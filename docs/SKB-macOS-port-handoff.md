# SENRAN KAGURA Burst Re:Newal — macOS port handoff (Recomp-Framework)

Port of the Windows x64 release to a native Apple Silicon `.app` using
[NightSightProductions/Recomp-Framework](https://github.com/NightSightProductions/Recomp-Framework).
Copy this doc (and the game folder) to the Mac; everything else happens there.

Work-in-progress copy note: the only game copy available is a non-Steam (CODEX) install.
That is fine: the recomp **never loads `steam_api64.dll`** — the runtime resolves those
imports itself and runs the Steam layer offline. Single-player game, so nothing is lost.
Do **not** copy `codex64.dll`, `GameOverlayRenderer64.dll`, `_CommonRedist/`,
`unins000.exe/.dat`, or `soundtrack/` to the Mac.

---

## 1. What the game is (from PE inspection, already done)

`SKBurstReNewal.exe`: x64 PE32+, GUI, preferred base **`0x140000000`** (exactly the guest
base the runtime reserves — no rebase needed), full `.pdata` (good function discovery),
VS2012 build, entry `0x2f1e8c`. Engine + CRIWARE middleware (USM movies, ADX audio) are
**statically linked** — the exe is the only code to translate.

| Subsystem | Imports | Runtime coverage |
|---|---|---|
| Graphics | `D3D11CreateDeviceAndSwapChain` (d3d11.dll), `D3DX11GetImageInfoFromMemory` (d3dx11_43.dll) | **Gap** — needs DXVK d3d11 modules (§7) + a small shim (§8) |
| Input | `DirectInput8Create` (DINPUT8), `XINPUT1_3.dll` **ordinal 2** (= XInputGetState) | `dinput.c` + GameController; ordinal shim fallback in §10 |
| Window | USER32/GDI classic (RegisterClassExA, PeekMessageA, ClipCursor, ShowCursor…) | `user32.c`, `window.c`, `cocoa.m` |
| CRT | MSVCR110 / MSVCP110 (~250 exports) | `vcruntime.c`, `msvcp.c`, `ucrt.c`, `cxxeh.c` |
| Steam | 9 flat `SteamAPI_*` functions | `steam.c` → real `libsteam_api.dylib`, or offline |
| COM | CoInitialize/Ex, CoCreateInstance, CoSetProxyBlanket | `input.c`/`wasapi.c` hooks (audio CLSIDs); unknown CLSIDs log + "class not registered" |
| Files | FindFirstFile/Next, ReadFile, MapViewOfFile, INI APIs | loose `GameData/` tree — easy virtualization |

Textures live in custom containers (no loose .dds/.png found), shaders in
`GameData/Binary/shader/*.bin`. Movies are CRI `.usm` (decoded in-guest; no FFmpeg needed).

## 2. Mac requirements

- Apple Silicon Mac, **macOS 26 or newer** (the build targets `MACOS_MIN=26.0`).
- Xcode Command Line Tools: `xcode-select --install`.
- Rosetta (for the instruction fuzzer only): `softwareupdate --install-rosetta`.
- Python 3 with the exact versions the translator expects:
  ```
  pip3 install capstone==5.0.6 lief==0.16.6
  ```
- Homebrew, then the KosmicKrisp driver toolchain:
  ```
  brew install llvm libclc spirv-llvm-translator
  ```
- Vulkan SDK (LunarG) installed so the build finds it at `/usr/local`
  (`/usr/local/lib/pkgconfig`, `/usr/local/lib/libvulkan.1.dylib` — symlink from
  `~/VulkanSDK/<ver>/macOS/...` into `/usr/local` if the installer doesn't).
  Only needed to build the Vulkan driver (once).

## 3. Layout on the Mac

```
~/Recomp-Framework/            # the framework (git clone --recursive)
~/SKB-port/                    # the game project (copy of template/, §6)
~/Games/SENRAN KAGURA Burst Re Newal/   # the game copy (21.5 GB)
    SKBurstReNewal.exe
    GameData/                  # all of it — the app reads this at runtime
```

- Clone with submodules: `git clone --recursive https://github.com/NightSightProductions/Recomp-Framework`
- Game copy: only `SKBurstReNewal.exe` + `GameData/` (exFAT drive or network share).

## 4. Game project (`~/SKB-port/Makefile`)

```make
FW        = $(HOME)/Recomp-Framework
GAME_EXE  = orig.exe
APP_NAME  = SKBurstReNewal
BUNDLE_ID = com.example.skb-recomp
GAME_SRC  = game.c
NATIVE    = native.txt
PATCHES   = patches.txt
include $(FW)/recomp.mk

# ---- DXVK D3D11, translated as guest modules (see §7) ----
$(eval $(call MODULE_RULES,d3d11,dxvk-x64/d3d11.dll,gen_d3d11,--rebase 160000000,))
$(eval $(call MODULE_RULES,dxgi,dxvk-x64/dxgi.dll,gen_dxgi,--rebase 161400000,))
EXTRA_LIBS_FORCE += $(BUILD)/libd3d11.a $(BUILD)/libdxgi.a
```

Link the exe:
```
ln -s "$HOME/Games/SENRAN KAGURA Burst Re Newal/SKBurstReNewal.exe" orig.exe
```

## 5. `~/SKB-port/game.c`

```c
#include "game.h"

const RtGame rt_game = {
    .name = "SENRAN KAGURA Burst Re:Newal",
    .exe = "SKBurstReNewal.exe",
    .win_dir = "C:\\Games\\SKBurstReNewal",   // where the game believes it lives (stable, any valid path)
    .data_name = "skb-recomp",                // ~/Library/Application Support/skb-recomp (saves, INI copies)
    .log_name = "SKB-recomp",                 // ~/Library/Logs/SKB-recomp.log  <-- your main debug source
    .env_prefix = "SKB",                      // SKB_GAME_DIR, SKB_DATA_DIR, SKB_STEAM_OFFLINE ...
    .steam_folder = "SENRAN KAGURA Burst Re Newal",
    .steam_app_id = 639770,                   // verify on the Steam store page if Steam features ever matter
    .relaunch_prefix = NULL,                  // exe spawns no other processes (no CreateProcess in imports)
    .extra_args = NULL,
    .cloud_save_dir = NULL,                   // no Steam Cloud (offline copy)
    .computer_name = "MAC",
    .pick_folder_msg = NULL,                  // default asks for the folder with SKBurstReNewal.exe
    // offline Steam: single-player copy, no Steam client
    .steam_offline_logged_off = 1,            // BLoggedOn reports false, like Steam in offline mode
    .offline_no_http = 1,                     // WinHTTP reports unavailable -> no web requests
    .win32_cursors = 1,                       // game imports SetCursor/ShowCursor/LoadCursorFromFileA
    // tuning knobs if camera/cursor misbehaves (leave 0 first):
    // .virtual_cursor = 1, .raw_mouse_hid = 1,
};
```

## 6. Build order (first bring-up)

```bash
cd ~/Recomp-Framework
make -C ~/SKB-port kosmickrisp     # once: Mesa Vulkan driver (~long build; needs §2 toolchain)
make -C ~/SKB-port gen             # translate the exe -> gen/code_*.c  (watch for "unsupported" lines)
make -C ~/SKB-port boot            # link runtime + translated game (first link wants the DXVK libs: do §7 first)
make -C ~/SKB-port app             # build/SKBurstReNewal.app
```

Run the app; on first launch it asks for the game folder (or set `SKB_GAME_DIR`).
Read `~/Library/Logs/SKB-recomp.log` — **this log drives the whole port**: unimplemented
imports, unknown COM CLSIDs, and unbound guest jump targets are all reported there.

## 7. DXVK d3d11 modules (the main engineering item)

The runtime implements Vulkan and OpenGL, not D3D11. The framework's own precedent
(`rt.c`: a UE4 port running DXVK as translated DLLs) is the path: translate DXVK's
Windows x64 `d3d11.dll` + `dxgi.dll` as modules. The game's `d3d11.dll` import then
resolves into the translated module, and DXVK's Vulkan calls flow into the runtime's
`vulkan.c` → KosmicKrisp → Metal (`spvfix.c` + the two Mesa patches handle Metal quirks).

1. Grab a DXVK Windows release tarball (github.com/doitsujin/dxvk/releases, x64 binaries;
   2.x needs Vulkan 1.3 — KosmicKrisp reports 1.4.0, fine):
   ```
   cd ~/SKB-port
   tar xzf dxvk-2.7.1.tar.gz --strip-components=2 -C . dxvk-2.7.1/x64/d3d11.dll dxvk-2.7.1/x64/dxgi.dll
   mkdir -p dxvk-x64 && mv d3d11.dll dxgi.dll dxvk-x64/
   ```
2. The `MODULE_RULES` lines in §4 translate them rebased into the guest DLL range
   `0x160000000`–`0x164000000` (bases must not overlap; DXVK d3d11 is >8 MB, hence the
   20 MB spacing). Both register themselves and load on first use.
3. `make gen-d3d11 gen-dxgi` then `make boot`. DXVK is large C++ (exceptions/RTTI —
   `cxxeh.c` covers it); if the log shows call-corruption weirdness, retry the module
   rules with `--no-abi-trim` (MinGW hand-written asm can skip the Win64 ABI).
4. First run: expect shader-creation traffic in the log (`[rt]`, `[vk]` lines). Debug
   shaders/pipelines with `RT_VK_DUMP=dir` (per-frame snapshots, F9 pipeline hiding) and
   `RT_GPU_CAPTURE=seconds` (Metal `.gputrace` for Xcode).

## 8. The d3dx11 shim (game.c)

The game's only d3dx11 import is `D3DX11GetImageInfoFromMemory`. Add to `game.c`
(the `I_<dll>_dll_<name>` symbol is exactly how runtime import shims are named):

```c
#include "rt.h"

// HRESULT D3DX11GetImageInfoFromMemory(LPCVOID pSrcData, SIZE_T SrcDataSize, D3DX11_IMAGE_INFO *pSrcInfo)
void I_d3dx11_43_dll_D3DX11GetImageInfoFromMemory(CPU *c) {
    const uint8_t *p = PTR(A0);
    size_t n = (size_t)A1;
    void *info = PTR(A2);
    rt_log("[d3dx11] GetImageInfoFromMemory(%p, %zu)\n", (const void *)p, n);
    if (!info) { RET(-1); return; }              // E_FAIL; extend per what the log shows
    uint32_t w = 0, h = 0, fmt = 0;              // DXGI_FORMAT 0 = unknown
    if (n > 128 && !memcmp(p, "DDS ", 4)) {      // DDS: header dwWidth/dwHeight at +12/+16
        w = rd32(A0 + 12); h = rd32(A0 + 16); fmt = 21;   // 21 = DXGI_FORMAT_B8G8R8A8_UNORM guess
    }
    if (!w || !h) { RET(-1); return; }           // add PNG/JPG/TGA branches when the log names them
    uint32_t *u = info;                          // D3DX11_IMAGE_INFO: verify field order against the
    u[0] = w; u[1] = h; u[2] = 1; u[3] = 1; u[4] = 1;   // June 2010 SDK d3dx11.h (Width,Height,Depth,
    RET(0);                                      // MipLevels,ArraySize,Format,...)
}
```

Start with logging + failure return, run the game, and implement only the image types
the log actually reports (no loose image files exist in `GameData/`, so it may rarely fire).

## 9. Validation & iteration

```bash
make -C ~/SKB-port fuzz    # differential test: translated vs original x86 (under Rosetta), 96 trials/form
```

- Crash / hang: `RT_WATCHDOG=seconds` (periodic dump of what each guest thread runs).
- Suspect a translated function vs native: `RT_NATIVE_OFF=all` (or an address list).
- In-game logging at a chosen instruction: `--probes FILE`; replace single instructions
  with C: `patches.txt`; replace whole guest functions with native ones: `native.txt`.
- Perf: `make app PGO=gen BUILD=build-pgo` → play → `make pgo-merge` → `make app PGO=use`.
- Useful env: `SKB_GAME_DIR=...`, `SKB_STEAM_OFFLINE=1`, `RT_FPS=1`, `RT_SCREENSHOT=n`.

## 10. Known rough edges / order of attack

1. **XInput by ordinal** — the exe imports `XINPUT1_3.dll` **ordinal 2** (XInputGetState).
   If the first log shows it unimplemented, add a shim in `game.c` named per the log
   (`I_xinput1_3_dll_ord2`-style) that calls the runtime's `gamepad_state(user, st, 0)`
   (16-byte XINPUT_STATE: packet number + buttons/triggers/sticks) and `RET(0)`, or
   `RET(1167)` (ERROR_DEVICE_NOT_CONNECTED) when no pad.
2. **Unknown COM CLSIDs** — `[ole32] CoCreateInstance(...): class not available` lines.
   `CoSetProxyBlanket` returning 0 is fine (0 = S_OK).
3. **Cursor/camera feel** — toggle `win32_cursors`, then `virtual_cursor` /
   `raw_mouse_hid` in `game.c`.
4. **d3dx11 struct layout** — if textures come in wrong, check the `D3DX11_IMAGE_INFO`
   field order against the June 2010 DirectX SDK header and fix the shim writes.
5. **Audio** — CRI ADX is static; it should come out through XAudio2/WASAPI (runtime
   implements both). Trace with `RT_AUDIO_TRACE=1` if silent.

## 11. Optional polish

- Bundle the exe image into the app so it's self-contained:
  `make app APP_FLAGS="--resource"` (uses `rt_game.image`; the game folder still supplies `GameData/`).
- Register with Steam for Mac via NSR (needs [NotProton](https://github.com/NotProtonNot/NotProton))
  so the game starts from its own library entry with the overlay — only useful if a
  Steam copy is ever used:
  ```
  python3 ~/Recomp-Framework/tools/nsr.py add --appid 639770 --app /Applications/SKBurstReNewal.app \
      --pass-paths --exe 'SKBurstReNewal.exe'
  ```

## 12. Quick reference

```bash
git clone --recursive https://github.com/NightSightProductions/Recomp-Framework ~/Recomp-Framework
xcode-select --install && softwareupdate --install-rosetta
pip3 install capstone==5.0.6 lief==0.16.6
brew install llvm libclc spirv-llvm-translator          # + Vulkan SDK in /usr/local
cp -R ~/Recomp-Framework/template ~/SKB-port            # then Makefile + game.c from §4/§5
ln -s "$HOME/Games/SENRAN KAGURA Burst Re Newal/SKBurstReNewal.exe" ~/SKB-port/orig.exe
cd ~/SKB-port
make kosmickrisp        # once
make gen gen-d3d11 gen-dxgi
make boot app
open build/SKBurstReNewal.app
tail -f ~/Library/Logs/SKB-recomp.log
```
