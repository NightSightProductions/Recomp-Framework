# SENRAN KAGURA macOS recomp ports — build & self-contained bundle reference

Audience: whoever ports the next Windows game with this framework. Everything here was
produced on an Apple-Silicon Mac (M2 Ultra, macOS 26) with the framework at
`/Users/chris/Projects/Recomp-Framework`. Companion docs: `port-game.md` (the
one-command tool), `senran-missing-apis-roadmap.md` (the API gap analysis),
`SKB-macOS-port-handoff.md` (the Burst bring-up), `test-harness.md` (scripted input).

Evidence labels used below:

- **[verified]** — executed and observed in this environment; the command/output is quoted.
- **[pre-existing]** — already present in the framework's uncommitted working tree before this
  effort; read and cited here, but not independently reproduced start-to-finish by this author.
- **[inference]** — a reasonable conclusion that was not directly proven.

---

## 1. Overview

### 1.1 The four games

| Game | exe | machine | runtime track | Steam app ID | source install |
|---|---|---|---|--:|---|
| SENRAN KAGURA Burst Re:Newal | `SKBurstReNewal.exe` | PE32+ (0x8664) | 64-bit (`runtime/`) | 889510 | `/Users/chris/games/Windows/SENRAN KAGURA Burst Re Newal` |
| Senran Kagura Estival Versus | `SKEstivalVersus.exe` | PE32+ (0x8664) | 64-bit (`runtime/`) | 502800 | `/Users/chris/games/Windows/Senran Kagura Estival Versus` |
| Senran Kagura Peach Beach Splash | `SKPeachBeachSplash.exe` | PE32+ (0x8664) | 64-bit (`runtime/`) | 696170 | `/Users/chris/games/Windows/Senran Kagura Peach Beach Splash` |
| Senran Kagura Shinovi Versus | `SKShinoviVersus.exe` | PE32 (0x14C) | 32-bit (`win32/runtime/`) | 411830 | `/Users/chris/games/Windows/Senran Kagura Shinovi Versus` |

All four x64 images have preferred base `0x140000000` (the guest base the runtime reserves,
`runtime/rt.c`), so no rebase is needed. Shinovi's PE32 image is loaded into the low guest
window by the 32-bit runtime.

### 1.2 The Windows source installs

The sources are ordinary Steam-style installs containing the exe, `GameData/` (and, for
Shinovi, many loose asset folders), plus `_CommonRedist/` (VC++ 2012 redists on the x64
games), leftover logs and — in this environment — a stale `.app` from an earlier experiment.
They are read-only inputs: **nothing under `/Users/chris/games/Windows/` is modified by the
build.** The only writes that ever land there are DXVK's own `*_d3d11.log` / `*_dxgi.log`
files, which the runtime does not control.

### 1.3 Final self-contained bundle layout **[verified]**

Each game is a normal, moveable `.app` whose game data lives inside it:

```
/Users/chris/games/<Game>/<App>.app/Contents/
    MacOS/<App>                       the runtime + recompiled game (arm64)
    Frameworks/kosmickrisp/           the Mesa KosmicKrisp Vulkan driver (+ loader) [both tracks]
    Frameworks/libdxvk_d3d9.dylib     native DXVK d3d9 backend                [32-bit only]
    Resources/game/                   THE GAME FOLDER: exe + GameData/ + everything
    Resources/modules/                translated guest DLLs                   [64-bit only]
    Resources/kosmickrisp/            ICD json, drirc.d, VERSION
    Info.plist, <App>.icns, <App>.png
```

The exe image the runtime loads lives inside `Contents/Resources/game/<exe>`. At launch the
runtime resolves the game folder **relative to the executable** and never consults an
external folder, an env var, a remembered path, or the folder picker:

- 64-bit: `runtime/boot.c` `bundle_data_dir(argv0)` → `<exe dir>/../Resources/game`, used when
  `rt_game.bundle_data` is set (field in `runtime/game.h`).
- 32-bit: `win32/runtime/rt32.c` `rt_resolve_bundle_dir()` sets `rt_game_dir` to
  `<exe dir>/../Resources/game`; `game.c` calls it before `chdir()`.

Both make the runtime's path mapper (`[files] C:\Games\Game -> .../Resources/game`, 64-bit
`runtime/files.c:69`; `win32/runtime/imports.c` `rt_host_path` for 32-bit) map the game's
install directory onto the bundle. Saves/config still default to
`~/Library/Application Support/<data_name>/` for non-install drives.

**Proof that `Windows/` is not needed** (details in §5.4): with
`/Users/chris/games/Windows` renamed to `Windows.hidden`, every app still booted and rendered
a title/menu frame, and its log begins
`[boot] game folder /Users/chris/games/<Game>/<App>.app/Contents/MacOS/../Resources/game`.

Deliverables and logical sizes (APFS copy-on-write clones, so physical usage is far lower;
`du` reports apparent bytes):

| App path | logical size |
|---|---|
| `/Users/chris/games/SENRAN KAGURA Burst Re Newal/SKBurstReNewal.app` | 22 GB |
| `/Users/chris/games/Senran Kagura Estival Versus/SKEstivalVersus.app` | 18 GB |
| `/Users/chris/games/Senran Kagura Peach Beach Splash/SKPeachBeachSplash.app` | 22 GB |
| `/Users/chris/games/Senran Kagura Shinovi Versus/SKShinoviVersus.app` | 5.0 GB |

---

## 2. Build pipeline and exact commands

### 2.1 The one-command tool

`./port-game` is a zsh wrapper that runs `tools/port_game.py` with `/usr/bin/python3`.
The tool detects the exe and architecture, creates the project, installs pinned Python
dependencies into `<project>/.venv` (`capstone==5.0.6`, `lief==0.16.6`), translates the exe,
builds translated DLL modules, builds native dependencies, runs the precheck, packages the
app and (with `--game-data`) bundles the game folder.

Basic use:

```sh
/Users/chris/Projects/Recomp-Framework/port-game \
    "/Users/chris/games/Windows/<Game>" --output "/Users/chris/games/<Game>" \
    [--exe <name.exe>] [--steam-app-id <id>]
```

