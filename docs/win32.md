# 32-bit Windows games (`win32/`)

A translator and runtime for i386 PE executables (Direct3D 9 era games, e.g. Unreal Engine 3), sharing the approach
of the x86-64 pipeline: guest memory is a 4 GiB reservation, Win32 APIs are native shims (`win32/runtime/`), and DLLs
the game ships (PhysX, Ogg Vorbis, Bink, OpenSSL…) are translated as modules alongside the executable.

Games ported on this target so far: Blacklight: Retribution (BLR Classic, Unreal Engine 3) and Fallout: New Vegas
(Gamebryo; [fnv-mac](https://github.com/bmbowdish/fnv-mac), where this repository is a submodule).

A game project is a Makefile that sets a few variables and includes `win32/win32.mk`; its targets are `gen`
(translate), `boot` (build the binary), `app` (build the `.app`) and `runtime` (compile check without the game).
`make gen` needs Python 3 with `capstone`.

| Variable | |
|---|---|
| `GAME_EXE`, `APP_NAME`, `GAME_SRC` | The game's executable (32-bit PE, DRM removed), the app's name, the game's own sources (C or Objective-C): `main()` with the settings, `rt_init`, `rt_run` |
| `MODULE_DIR`, `MODULES` | DLLs the game ships, translated with it: `name.dll@base` in dependency order |
| `D3D9_BACKEND=metal` | Build with the Metal renderer only (no DXVK, no Vulkan in the app) |
| `FUNCS` | `address size` lines: function starts known exactly, for example a decompilation's function list (`recomp_w32.py --funcs`) |
| `NATIVE` | `address name` lines: guest functions replaced by native ones |
| `PATCHES` | `address code` lines: guest instructions replaced by C |
| `HOOKS` | `address code` lines: C run before the instruction at that address (game fixes hooked into translated code) |
| `CODE_PATCH` | `address hex-bytes` lines written over the image before translating (code a DLL rewrites at run time) |

## Opt-in behaviours

Behaviour added for a particular port is off by default, so a game that sets none of it builds and runs as before.
Build and translator switches (Makefile, default 0):

| Variable | |
|---|---|
| `DISCOVER2=1` | The translator's newer function-start heuristics, jump-table fallbacks and calls outside the image (`recomp_w32.py --discover2`) |
| `CXX_EH=1` | MSVC C++ exceptions: catch handlers as functions, setjmp frames for functions with catch blocks (`--cxx-eh`; with `RT_F_CXX_EH`) |
| `SM3_PP_FULL=1` | Offline shaders: partial precision at full precision (`sm3msl --pp-full`; with `RT_F_PP_FULL`) |
| `SHADER_INVARIANCE=1` | Metal shaders compiled with `-fpreserve-invariance`, offline and when the renderer compiles them at run time |
| `DEV_INFO_PLIST=1` | The development binary embeds an Info.plist (bundle ID: a persistent Metal shader cache) |
| `METAL_HUD=1` | The app relaunches with `MTL_HUD_ENABLED=1` so Metal's HUD can be shown (with `RT_F_METAL_HUD`) |
| `GDI=1` | `gdi32.c`: GDI drawing into memory DCs and DIB sections (bitmaps, font metrics, regions, palettes) for a game that draws with GDI; without it GDI calls are stubs that draw nothing |
| `FW_OPTIONAL=<names>` | Stand-ins for Windows libraries only some games link, from `runtime/optional/<name>.c`: `berkelium` (no in-game browser), `cuda` (the CUDA 4.1 runtime with no device), `nvtt` (NVIDIA Texture Tools that compress nothing), `teamspeak` (no voice chat) |

Run-time behaviours are bits of `rt_game.features`, set in the game's `main()` before `rt_init` (`RT_F_*`, listed with
what each does in `win32/runtime/rt32.h`): per-thread message queues, mouse grab and pixel deltas, wheel notches, focus
handling, sRGB layers, MetalFX present upscaling, frames in flight, the pipeline archive and encoder state cache,
DirectSound/DirectShow through COM, networking, the mimalloc guest heap, file-delete guards, path mapping, system DLL
handles and others.

`rt_game.features` has no bits left, so newer switches are bits of `rt_game.features2` (`RT_F2_*`):

| Bit | |
|---|---|
| `RT_F2_MODULES_ON_LOAD` | A `MODULES` DLL loads when the game asks for it with LoadLibrary (by path, or by name from the game folder, the app's Resources, the binary's folder or the current folder) and its DllMain runs then; at startup only the DLLs the executable imports are loaded. For a game that unpacks or picks its DLLs at run time |
| `RT_F2_INPUT_ROUTING` | Keys go to the window the game gave focus, mouse messages to the capture window or the deepest visible child under the cursor, in that child's client coordinates |
| `RT_F2_FIT_DRAWABLE` | The game's layer keeps its drawable's size, scaled to fit the window with bars, and the mouse is mapped through the bars (a game whose swap chain stays at one size) |
| `RT_F2_METAL_DEPTH_CLEARS` | Metal: a depth/stencil-only clear quad leaves the colour targets alone, and a viewport within a pixel of the target counts as a full clear |
| `RT_F2_METAL_CONSTANT_STREAMS` | Metal: a vertex stream bound with stride 0 is a constant-step layout (every vertex reads the same element, as on D3D9) |
| `RT_F2_METAL_SHORT_PIPELINE_WAIT` | Metal: a draw waits 30 ms, not 1 s, for a pipeline compiling in the background, then builds it itself |
| `RT_F2_WIN32_KEY_LPARAM` | WM_KEYDOWN/UP carry the Windows scan code and the extended-key bit, and left and right Shift, Ctrl and Alt are told apart |
| `RT_F2_DRAG_MOTION` | Dragging with any mouse button moves the mouse, as on Windows |
| `RT_F2_DINPUT_MOUSE_BUFFER` | DirectInput's mouse returns buffered motion, wheel and button events from GetDeviceData (Unreal Engine 3 reads it only that way) |
| `RT_F2_DESTROY_CLOSES_WINDOW` | DestroyWindow closes the Mac window and drops the window's queued messages |
| `RT_F2_CHILD_WINDOW_LAYERS` | A child window presents through its top-level window's layer (a D3D device made on a child window) |
| `RT_F2_FULLSCREEN_ON_DISPLAY` | Going fullscreen first moves the window to the display it is on |
| `RT_F2_CURSOR_ON_ACTIVATE` | The game's cursor state is applied again when the app comes to the front |
| `RT_F2_STEAM_INTERFACES` | ISteamClient's GetISteam* calls return the interfaces (otherwise 0, as before) |

`rt_game.display_width` and `display_height` give the game a fixed screen size (GetSystemMetrics, the desktop window)
for a game that sizes itself to the screen but was drawn for one resolution. The DXVK path's KosmicKrisp library cache (kosmickrisp/patches/0006) is on with `KK_LIBRARY_CACHE=1`.

Shaders built by an older `sm3msl` must be rebuilt (`make shaders`): the vertex attribute scale buffer is now
`float4[16]`, and the runtime's shader cache moved to `shader_cache_v4`.

| Area | |
|---|---|
| Direct3D 9 | `d3d9_metal.cpp` + `mtl_render.m`: a Direct3D 9 device on Metal (`D3D9_BACKEND=metal`, or `RT_D3D9=metal` in a DXVK build), with SM3 shaders converted by `sm3msl` (dxbc-spirv + SPIRV-Cross) and cached as Metal libraries and a pipeline archive; or DXVK on KosmicKrisp (`d3d9_dxvk.cpp`). `d3d9_bridge.cpp` turns the 32-bit guest's COM calls into either backend's |
| Input | `user32.c` (window, cursor, capture), `dinput8.c` (buffered keyboard and mouse), `cocoa32.m` (the Cocoa host: window, fullscreen, mouse grab, Metal HUD) |
| Direct3DX 9 | `d3dx9.c`: the D3DX 9 functions games import (math and helpers) |
| Audio | `dsound.c`: DirectSound 8 buffers mixed onto a `host/audio.h` stream; `xaudio2_9.c`; `mmio.c` (wave files) |
| Video, music | `dshow.m`: DirectShow graphs played through AVFoundation (music); Bink through the game's own `binkw32.dll`, translated as a module |
| Memory | `gheap.c`: the guest heap on mimalloc with `RT_F_GUEST_MIMALLOC` (`RT_HEAP_MB`, default 1536) |
| Controllers | `win64/runtime/gamepad.m`: GameController as XInput, shared with the 64-bit runtime |
| Scripted input | `dinput8.c`: `rt_game.dinput_filter` (`RtDinputFilter`, `rt32.h`) lets a game change the keyboard and mouse state DirectInput reports and drop buffered key events (keys a script holds, taps or disables); `rt_dinput_key_down` (the user's key) and `rt_dinput_queue_key_event` for the game's own code |
| Steam, network | `steam32.c` (Steamworks SDK 1.41 flat API), `winsock.c` |

## Settings of the Metal renderer

| Setting | |
|---|---|
| `RT_D3D9=metal` | Use the Metal renderer (a build with DXVK; a `D3D9_BACKEND=metal` build always does) |
| `RT_D3DM_OCCLUSION=0` | Answer every occlusion query "visible" (real queries are on by default) |
| `RT_D3DM_OCC_WAIT_US=µs` | How long a frame may wait for occlusion results (default 1000) |
| `RT_METAL_FRAMES=1..3` | Command buffers the CPU may queue ahead of the GPU (default 3; 2 with `RT_F_METAL_2_FRAMES`). A game that commits several a frame (occlusion query batches) gets less than that many frames |
| `RT_METAL_TIMING=1` | Every 120 frames, per frame: command buffers, GPU busy time, and the time the CPU waited for a free command buffer and for a drawable |
| `RT_METALFX=0` | No MetalFX upscaling (on with `RT_F_METALFX_PRESENT` when the game renders below the window's pixel size; Cmd+Shift+U toggles it) |
| `RT_PANEL_MODE=0` / `1` | Fullscreen on a scaled display mode (a 4K panel at "looks like 2560x1440", drawn at 5120x2880) switches that display to its panel's own pixels until fullscreen ends, never at a lower refresh rate; macOS puts the mode back when the game quits (on with `RT_F_PANEL_MODE`) |
| `RT_DISPLAY=<name>` | The display the game's window opens and goes fullscreen on, by its name in macOS's Displays settings (default: the one in use); the D3D9 mode list goes up to its size |
| `RT_D3DM_NOVSYNC=1` | Present without waiting for the display |
| `RT_RENDER_SCALE=0..1` | Render the scene below the window's pixel size and upscale it with MetalFX (temporal by default; `RT_TAA=0` for spatial) |
| `RT_FORCE_AF=n` | Anisotropic filtering forced to n |
| `RT_BACKGROUND=1` | The game's window is shown but neither focused nor brought forward, and the game is told it is active (scripted runs) |
| `RT_NO_MOUSE_GRAB=1` | Do not capture the mouse |
| `RT_MSL_DUMP` | Dump the converted Metal shaders |
| `RT_METAL_HUD=1` | Start with Metal's performance HUD shown (Cmd+Shift+H toggles it; `RT_NO_METAL_HUD=1` disables it). On macOS 27 the HUD exists only with this set, and Cmd+Shift+H does not hide it |
| `RT_METAL_NO_AUTOCACHE`, `RT_METAL_NO_ARCHIVE`, `RT_METAL_NO_STATE_CACHE`, `RT_METAL_FULL_CONSTS` | Turn off the shader cache build, the pipeline archive, the encoder state cache, per-shader constant uploads |
| `RT_SHOT_DIR=dir` | Debug requests: a file `bb.req` / `rts.req` / `frame.req` there dumps the back buffer, all render targets, or logs the next frame's draws |
| `RT_CODE_PATCHES=file` | Records the bytes a DLL changes in the game's code (through VirtualProtect), for the translator's `--code-patch` / `CODE_PATCH` |
| `RT_TRACE_KEYS=1` | Logs keys, mouse buttons (arriving, read, or flushed by the game), mouse capture and focus changes |
| `RT_TRACE_DSOUND=1` / `all` | Logs DirectSound buffer calls: of stereo (music, video) buffers, or of every buffer with `all` |
| `RT_TRACE_DSHOW=1`, `RT_TRACE_NET=1` | Log DirectShow releases, pauses, stops and volume changes; winsock and WinINet connections and requests |
| `RT_D3DM_TRACE=1` | Logs the Metal D3D9 device's calls |
| `RT_D3DM_PCF=1` | Sampling a fixed-point depth texture compares (NVIDIA-style hardware PCF); off, the adapter reports AMD, whose engines don't expect it |
| `RT_D3DM_MSAA_ALL=1` | MSAA also for render targets smaller than the back buffer |
| `RT_D3DM_NO_PRELOAD=1` | Don't compile the shaders seen in earlier runs at startup |
| `RT_TAA_MIPBIAS=b`, `RT_TAA_REACTIVE_VALUE=v`, `RT_TAA_REACTIVE_RADIUS=px` | Temporal upscaling (`RT_RENDER_SCALE` below 1): texture mip bias (default -0.9), the reactive mask's value (0.8) and radius (6) |
| `RT_BORDERLESS_FULLSCREEN=1` | Fullscreen covers the screen with a frameless window instead of a fullscreen space (macOS holds a game in a fullscreen space to the display's refresh rate) |
| `RT_SEND_DEACTIVATE=1` | Send WM_ACTIVATE(WA_INACTIVE) when the app goes to the background even with `RT_F_NO_DEACTIVATE` |
| `RT_AUTOMOUSE="<s>:<x>/<y>[/click\|/rclick],..."` | Scripted runs: moves (and clicks) the mouse at those times, in back-buffer pixels, like `RT_AUTOKEYS` for keys |
| `RT_SHOT_AT=5,20,60` | Scripted runs: a PNG of each of the game's windows at those seconds, into `RT_SHOT_DIR` |
| `RT_CMD_FILE=path` | Scripted runs: commands written to that file (`click`, `rclick`, `move`, `key`, `type`, `sleep`, `shot`) are carried out and the file deleted |