Options that matter here: `--output` now accepts spaces; `--exe` disambiguates when a stale
`.app/Contents/Resources/orig.exe` also looks like a game exe; `--steam-app-id` bakes the
offline Steam identity into `game.c`.

Exact commands used for the four ports **[verified]**:

```sh
port-game "/Users/chris/games/Windows/SENRAN KAGURA Burst Re Newal" \
    --output "/Users/chris/games/SENRAN KAGURA Burst Re Newal" --steam-app-id 889510
port-game "/Users/chris/games/Windows/Senran Kagura Estival Versus" \
    --output "/Users/chris/games/Senran Kagura Estival Versus" --steam-app-id 502800
port-game "/Users/chris/games/Windows/Senran Kagura Peach Beach Splash" \
    --output "/Users/chris/games/Senran Kagura Peach Beach Splash" --steam-app-id 696170
port-game "/Users/chris/games/Windows/Senran Kagura Shinovi Versus" \
    --exe SKShinoviVersus.exe --output "/Users/chris/games/Senran Kagura Shinovi Versus" --steam-app-id 411830
```

### 2.2 Generated project

`<project>/` (e.g. `/Users/chris/games/Senran Kagura Shinovi Versus/`) holds:

- `Makefile` — sets `FW`, `GAME_EXE=orig.exe`, `APP_NAME`, `BUNDLE_ID`, `GAME_SRC=game.c`,
  `PYTHON`, `MACOS_MIN=26.0`, `GAME_DATA=<windows folder>=game`, `APP_SIGN=code` (32-bit also
  `FFMPEG_OUT=<cache>/ffmpeg`), then `include $(FW)/recomp.mk` or `$(FW)/win32/win32.mk`.
- `game.c` — the per-game `RtGame`/`RtGame32` (names, offline Steam, `.bundle_data = 1`).
- `orig.exe` — a symlink to the Windows exe (translation input).
- `port.json`, `native.txt`, `patches.txt`, `.venv/`, `build.log`, `gen/`, `build/`, `modules/`.

### 2.3 Translation (`make gen`)

- 64-bit: `tools/recomp64.py` (capstone/lief) → `gen/code_*.c`, `gen/tables.c`.
- 32-bit: `win32/tools/recomp_w32.py` (capstone) → `gen/`.

`recomp64.py`/`recomp_w32.py` take `--native FILE` and `--patches FILE`, and the 32-bit one
also `--starts FILE` / `--probes FILE` (see §3, §4.2).

### 2.4 Translated guest modules (`MODULE_RULES`)

`MODULE_RULES` in `recomp.mk` translates a real DLL into a guest module (rebase into the DLL
segment at `0x160000000`, `runtime/rt.c:323`) and force-loads its archive:

- x64 DXVK: `d3d11` at `--rebase 160000000`, `dxgi` at `--rebase 161400000`
  (`tools/port_game.py` `DXVK_MODULES`).
- x64 CRT: `msvcr110` at `--rebase 162000000 --table-targets`, `msvcp110` at `--rebase 162800000`
  (`CRT_MODULES`). `--table-targets` also exports the CRT's data symbols
  (`_fmode`, `_commode`, `_acmdln`, …).
- The guest DLL files are copied to `<project>/modules/` and the app carries them at
  `Contents/Resources/modules/` (`APP_FLAGS += --resource modules`); `runtime/rt.c`
  `rt_module_file()` maps them from there.

### 2.5 Native dependencies

- 32-bit DXVK d3d9: `win32/dxvk.mk` builds `third_party/dxvk` (git submodule, with
  `patches/dxvk/0001-macos-native-build.patch`) into `build/dxvk/libdxvk_d3d9.dylib`
  (meson/ninja, `-Denable_d3d9=true`). Bundled as `--lib` into `Contents/Frameworks/`.
- FFmpeg: `win32/ffmpeg.mk` builds a minimal static `third_party/ffmpeg` (ASF demuxer,
  WMV/VC-1/WMA decoders) for the WMV path (`win32/runtime/wmvcore.c`). Installed to a
  space-free shared prefix (see §3, `FFMPEG_OUT`).
- KosmicKrisp (Mesa Vulkan driver for Metal): `kosmickrisp.mk` clones/patches Mesa, builds
  `external/kk-install`, and stages driver + loader + ICD + driconf into `$(BUILD)/kosmickrisp`.
  `make_app.py` splits code (`Frameworks/kosmickrisp/*.dylib`) from data
  (`Resources/kosmickrisp/`) because codesign rejects non-code files under Frameworks.
- vkd3d-shader (`win32/shader.mk`): static `libvkd3d-shader.a` used by `win32/runtime/d3dx9_shader.c`
  and the 64-bit `runtime/d3dx11.c`.

### 2.6 Packaging / bundling (`make app` → `tools/make_app.py`)

```
make_app.py <binary> <game_exe> build/<App>.app --name <App> --display-name <App> \
    --bundle-id ... --category ... \
    --resource modules \
    --game-data "/Users/chris/games/Windows/<Game>=game" --sign code \
    [--lib build/dxvk/libdxvk_d3d9.dylib] [--icon ...]
```

- `--game-data SRC[=NAME]` materializes `SRC` into `Contents/Resources/<NAME>` (default
  `game`) with an **APFS copy-on-write clone** (`cp -c -R`), falling back to `cp -R` if
  cloning is unavailable. If the destination already holds data it is **moved aside and moved
  back** (an instant rename), so a rebuild never re-copies/gigabytes. [verified]
- `--sign full|code|none`: `full` signs every dylib and the whole bundle; `code` signs only the
  dlopened dylibs (the executable stays linker-signed); `none` signs nothing.

Convenience: `make -C "<project>" app`, `make -C "<project>" precheck`.

### 2.7 Shared cache

`tools/port_game.py` writes inputs no project should carry itself to
`$RECOMP_CACHE` (default `~/Library/Caches/recomp-framework`):

```
~/Library/Caches/recomp-framework/
    dxvk-2.7.1.tar.gz        the pinned DXVK Windows release (download source)
    dxvk-x64/{d3d11,dxgi}.dll   translated x64 modules' inputs
    crt110/{msvcr110,msvcp110}.dll   extracted from a game's vcredist, reused by the next
    kosmickrisp/             the built Mesa driver stage
    ffmpeg/                  the static FFmpeg install (space-free FFMPEG_OUT)
```

### 2.8 End-to-end touch points

```
port-game → venv → gen (recomp*.py) → gen-<module> (DXVK/CRT) → precheck
         → make ffmpeg dxvk   (32-bit only)   → make app (make_app.py)
              └── make_app: binary + modules/dylibs + KosmicKrisp + --game-data clone + sign
```

---

## 3. Every framework/tooling change, grouped

The framework's working tree was already heavily modified before this effort; the groups
below include both those changes and the ones made here. `M` = modified, `??` = new
(untracked). No commits were made.

### Translation / tooling

| File | Purpose |
|---|---|
| `tools/precheck.py` (`??`) | Compare a PE's imports against the strong shims the runtime/project/module tables define; report the ones that would hit `unimpl_import`. Weak translator stubs don't count. |
| `tools/recomp64.py` (`M`) **[pre-existing]** | x64 translator: SSE4.2 string-compare/crc32, switch tables that leave the function, improved function discovery. |
| `win32/tools/recomp_w32.py` (`M`) | x86 translator; `--starts` seeds and `--probes`; function discovery includes non-aligned this-adjusting thunks (§4.2). |
| `tools/test_harness.py` (`??`) + `win32/runtime/input_script.c` (`??`) + `runtime/window.c` (`M`) | `RT_INPUT_SCRIPT`: timed key/pad steps and shot= captures injected in-process (no Accessibility/Screen Recording); frame classifier in Python. `test-harness.md`. |
| `tools/port_game.py` (`??`) | The one-command port: spaces-safe output, shared cache, DXVK/KosmicKrisp/CRT acquisition, offline `game.c`, `GAME_DATA`/`APP_SIGN`. |
| `tools/make_app.py` (`M`) | Bundle packaging: `--game-data` CoW clone + preserve, `--sign full/code/none` (§2.6). |
| `port-game` (`??`) | zsh wrapper around `tools/port_game.py`. |
| `win32/shader.mk` (`??`) | Static vkd3d-shader for D3DX shader compilation. |

### 64-bit runtime (`runtime/`)

| File | Purpose |
|---|---|
| `runtime/d3dx11.c` (`??`) | `d3dx11_43.dll` shims: `D3DX11GetImageInfoFromMemory`, `D3DX11CreateTextureFromMemory`, `D3DX11CompileFromMemory` (DDS/BMP/PNG header decode; HLSL→DXBC via vkd3d-shader). |
| `runtime/user32.c` (`M`) | `gdi32` text metrics (`GetTextMetricsW`, `GetGlyphOutlineW`), dialog-message guards, and `wvsprintfA` (varargs over a guest va_list via `ucrt_format`). |
| `runtime/kernel32.c` (`M`) | `WritePrivateProfileSectionA` (INI-writer no-op, mirrors `WritePrivateProfileStringA`). |
| `runtime/rt.c`, `runtime/rt.h` (`M`) **[pre-existing]** | Guest/import plumbing, DLL segment, dispatch, WMI/COM helpers. |
| `runtime/wbem.c`, `runtime/oleaut32.c/.h`, `runtime/gamepad_identity.c`, `runtime/gamepad.h` (`??`) | Win32 WMI + OLE Automation + GameController identity so controller enumeration works and the WMI `Next` contract is correct (§4.1). |
| `runtime/boot.c` (`M`), `runtime/game.h` (`M`) | `bundle_data`: resolve `<exe>/../Resources/game` and load the exe there (§1.3). |
| `runtime/apiset.c`, `cxxeh.c`, `dinput.c`, `gamepad.m`, `handles.c`, `input.c`, `vulkan.c`, `window.c` (`M`) **[pre-existing]** | API-set shims, C++ exception handling, DirectInput, GameController, handles, input, Vulkan (DXVK) paths, window/input. |

### 32-bit runtime (`win32/runtime/`)

| File | Purpose |
|---|---|
| `xaudio2_9.c` (`M`) | XAudio2 engine/voices on CoreAudio; `FlushSourceBuffers` drops the in-flight buffer so `OnBufferEnd` always fires (§4.4); COM callbacks use the Win32 `__stdcall` convention (§4.6). |
| `misc.c` (`M`) | `ole32_CoCreateInstance` serves `CLSID_XAudio2` (CRIWARE creates XAudio2 by CLSID, not `XAudio2Create`) (§4.6); XInput/scripted pad merge. |
| `galaxy32.c` (`??`) | Offline GOG-Galaxy `IUser`/`IStats` + factories; every method is `__thiscall` with the right `ret n` pop so the cloud-save path doesn't corrupt the stack (§4.7). |
| `sockets32.c` (`??`) | Winsock `ws2_32` shims (ordinals) ported from the 64-bit `runtime/sockets.c`. |
| `kernel32.c`, `user32.c` (`M`) | Wide/file/locale/threadpool and dialog-message shims that brought Shinovi's precheck from 67 missing to 0. |
| `rt32.c` (`M`), `rt32.h` (`M`), `imports.c` (`M`) | 32-bit runtime: `rt_resolve_bundle_dir()` + `RtGame32.bundle_data` (self-contained folder), `unimpl_import` behaviour (§4.3). |
| `d3d9_bridge.cpp` (`M`) | D3D9→DXVK bridge; `promote_unsupported` maps `D3DFMT_R8G8B8` render targets to `X8R8G8B8` (§4.5); BMP frame capture. |
| `cocoa32.m` (`M`) | AppKit window/event/input for the 32-bit runtime. |
| `imports.c`, `d3dx9_shader.c`, `wmvcore.c`, `input_script.c` (`??`) | Import binding, D3DX9 HLSL compile (vkd3d-shader), WMV decode (FFmpeg), scripted input. |

### Packaging / bundling / self-contained loading

| File | Purpose |
|---|---|
| `tools/make_app.py` (`M`) | `--game-data` clone-and-preserve; `--sign`; ICD/resources handling. |
| `recomp.mk` (`M`) | `GAME_DATA`/`APP_SIGN`; quoted `--project "$(CURDIR)"`; `APP_SIGN`/`GAME_DATA` pass-through. |
| `win32/win32.mk` (`M`) | Same, plus `FFMPEG_OUT` override and the `W32_RT_C` list (`sockets32.c`, `input_script.c`). |
| `recomp.mk`, `win32/win32.mk`, `win32/dxvk.mk` (`M`) | **Deployment-target fix** (2026-12): `-mmacosx-version-min=$(MACOS_MIN)` added to the link lines and the DXVK meson/ninja build, so binaries no longer inherit the host OS's `minos`; see §7.1. |
| `win32/ffmpeg.mk` (`M`) | `FFMPEG_OUT ?=` so a space-free cached prefix can be used. |
| `kosmickrisp.mk` (`M`) | Quoted `--prefix`; shared driver stage. |
| `tools/port_game.py` (`??`) | Emits `GAME_DATA=<src>=game`, `APP_SIGN=code`, `.bundle_data = 1`; space-safe Makefile. |

### Tests

| File | Purpose |
|---|---|
| `tests/test_precheck.py` (`??`) | Symbol-mapping and scan tests for `tools/precheck.py`. |
| `tests/test_port_game.py` (`??`) | Architecture detection, module fragment, spaces/quoting, DXVK/Kosmickrisp cache, self-contained `game.c`, `GAME_DATA`/`APP_SIGN`. |
| `tests/test_make_app.py` (`??`) | Runs `make_app.py` end-to-end: bundles `--game-data`, preserves it on rebuild (inode-stable), `--sign none`, rejects a bad `--sign`. |
| `tests/controller_wbem_test.c`, `tests/test_harness.py` (`??`) | Standalone WMI/COM contract regression and the input-harness test. |

---

## 4. Issues worked through

Each is **SYMPTOM → ROOT CAUSE → FIX → EVIDENCE → LESSON**. Items marked **[pre-existing]**
are implemented in the framework's working tree and cited from source; this author read and
reports them rather than having reproduced each from first principles.

### 4.1 Zero-count WMI bug (the `RET`/fall-through misconception)

- **Symptom** [pre-existing]: controller detection misbehaved when the WMI query returned
  **zero** objects (no pad): the game saw stale/zeroed data instead of a clean "none".
- **Root cause**: `RET(v)` is `c->rax = v` only — it is **not** a return (`runtime/rt.h:19`).
  A shim that wrote `RET(...)` expecting to leave the function fell through and kept executing;
  on the zero-object path that corrupted the outputs.
- **Fix**: explicit `return;` after `RET(...)`; `runtime/wbem.c` `enm_next` now returns
  `WBEM_S_FALSE` for a partial (including zero) batch and writes `*returned` correctly
  (`runtime/wbem.c:91-109`).
- **Evidence**: `runtime/rt.h:19` (`#define RET(v) (c->rax = (uint64_t)(v))`); the regression
  test `tests/controller_wbem_test.c` exercises the COM contract with no game/window.
- **Lesson**: `RET` sets a register, it does not return. This was a **shim bug, not a
  translator fault** — do not chase the generated code first.

### 4.2 Translator: untranslated indirect call/jump and MSVC this-adjusting thunks

- **Symptom** [pre-existing]: a crash at an untranslated indirect target (the canonical case
  cited in bring-up was `0x504b34`), and missing functions behind vtables.
- **Root cause**: function discovery missed (a) a code address reached only through an
  indirect call/jump, and (b) non-16-byte-aligned **this-adjusting thunks** that MSVC packs
  against a vtable (`sub ecx,[ecx-4]; jmp real`), whose address is only 4-byte aligned.
- **Fix**: `win32/tools/recomp_w32.py` discovers data code pointers that sit beside other code
  pointers (`discover()`, lines ~1216-1276) and accepts `--starts FILE` explicit seeds
  (`STARTS` in `win32/win32.mk:32-33`); the runtime reports a lost indirect target at
  `win32/runtime/rt32.c:299` and the 64-bit runtime at `runtime/rt.c:144`.
- **Evidence**: `win32/tools/recomp_w32.py:1270-1276` (neighbour-pointer heuristic),
  `:1251-1253` (`EXTRA_STARTS`).
- **Lesson**: for a 32-bit MSVC binary, function-pointer tables and packed thunks must be seeds;
  a single missed thunk can make a whole vtable unusable.

### 4.3 32-bit lax `unimpl_import` does not pop stdcall arguments

- **Symptom** [pre-existing]: an unimplemented stdcall import silently corrupted the guest
  stack ("[lax] … stdcall arguments are NOT popped").
- **Root cause**: the lax path (`RT_STRICT` unset) returns 0 **without** popping the `n`
  stdcall arguments (`win32/runtime/rt32.c:331-345`), misaligning `esp` for later calls.
- **Fix / tool**: debug the 32-bit runtime with `RT_STRICT=1`, which aborts with a backtrace
  instead (`rt32.c:332,342`).
- **Evidence**: `win32/runtime/rt32.c:342` prints
  `"[lax] %s (from %s) -> 0   (stdcall arguments are NOT popped)"`.
- **Lesson**: on x86, **always** debug with `RT_STRICT=1`; the lax path is unsafe, not harmless.

### 4.4 Shinovi hang + black opening movie (XAudio2 `FlushSourceBuffers`)

- **Symptom** [pre-existing]: Shinovi hung during the opening, and the opening movie stayed
  black.
- **Root cause**: after `Stop()` the game calls `FlushSourceBuffers()`. The runtime kept the
  "current in-flight" buffer, so it could never be consumed; its `OnBufferEnd` never fired,
  and the CRIWARE sound server waited for that completion forever — which also stalled movie
  playback (black).
- **Fix**: `win32/runtime/xaudio2_9.c` `s_FlushSourceBuffers` (line ~436) drops the in-flight
  buffer (`v->cur_started && v->started`, mirroring the 64-bit `runtime/xaudio2.c`), so
  `OnBufferEnd(ctx)` (dispatched at `xaudio2_9.c:307`) always fires.
- **Evidence**: the comment at `win32/runtime/xaudio2_9.c:440-442`; callback dispatch at
  `:225-241`.
- **Lesson**: a missing "completion" callback can hang an unrelated subsystem (video); check
  the audio voice lifecycle when a movie never advances.

### 4.5 Shinovi gameplay blank 3D (DXVK has no `D3DFMT_R8G8B8`)

- **Symptom** [pre-existing]: menus rendered but in-game 3D was blank.
- **Root cause**: DXVK has no 24-bit `D3DFMT_R8G8B8` (`d3d9_format.cpp` returns
  "Unsupported"); a `CreateTexture`/`CreateRenderTarget` at that format failed, so the game
  bound a **NULL render target** and drew nothing visible.
- **Fix**: `win32/runtime/d3d9_bridge.cpp` `promote_unsupported` (line 258) maps an R8G8B8
  **render target / depth-stencil** to `X8R8G8B8` (identical RGB), applied in the host-call
  wrapper at `d3d9_bridge.cpp:292-295`. Lockable non-RT R8G8B8 textures are left alone.
- **Evidence**: comments at `d3d9_bridge.cpp:253-260`.
- **Lesson**: a real Windows driver often promotes unsupported 24-bit RTs; a translation layer
  must do the same or silently lose the 3D pass.

### 4.6 Shinovi audio COM gaps (CoCreateInstance, `GetState` nargs, callback convention)

- **Symptom** [pre-existing]: no audio and/or a crash/abort during CRIWARE audio init.
- **Root cause(s)**:
  1. CLSID_XAudio2 was not served: `ole32!CoCreateInstance` returned
     `REGDB_E_CLASSNOTREG`, because CRIWARE creates XAudio2 **through COM**, not `XAudio2Create`.
  2. A voice `GetState` method was declared with the wrong argument count (3 vs the correct 2),
     shifting the guest stack.
  3. Voice/engine callbacks are COM interfaces whose methods on Win32 are `__stdcall` with
     `this` as the first **stack** argument (`ret 8`), not `__thiscall` (`ret n`); calling them
     with the wrong convention unbalanced the stack.
- **Fix**: `win32/runtime/misc.c:65-68` routes `CLSID_XAudio2` to `xaudio2_cocreate`;
  `xaudio2_9.c:489` declares `{"GetState", 2, …}`; `xaudio2_9.c:225-241` `callback()` passes
  `this` first and uses `guest_call(fn, nargs+1, args)`.
- **Evidence**: comments at `misc.c:65-68` and `xaudio2_9.c:225-228`.
- **Lesson**: on Win32, COM server CLSIDs matter (`CoCreateInstance`), and callback interfaces
  follow their own calling convention — verify `ret n` against the SDK.

### 4.7 Galaxy save-file crash (thiscall argument popping)

- **Symptom** [pre-existing]: a crash in the GOG-Galaxy save-file path.
- **Root cause**: Galaxy interfaces are plain C++ virtual classes; on Win32 their methods are
  `__thiscall` — `this` in ECX and the caller's args popped by the callee (`ret n`). Stubbing
  them without popping left the stack unbalanced.
- **Fix**: `win32/runtime/galaxy32.c` gives each stub the right pop count via
  `rt_host_fn_ctx_pop(gx_stub, slot, 4u * args[i], …)` (line ~100), with counts from the
  Galaxy SDK headers; factories use the game's mangled cdecl entry points.
- **Evidence**: comment at `win32/runtime/galaxy32.c:80-84`.
- **Lesson**: C++ virtual methods are `__thiscall` on x86; a stub must pop exactly `4*nargs`.

### 4.8 D3DX11 pre-RTM argument order

- **Symptom** [pre-existing/observed]: `D3DX11CreateTextureFromMemory` returned "cannot parse
  image" or produced no texture on Burst/Estival/PBS.
- **Root cause**: D3DX11 changed this signature. The June-2010 RTM order ends
  `(…, pSrcInfo, pHResult, ppTexture)`; these games were compiled against the earlier order
  ending `(…, ppTexture, pHResult, pSrcInfo)`. Reading `ppTexture` from a fixed slot gave the
  wrong pointer.
- **Fix**: `runtime/d3dx11.c:176-181` takes `ppTexture = arg 5 when present, else arg 7` so
  both layouts work.
- **Evidence**: comment at `runtime/d3dx11.c:176-178`.
- **Lesson**: D3DX had an RTM signature change; be permissive about argument order when a game
  predates the RTM header.

### 4.9 `port_game.py` hardcoded `../SKB-port` and space-path rejection

- **Symptom** [verified]: after the previous projects were deleted, `port_game.py` refused any
  output path containing spaces (`"Framework/output paths must contain only letters, digits,
  / . _ and -."`) and failed with
  `D3D11 requires DXVK inputs in .../SKB-port/dxvk-x64`; the KosmicKrisp stage also came from
  `../SKB-port/build/kosmickrisp`, which no longer existed. A build into
  `/Users/chris/games/<Game>` (spaces) was impossible, and the 32-bit ffmpeg build broke with
  `--prefix=/Users/chris/games/Senran Kagura …` → *Unknown option "Kagura"*.
- **Root cause**: an inline regex rejected spaces; DXVK/CRT/KosmicKrisp inputs were hardwired
  to a deleted sibling project; the generated `Makefile` left `$(CURDIR)`/`$(PYTHON)`
  unquoted, and `ffmpeg.mk` passed an absolute prefix unquoted.
- **Fix** [verified]:
  - removed the rejection; the generated `Makefile` sets `PYTHON = "$(CURDIR)/.venv/bin/python"`
    and `recomp.mk`/`win32.mk` pass `--project "$(CURDIR)"`; `kosmickrisp.mk` quotes `--prefix`;
  - `dxvk_x64_inputs()` downloads the pinned DXVK 2.7.1 release into the shared cache;
  - `kosmickrisp_stage()` reuses a cached stage or builds Mesa once in the framework root;
  - `provide_crt_dlls()` extracts the CRT from each game's vcredist first, then the cache;
  - 32-bit builds set `FFMPEG_OUT` to a space-free shared dir (`ffmpeg.mk` `?=`).
- **Evidence**: the first successful build log:
  `SKBurstReNewal.exe: 385/385 imports implemented` and
  `bundled game data /Users/chris/games/Windows/SENRAN KAGURA Burst Re Newal -> build/SKBurstReNewal.app/Contents/Resources/game`.
- **Lesson**: keep build inputs in a shared cache, not in a sibling scratch project, and make
  `make` quotation a first-class concern (spaces are common in game titles).

### 4.10 Bundling: preserving multi-GB data and avoiding full-bundle signing

- **Symptom** [verified]: naive packaging would re-copy 5–22 GB per rebuild and ad-hoc-sign the
  whole bundle (hashing every resource).
- **Root cause**: `make_app.py` `rmtree`d the app each build and always ran `codesign … <app>`.
- **Fix** [verified]: `--game-data` moves an existing bundled folder aside before the `rmtree`
  and back after (an instant same-volume rename), clones with `cp -c -R` only when missing; and
  `--sign code` signs only the dlopened dylibs. Signing a bundle's **main executable** with
  `codesign` makes codesign seal the whole bundle, so `code` deliberately does not re-sign the
  executable — the arm64 linker already ad-hoc signs it (`flags=…(adhoc,linker-signed)`).
- **Evidence**: a rebuild printed `kept bundled game data …` and took **0.72 s** (vs ~90 s for
  the first clone); `ls Contents | grep _CodeSignature` is empty;
  `codesign -dv build/boot` shows `adhoc,linker-signed`.
- **Lesson**: `cp -c` (clonefile) makes bundling large data cheap; signing a bundle’s main
  executable inside the bundle re-seals all resources.

### 4.11 Verification gotcha: capture timing, and a `DXVK_LOG_PATH` observation

- **Symptom** [verified]: `RT_SCREENSHOT=1` (present #1) is **always black** for these D3D11
  engines; some early Burst runs captured all-black frames while later runs at the same wall
  clock rendered the title.
- **Root cause**: present #1 is the engine's first clear; the title/menu appears after tens of
  seconds, so a present-counted capture must pick a later present (or a timed input-script
  `shot=`). Timing is not perfectly stable run to run.
- **Fix / usage**: capture several timed frames in one launch via `RT_INPUT_SCRIPT` and pick a
  non-black one; for Burst press Enter around 40–45 s to reach the title.
- **Observation, not conclusively root-caused** [inference]: setting `DXVK_LOG_PATH` to a temp
  dir correlated with black Burst frames in one series; a later run with it set rendered for
  Estival/PBS. Verification scripts avoid `DXVK_LOG_PATH` and let DXVK log into the app's own
  `Resources/game`.
- **Lesson**: "the app rendered black" is not proof of failure; verify against the boot path in
  the log and sample multiple presents before concluding.

---

## 5. Verification methodology

### 5.1 Import precheck (`make precheck`) **[verified]**

`tools/precheck.py` compares each PE import against the **strong** symbols defined by the
runtime (`runtime/` or `win32/runtime/`), the project's own sources (`game.c`), and translated
module tables (`gen*/tables.c`). The translator emits a **weak** `I_<dll>_<name>` stub for
every import; a strong definition overrides it. "Missing" means the call would hit
`unimpl_import`. Run it directly or via `make -C "<project>" precheck` (the recipe now quotes
`--project "$(CURDIR)"`, so a spaced folder works). Results for the four ports:

```
SKBurstReNewal.exe:    385/385 imports implemented
SKEstivalVersus.exe:   286/286 imports implemented
SKPeachBeachSplash.exe:313/313 imports implemented
SKShinoviVersus.exe:   235/235 imports implemented
```

### 5.2 Framebuffer captures (no Screen-Recording permission)

- 64-bit D3D11: `RT_SCREENSHOT=<present#>` + `RT_SCREENSHOT_FILE=<out.ppm>` (binary P6),
  `runtime/vulkan.c:902-966`; `RT_GPU_CAPTURE=<sec>[:path.gputrace]` (`runtime/gpucapture.m`).
- 32-bit D3D9: `RT_CAPTURE_FRAME=<out.bmp>` + `RT_CAPTURE_AFTER=<sec[,sec…]>`
  (`win32/runtime/d3d9_bridge.cpp:200-255`); multiple times write `<name>_<t>.bmp`.
- `screencapture` is TCC-blocked here; the runtime captures its own framebuffer instead.

### 5.3 Scripted input (`RT_INPUT_SCRIPT`) **[verified]**

- 64-bit (`runtime/window.c:1183-1216`): `"ms:item,ms:item,…"`, delays **cumulative**; items
  `esc enter up down left right tab space backspace`, a mac key code, or `shot=/path.ppm`.
- 32-bit (`win32/runtime/input_script.c`): `t=<sec> key=… | pad=… | shot=… | log=…`, with
  `$NAME` env expansion; `shot=` calls `rt_capture_request()`.
- Note: the 32-bit parser splits a step value at whitespace, so a `shot=` path must not contain
  spaces (capture to a temp path and copy).
- `tools/test_harness.py` builds scripts, watches a capture directory and classifies frames
  (black / blank / hud_only / flat / scene).

### 5.4 Self-contained proof **[verified]**

Rename the source tree away for the duration of the launch, capture, then restore:

```sh
mv /Users/chris/games/Windows /Users/chris/games/Windows.hidden
# 64-bit:  RT_SCREENSHOT=1 RT_SCREENSHOT_FILE=… (plus RT_INPUT_SCRIPT shots for the title)
# 32-bit:  RT_CAPTURE_FRAME=… RT_CAPTURE_AFTER=10 (plus RT_INPUT_SCRIPT)
mv /Users/chris/games/Windows.hidden /Users/chris/games/Windows
```

Every app booted and rendered while `Windows/` was hidden; each `bundle-proof.txt` records the
launch line and the runtime's `[boot] game folder …/Resources/game`. Evidence frames:

| Game | frame | shows |
|---|---|---|
| Burst | `/Users/chris/games/SENRAN KAGURA Burst Re Newal/burst-bundle-proof.ppm` (+`.png`) | the *Burst Re:Newal* title with the Continue / New Game / Settings / Exit menu |
| Estival | `/Users/chris/games/Senran Kagura Estival Versus/estival-bundle-proof.ppm` (+`.png`) | the *Estival Versus* title with the Exit / New Game / Settings menu |
| PBS | `/Users/chris/games/Senran Kagura Peach Beach Splash/pbs-bundle-proof.ppm` (+`.png`) | the *Peach Beach Splash* title with the Peach Menu / Settings menu |
| Shinovi | `/Users/chris/games/Senran Kagura Shinovi Versus/shinovi-bundle-proof.bmp` (+`.png`) | the *Shinovi Versus* title with the New Game / Continue / Settings / Exit menu |

`bundle-proof.txt` in each game folder records the launch path and boot line. Unit tests:
`python3 -m unittest discover -s tests` → **27 tests OK**.

---

## 6. Known limitations, not-verified items, and a reproduction recipe

### 6.1 Not verified / limitations

- **Gameplay, controller response, save/load and audio are not verified** — only title/menu
  frames. The self-contained proof is a rendered frame, not a playthrough.
- `RT_SCREENSHOT=1` is black for these engines (present #1); use later presents / input-script
  shots. Burst capture timing is somewhat unstable.
- The `DXVK_LOG_PATH` ↔ black-frame correlation (§4.11) was not conclusively root-caused.
- The 32-bit `shot=` parser cannot take a path with spaces.
- Bundles intentionally include the source folder verbatim, so leftovers such as
  `_CommonRedist/`, `unins000.*`, `*.log`, and a stale nested `<App>.app` are present inside
  `Resources/game` (harmless; `cp -c` makes them cost ~no disk).
- Games may write saves/logs into `Contents/Resources/game` (their install dir) at runtime;
  other drives still map to `~/Library/Application Support/<data_name>/`.
- Several framework fixes above (§4.1–4.8) are **[pre-existing]**: cited from source and code
  comments, not reproduced start-to-finish here.
- Logical bundle sizes are large (22/18/22/5 GB) but APFS clones make physical usage ~0 extra
  on the same volume.

### 6.2 Reproduction recipe for a new game

```sh
# 0. Prereqs: Apple Silicon Mac; xcode-select; Homebrew llvm libclc spirv-llvm-translator;
#    Vulkan SDK (~/VulkanSDK/macOS); 7z for vcredist extraction.
# 1. Build a self-contained port (also fetches/builds DXVK, CRT, KosmicKrisp; caches them):
port-game "/Users/chris/games/Windows/<Game>" --output "/Users/chris/games/<Game>" \
    [--exe <name.exe>] [--steam-app-id <id>]
# 2. Confirm the import set:
make -C "/Users/chris/games/<Game>" precheck        # expect 0 missing (or add shims)
# 3. Verify it renders with no external install:
mv /Users/chris/games/Windows /Users/chris/games/Windows.hidden
RT_SCREENSHOT=1 RT_SCREENSHOT_FILE=/tmp/out.ppm \
  "/Users/chris/games/<Game>/<App>.app/Contents/MacOS/<App>"   # use later presents / input script
mv /Users/chris/games/Windows.hidden /Users/chris/games/Windows
# 4. Run the suite:
cd /Users/chris/Projects/Recomp-Framework && python3 -m unittest discover -s tests
```

Read the app's log at `~/Library/Logs/<log_name>.log`: it confirms the bundle folder, lists
loaded translated modules, and reports any `unimplemented import` or unbound guest jump.

---

## 7. Post-build enhancements: host window, input, macOS floor (2026-12-06)

After the four ports were built and cleaned, real play surfaced several host-window/input
problems. All were fixed **without a full rebuild** (the generated `gen*/` and `build/`
trees were deleted), using (a) a framework build-flag fix that applies to future builds and
(b) a small injected Objective-C shim applied to the existing `.app` bundles.

### 7.1 macOS deployment floor: `minos 27.2` → `26.0` **[verified]**

**Symptom.** The built apps refused to launch on other Macs running **macOS 26** (the older
machines); they ran only on the build host (macOS 27.2).

**Root cause.** The framework's **link step never passed `-mmacosx-version-min`.** The
*objects* were compiled at the deployment target (`CFLAGS`/`GEN_CFLAGS` set it), but
`LDFLAGS` (64-bit) and the win32 link line (32-bit) omitted it, so the linked binary took
the linker's default = the host OS version. Confirmed with `vtool -show-build`: the
executables reported `minos 27.2` while the objects were 26.0.

**Fix (framework — future builds).**
- `recomp.mk:118` — `LDFLAGS ?= $(ARCH) -mmacosx-version-min=$(MACOS_MIN) -Wl,…`
- `win32/win32.mk:105` — the 32-bit link line gains `-mmacosx-version-min=$(MACOS_MIN)`
- `win32/dxvk.mk` — the DXVK dylib build gets `MACOSX_DEPLOYMENT_TARGET=$(MACOS_MIN)` and
  `-Dc_args=-mmacosx-version-min=$(MACOS_MIN)` (meson/ninja).

**Fix (shipped apps — no rebuild).** Lowered each existing binary's `LC_BUILD_VERSION minos`
27.2 → 26.0 with `vtool -set-build-version macos 26.0 27.2 -replace`, set
`LSMinimumSystemVersion 26.0` in each `Info.plist`, and re-sealed ad-hoc
(`codesign --force --sign -`). Also removed a redundant **nested `.app`** artifact found
inside each `Contents/Resources/game/`. All four executables now report `minos 26.0`.

### 7.2 Window cannot be resized / maximized **[verified]**

**Symptom.** No green‑button zoom, no edge‑drag, no maximize.

**Root cause.** The games create a **fixed‑size** window:
`SetWindowLong(GWL_STYLE, 0x00CA0000)` = `WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX` — **no**
`WS_THICKFRAME` (resizable) and **no** `WS_MAXIMIZEBOX`. `runtime/window.c:426` maps
`WS_THICKFRAME → resizable`, so the `NSWindow` was created non‑resizable; and
`runtime/cocoa.m:265` additionally set `NSWindowCollectionBehaviorFullScreenNone`, disabling
native fullscreen too.

**Fix (shim).** Swizzle `-[NSWindow initWithContentRect:styleMask:backing:defer:]` and
`-setStyleMask:` to OR in `NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable`, and
swizzle `-setCollectionBehavior:` to replace `FullScreenNone` with `FullScreenPrimary`.
Result: drag‑to‑resize, green‑button zoom/fullscreen, and `Cmd`+`Ctrl`+`F` all work.
Evidence: `init(styleMask) 0x7 -> 0xf`, `setCollectionBehavior 0x200 -> 0x80`.

### 7.3 Mouse confined to the window **[verified]**

**Symptom.** The cursor could not leave the game window.

**Root cause.** The game calls `ClipCursor`; `runtime/window.c:951` records the rect and
`runtime/cocoa.m:167-170` warps the Mac cursor back inside on every mouse move
(`CGWarpMouseCursorPosition`).

**Fix (shim).** `DYLD_INTERPOSE(CGWarpMouseCursorPosition, …)` → a no‑op, dropping the clamp
warps. Evidence: 214 warp calls dropped under synthetic mouse motion; the cursor now moves
freely.

### 7.4 Game pauses when clicking outside **[verified — hooks fire]**

**Symptom.** The game pauses whenever the app loses focus.

**Root cause.** `RTWindow -windowDidResignKey:` sends `WM_ACTIVATE(0)` + `WM_KILLFOCUS`
(`runtime/cocoa.m:233`), and `RTAppDelegate -applicationDidResignActive:` sends
`WM_ACTIVATEAPP(0)` (`runtime/cocoa.m:80`). The game's loop pauses on these. The vblank/flip
clock is **not** gated on focus, so suppressing the messages is enough to keep it simulating.

**Fix (shim).** Swizzle `-[RTWindow windowDidResignKey:]` and
`-[RTAppDelegate applicationDidResignActive:]` to no‑ops. Installed **lazily** at first
window creation — the app's classes are not yet registered when the dylib constructor runs
(`NSClassFromString(@"RTWindow")` returns nil there). Evidence: `focus-hooks 1 -> 1` and
`focus-loss-suppressed` entries fire on unfocus. (Input still only reaches a key window, as
expected; the game simply keeps running.)

### 7.5 Window size/position not persisted **[restore verified]**

**Symptom.** Every launch resets the window to the default 1280×720, forcing a re‑maximize.

**Root cause.** The game creates its window at `client 1280x720` on every launch
(`CreateWindowEx … client 1280x720` then `SetWindowPos … 1280x784`), and neither the game nor
the framework remembered the size.

**Fix (shim).** On the game window, observe
`NSWindowDidResize/Move/EnterFullScreen/ExitFullScreenNotification` and save the frame
(size+position) plus a fullscreen flag to a **fixed `NSUserDefaults` suite**
(`com.recomp.windowstate`, keyed by the window title), gated by a **2.5 s grace** so the
game's startup sizing is not recorded. At launch, re‑apply the saved frame ~2.5 s after
creation (and re‑enter fullscreen if it was saved). Evidence: a seeded frame
`{{300,150},{1000,700}}` is restored (window came back at 1000×690, height adjusted by the
title‑bar math).

*Why a fixed suite:* at runtime `[NSBundle mainBundle].bundleIdentifier` is the framework's
embedded `local.recomp.boot`, **not** the app's `com.recomp.…` — so the standard defaults
domain is shared across all four games and doesn't match the `Info.plist` id. Keying by the
window title in a dedicated suite keeps each game's state separate and launch‑method
independent.

### 7.6 How the shim is delivered (no rebuild)

The framework runtime is statically linked into each app, so a source change would need a
rebuild — impractical after the generated trees were deleted. Instead, one small ObjC dylib
(`libresizable.dylib`, source recorded in this doc) is:
- bundled at `<App>.app/Contents/Frameworks/libresizable.dylib` (ad‑hoc signed), and
- loaded by **wrapping the app's main executable**: `Contents/MacOS/<App>` becomes a shell
  script that sets `DYLD_INSERT_LIBRARIES` (relative to the bundle) and `exec`s the real
  binary, kept beside it as `<App>-real`.

Applied to all four apps. Because they are ad‑hoc signed with **no hardened runtime / library
validation**, `DYLD_INSERT_LIBRARIES` and `DYLD_INTERPOSE` load fine.

**Caveats.** Replacing the main executable invalidates the bundle's code seal; the apps still
launch locally (verified via Finder `open`), but a **quarantined** copy (download/AirDrop) may
draw a Gatekeeper warning. The clean permanent version is a framework change
(`runtime/window.c` / `runtime/cocoa.m`: honor a resize/fullscreen override, ignore
`ClipCursor`, persist the frame — plus the link‑flag fix in §7.1) followed by a rebuild.

### 7.7 Open issue: high in-game resolution doesn't scale

**Symptom.** Selecting a high in‑game resolution (e.g. 3840×2160) enlarges the image ~4× and
it doesn't scale to fit the window.

**State (diagnosed, not yet fixed).** The guest backbuffer is presented into a `CAMetalLayer`
whose `contentsGravity` is `resize` (`[cocoa] layer bounds 640x360 pt, contentsScale 2.000,
drawableSize 1280x720, gravity resize`), so the layer *should* stretch the drawable to the
view. The framework's emulated‑display path (`runtime/display.c` `ChangeDisplaySettings` →
`cocoa_set_virtual_screen(w,h)` → `cocoa.m layout()`) sizes the window to the guest client
rect and scales that mode to the screen. The exact failure needs the runtime log at the moment
of the switch — the `[cocoa] layout`, `[cocoa] layer`, and `vkCreateSwapchainKHR` lines from
`~/Library/Logs/<log_name>.log` when 4K is selected — to decide whether the window grows, the
drawable stops scaling, or the emulated/display path is bypassed. Then it is likely another
shim fix (force `contentsGravity`/cap the window) rather than a runtime rebuild. **Open.**
