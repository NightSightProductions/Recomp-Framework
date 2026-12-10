# SENRAN KAGURA — missing Windows API shims roadmap

Audience: the person implementing the remaining shims, then building and testing
**Estival Versus**, **Peach Beach Splash** and **Shinovi Versus** (and using
**Burst Re:Newal** as the working reference). This document is research only; it
changes no code.

Generated from the framework at `/Users/chris/Projects/Recomp-Framework` with the
new precheck tool `tools/precheck.py`. Everything labelled **[verified]** was read
from the sources or produced by the commands shown; **[inference]** marks a
reasonable conclusion that was not directly executed.

---

## 0. Executive summary

- There are **two separate runtimes** in play, so there are **two independent work
  streams**:
  - **64-bit** (`runtime/*.c`) for **Estival** and **Peach Beach Splash** (both
    PE32+ x86-64). `runtime/rt.h` defines `A0..A3`, `AN(n)`, `RET(v)`.
  - **32-bit** (`win32/runtime/*.c`) for **Shinovi Versus** (PE32 i386).
    `win32/runtime/rt32.h` defines `SHIM/CSHIM/RAWSHIM` and `ARG(i)/PTR(i)/
    STR(i)/WSTR(i)`.
- **Estival / Peach Beach Splash** look scary in the raw precheck (170 and 187
  missing) but are almost entirely solved by the same mechanism Burst Re:Newal
  already uses: **translate the real game DLLs as guest modules**, not by writing
  native shims. Of the missing imports:
  - **163 / 181** are `msvcr110.dll` + `msvcp110.dll` — fixed by translating the
    VC++ 2012 DLLs as modules (`MODULE_RULES ... --table-targets`, exactly
    `SKB-port/Makefile:30-32`). **Every Estival/PBS CRT import is already covered
    by Burst's translated CRT modules** **[verified]**.
  - **1** is `d3d11.dll!D3D11CreateDeviceAndSwapChain` — fixed by the translated
    DXVK `d3d11.dll`/`dxgi.dll` modules (`SKB-port/Makefile:24-25`;
    `SKB-port/gen_d3d11/tables.c:24456`).
  - What is left is a **handful of genuinely native shims**: 6 for Estival, 5 for
    PBS (`d3dx11_43` image helpers, two `gdi32` text-metric calls, one `user32`
    call). One of those (`D3DX11GetImageInfoFromMemory`) already has a working
    implementation to copy in `SKB-port/game.c:52`.
- **Shinovi Versus** is the real 32-bit work: **67** genuinely missing imports
  (`galaxy.dll` 5, `kernel32.dll` 38, `user32.dll` 9, `ws2_32.dll` 15 ordinals).
  It already **translates, builds, packages and boots to a rendered title screen**
  (log: `~/Library/Logs/SKShinoviVersus-recomp.log`), but the runtime lacks a
  whole Winsock layer (`win32/runtime` has no `sockets.c`) and several file/wide
  APIs. The 15 `ws2_32` ordinals are Winsock functions like `accept`/`send`/
  `gethostbyname`, not anonymous numbers (see §5.4).
- **Important debugging caveat — the 32-bit lax path is unsafe, not harmless.**
  `win32/runtime/rt32.c:305` `unimpl_import` returns `0` **without popping the
  stdcall arguments**. A normal stdcall shim pops them, so every unimplemented
  stdcall call leaves the guest stack misaligned, which can corrupt later calls.
  `RT_STRICT=1` (`win32/runtime/rt32.c:306`) makes it abort with a backtrace
  instead, which is the right way to find what actually runs. The 64-bit
  `unimpl_import` (`runtime/rt.c:133`) logs and returns `0` (rax), also aborting
  under `RT_STRICT=1`.
- **Recommended order**: (1) 64-bit Estival/PBS module translation + the handful
  of native shims (6 Estival / 5 PBS) — the fastest path to three more titles on
  top of the Burst reference; (2) Shinovi 32-bit `kernel32` wide/threadpool shims
  (boot/menu/save); (3) Shinovi `user32` dialogs; (4) Shinovi `galaxy` factories;
  (5) Shinovi Winsock, ported from `runtime/sockets.c`.
- **Verification without Screen Recording permission is already solved**: the
  runtime captures its own framebuffer. 32-bit D3D9/DXVK uses
  `RT_CAPTURE_FRAME=<path.bmp>` (`win32/runtime/d3d9_bridge.cpp:152`); 64-bit
  D3D11/DXVK uses `RT_SCREENSHOT=<present#> RT_SCREENSHOT_FILE=<path.ppm>`
  (`runtime/vulkan.c:902,1028`). This is what produced the existing Shinovi title
  shot. The `screencapture … could not create image from display` failure is a
  macOS **TCC Screen-Recording** denial charged to the **launching host**
  (Terminal/opencode), not to the game `.app` — see §7.

---

## 1. How the missing set was computed (exact commands)

The precheck compares a PE's import table against the symbols the runtime, the
project's own sources and any translated module tables actually define. A symbol
that only has the translator's weak `I_…` stub resolves to `unimpl_import`.

Tooling python that can parse x64 with `lief`/`capstone`:

```
/Users/chris/Projects/SKB-port/.venv/bin/python
```

Commands run **[verified]**:

```sh
cd /Users/chris/Projects/Recomp-Framework
PY=/Users/chris/Projects/SKB-port/.venv/bin/python

# Estival (no project yet)
$PY tools/precheck.py "/Users/chris/games/Senran Kagura Estival Versus/SKEstivalVersus.exe"

# Peach Beach Splash (no project yet)
$PY tools/precheck.py "/Users/chris/games/Senran Kagura Peach Beach Splash/SKPeachBeachSplash.exe"

# Shinovi (32-bit; project exists, so project-local + translated-module shims count)
$PY tools/precheck.py "/Users/chris/games/Senran Kagura Shinovi Versus/SKShinoviVersus.exe" \
    --project /Users/chris/Projects/GamePorts/Senran-Kagura-Shinovi-Versus-c8a3f24c

# Burst Re:Newal, the working reference
$PY tools/precheck.py "/Users/chris/games/SENRAN KAGURA Burst Re Newal/SKBurstReNewal.exe" \
    --project /Users/chris/Projects/SKB-port
```

Architecture detection (precheck prints `bits`; `tools/pe.py` is x64,
`win32/tools/pe32.py` is x86) **[verified]**:

| Game | exe | machine | runtime track |
|---|---|---|---|
| Estival Versus | `Senran Kagura Estival Versus/SKEstivalVersus.exe` | PE32+ (0x8664) | `runtime/` (64-bit) |
| Peach Beach Splash | `Senran Kagura Peach Beach Splash/SKPeachBeachSplash.exe` | PE32+ (0x8664) | `runtime/` (64-bit) |
| Shinovi Versus | `Senran Kagura Shinovi Versus/SKShinoviVersus.exe` | PE32 (0x14C) | `win32/runtime/` (32-bit) |
| Burst Re:Newal (ref) | `SENRAN KAGURA Burst Re Newal/SKBurstReNewal.exe` | PE32+ (0x8664) | `runtime/` (64-bit) |

Summary counts **[verified]**:

| Game | imports | implemented (as run) | missing (as run) |
|---|---|---|---|
| Estival | 286 | 116 | 170 |
| Peach Beach Splash | 313 | 126 | 187 |
| Shinovi | 235 | 168 | 67 |
| Burst (ref) | 385 | 382 | 3 |

The full raw output of each run is in **Appendix A**.

### What the precheck over-reports (read this before the tables)

- **Translated modules are invisible without `--project`.** Estival and PBS have
  no project, so `msvcr110`/`msvcp110`/`d3d11` show as missing even though the
  intended fix is module translation. `precheck.py:121` `module_symbols()` only
  reads `gen*/tables.c` from a project.
- **CRT data imports** (`_fmode`, `_commode`, `_acmdln`, …) are handled by the
  module's `--table-targets` output, e.g.
  `SKB-port/gen_msvcr110/tables.c:5883 I_msvcr110_dll__fmode` **[verified]**.
  Burst proves the whole CRT set is covered that way (Burst has no CRT entries in
  its missing list despite importing 122+131 CRT symbols).
- **Already-strong shims that Burst relies on** are not visible in Estival/PBS
  output either (e.g. `dinput8`, `xinput1_3`, `steam_api64`, `ole32`), because
  the framework resolves them under its own names.
- **`galaxy.dll`'s five factories are truly missing, not renamed.**
  `win32/runtime/galaxy32.c` defines only `I_galaxy__User_…`,
  `I_galaxy__Stats_…`, `Init`, `ListenerRegistrar`, `Shutdown`, `ProcessData`
  (`galaxy32.c:39,49,57,60,61,62`). The five missing mangled names
  (`Apps`/`Friends`/`Matchmaking`/`Networking`/`Storage`) are different entry
  points and have no definition **[verified]**.
- Burst's three remaining misses (`WritePrivateProfileSectionA`,
  `SendDlgItemMessageA`, `wvsprintfA`) are **referenced** in Burst's generated
  code yet Burst is reported working **[verified: `SKB-port/gen/code_*.c`]** —
  they are tolerated because they are not on the critical path (lax `return 0`).

---

## 2. Union of missing imports, grouped by DLL

### 2A. 64-bit track — Estival (E) and Peach Beach Splash (P)

Non-CRT (must be addressed by hand or by a translated module):

| DLL | Function | E | P | Resolution |
|---|---|:-:|:-:|---|
| `d3d11.dll` | `D3D11CreateDeviceAndSwapChain` | ✓ | ✓ | **translated DXVK module** (`gen_d3d11`), no native code |
| `d3dx11_43.dll` | `D3DX11GetImageInfoFromMemory` | ✓ | ✓ | native shim — **copy `SKB-port/game.c:52`** |
| `d3dx11_43.dll` | `D3DX11CreateTextureFromMemory` | ✓ | ✓ | native shim (new, §5.1) |
| `d3dx11_43.dll` | `D3DX11CompileFromMemory` | ✓ | – | native shim (new, optional, §5.1) |
| `gdi32.dll` | `GetTextMetricsW` | ✓ | ✓ | native shim (§5.2) |
| `gdi32.dll` | `GetGlyphOutlineW` | ✓ | ✓ | native shim (§5.2) |
| `user32.dll` | `SendDlgItemMessageA` | ✓ | ✓ | native shim (§5.3) |

CRT (resolved by translating the real game DLLs as modules):

| DLL | Symbols — E | Symbols — P | Union | Resolution |
|---|---:|---:|---:|---|
| `msvcp110.dll` | 54 | 66 | **69** | translate `msvcp110.dll` as a module |
| `msvcr110.dll` | 109 | 115 | **119** | translate `msvcr110.dll` as a module (`--table-targets`) |
| **total CRT** | 163 | 181 | **188** | all covered by Burst's existing `gen_msvcr110`/`gen_msvcp110` **[verified]** |

### 2B. 32-bit track — Shinovi (S)

| DLL | Functions | Count |
|---|---|--:|
| `galaxy.dll` | `Apps`, `Friends`, `Matchmaking`, `Networking`, `Storage` (factories) | 5 |
| `kernel32.dll` | see below | 38 |
| `user32.dll` | see below | 9 |
| `ws2_32.dll` | 15 ordinals → Winsock names | 15 |
| | **total** | **67** |

`kernel32.dll` (38): `ChangeTimerQueueTimer`, `CloseThreadpoolTimer`,
`CompareStringEx`, `CreateDirectoryW`, `CreateThreadpoolTimer`,
`CreateTimerQueue`, `DeleteFileW`, `EnumSystemLocalesEx`, `FlushFileBuffers`,
`FlushProcessWriteBuffers`, `FreeLibrary`, `FreeLibraryAndExitThread`,
`FreeLibraryWhenCallbackReturns`, `GetDriveTypeW`, `GetFileAttributesW`,
`GetFileInformationByHandle`, `GetFullPathNameW`, `GetLocaleInfoEx`,
`GetLogicalProcessorInformation`, `GetUserDefaultLocaleName`,
`IsDebuggerPresent`, `IsValidLocaleName`, `MoveFileW`, `OutputDebugStringA`,
`OutputDebugStringW`, `PeekNamedPipe`, `QueryDepthSList`, `RaiseException`,
`ReadConsoleW`, `RtlUnwind`, `SetEnvironmentVariableA`, `SetStdHandle`,
`SetThreadpoolTimer`, `SignalObjectAndWait`, `TerminateProcess`,
`UnhandledExceptionFilter`, `WaitForThreadpoolTimerCallbacks`, `WriteConsoleW`.

`user32.dll` (9): `DestroyCursor`, `DialogBoxParamA`, `EndDialog`, `GetDlgItem`,
`GetDlgItemTextA`, `PostMessageA`, `SendDlgItemMessageA`, `SetDlgItemTextA`,
`SetFocus`.

`ws2_32.dll` (15 ordinals, resolved in §5.4): `#1`, `#2`, `#3`, `#6`, `#9`,
`#12`, `#13`, `#16`, `#19`, `#21`, `#22`, `#23`, `#52`, `#57`, `#111`.

---

## 3. Referenced vs imported-only (normal-path impact)

Shinovi has a translated `gen/` tree, so each missing symbol can be checked for
call sites (grep `I_<dll>_<sym>(` in `gen/code_*.c`). Results **[verified]**:

- **All 15 `ws2_32` ordinals**: referenced in generated code. **All 5 `galaxy`
  factories**: referenced (Friends/Matchmaking/Storage in 2 files each, Apps/
  Networking in 1). **37 of 38 `kernel32`**: referenced; only
  **`GetLogicalProcessorInformation` has 0 call sites** (imported-only).
  **8 of 9 `user32`**: referenced; **`DialogBoxParamA` has 0 call sites**
  (imported-only).
- Estival and PBS have **no project/gen tree yet**, so per-symbol reachability
  could not be measured. Treat the CRT and `d3d11` as guaranteed (they run the
  renderer), and the `d3dx11`/`gdi32`/`user32` shims as **unknown until a project
  is generated**; the log-first approach in §5.1/§5.2 handles that.

On the **64-bit** runtime an unimplemented import logs
`[rt] unimplemented import <dll>!<name>` to the game log
(`runtime/rt.c:133`; Burst's log shows several non-fatal ones, e.g.
`advapi32.dll!AllocateLocallyUniqueId`). On the **32-bit** runtime the lax path
prints `[lax] <name> … -> 0   (stdcall arguments are NOT popped)` to **stderr**
(not the log file) once per name, and does **not pop stdcall args**
(`win32/runtime/rt32.c:305`) — so it can silently corrupt the stack. Always debug
Shinovi with `RT_STRICT=1` to turn these into an abort + backtrace.

---

## 4. Implementation tracks at a glance

- 64-bit shims are `void I_<dll>_<name>(CPU *c)` using `A0..A3`, `AN(n)`, `RET(v)`,
  `PTR(a)`, `G(p)` (`runtime/rt.h:10-23`). No arg popping; the translated caller
  manages the stack (Win64 ABI).
- 32-bit shims use the macros in `win32/runtime/rt32.h:17-21`:
  `SHIM(sym, n)` for stdcall (pops `n` args), `CSHIM(sym)` for cdecl, and
  `RAWSHIM(sym)` when the shim sets registers itself (64-bit edx:eax, x87 st0, or
  unusual pops).
- Existing module list for the 32-bit runtime: `win32/win32.mk:51`
  `W32_RT_C = rt32.c native32.c imports.c kernel32.c crt.c user32.c misc.c
  com32.c dinput8.c steam32.c galaxy32.c wmvcore.c xaudio2_9.c`. New Winsock code
  belongs in a new `win32/runtime/sockets32.c` added to that list (mirroring the
  64-bit `runtime/sockets.c`), or in `misc.c` for tiny stubs.

---

## 5. Detailed per-function notes

### 5.1 64-bit `d3dx11_43.dll` (Estival, PBS)

The 64-bit runtime has **no** `d3dx11` module of its own; Burst implements its
single import directly in the game project. The symbol name pattern is
`I_d3dx11_43_dll_<name>` (`SKB-port/game.c:52`).

**`D3DX11GetImageInfoFromMemory(pSrcData, SrcDataSize, pPump, pSrcInfo, pHResult)`**

- Semantics: HRESULT; parses an in-memory image header (DDS/PNG/BMP/TGA/JPG) and
  fills `D3DX11_IMAGE_INFO` (Width, Height, Depth, MipLevels, ArraySize, Format,
  ResourceDimension, MiscFlags). Work is synchronous even with a thread pump.
- Convention: Win64, plain `void I_…(CPU *c)`.
- Framework: **copy the working implementation** from `SKB-port/game.c:52-108`;
  it handles DDS (incl. DX10 header + DXT1/3/5 + BGRA), PNG and BMP and writes the
  `D3DX11_IMAGE_INFO` fields.
- Priority: **essential if the game loads fonts/UI textures from memory**;
  cheap, already proven on Burst.

**`D3DX11CreateTextureFromMemory(pDevice, pSrcData, SrcDataSize, pLoadInfo, pPump, pSrcInfo, pHResult, ppTexture)`**

- Semantics: HRESULT + out `ID3D11Resource*`. Decodes the same formats, then
  creates a `ID3D11Texture2D` via `ID3D11Device::CreateTexture2D` and uploads the
  pixels (`UpdateSubresource`/`Map`). 4th arg is `D3DX11_IMAGE_LOAD_INFO*`; 5th is
  `ID3DX11ThreadPump*`. **Verify the exact June-2010 order against the game's
  d3dx11 headers before relying on it** — D3DX had one signature change.
- Framework: implement in the game project (`game.c`), because it needs the DXVK
  device vtable. `D3DX11GetImageInfoFromMemory` gives you width/height/format, so
  start with a DDS-only path and log every call; expand only for formats the log
  reports. Sketch:

```c
// HRESULT D3DX11CreateTextureFromMemory(ID3D11Device *dev, LPCVOID src, SIZE_T n,
//     D3DX11_IMAGE_LOAD_INFO *load, ID3DX11ThreadPump *pump, IUnknown *srcInfo,
//     HRESULT *pHResult, ID3D11Resource **ppTex)
void I_d3dx11_43_dll_D3DX11CreateTextureFromMemory(CPU *c) {
    uint64_t ppTex = AN(4 + 3);              // 8th argument -> ID3D11Resource **
    uint64_t pHR   = AN(4 + 2);              // 7th argument -> HRESULT *
    rt_log("[d3dx11] CreateTextureFromMemory(dev=%llx, src=%p, n=%llu)\n",
           (unsigned long long)A0, PTR(A1), (unsigned long long)A2);
    if (ppTex) wr64(ppTex, 0);
    if (pHR) wr32(pHR, 0);
    RET(0x80004005ull);                      // E_FAIL until the decode path is filled in
}
```

- Priority: **implement after logging proves it is reached**. Estival and PBS may
  ship textures in their own containers and never call it.

**`D3DX11CompileFromMemory(pSrcData, SrcDataSize, pFileName, pDefines, pInclude, pEntrypoint, pTarget, Flags1, Flags2, pPump, ppShader, ppErrorMsgs, pHResult)`** (Estival only)

- Semantics: HRESULT; compiles HLSL text to a shader blob (`ID3D10Blob`).
- Framework: the 32-bit runtime already compiles HLSL with `vkd3d_shader` in
  `win32/runtime/d3dx9_shader.c:22` (`D3DXCompileShader`) and wraps the result in
  an `ID3DXBuffer`. **The 64-bit `recomp.mk` does not link vkd3d-shader** (that
  library is set up only in `win32/shader.mk`, included by `win32.mk`), so backing
  this shim would require adding `$(VKD3D_SHADER_LIB)`/its include path to the
  64-bit link and writing an analogous `vkd3d_shader_compile()` shim in the game
  project. **[verified: `recomp.mk:121-123` has no shader lib; `win32/shader.mk:4`
  defines `VKD3D_SHADER_LIB`]**
- Priority: **optional** — most 2017 engines ship precompiled shaders
  (`GameData/Binary/shader/*.bin` for Burst). Log first; do the vkd3d link only if
  the log shows real calls.

### 5.2 64-bit `gdi32.dll` (Estival, PBS)

No `d3dx11`-style module exists; add plain functions to `runtime/user32.c` (which
already owns `gdi32` shims, e.g. `I_gdi32_dll_GetTextMetricsA` at
`runtime/user32.c:203`).

**`GetTextMetricsW(hdc, LPTEXTMETRICW)`** — fills the 60-byte `TEXTMETRICW`
(same numeric fields as `TEXTMETRICA`; `tmFaceName` is 32 WCHARs after the fixed
part). Mirror the A shim:

```c
void I_gdi32_dll_GetTextMetricsW(CPU *c) {
    uint64_t tm = A1; if (!tm) { RET(0); return; }
    memset(PTR(tm), 0, 60);
    wr32(tm + 0, 16); wr32(tm + 4, 13); wr32(tm + 8, 3);      // height, ascent, descent
    wr32(tm + 20, 7); wr32(tm + 24, 14); wr32(tm + 28, 400);
    wr32(tm + 36, 96); wr32(tm + 40, 96);
    wr8(tm + 44, 32); wr8(tm + 45, 255); wr8(tm + 46, '?'); wr8(tm + 47, ' ');
    wr8(tm + 51, 0x06);                                        // TMPF_VECTOR|TMPF_TRUETYPE
    for (int i = 0; i < 32; i++) wr16(tm + 60 + 2*i, 0);       // tmFaceName empty
    RET(1);
}
```

**`GetGlyphOutlineW(hdc, uChar, fuFormat, LPGLYPHMETRICS, cjBuffer, pvBuffer, const MAT2*)`**

- Returns `GDI_ERROR` (`0xFFFFFFFF`) on failure, else the byte count. `GLYPHMETRICS`
  is 20 bytes: `gmBlackBoxX` +0, `gmBlackBoxY` +4, `gmptGlyphOrigin` (POINT) +8,
  `gmCellIncX` +16, `gmCellIncY` +18.
- Framework: there is no font rasteriser. Minimal correct stub that fails
  cleanly for a buffer request but satisfies a metrics query:

```c
void I_gdi32_dll_GetGlyphOutlineW(CPU *c) {
    uint64_t gm = A3, buf = AN(4); uint32_t cj = (uint32_t)A4;
    if (gm) { memset(PTR(gm), 0, 20); wr16(gm+16, (uint16_t)A1); }  // advance = char cell
    if (cj && buf) { RET(0xFFFFFFFFu); return; }                    // no outline data
    RET(20);                                                        // GGO_METRICS size
}
```

- Priority: **needed only if the launcher/config dialog renders CJK glyph
  outlines**; the main renderer uses D3D11, not GDI. Log first, then cook the
  metrics if the game divides by them.

### 5.3 64-bit `user32.dll` (Estival, PBS)

**`SendDlgItemMessageA(hDlg, nIDDlgItem, Msg, wParam, lParam)`** — there is no
child-control map in the runtime (dialogs are unsupported:
`runtime/user32.c:112-122`), so mirror the "no dialog" policy:

```c
void I_user32_dll_SendDlgItemMessageA(CPU *c) {
    static int n; if (n++ < 3) rt_log("[user32] SendDlgItemMessageA(0x%llx, %d, 0x%x): no child controls\n",
                                      (unsigned long long)A0, (int)A1, (unsigned)A2);
    RET(0);
}
```

- Also add `SendDlgItemMessageW` if a wide variant appears later.
- Priority: **optional/guard only** — Burst reaches the same call and works.

### 5.4 32-bit `ws2_32.dll` ordinals (Shinovi) — resolved names

Shinovi imports Winsock **by ordinal**. The framework's own 64-bit Winsock proves
the mapping (`runtime/sockets.c:2`, `:450-459`): ws2_32 ordinals 1–23 are
alphabetical except that ws2_32 does `10 ioctlsocket / 11 inet_addr / 12 inet_ntoa`
(wsock32 is the reverse for 10–12). The 32-bit runtime already uses this
convention for `ws2_32_ord115`/`ord116` (`win32/runtime/misc.c:91-92`).

| ordinal | function | Shrinked semantics |
|--:|---|---|
| 1 | `accept(s, addr, *len)` | returns new SOCKET, or `INVALID_SOCKET` |
| 2 | `bind(s, addr, len)` | 0 / `SOCKET_ERROR` |
| 3 | `closesocket(s)` | 0 / `SOCKET_ERROR` |
| 6 | `getsockname(s, addr, *len)` | 0 / `SOCKET_ERROR` |
| 9 | `htons(hostshort)` | network-order uint16 |
| 12 | `inet_ntoa(in_addr)` | per-thread static dotted string |
| 13 | `listen(s, backlog)` | 0 / `SOCKET_ERROR` |
| 16 | `recv(s, buf, len, flags)` | bytes / `SOCKET_ERROR` |
| 19 | `send(s, buf, len, flags)` | bytes / `SOCKET_ERROR` |
| 21 | `setsockopt(s, level, opt, val, len)` | 0 / `SOCKET_ERROR` |
| 22 | `shutdown(s, how)` | 0 / `SOCKET_ERROR` |
| 23 | `socket(af, type, proto)` | SOCKET / `INVALID_SOCKET` |
| 52 | `gethostbyname(name)` | `hostent*` (32-bit layout) |
| 57 | `gethostname(buf, len)` | 0 / `SOCKET_ERROR` |
| 111 | `WSAGetLastError()` | thread-local WSA error |

The 64-bit `runtime/sockets.c` is the reference implementation (`accept` :242,
`listen` :250, `gethostbyname` :266, `gethostname` :283, error map `wsa_err`
near the top) but **cannot be reused verbatim**: the 32-bit ABI differs
(`SOCKET` is 32-bit; `INVALID_SOCKET = 0xFFFFFFFF`; `hostent` fields are 4-byte
pointers: `h_name`+0, `h_aliases`+4, `h_addrtype`+8, `h_length`+10,
`h_addr_list`+12; `fd_set` is `{ u_int fd_count; SOCKET fd_array[64]; }`). Put
new code in `win32/runtime/sockets32.c` and add it to `W32_RT_C`
(`win32/win32.mk:51`). Skeletons:

```c
// win32/runtime/sockets32.c  -- add to W32_RT_C
#include "rt32.h"
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <unistd.h>

#define INVALID_SOCKET 0xFFFFFFFFu
#define SOCKET_ERROR   0xFFFFFFFFu
static int sfd(uint32_t s) { return s == INVALID_SOCKET ? -1 : (int)s; }
static uint32_t wsa_errno(void) { /* map errno -> 10013/10035/10048/10061... like sockets.c:wsa_err */ }

SHIM(ws2_32_ord23, 3) {                       // socket
    int fd = socket((int)ARG(0) == 23 ? AF_INET6 : (int)ARG(0), (int)ARG(1), (int)ARG(2));
    if (fd < 0) { LAST_ERROR = wsa_errno(); return INVALID_SOCKET; }
    return (uint32_t)fd;                       // host fd as SOCKET
}
SHIM(ws2_32_ord1, 3)  { int fd = accept(sfd(ARG(0)), gp(ARG(1)), gp(ARG(2))); return fd < 0 ? (LAST_ERROR = wsa_errno(), INVALID_SOCKET) : (uint32_t)fd; }
SHIM(ws2_32_ord2, 3)  { return bind(sfd(ARG(0)), gp(ARG(1)), ARG(2)) ? (LAST_ERROR = wsa_errno(), SOCKET_ERROR) : 0; }
SHIM(ws2_32_ord3, 1)  { return close(sfd(ARG(0))) ? (LAST_ERROR = wsa_errno(), SOCKET_ERROR) : 0; }
SHIM(ws2_32_ord6, 3)  { uint32_t n = rd32(ARG(2)); int r = getsockname(sfd(ARG(0)), gp(ARG(1)), (socklen_t *)&n); wr32(ARG(2), n); return r ? (LAST_ERROR = wsa_errno(), SOCKET_ERROR) : 0; }
SHIM(ws2_32_ord9, 1)  { return (uint32_t)__builtin_bswap16((uint16_t)ARG(0)); }
SHIM(ws2_32_ord12, 1) { static __thread char b[16]; uint32_t a = ARG(0);
                        snprintf(b, sizeof b, "%u.%u.%u.%u", a & 0xFF, (a>>8)&0xFF, (a>>16)&0xFF, a>>24); return (uint32_t)(uintptr_t)b; }
SHIM(ws2_32_ord13, 2) { return listen(sfd(ARG(0)), (int)ARG(1)) ? (LAST_ERROR = wsa_errno(), SOCKET_ERROR) : 0; }
SHIM(ws2_32_ord16, 4) { ssize_t r = recv(sfd(ARG(0)), gp(ARG(1)), ARG(2), (int)ARG(3) & 3); return r < 0 ? (LAST_ERROR = wsa_errno(), SOCKET_ERROR) : (uint32_t)r; }
SHIM(ws2_32_ord19, 4) { ssize_t r = send(sfd(ARG(0)), gp(ARG(1)), ARG(2), (int)ARG(3) & 3); return r < 0 ? (LAST_ERROR = wsa_errno(), SOCKET_ERROR) : (uint32_t)r; }
SHIM(ws2_32_ord21, 5) { return setsockopt(sfd(ARG(0)), (int)ARG(1), (int)ARG(2), gp(ARG(3)), ARG(4)) ? (LAST_ERROR = wsa_errno(), SOCKET_ERROR) : 0; }
SHIM(ws2_32_ord22, 2) { return shutdown(sfd(ARG(0)), (int)ARG(1)) ? (LAST_ERROR = wsa_errno(), SOCKET_ERROR) : 0; }
SHIM(ws2_32_ord111, 0){ return LAST_ERROR; }          // WSAGetLastError
// hostent (32-bit): h_name+0, h_aliases+4, h_addrtype+8, h_length+10, h_addr_list+12
SHIM(ws2_32_ord52, 1) { /* getaddrinfo IPv4 -> fill static 32-bit hostent; see sockets.c:266 */ return 0; }
SHIM(ws2_32_ord57, 2) { return gethostname(gp(ARG(0)), ARG(1)) ? (LAST_ERROR = wsa_errno(), SOCKET_ERROR) : 0; }
```

- Priority: **offline Galaxy means the network is not on the boot/menu path**
  **[inference]**, but all 15 are referenced, and `socket`/`gethostbyname` are
  cheap. Implement `socket`/`closesocket`/`gethostbyname`/`WSAGetLastError`
  first (safe returns), then the rest. Do **not** leave the lax no-pop stub in
  place for these: an unimplemented stdcall import corrupts the stack.

### 5.5 32-bit `galaxy.dll` factories (Shinovi)

`win32/runtime/galaxy32.c` already builds an offline `IUser`/`IStats` whose
methods all point at `unavailable` (`galaxy32.c:30-38`). The five missing imports
are additional interface factories. Add them with the same helper, but make the
default method **log and return 0** rather than `rt_fatal`, so a stray call does
not abort the game:

```c
// win32/runtime/galaxy32.c
static void gx_stub(CPU *c, uintptr_t slot) {   // no argument popping (thiscall ret n)
    rt_log("[galaxy] unsupported interface method slot=%u -> 0", (unsigned)slot);
    c->eax = 0;
}
static uint32_t generic_iface(void) {
    uint32_t p = gcalloc(1, 4), vt = gcalloc(32, 4);
    for (unsigned i = 0; i < 32; i++) wr32(vt + i*4, rt_host_fn_ctx(gx_stub, i, "Galaxy stub"));
    wr32(p, vt); return p;
}
#define GALAXY_FACTORY(nm) \
    CSHIM(galaxy__##nm##_api_galaxy__YAPAVI##nm##_12_XZ) { static uint32_t p; if (!p) p = generic_iface(); return p; }
GALAXY_FACTORY(Apps)
GALAXY_FACTORY(Friends)
GALAXY_FACTORY(Matchmaking)
GALAXY_FACTORY(Networking)
GALAXY_FACTORY(Storage)
```

- Convention: these are the game's mangled cdecl entry points, so `CSHIM` (no arg
  popping) is correct, matching the existing `galaxy__Init_…` (`galaxy32.c:57`).
- Priority: **boot/menu** (referenced), low effort. If a slot is later found to
  do something the game needs (log it), fill that slot like `User::SignedIn`
  (`galaxy32.c:43`).

### 5.6 32-bit `user32.dll` (Shinovi)

Mirror the 64-bit implementations in `runtime/user32.c:112-122` and the 32-bit
message helpers (`win32/runtime/user32.c:54` `send`, `:48` `rt_post_message`).

| Function | Purpose / semantics | Skeleton (`win32/runtime/user32.c`) |
|---|---|---|
| `DestroyCursor` | delete a cursor; returns BOOL | `SHIM(user32_DestroyCursor, 1) { return 1; }` |
| `DialogBoxParamA` | modal dialog; no templates in runtime → fail like Windows without the resource | `SHIM(user32_DialogBoxParamA, 5) { LAST_ERROR = 1813; return 0xFFFFFFFFu; }` (referenced **0** times → optional) |
| `EndDialog` | close a dialog | `SHIM(user32_EndDialog, 2) { return 1; }` |
| `GetDlgItem` | child control by id; none exist | `SHIM(user32_GetDlgItem, 2) { return 0; }` |
| `GetDlgItemTextA` | read control text; none | `SHIM(user32_GetDlgItemTextA, 3) { if (ARG(2) && ARG(3)) wr8(ARG(2), 0); LAST_ERROR = 1421; return 0; }` |
| `PostMessageA` | enqueue to the process queue | `SHIM(user32_PostMessageA, 4) { rt_post_message(ARG(0), ARG(1), ARG(2), ARG(3)); return 1; }` |
| `SendDlgItemMessageA` | send to a child control; none | `SHIM(user32_SendDlgItemMessageA, 5) { return 0; }` |
| `SetDlgItemTextA` | set control text; none | `SHIM(user32_SetDlgItemTextA, 3) { LAST_ERROR = 1421; return 0; }` |
| `SetFocus` | set keyboard focus; returns previous | `SHIM(user32_SetFocus, 1) { static uint32_t f; uint32_t old = f; if (ARG(0)) f = ARG(0); return old; }` |

Priority: the 8 referenced ones are low-risk; `DialogBoxParamA` is unreferenced
and can be left until the end.

### 5.7 32-bit `kernel32.dll` (Shinovi)

Convention: all are stdcall → `SHIM(sym, n)`. Preferred sources to mirror:

- File/wide/path: `runtime/files.c` (64-bit) and the existing 32-bit A shims in
  `win32/runtime/kernel32.c` (`CreateDirectoryA:682`, `DeleteFileA:681`,
  `GetFileAttributesA:676`, `MoveFileA:688`, `GetModuleFileNameW:1091`,
  `file_error():554`). Convert the wide name with `w_to_utf8`, then run the
  existing A body or call `rt_host_path`.

```c
SHIM(kernel32_CreateDirectoryW, 2) {                       // mirror kernel32.c:682
    char p[1024], u[1024]; w_to_utf8(WSTR(0), u, sizeof u); rt_host_path(u, p, sizeof p);
    if (mkdir(p, 0755)) { LAST_ERROR = errno == EEXIST ? 183 : file_error(); return 0; }
    return 1;
}
SHIM(kernel32_DeleteFileW, 1)   { char u[1024], p[1024]; w_to_utf8(WSTR(0), u, sizeof u); return unlink(rt_host_path(u, p, sizeof p)) ? (LAST_ERROR = file_error(), 0) : 1; }
SHIM(kernel32_MoveFileW, 2)     { char a[1024], b[1024], ua[1024], ub[1024];
                                  w_to_utf8(WSTR(0), ua, sizeof ua); w_to_utf8(WSTR(1), ub, sizeof ub);
                                  return rename(rt_host_path(ua, a, sizeof a), rt_host_path(ub, b, sizeof b)) ? (LAST_ERROR = file_error(), 0) : 1; }
SHIM(kernel32_GetFileAttributesW, 1) { char u[1024], p[1024]; struct stat st;
                                  w_to_utf8(WSTR(0), u, sizeof u);
                                  if (stat(rt_host_path(u, p, sizeof p), &st)) { LAST_ERROR = file_error(); return 0xFFFFFFFFu; }
                                  return attrs_of(&st); }
SHIM(kernel32_GetFullPathNameW, 4) { /* w_to_utf8 -> normalize -> utf8_to_w into ARG(1); mirror runtime/files.c:698 full_path(c,1) */ }
SHIM(kernel32_GetDriveTypeW, 1) { return 3; }              // DRIVE_FIXED (mirror runtime/files.c:758)
```

- Handles / console / process: mirror 64-bit one-liners
  (`runtime/files.c:418,439,877-881`, `runtime/kernel32.c:62,68,70,479,956-958`):

```c
SHIM(kernel32_GetFileInformationByHandle, 2) { /* BY_HANDLE_FILE_INFORMATION (52 bytes) from fstat; mirror files.c:418 */ return 1; }
SHIM(kernel32_FlushFileBuffers, 1)  { Handle *f = hget(ARG(0)); if (f && f->type == H_FILE) fsync(f->fd); return 1; }
SHIM(kernel32_SetStdHandle, 1)      { return 1; }
SHIM(kernel32_ReadConsoleW, 3)      { LAST_ERROR = ERROR_INVALID_HANDLE; return 0; }   // 6
SHIM(kernel32_PeekNamedPipe, 3)     { LAST_ERROR = ERROR_INVALID_HANDLE; return 0; }
SHIM(kernel32_WriteConsoleW, 5)     { return 0; }
SHIM(kernel32_SetEnvironmentVariableA, 2) { return 1; }
SHIM(kernel32_IsDebuggerPresent, 0) { return 0; }
SHIM(kernel32_TerminateProcess, 2)  { rt_log("[win32] TerminateProcess(0x%x)", ARG(0)); exit((int)ARG(1)); }
SHIM(kernel32_UnhandledExceptionFilter, 1) { return 0; }
SHIM(kernel32_FreeLibrary, 1)       { return 1; }
SHIM(kernel32_FreeLibraryWhenCallbackReturns, 2) { return I_kernel32_FreeLibrary_body(c); }
SHIM(kernel32_OutputDebugStringA, 1) { if (STR(0)) rt_log("[odb] %s", STR(0)); return 0; }
SHIM(kernel32_OutputDebugStringW, 1) { char b[1024]; w_to_utf8(WSTR(0), b, sizeof b); rt_log("[odb] %s", b); return 0; }
SHIM(kernel32_RaiseException, 4)    { rt_log("[win32] RaiseException(0x%x)", ARG(0)); return 0; }   // no SEH unwinder; log (guest_backtrace is static in rt32.c)
```

- Locale/collation: mirror 64-bit (`runtime/kernel32.c:633` `GetLocaleInfoEx`,
  `:838` `CompareStringEx`, `:854-860`) and reuse the existing 32-bit
  `GetLocaleInfoA` (`win32/runtime/kernel32.c:803`):

```c
SHIM(kernel32_GetLocaleInfoEx, 4) {
    // GetLocaleInfoEx(locale, LCType, wide buf, cch): the same values as GetLocaleInfoA, encoded UTF-16.
    // Reuse the existing A shim's switch (kernel32.c:803) by building its 4-slot argument frame, the same
    // technique the 64-bit version uses (runtime/kernel32.c:633); LOCALE_RETURN_NUMBER writes a DWORD.
    uint32_t type = ARG(1), buf = ARG(2), n = ARG(3);
    (void)type; (void)buf; (void)n;   // implement via kernel32_GetLocaleInfoA_body + utf8_to_w, per runtime/kernel32.c:633
    return 0;
}
SHIM(kernel32_GetUserDefaultLocaleName, 2) { static const uint16_t en[] = {'e','n','-','U','S',0};
    if (ARG(0) && ARG(1) >= 6) memcpy(G2H(ARG(0)), en, sizeof en); return 6; }
SHIM(kernel32_IsValidLocaleName, 1)  { return 1; }
SHIM(kernel32_EnumSystemLocalesEx, 4) { return 0; }         // no callback
SHIM(kernel32_CompareStringEx, 9)    { /* mirror runtime/kernel32.c:838 */ return 2; }
```

- Processor/topology: mirror 64-bit (`runtime/kernel32.c:330`); the 32-bit
  runtime already has `GetLogicalProcessorInformationEx` at
  `win32/runtime/kernel32.c:1064` you can adapt. `GetLogicalProcessorInformation`
  is unreferenced (0 call sites) → lowest priority.

```c
SHIM(kernel32_GetLogicalProcessorInformation, 2) { /* SYSTEM_LOGICAL_PROCESSOR_INFORMATION[]; see kernel32.c:330/1064 */ return 0; }
```

- Threadpool timers (ConcRT/PPL startup resolves these through GetProcAddress;
  NULL handles make scheduler setup throw). Mirror the 64-bit dummy handles
  `runtime/kernel32.c:809-816`:

```c
static uint32_t tp_next_handle = 0x70000001;
SHIM(kernel32_CreateThreadpoolTimer, 3)  { return ++tp_next_handle; }
SHIM(kernel32_SetThreadpoolTimer, 2)     { return 0; }
SHIM(kernel32_WaitForThreadpoolTimerCallbacks, 2) { return 0; }
SHIM(kernel32_CloseThreadpoolTimer, 1)   { return 0; }
SHIM(kernel32_CreateTimerQueue, 1)       { static uint32_t q = 0x70001000; return ++q; }   // mirror handles.c:481
SHIM(kernel32_ChangeTimerQueueTimer, 4)  { return 1; }                                       // mirror handles.c:490
// CreateTimerQueueTimer already exists at kernel32.c:396
```

- Remaining odds and ends:

```c
SHIM(kernel32_QueryDepthSList, 1)   { return 0; }                       // no lock-free SList depth tracked
SHIM(kernel32_RtlUnwind, 4)         { return 0; }                       // best-effort SEH unwind no-op
SHIM(kernel32_FreeLibraryAndExitThread, 2) { return I_kernel32_FreeLibrary_body(c); /* then ExitThread(ARG(1)) */ }
SHIM(kernel32_FlushProcessWriteBuffers, 0) { __atomic_thread_fence(__ATOMIC_SEQ_CST); return 0; }  // mirror handles.c:376
SHIM(kernel32_SignalObjectAndWait, 4) {                                 // set ARG(0) then wait ARG(1)
    uint32_t h = ARG(0); /* SetEvent(h); */ return wait_many(1, &h, 0, ARG(2), 0);
}
```

`SignalObjectAndWait` should set the first object and wait the second: reuse the
existing `SetEvent`/`wait_many` helpers (`win32/runtime/kernel32.c:149,108`).

Priority ranking within `kernel32`:
1. **Boot/menu/save** — `CreateDirectoryW`, `DeleteFileW`, `GetFileAttributesW`,
   `MoveFileW`, `GetFullPathNameW`, `GetDriveTypeW`, `FlushFileBuffers`,
   `GetFileInformationByHandle`, `SetEnvironmentVariableA`, `OutputDebugStringA/W`,
   `IsDebuggerPresent`. `GetFileAttributesW`/`DeleteFileW`/`GetDriveTypeW` have 2
   call sites each — highest.
2. **Scheduler/threads** — the 6 threadpool/timer calls plus `FreeLibrary*`,
   `FlushProcessWriteBuffers`, `SignalObjectAndWait`.
3. **Locale** — `GetLocaleInfoEx` (2 sites), `GetUserDefaultLocaleName`,
   `CompareStringEx`, `IsValidLocaleName`, `EnumSystemLocalesEx`.
4. **Console/exception/topology** — `ReadConsoleW`, `WriteConsoleW`,
   `PeekNamedPipe`, `SetStdHandle`, `RaiseException`, `RtlUnwind`,
   `QueryDepthSList`, `TerminateProcess`, `UnhandledExceptionFilter`,
   `FreeLibraryAndExitThread`, `GetLogicalProcessorInformation` (0 sites).

---

## 6. Recommended implementation order

End-to-end: implement → `make gen` (if needed) → `make boot app` → launch → capture
a frame (§7) → read the log.

1. **Estival / PBS (64-bit), fastest win.**
   1. Create the two projects from `SKB-port` (same Makefile shape,
      `MODULE_RULES` for `d3d11`, `dxgi`, `msvcr110`, `msvcp110`; copy
      `crt110/msvcr110.dll` + `msvcp110.dll` — available from the game's
      `_CommonRedist/vcredist/2012/vcredist_x64.exe`, or reuse
      `SKB-port/crt110/`).
   2. Copy `SKB-port/game.c:52` `D3DX11GetImageInfoFromMemory`; add
      `D3DX11CreateTextureFromMemory` and (Estival) `D3DX11CompileFromMemory` as
      log-and-fail first.
   3. Add `GetTextMetricsW`, `GetGlyphOutlineW` to `runtime/user32.c` and
      `SendDlgItemMessageA` to `runtime/user32.c`.
   4. `make gen && make boot && make app`, run, then run `precheck` with
      `--project` to confirm only the module-provided symbols remain.
2. **Shinovi (32-bit) boot/menu/save** — implement the `kernel32` file/locale/
   threadpool shims in `win32/runtime/kernel32.c` (§5.7), rebuild the existing
   project (`make -C GamePorts/Senran-Kagura-Shinovi-Versus-c8a3f24c boot app`).
3. **Shinovi `user32` dialogs** (§5.6) — cheap, unblocks config dialogs.
4. **Shinovi `galaxy` factories** (§5.5) — cheap, prevents online-service aborts.
5. **Shinovi Winsock** (§5.4) — new `win32/runtime/sockets32.c` ported from
   `runtime/sockets.c`; wire into `W32_RT_C`.

Cross-cutting: debug 64-bit with `RT_STRICT=1` (abort on first unimplemented
import) and the game log; debug 32-bit with `RT_STRICT=1` too, because the lax
path silently mis-aligns the stack.

---

## 7. Verification screenshots

### 7.1 The framework already captures its own framebuffer (preferred)

Because the runtime owns the swapchain (DXVK→Vulkan→Metal for 64-bit D3D11;
Dxvk d3d9 for the 32-bit path), it can read back frames **without any macOS
Screen-Recording permission**.

**64-bit D3D11 games (Estival, PBS) — `runtime/vulkan.c` [verified]:**

- `RT_SCREENSHOT=<present#>` selects a present index (e.g. `1` = first frame);
  `RT_SCREENSHOT_FILE=<path>` is where to write it
  (`runtime/vulkan.c:902-910`, triggered at `:1028-1031`). The output is a
  **binary PPM (P6)** copied from the swapchain image, with BGRA→RGB conversion
  (`:953-961`). `rt_request_screenshot(path)` (`:907`) is the programmatic hook.

```sh
RT_SCREENSHOT=1 RT_SCREENSHOT_FILE="$PWD/title.ppm" \
  "build/SKEstivalVersus.app/Contents/MacOS/SKEstivalVersus"
```

**32-bit D3D9 game (Shinovi) — `win32/runtime/d3d9_bridge.cpp` [verified]:**

- `RT_CAPTURE_FRAME=<path.bmp>` captures the D3D9 back buffer after
  `RT_CAPTURE_AFTER=<seconds>` (default 10) (`d3d9_bridge.cpp:152-179`). Output is
  a **32-bit BMP**. This is exactly what already produced a Shinovi title frame
  (log tail: `[d3d9] captured 1920x1080 frame to …/shinovi-title2.bmp`).

```sh
RT_CAPTURE_FRAME="$PWD/shinovi-title.bmp" RT_CAPTURE_AFTER=8 \
  "build/SKShinoviVersus.app/Contents/MacOS/SKShinoviVersus"
```

**Metal GPU trace (64-bit, Xcode) — `runtime/gpucapture.m` [verified]:**

- `RT_GPU_CAPTURE=<seconds>[:path]` writes a `.gputrace` of one presented frame
  (`gpucapture.m:1-53`). It sets `MTL_CAPTURE_ENABLED=1` and
  `MESA_KK_GPU_CAPTURE=1` itself, so it works from a plain launch.

```sh
RT_GPU_CAPTURE=8:"$PWD/frame.gputrace" "build/SKPeachBeachSplash.app/Contents/MacOS/SKPeachBeachSplash"
```

These three are the reliable path and should be the default verification loop.

### 7.2 Why `screencapture` failed with "could not create image from display"

That message is macOS **TCC** refusing screen capture, not a display problem
**[verified via web research, see note]**. On macOS 15/26 `screencapture` asks
ScreenCaptureKit/`replayd`, which asks `tccd` for `kTCCServiceScreenCapture`.
TCC checks the **responsible process**, i.e. the app that launched the process
tree. When the game (or a script) is launched from a terminal or agent host, the
grant it needs belongs to **the terminal/opencode host**, not to the game `.app`.
Running under `launchd` charges `/usr/sbin/screencapture` itself. The wording
changes with the flags: "could not create image from display" (screen),
"…from rect" (`-R`), "…from window" (`-l`), so grepping one string misses the
others [web].

Which binary needs the permission **[verified]**:

- Launched from Terminal/iTerm/opencode: **that host app** (Terminal, iTerm2, or
  the opencode host binary path). The game `.app` does **not** need it.
- Launched by Finder/double-click: the process asking is `screencapture` run by
  you; you still grant the responsible terminal, or run the capture from the
  game's own process (not possible here).
- Verify with the unified log (note: `tccd`, not `log`):

```sh
/usr/sbin/screencapture -x /tmp/probe.png; echo "rc=$?"
/usr/bin/log show --last 10s --style compact \
  --predicate 'process == "tccd" AND eventMessage CONTAINS "AUTHREQ"' 2>/dev/null |
awk '/kTCCServiceScreenCapture/ { match($0,/msgID=[^,]+/); id[substr($0,RSTART,RLENGTH)]=1; next }
     /AUTHREQ_(SUBJECT|RESULT)/ { match($0,/msgID=[^,]+/); if (substr($0,RSTART,RLENGTH) in id) print substr($0,index($0,"AUTHREQ_")) }'
```

The `AUTHREQ_SUBJECT: …subject=<path>` line names the binary to grant.

### 7.3 `screencapture` CLI fallback

Only needed when you want the native window compositor look (e.g. to prove the
window is really on screen). Permissions apply as in §7.2.

```sh
# whole main display, no shutter sound
/usr/sbin/screencapture -x /tmp/full.png

# one window by id (find ids with: osascript/CGWindowList) -l = window, -o = no shadow
/usr/sbin/screencapture -x -o -l "$WINDOWID" /tmp/window.png

# a rectangle
/usr/sbin/screencapture -x -R100,100,800,600 /tmp/rect.png
```

Window id lookup (no extra tools):

```sh
osascript -e 'tell application "System Events" to get id of every window of (first process whose name contains "Estival")'
```

### 7.4 Recommendation for the user

1. **Use the built-in captures first** (§7.1). They are deterministic, need no
   System Settings change, and prove the renderer output. Use
   `RT_CAPTURE_FRAME` for Shinovi, `RT_SCREENSHOT`/`RT_GPU_CAPTURE` for
   Estival/PBS.
2. **Only if you want an OS-level screenshot**, change
   **System Settings → Privacy & Security → Screen & System Audio Recording**:
   - Add and switch **ON** the host that launches the game/script — for launching
     from this environment that is the **Terminal / opencode host binary**
     (the `.app` is just the subject being filmed).
   - Quit and reopen that host (a new tab is not enough; the grant is read at
     process start) [web].
   - If you launch the game from Finder and then capture, grant whichever
     terminal you run `screencapture` from.
   - Then run `/usr/sbin/screencapture -x out.png`; if it still fails with the
     permission already on, use the `tccd` log in §7.2 to see which subject was
     refused (bad output path gives the same message, so use a writable path).
   - `tccutil reset ScreenCapture` resets the grant if it gets stuck.

---

## Appendix A — exact precheck output per game

Commands as in §1. Estival and PBS were run **without** `--project` (no project
exists), so their translated-module coverage (DXVK/CRT) is not counted here and
the CRT/`d3d11` entries are expected over-reports.

### A.1 Estival Versus (`SKEstivalVersus.exe`, 64-bit)

```
SKEstivalVersus.exe: 116/286 imports implemented
Unimplemented imports (would call unimpl_import):
  d3d11.dll (1): D3D11CreateDeviceAndSwapChain
  d3dx11_43.dll (3): D3DX11CompileFromMemory, D3DX11CreateTextureFromMemory, D3DX11GetImageInfoFromMemory
  gdi32.dll (2): GetGlyphOutlineW, GetTextMetricsW
  msvcp110.dll (54): ??0?$basic_ios@DU?$char_traits@D@std@@@std@@IEAA@XZ, ??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z, ??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAA@XZ, ??0_Lockit@std@@QEAA@H@Z, ??1?$basic_ios@DU?$char_traits@D@std@@@std@@UEAA@XZ, ??1?$basic_iostream@DU?$char_traits@D@std@@@std@@UEAA@XZ, ??1?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAA@XZ, ??1_Lockit@std@@QEAA@XZ, ??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAH@Z, ??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@H@Z, ??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@P6AAEAV01@AEAV01@@Z@Z, ??Bid@locale@std@@QEAA_KXZ, ?_Add_vtordisp1@?$basic_istream@DU?$char_traits@D@std@@@std@@UEAAXXZ, ?_Add_vtordisp2@?$basic_ostream@DU?$char_traits@D@std@@@std@@UEAAXXZ, ?_BADOFF@std@@3_JB, ?_Getcat@?$ctype@D@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z, ?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ, ?_Ipfx@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA_N_N@Z, ?_Lock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAAXXZ, ?_Orphan_all@_Container_base0@std@@QEAAXXZ, ?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAXXZ, ?_Pninc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAPEADXZ, ?_Random_device@std@@YAIXZ, ?_Swap_all@_Container_base0@std@@QEAAXAEAU12@@Z, ?_Syserror_map@std@@YAPEBDH@Z, ?_Throw_C_error@std@@YAXH@Z, ?_Unlock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAAXXZ, ?_Winerror_map@std@@YAPEBDH@Z, ?_Xbad_alloc@std@@YAXXZ, ?_Xlength_error@std@@YAXPEBD@Z, ?_Xout_of_range@std@@YAXPEBD@Z, ?cout@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A, ?endl@std@@YAAEAV?$basic_ostream@DU?$char_traits@D@std@@@1@AEAV21@@Z, ?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@XZ, ?getloc@ios_base@std@@QEBA?AVlocale@2@XZ, ?id@?$ctype@D@std@@2V0locale@2@A, ?imbue@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAXAEBVlocale@2@@Z, ?setbuf@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAPEAV12@PEAD_J@Z, ?setg@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAD00@Z, ?setstate@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAAXH_N@Z, ?sgetc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ, ?showmanyc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JXZ, ?snextc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ, ?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHD@Z, ?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAA_JPEBD_J@Z, ?sync@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHXZ, ?uflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHXZ, ?uncaught_exception@std@@YA_NXZ, ?xsgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JPEAD_J@Z, ?xsputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JPEBD_J@Z, _Mtx_destroy, _Mtx_init, _Mtx_lock, _Mtx_unlock
  msvcr110.dll (109): ??0bad_cast@std@@QEAA@AEBV01@@Z, ??0bad_cast@std@@QEAA@PEBD@Z, ??0exception@std@@QEAA@AEBV01@@Z, ??1bad_cast@std@@UEAA@XZ, ??_V@YAXPEAX@Z, ?_type_info_dtor_internal_method@type_info@@QEAAXXZ, ?terminate@@YAXXZ, _CxxThrowException, _XcptFilter, __C_specific_handler, __CxxFrameHandler3, __crtCaptureCurrentContext, __crtCapturePreviousContext, __crtSetUnhandledExceptionFilter, __crtTerminateProcess, __crtUnhandledException, __crt_debugger_hook, __dllonexit, __getmainargs, __initenv, __set_app_type, __setusermatherr, _aligned_free, _aligned_malloc, _amsg_exit, _beginthreadex, _calloc_crt, _cexit, _commode, _configthreadlocale, _endthreadex, _exit, _fmode, _hypotf, _initterm, _initterm_e, _isnanf, _localtime64_s, _lock, _mbstrlen, _mkdir, _onexit, _purecall, _snprintf, _stat64i32, _time64, _unlock, _vsnprintf_s, acosf, asinf, atan2f, atanf, atoi, cos, cosf, exit, expf, fabs, fclose, floorf, fmodf, fopen, fopen_s, fread, free, fseek, ftell, fwrite, log10, logf, malloc, memchr, memcmp, memcpy, memcpy_s, memmove, memset, modf, pow, powf, printf, qsort, rand, remove, sinf, sprintf, sprintf_s, sqrt, sqrtf, srand, sscanf, strcat_s, strchr, strcmp, strcpy_s, strlen, strncat, strncat_s, strncmp, strncpy, strncpy_s, strrchr, strstr, swscanf_s, tan, tanf, vsprintf_s, wcslen, wcsstr
  user32.dll (1): SendDlgItemMessageA

Define these shims (or mark them optional with --allow):
  I_d3d11_dll_D3D11CreateDeviceAndSwapChain
  I_d3dx11_43_dll_D3DX11CompileFromMemory
  I_d3dx11_43_dll_D3DX11CreateTextureFromMemory
  I_d3dx11_43_dll_D3DX11GetImageInfoFromMemory
  I_gdi32_dll_GetGlyphOutlineW
  I_gdi32_dll_GetTextMetricsW
  I_msvcp110_dll__Mtx_destroy
  I_msvcp110_dll__Mtx_init
  I_msvcp110_dll__Mtx_lock
  I_msvcp110_dll__Mtx_unlock
  I_msvcp110_dll___0_Lockit_std__QEAA_H_Z
  I_msvcp110_dll___0__basic_ios_DU__char_traits_D_std___std__IEAA_XZ
  I_msvcp110_dll___0__basic_iostream_DU__char_traits_D_std___std__QEAA_PEAV__basic_streambuf_DU__char_traits_D_std___1__Z
  I_msvcp110_dll___0__basic_streambuf_DU__char_traits_D_std___std__IEAA_XZ
  I_msvcp110_dll___1_Lockit_std__QEAA_XZ
  I_msvcp110_dll___1__basic_ios_DU__char_traits_D_std___std__UEAA_XZ
  I_msvcp110_dll___1__basic_iostream_DU__char_traits_D_std___std__UEAA_XZ
  I_msvcp110_dll___1__basic_streambuf_DU__char_traits_D_std___std__UEAA_XZ
  I_msvcp110_dll___5__basic_istream_DU__char_traits_D_std___std__QEAAAEAV01_AEAH_Z
  I_msvcp110_dll___6__basic_ostream_DU__char_traits_D_std___std__QEAAAEAV01_H_Z
  I_msvcp110_dll___6__basic_ostream_DU__char_traits_D_std___std__QEAAAEAV01_P6AAEAV01_AEAV01__Z_Z
  I_msvcp110_dll___Add_vtordisp1___basic_istream_DU__char_traits_D_std___std__UEAAXXZ
  I_msvcp110_dll___Add_vtordisp2___basic_ostream_DU__char_traits_D_std___std__UEAAXXZ
  I_msvcp110_dll___BADOFF_std__3_JB
  I_msvcp110_dll___Bid_locale_std__QEAA_KXZ
  I_msvcp110_dll___Getcat___ctype_D_std__SA_KPEAPEBVfacet_locale_2_PEBV42__Z
  I_msvcp110_dll___Getgloballocale_locale_std__CAPEAV_Locimp_12_XZ
  I_msvcp110_dll___Ipfx___basic_istream_DU__char_traits_D_std___std__QEAA_N_N_Z
  I_msvcp110_dll___Lock___basic_streambuf_DU__char_traits_D_std___std__UEAAXXZ
  I_msvcp110_dll___Orphan_all__Container_base0_std__QEAAXXZ
  I_msvcp110_dll___Osfx___basic_ostream_DU__char_traits_D_std___std__QEAAXXZ
  I_msvcp110_dll___Pninc___basic_streambuf_DU__char_traits_D_std___std__IEAAPEADXZ
  I_msvcp110_dll___Random_device_std__YAIXZ
  I_msvcp110_dll___Swap_all__Container_base0_std__QEAAXAEAU12__Z
  I_msvcp110_dll___Syserror_map_std__YAPEBDH_Z
  I_msvcp110_dll___Throw_C_error_std__YAXH_Z
  I_msvcp110_dll___Unlock___basic_streambuf_DU__char_traits_D_std___std__UEAAXXZ
  I_msvcp110_dll___Winerror_map_std__YAPEBDH_Z
  I_msvcp110_dll___Xbad_alloc_std__YAXXZ
  I_msvcp110_dll___Xlength_error_std__YAXPEBD_Z
  I_msvcp110_dll___Xout_of_range_std__YAXPEBD_Z
  I_msvcp110_dll__cout_std__3V__basic_ostream_DU__char_traits_D_std___1_A
  I_msvcp110_dll__endl_std__YAAEAV__basic_ostream_DU__char_traits_D_std___1_AEAV21__Z
  I_msvcp110_dll__flush___basic_ostream_DU__char_traits_D_std___std__QEAAAEAV12_XZ
  I_msvcp110_dll__getloc_ios_base_std__QEBA_AVlocale_2_XZ
  I_msvcp110_dll__id___ctype_D_std__2V0locale_2_A
  I_msvcp110_dll__imbue___basic_streambuf_DU__char_traits_D_std___std__MEAAXAEBVlocale_2__Z
  I_msvcp110_dll__setbuf___basic_streambuf_DU__char_traits_D_std___std__MEAAPEAV12_PEAD_J_Z
  I_msvcp110_dll__setg___basic_streambuf_DU__char_traits_D_std___std__IEAAXPEAD00_Z
  I_msvcp110_dll__setstate___basic_ios_DU__char_traits_D_std___std__QEAAXH_N_Z
  I_msvcp110_dll__sgetc___basic_streambuf_DU__char_traits_D_std___std__QEAAHXZ
  I_msvcp110_dll__showmanyc___basic_streambuf_DU__char_traits_D_std___std__MEAA_JXZ
  I_msvcp110_dll__snextc___basic_streambuf_DU__char_traits_D_std___std__QEAAHXZ
  I_msvcp110_dll__sputc___basic_streambuf_DU__char_traits_D_std___std__QEAAHD_Z
  I_msvcp110_dll__sputn___basic_streambuf_DU__char_traits_D_std___std__QEAA_JPEBD_J_Z
  I_msvcp110_dll__sync___basic_streambuf_DU__char_traits_D_std___std__MEAAHXZ
  I_msvcp110_dll__uflow___basic_streambuf_DU__char_traits_D_std___std__MEAAHXZ
  I_msvcp110_dll__uncaught_exception_std__YA_NXZ
  I_msvcp110_dll__xsgetn___basic_streambuf_DU__char_traits_D_std___std__MEAA_JPEAD_J_Z
  I_msvcp110_dll__xsputn___basic_streambuf_DU__char_traits_D_std___std__MEAA_JPEBD_J_Z
  I_msvcr110_dll__CxxThrowException
  I_msvcr110_dll__XcptFilter
  I_msvcr110_dll___0bad_cast_std__QEAA_AEBV01__Z
  I_msvcr110_dll___0bad_cast_std__QEAA_PEBD_Z
  I_msvcr110_dll___0exception_std__QEAA_AEBV01__Z
  I_msvcr110_dll___1bad_cast_std__UEAA_XZ
  I_msvcr110_dll___C_specific_handler
  I_msvcr110_dll___CxxFrameHandler3
  I_msvcr110_dll____V_YAXPEAX_Z
  I_msvcr110_dll___crtCaptureCurrentContext
  I_msvcr110_dll___crtCapturePreviousContext
  I_msvcr110_dll___crtSetUnhandledExceptionFilter
  I_msvcr110_dll___crtTerminateProcess
  I_msvcr110_dll___crtUnhandledException
  I_msvcr110_dll___crt_debugger_hook
  I_msvcr110_dll___dllonexit
  I_msvcr110_dll___getmainargs
  I_msvcr110_dll___initenv
  I_msvcr110_dll___set_app_type
  I_msvcr110_dll___setusermatherr
  I_msvcr110_dll___type_info_dtor_internal_method_type_info__QEAAXXZ
  I_msvcr110_dll__aligned_free
  I_msvcr110_dll__aligned_malloc
  I_msvcr110_dll__amsg_exit
  I_msvcr110_dll__beginthreadex
  I_msvcr110_dll__calloc_crt
  I_msvcr110_dll__cexit
  I_msvcr110_dll__commode
  I_msvcr110_dll__configthreadlocale
  I_msvcr110_dll__endthreadex
  I_msvcr110_dll__exit
  I_msvcr110_dll__fmode
  I_msvcr110_dll__hypotf
  I_msvcr110_dll__initterm
  I_msvcr110_dll__initterm_e
  I_msvcr110_dll__isnanf
  I_msvcr110_dll__localtime64_s
  I_msvcr110_dll__lock
  I_msvcr110_dll__mbstrlen
  I_msvcr110_dll__mkdir
  I_msvcr110_dll__onexit
  I_msvcr110_dll__purecall
  I_msvcr110_dll__snprintf
  I_msvcr110_dll__stat64i32
  I_msvcr110_dll__terminate__YAXXZ
  I_msvcr110_dll__time64
  I_msvcr110_dll__unlock
  I_msvcr110_dll__vsnprintf_s
  I_msvcr110_dll_acosf
  I_msvcr110_dll_asinf
  I_msvcr110_dll_atan2f
  I_msvcr110_dll_atanf
  I_msvcr110_dll_atoi
  I_msvcr110_dll_cos
  I_msvcr110_dll_cosf
  I_msvcr110_dll_exit
  I_msvcr110_dll_expf
  I_msvcr110_dll_fabs
  I_msvcr110_dll_fclose
  I_msvcr110_dll_floorf
  I_msvcr110_dll_fmodf
  I_msvcr110_dll_fopen
  I_msvcr110_dll_fopen_s
  I_msvcr110_dll_fread
  I_msvcr110_dll_free
  I_msvcr110_dll_fseek
  I_msvcr110_dll_ftell
  I_msvcr110_dll_fwrite
  I_msvcr110_dll_log10
  I_msvcr110_dll_logf
  I_msvcr110_dll_malloc
  I_msvcr110_dll_memchr
  I_msvcr110_dll_memcmp
  I_msvcr110_dll_memcpy
  I_msvcr110_dll_memcpy_s
  I_msvcr110_dll_memmove
  I_msvcr110_dll_memset
  I_msvcr110_dll_modf
  I_msvcr110_dll_pow
  I_msvcr110_dll_powf
  I_msvcr110_dll_printf
  I_msvcr110_dll_qsort
  I_msvcr110_dll_rand
  I_msvcr110_dll_remove
  I_msvcr110_dll_sinf
  I_msvcr110_dll_sprintf
  I_msvcr110_dll_sprintf_s
  I_msvcr110_dll_sqrt
  I_msvcr110_dll_sqrtf
  I_msvcr110_dll_srand
  I_msvcr110_dll_sscanf
  I_msvcr110_dll_strcat_s
  I_msvcr110_dll_strchr
  I_msvcr110_dll_strcmp
  I_msvcr110_dll_strcpy_s
  I_msvcr110_dll_strlen
  I_msvcr110_dll_strncat
  I_msvcr110_dll_strncat_s
  I_msvcr110_dll_strncmp
  I_msvcr110_dll_strncpy
  I_msvcr110_dll_strncpy_s
  I_msvcr110_dll_strrchr
  I_msvcr110_dll_strstr
  I_msvcr110_dll_swscanf_s
  I_msvcr110_dll_tan
  I_msvcr110_dll_tanf
  I_msvcr110_dll_vsprintf_s
  I_msvcr110_dll_wcslen
  I_msvcr110_dll_wcsstr
  I_user32_dll_SendDlgItemMessageA
```

### A.2 Peach Beach Splash (`SKPeachBeachSplash.exe`, 64-bit)

```
SKPeachBeachSplash.exe: 126/313 imports implemented
Unimplemented imports (would call unimpl_import):
  d3d11.dll (1): D3D11CreateDeviceAndSwapChain
  d3dx11_43.dll (2): D3DX11CreateTextureFromMemory, D3DX11GetImageInfoFromMemory
  gdi32.dll (2): GetGlyphOutlineW, GetTextMetricsW
  msvcp110.dll (66): ??0?$basic_ios@DU?$char_traits@D@std@@@std@@IEAA@XZ, ??0?$basic_iostream@DU?$char_traits@D@std@@@std@@QEAA@PEAV?$basic_streambuf@DU?$char_traits@D@std@@@1@@Z, ??0?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAA@XZ, ??0?$codecvt@_WDH@std@@QEAA@_K@Z, ??0_Lockit@std@@QEAA@H@Z, ??1?$basic_ios@DU?$char_traits@D@std@@@std@@UEAA@XZ, ??1?$basic_iostream@DU?$char_traits@D@std@@@std@@UEAA@XZ, ??1?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAA@XZ, ??1_Lockit@std@@QEAA@XZ, ??4?$_Yarn@D@std@@QEAAAEAV01@PEBD@Z, ??5?$basic_istream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@AEAH@Z, ??6?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV01@H@Z, ??Bid@locale@std@@QEAA_KXZ, ??_7?$codecvt@_WDH@std@@6B@, ??_7_Facet_base@std@@6B@, ??_7codecvt_base@std@@6B@, ??_7facet@locale@std@@6B@, ?_Add_vtordisp1@?$basic_istream@DU?$char_traits@D@std@@@std@@UEAAXXZ, ?_Add_vtordisp2@?$basic_ostream@DU?$char_traits@D@std@@@std@@UEAAXXZ, ?_Addfac@_Locimp@locale@std@@AEAAXPEAVfacet@23@_K@Z, ?_BADOFF@std@@3_JB, ?_Decref@facet@locale@std@@UEAAPEAV_Facet_base@3@XZ, ?_Getcat@?$codecvt@_WDH@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z, ?_Getcat@?$ctype@D@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z, ?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ, ?_Incref@facet@locale@std@@UEAAXXZ, ?_Init@locale@std@@CAPEAV_Locimp@12@_N@Z, ?_Ipfx@?$basic_istream@DU?$char_traits@D@std@@@std@@QEAA_N_N@Z, ?_Lock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAAXXZ, ?_New_Locimp@_Locimp@locale@std@@CAPEAV123@AEBV123@@Z, ?_Orphan_all@_Container_base0@std@@QEAAXXZ, ?_Osfx@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAXXZ, ?_Pninc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAPEADXZ, ?_Random_device@std@@YAIXZ, ?_Swap_all@_Container_base0@std@@QEAAXAEAU12@@Z, ?_Syserror_map@std@@YAPEBDH@Z, ?_Throw_C_error@std@@YAXH@Z, ?_Unlock@?$basic_streambuf@DU?$char_traits@D@std@@@std@@UEAAXXZ, ?_Winerror_map@std@@YAPEBDH@Z, ?_Xbad_alloc@std@@YAXXZ, ?_Xbad_function_call@std@@YAXXZ, ?_Xlength_error@std@@YAXPEBD@Z, ?_Xout_of_range@std@@YAXPEBD@Z, ?flush@?$basic_ostream@DU?$char_traits@D@std@@@std@@QEAAAEAV12@XZ, ?getloc@ios_base@std@@QEBA?AVlocale@2@XZ, ?id@?$codecvt@_WDH@std@@2V0locale@2@A, ?id@?$ctype@D@std@@2V0locale@2@A, ?imbue@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAXAEBVlocale@2@@Z, ?in@?$codecvt@_WDH@std@@QEBAHAEAHPEBD1AEAPEBDPEA_W3AEAPEA_W@Z, ?setbuf@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAPEAV12@PEAD_J@Z, ?setg@?$basic_streambuf@DU?$char_traits@D@std@@@std@@IEAAXPEAD00@Z, ?setstate@?$basic_ios@DU?$char_traits@D@std@@@std@@QEAAXH_N@Z, ?sgetc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ, ?showmanyc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JXZ, ?snextc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHXZ, ?sputc@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAAHD@Z, ?sputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@QEAA_JPEBD_J@Z, ?sync@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHXZ, ?uflow@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAAHXZ, ?uncaught_exception@std@@YA_NXZ, ?xsgetn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JPEAD_J@Z, ?xsputn@?$basic_streambuf@DU?$char_traits@D@std@@@std@@MEAA_JPEBD_J@Z, _Mtx_destroy, _Mtx_init, _Mtx_lock, _Mtx_unlock
  msvcr110.dll (115): ??0bad_cast@std@@QEAA@AEBV01@@Z, ??0bad_cast@std@@QEAA@PEBD@Z, ??0exception@std@@QEAA@AEBQEBD@Z, ??0exception@std@@QEAA@AEBV01@@Z, ??1bad_cast@std@@UEAA@XZ, ??1exception@std@@UEAA@XZ, ??2@YAPEAX_K@Z, ??3@YAXPEAX@Z, ??_V@YAXPEAX@Z, ?_type_info_dtor_internal_method@type_info@@QEAAXXZ, ?terminate@@YAXXZ, ?what@exception@std@@UEBAPEBDXZ, _CxxThrowException, _XcptFilter, __C_specific_handler, __CxxFrameHandler3, __crtCaptureCurrentContext, __crtCapturePreviousContext, __crtGetShowWindowMode, __crtSetUnhandledExceptionFilter, __crtTerminateProcess, __crtUnhandledException, __crt_debugger_hook, __dllonexit, __getmainargs, __set_app_type, __setusermatherr, _acmdln, _aligned_free, _aligned_malloc, _amsg_exit, _beginthreadex, _calloc_crt, _cexit, _commode, _configthreadlocale, _endthreadex, _errno, _exit, _fmode, _hypotf, _initterm, _initterm_e, _ismbblead, _localtime64_s, _lock, _mkdir, _onexit, _purecall, _set_errno, _snprintf, _stat64i32, _time64, _unlock, _vsnprintf_s, acosf, asinf, atan2f, atanf, atoi, cos, cosf, exit, expf, fabs, fclose, floorf, fmodf, fopen, fopen_s, fread, free, fseek, ftell, fwrite, log10, logf, malloc, memchr, memcmp, memcpy, memcpy_s, memmove, memset, modf, pow, powf, printf, qsort, rand, remove, sinf, sprintf, sprintf_s, sqrt, sqrtf, srand, sscanf, strcat_s, strcmp, strcpy_s, strlen, strncat, strncat_s, strncmp, strncpy, strncpy_s, strrchr, strstr, swscanf_s, tan, tanf, vsprintf_s, wcslen, wcsstr
  user32.dll (1): SendDlgItemMessageA

Define these shims (or mark them optional with --allow):
  I_d3d11_dll_D3D11CreateDeviceAndSwapChain
  I_d3dx11_43_dll_D3DX11CreateTextureFromMemory
  I_d3dx11_43_dll_D3DX11GetImageInfoFromMemory
  I_gdi32_dll_GetGlyphOutlineW
  I_gdi32_dll_GetTextMetricsW
  I_msvcp110_dll__Mtx_destroy
  I_msvcp110_dll__Mtx_init
  I_msvcp110_dll__Mtx_lock
  I_msvcp110_dll__Mtx_unlock
  I_msvcp110_dll___0_Lockit_std__QEAA_H_Z
  I_msvcp110_dll___0__basic_ios_DU__char_traits_D_std___std__IEAA_XZ
  I_msvcp110_dll___0__basic_iostream_DU__char_traits_D_std___std__QEAA_PEAV__basic_streambuf_DU__char_traits_D_std___1__Z
  I_msvcp110_dll___0__basic_streambuf_DU__char_traits_D_std___std__IEAA_XZ
  I_msvcp110_dll___0__codecvt__WDH_std__QEAA__K_Z
  I_msvcp110_dll___1_Lockit_std__QEAA_XZ
  I_msvcp110_dll___1__basic_ios_DU__char_traits_D_std___std__UEAA_XZ
  I_msvcp110_dll___1__basic_iostream_DU__char_traits_D_std___std__UEAA_XZ
  I_msvcp110_dll___1__basic_streambuf_DU__char_traits_D_std___std__UEAA_XZ
  I_msvcp110_dll___4___Yarn_D_std__QEAAAEAV01_PEBD_Z
  I_msvcp110_dll___5__basic_istream_DU__char_traits_D_std___std__QEAAAEAV01_AEAH_Z
  I_msvcp110_dll___6__basic_ostream_DU__char_traits_D_std___std__QEAAAEAV01_H_Z
  I_msvcp110_dll___Add_vtordisp1___basic_istream_DU__char_traits_D_std___std__UEAAXXZ
  I_msvcp110_dll___Add_vtordisp2___basic_ostream_DU__char_traits_D_std___std__UEAAXXZ
  I_msvcp110_dll___Addfac__Locimp_locale_std__AEAAXPEAVfacet_23__K_Z
  I_msvcp110_dll___BADOFF_std__3_JB
  I_msvcp110_dll___Bid_locale_std__QEAA_KXZ
  I_msvcp110_dll___Decref_facet_locale_std__UEAAPEAV_Facet_base_3_XZ
  I_msvcp110_dll___Getcat___codecvt__WDH_std__SA_KPEAPEBVfacet_locale_2_PEBV42__Z
  I_msvcp110_dll___Getcat___ctype_D_std__SA_KPEAPEBVfacet_locale_2_PEBV42__Z
  I_msvcp110_dll___Getgloballocale_locale_std__CAPEAV_Locimp_12_XZ
  I_msvcp110_dll___Incref_facet_locale_std__UEAAXXZ
  I_msvcp110_dll___Init_locale_std__CAPEAV_Locimp_12__N_Z
  I_msvcp110_dll___Ipfx___basic_istream_DU__char_traits_D_std___std__QEAA_N_N_Z
  I_msvcp110_dll___Lock___basic_streambuf_DU__char_traits_D_std___std__UEAAXXZ
  I_msvcp110_dll___New_Locimp__Locimp_locale_std__CAPEAV123_AEBV123__Z
  I_msvcp110_dll___Orphan_all__Container_base0_std__QEAAXXZ
  I_msvcp110_dll___Osfx___basic_ostream_DU__char_traits_D_std___std__QEAAXXZ
  I_msvcp110_dll___Pninc___basic_streambuf_DU__char_traits_D_std___std__IEAAPEADXZ
  I_msvcp110_dll___Random_device_std__YAIXZ
  I_msvcp110_dll___Swap_all__Container_base0_std__QEAAXAEAU12__Z
  I_msvcp110_dll___Syserror_map_std__YAPEBDH_Z
  I_msvcp110_dll___Throw_C_error_std__YAXH_Z
  I_msvcp110_dll___Unlock___basic_streambuf_DU__char_traits_D_std___std__UEAAXXZ
  I_msvcp110_dll___Winerror_map_std__YAPEBDH_Z
  I_msvcp110_dll___Xbad_alloc_std__YAXXZ
  I_msvcp110_dll___Xbad_function_call_std__YAXXZ
  I_msvcp110_dll___Xlength_error_std__YAXPEBD_Z
  I_msvcp110_dll___Xout_of_range_std__YAXPEBD_Z
  I_msvcp110_dll____7_Facet_base_std__6B_
  I_msvcp110_dll____7__codecvt__WDH_std__6B_
  I_msvcp110_dll____7codecvt_base_std__6B_
  I_msvcp110_dll____7facet_locale_std__6B_
  I_msvcp110_dll__flush___basic_ostream_DU__char_traits_D_std___std__QEAAAEAV12_XZ
  I_msvcp110_dll__getloc_ios_base_std__QEBA_AVlocale_2_XZ
  I_msvcp110_dll__id___codecvt__WDH_std__2V0locale_2_A
  I_msvcp110_dll__id___ctype_D_std__2V0locale_2_A
  I_msvcp110_dll__imbue___basic_streambuf_DU__char_traits_D_std___std__MEAAXAEBVlocale_2__Z
  I_msvcp110_dll__in___codecvt__WDH_std__QEBAHAEAHPEBD1AEAPEBDPEA_W3AEAPEA_W_Z
  I_msvcp110_dll__setbuf___basic_streambuf_DU__char_traits_D_std___std__MEAAPEAV12_PEAD_J_Z
  I_msvcp110_dll__setg___basic_streambuf_DU__char_traits_D_std___std__IEAAXPEAD00_Z
  I_msvcp110_dll__setstate___basic_ios_DU__char_traits_D_std___std__QEAAXH_N_Z
  I_msvcp110_dll__sgetc___basic_streambuf_DU__char_traits_D_std___std__QEAAHXZ
  I_msvcp110_dll__showmanyc___basic_streambuf_DU__char_traits_D_std___std__MEAA_JXZ
  I_msvcp110_dll__snextc___basic_streambuf_DU__char_traits_D_std___std__QEAAHXZ
  I_msvcp110_dll__sputc___basic_streambuf_DU__char_traits_D_std___std__QEAAHD_Z
  I_msvcp110_dll__sputn___basic_streambuf_DU__char_traits_D_std___std__QEAA_JPEBD_J_Z
  I_msvcp110_dll__sync___basic_streambuf_DU__char_traits_D_std___std__MEAAHXZ
  I_msvcp110_dll__uflow___basic_streambuf_DU__char_traits_D_std___std__MEAAHXZ
  I_msvcp110_dll__uncaught_exception_std__YA_NXZ
  I_msvcp110_dll__xsgetn___basic_streambuf_DU__char_traits_D_std___std__MEAA_JPEAD_J_Z
  I_msvcp110_dll__xsputn___basic_streambuf_DU__char_traits_D_std___std__MEAA_JPEBD_J_Z
  I_msvcr110_dll__CxxThrowException
  I_msvcr110_dll__XcptFilter
  I_msvcr110_dll___0bad_cast_std__QEAA_AEBV01__Z
  I_msvcr110_dll___0bad_cast_std__QEAA_PEBD_Z
  I_msvcr110_dll___0exception_std__QEAA_AEBQEBD_Z
  I_msvcr110_dll___0exception_std__QEAA_AEBV01__Z
  I_msvcr110_dll___1bad_cast_std__UEAA_XZ
  I_msvcr110_dll___1exception_std__UEAA_XZ
  I_msvcr110_dll___2_YAPEAX_K_Z
  I_msvcr110_dll___3_YAXPEAX_Z
  I_msvcr110_dll___C_specific_handler
  I_msvcr110_dll___CxxFrameHandler3
  I_msvcr110_dll____V_YAXPEAX_Z
  I_msvcr110_dll___crtCaptureCurrentContext
  I_msvcr110_dll___crtCapturePreviousContext
  I_msvcr110_dll___crtGetShowWindowMode
  I_msvcr110_dll___crtSetUnhandledExceptionFilter
  I_msvcr110_dll___crtTerminateProcess
  I_msvcr110_dll___crtUnhandledException
  I_msvcr110_dll___crt_debugger_hook
  I_msvcr110_dll___dllonexit
  I_msvcr110_dll___getmainargs
  I_msvcr110_dll___set_app_type
  I_msvcr110_dll___setusermatherr
  I_msvcr110_dll___type_info_dtor_internal_method_type_info__QEAAXXZ
  I_msvcr110_dll__acmdln
  I_msvcr110_dll__aligned_free
  I_msvcr110_dll__aligned_malloc
  I_msvcr110_dll__amsg_exit
  I_msvcr110_dll__beginthreadex
  I_msvcr110_dll__calloc_crt
  I_msvcr110_dll__cexit
  I_msvcr110_dll__commode
  I_msvcr110_dll__configthreadlocale
  I_msvcr110_dll__endthreadex
  I_msvcr110_dll__errno
  I_msvcr110_dll__exit
  I_msvcr110_dll__fmode
  I_msvcr110_dll__hypotf
  I_msvcr110_dll__initterm
  I_msvcr110_dll__initterm_e
  I_msvcr110_dll__ismbblead
  I_msvcr110_dll__localtime64_s
  I_msvcr110_dll__lock
  I_msvcr110_dll__mkdir
  I_msvcr110_dll__onexit
  I_msvcr110_dll__purecall
  I_msvcr110_dll__set_errno
  I_msvcr110_dll__snprintf
  I_msvcr110_dll__stat64i32
  I_msvcr110_dll__terminate__YAXXZ
  I_msvcr110_dll__time64
  I_msvcr110_dll__unlock
  I_msvcr110_dll__vsnprintf_s
  I_msvcr110_dll__what_exception_std__UEBAPEBDXZ
  I_msvcr110_dll_acosf
  I_msvcr110_dll_asinf
  I_msvcr110_dll_atan2f
  I_msvcr110_dll_atanf
  I_msvcr110_dll_atoi
  I_msvcr110_dll_cos
  I_msvcr110_dll_cosf
  I_msvcr110_dll_exit
  I_msvcr110_dll_expf
  I_msvcr110_dll_fabs
  I_msvcr110_dll_fclose
  I_msvcr110_dll_floorf
  I_msvcr110_dll_fmodf
  I_msvcr110_dll_fopen
  I_msvcr110_dll_fopen_s
  I_msvcr110_dll_fread
  I_msvcr110_dll_free
  I_msvcr110_dll_fseek
  I_msvcr110_dll_ftell
  I_msvcr110_dll_fwrite
  I_msvcr110_dll_log10
  I_msvcr110_dll_logf
  I_msvcr110_dll_malloc
  I_msvcr110_dll_memchr
  I_msvcr110_dll_memcmp
  I_msvcr110_dll_memcpy
  I_msvcr110_dll_memcpy_s
  I_msvcr110_dll_memmove
  I_msvcr110_dll_memset
  I_msvcr110_dll_modf
  I_msvcr110_dll_pow
  I_msvcr110_dll_powf
  I_msvcr110_dll_printf
  I_msvcr110_dll_qsort
  I_msvcr110_dll_rand
  I_msvcr110_dll_remove
  I_msvcr110_dll_sinf
  I_msvcr110_dll_sprintf
  I_msvcr110_dll_sprintf_s
  I_msvcr110_dll_sqrt
  I_msvcr110_dll_sqrtf
  I_msvcr110_dll_srand
  I_msvcr110_dll_sscanf
  I_msvcr110_dll_strcat_s
  I_msvcr110_dll_strcmp
  I_msvcr110_dll_strcpy_s
  I_msvcr110_dll_strlen
  I_msvcr110_dll_strncat
  I_msvcr110_dll_strncat_s
  I_msvcr110_dll_strncmp
  I_msvcr110_dll_strncpy
  I_msvcr110_dll_strncpy_s
  I_msvcr110_dll_strrchr
  I_msvcr110_dll_strstr
  I_msvcr110_dll_swscanf_s
  I_msvcr110_dll_tan
  I_msvcr110_dll_tanf
  I_msvcr110_dll_vsprintf_s
  I_msvcr110_dll_wcslen
  I_msvcr110_dll_wcsstr
  I_user32_dll_SendDlgItemMessageA
```

### A.3 Shinovi Versus (`SKShinoviVersus.exe`, 32-bit; project counted)

```
SKShinoviVersus.exe: 168/235 imports implemented
Unimplemented imports (would call unimpl_import):
  galaxy.dll (5): ?Apps@api@galaxy@@YAPAVIApps@12@XZ, ?Friends@api@galaxy@@YAPAVIFriends@12@XZ, ?Matchmaking@api@galaxy@@YAPAVIMatchmaking@12@XZ, ?Networking@api@galaxy@@YAPAVINetworking@12@XZ, ?Storage@api@galaxy@@YAPAVIStorage@12@XZ
  kernel32.dll (38): ChangeTimerQueueTimer, CloseThreadpoolTimer, CompareStringEx, CreateDirectoryW, CreateThreadpoolTimer, CreateTimerQueue, DeleteFileW, EnumSystemLocalesEx, FlushFileBuffers, FlushProcessWriteBuffers, FreeLibrary, FreeLibraryAndExitThread, FreeLibraryWhenCallbackReturns, GetDriveTypeW, GetFileAttributesW, GetFileInformationByHandle, GetFullPathNameW, GetLocaleInfoEx, GetLogicalProcessorInformation, GetUserDefaultLocaleName, IsDebuggerPresent, IsValidLocaleName, MoveFileW, OutputDebugStringA, OutputDebugStringW, PeekNamedPipe, QueryDepthSList, RaiseException, ReadConsoleW, RtlUnwind, SetEnvironmentVariableA, SetStdHandle, SetThreadpoolTimer, SignalObjectAndWait, TerminateProcess, UnhandledExceptionFilter, WaitForThreadpoolTimerCallbacks, WriteConsoleW
  user32.dll (9): DestroyCursor, DialogBoxParamA, EndDialog, GetDlgItem, GetDlgItemTextA, PostMessageA, SendDlgItemMessageA, SetDlgItemTextA, SetFocus
  ws2_32.dll (15): #1, #111, #12, #13, #16, #19, #2, #21, #22, #23, #3, #52, #57, #6, #9

Define these shims (or mark them optional with --allow):
  I_galaxy__Apps_api_galaxy__YAPAVIApps_12_XZ
  I_galaxy__Friends_api_galaxy__YAPAVIFriends_12_XZ
  I_galaxy__Matchmaking_api_galaxy__YAPAVIMatchmaking_12_XZ
  I_galaxy__Networking_api_galaxy__YAPAVINetworking_12_XZ
  I_galaxy__Storage_api_galaxy__YAPAVIStorage_12_XZ
  I_kernel32_ChangeTimerQueueTimer
  I_kernel32_CloseThreadpoolTimer
  I_kernel32_CompareStringEx
  I_kernel32_CreateDirectoryW
  I_kernel32_CreateThreadpoolTimer
  I_kernel32_CreateTimerQueue
  I_kernel32_DeleteFileW
  I_kernel32_EnumSystemLocalesEx
  I_kernel32_FlushFileBuffers
  I_kernel32_FlushProcessWriteBuffers
  I_kernel32_FreeLibrary
  I_kernel32_FreeLibraryAndExitThread
  I_kernel32_FreeLibraryWhenCallbackReturns
  I_kernel32_GetDriveTypeW
  I_kernel32_GetFileAttributesW
  I_kernel32_GetFileInformationByHandle
  I_kernel32_GetFullPathNameW
  I_kernel32_GetLocaleInfoEx
  I_kernel32_GetLogicalProcessorInformation
  I_kernel32_GetUserDefaultLocaleName
  I_kernel32_IsDebuggerPresent
  I_kernel32_IsValidLocaleName
  I_kernel32_MoveFileW
  I_kernel32_OutputDebugStringA
  I_kernel32_OutputDebugStringW
  I_kernel32_PeekNamedPipe
  I_kernel32_QueryDepthSList
  I_kernel32_RaiseException
  I_kernel32_ReadConsoleW
  I_kernel32_RtlUnwind
  I_kernel32_SetEnvironmentVariableA
  I_kernel32_SetStdHandle
  I_kernel32_SetThreadpoolTimer
  I_kernel32_SignalObjectAndWait
  I_kernel32_TerminateProcess
  I_kernel32_UnhandledExceptionFilter
  I_kernel32_WaitForThreadpoolTimerCallbacks
  I_kernel32_WriteConsoleW
  I_user32_DestroyCursor
  I_user32_DialogBoxParamA
  I_user32_EndDialog
  I_user32_GetDlgItem
  I_user32_GetDlgItemTextA
  I_user32_PostMessageA
  I_user32_SendDlgItemMessageA
  I_user32_SetDlgItemTextA
  I_user32_SetFocus
  I_ws2_32_ord1
  I_ws2_32_ord111
  I_ws2_32_ord12
  I_ws2_32_ord13
  I_ws2_32_ord16
  I_ws2_32_ord19
  I_ws2_32_ord2
  I_ws2_32_ord21
  I_ws2_32_ord22
  I_ws2_32_ord23
  I_ws2_32_ord3
  I_ws2_32_ord52
  I_ws2_32_ord57
  I_ws2_32_ord6
  I_ws2_32_ord9
```

### A.4 Burst Re:Newal (`SKBurstReNewal.exe`, 64-bit; reference, working)

```
{
  "exe": "/Users/chris/games/SENRAN KAGURA Burst Re Newal/SKBurstReNewal.exe",
  "bits": 64,
  "imports": 385,
  "implemented": 382,
  "missing": 3,
  "dlls": {
    "kernel32.dll": [
      "I_kernel32_dll_WritePrivateProfileSectionA"
    ],
    "user32.dll": [
      "I_user32_dll_SendDlgItemMessageA",
      "I_user32_dll_wvsprintfA"
    ]
  }
}
```

---

## Appendix B — evidence index (file:line)

- Precheck tool: `tools/precheck.py:1` (docstring), `:62` `imports()`,
  `:82` `runtime_symbols()`, `:121` `module_symbols()`.
- 32-bit macros: `win32/runtime/rt32.h:17` `SHIM`, `:19` `CSHIM`, `:21`
  `RAWSHIM`, `:24` `ARG`, `:26` `PTR/STR/WSTR`.
- 64-bit macros: `runtime/rt.h:10-23` `A0..A3`, `AN`, `RET`, `PTR`, `G`.
- Lax imports: `win32/runtime/rt32.c:305`; 64-bit `runtime/rt.c:133`.
- Module list: `win32/win32.mk:51` (`W32_RT_C`).
- Galaxy: `win32/runtime/galaxy32.c:30` `unavailable`, `:34` `interface_new`,
  `:39`/`:49` existing factories.
- 32-bit `user32`: `win32/runtime/user32.c:54` `send`, `:48` `rt_post_message`,
  `:169` `PeekMessageA`.
- 32-bit `kernel32`: `:396` `CreateTimerQueueTimer`, `:411` `CreateThreadpoolWait`,
  `:554` `file_error`, `:676` `GetFileAttributesA`, `:681` `DeleteFileA`,
  `:682` `CreateDirectoryA`, `:688` `MoveFileA`, `:803` `GetLocaleInfoA`,
  `:1064` `GetLogicalProcessorInformationEx`, `:1091` `GetModuleFileNameW`.
- Winsock ordinal mapping: `runtime/sockets.c:2`, `:95-103`, `:242,250,266,283`,
  `:450-459`; 32-bit precedent `win32/runtime/misc.c:91-92`.
- 64-bit mirrors: `runtime/user32.c:115` `DialogBoxParamA`, `:120` `EndDialog`,
  `:121` `GetDlgItemTextA`, `:122` `SetDlgItemTextA`, `:203` `GetTextMetricsA`;
  `runtime/kernel32.c:62,68,70,330,479,633,773,809-816,838,854-860,956-958`;
  `runtime/handles.c:376,481,482,490`; `runtime/files.c:418,439,497,537,539,560,
  698,758,877-881`.
- D3DX11 reference shim: `SKB-port/game.c:28` `rt_import_data`, `:52`
  `D3DX11GetImageInfoFromMemory`.
- Module rules (copy for Estival/PBS): `SKB-port/Makefile:24-32`; CRT data-target
  example `SKB-port/gen_msvcr110/tables.c:5883`; DXVK d3d11 entry
  `SKB-port/gen_d3d11/tables.c:24456`.
- 32-bit shader compiler to mirror for `D3DX11CompileFromMemory`:
  `win32/runtime/d3dx9_shader.c:22`.
- Capture: `runtime/vulkan.c:902` (`RT_SCREENSHOT`, PPM), `:1028`,
  `runtime/gpucapture.m:1` (`RT_GPU_CAPTURE`), `win32/runtime/d3d9_bridge.cpp:152`
  (`RT_CAPTURE_FRAME`, BMP).
- Handoff doc: `docs/SKB-macOS-port-handoff.md:131` (DXVK modules), `:156`
  (d3dx11 shim), `:185` (validation), `:196` (capture env).

**Web note (TCC):** the "could not create image from display" cause is
independently reported (e.g. picklog.cc, 2026-10-09; whatismyerror.com) as a
`kTCCServiceScreenCapture` denial attributed to the responsible process, with the
`AUTHREQ_SUBJECT` log method used in §7.2. Treat the exact TCC reason codes as
informational; the subject path is authoritative.

---

## 8. Implementation status (done)

All items in §5 are implemented. Precheck is now **0 missing** for all three games:
`SKEstivalVersus.exe: 286/286`, `SKPeachBeachSplash.exe: 313/313`,
`SKShinoviVersus.exe: 235/235`; `python3 -m unittest discover -s tests` passes (9 tests).

### 8.1 Framework changes

**64-bit (`runtime/`, `recomp.mk`, `tools/`)**

- `runtime/d3dx11.c` (new, added to `FW_RT_C`): `D3DX11GetImageInfoFromMemory`,
  `D3DX11CreateTextureFromMemory` (a real one — parses the DDS/BMP header and creates
  the texture through the game's D3D11 device vtable slot 5, uploading mip 0), and
  `D3DX11CompileFromMemory` (compiles HLSL with **vkd3d-shader** to a guest
  `ID3D10Blob`). `recomp.mk` now links `$(VKD3D_SHADER_LIB)` and includes
  `win32/shader.mk`.
  - **Two things differed from §5.1:** (a) `D3DX11CreateTextureFromMemory` must be
    real, not log-and-fail — Estival calls it for every texture and dereferences the
    result. (b) These games use the **pre-RTM D3DX11 argument order** where
    `ppTexture` is the **6th** argument (`AN(5)`), not the 8th; the shim uses `AN(5)`
    and ignores `AN(7)`.
  - `D3DX11CompileFromMemory` needs `VKD3D_SHADER_TARGET_DXBC_TPF` for SM4/5 profiles
    (the `D3D_BYTECODE` target rejects `vs_4_0`); SM2/3 (incl. `*_level_9_*`) use
    `D3D_BYTECODE`.
- `runtime/user32.c`: `GetTextMetricsW`, `GetGlyphOutlineW`,
  `SendDlgItemMessageA`/`W`. (The §5.2 skeleton had the `GetGlyphOutlineW` argument
  slots swapped: `cjBuffer` is `AN(4)` and `pvBuffer` is `AN(5)`.)
- `runtime/rt.c`: `rt_import_data` now has a real (still weak/overridable) default
  that supplies storage for the CRT data imports `_fmode`, `_commode`, `_acmdln`,
  `_wcmdln`, `_pgmptr`, `_wpgmptr`, `__argc`, `__argv`, `__wargv`, `_environ`,
  `_wenviron`, `__initenv`, `__winitenv`. **Estival crashed in msvcr110's startup on
  `__initenv`** before this. The crash handler also names a faulting host function,
  and `rt_backtrace` now includes translated-module frames.
- `tools/port_game.py`: when the import table has `msvcr110.dll`+`msvcp110.dll` (and
  `d3d11.dll`), it adds the translated-module rules automatically, extracts
  `msvcr110.dll`/`msvcp110.dll` from the game's own `_CommonRedist` vcredist with 7z
  (byte-identical to `SKB-port/crt110`, with that as a fallback), and populates
  `modules/` for `--resource modules`. New tests in `tests/test_port_game.py`
  (`test_module_fragment`, `test_find_redist`).

**32-bit (`win32/runtime/`)**

- `galaxy32.c`: the five missing factories (`Apps`, `Friends`, `Matchmaking`,
  `Networking`, `Storage`), each handing out an interface whose methods log once and
  return 0.
- `user32.c`: the 9 dialog/cursor/message shims of §5.6.
- `kernel32.c`: the 38 shims of §5.7 (wide file ops, locale, threadpool timers,
  console, `SignalObjectAndWait`, …).
- `sockets32.c` (new, added to `W32_RT_C`): the 15 `ws2_32` ordinals of §5.4.
- `xaudio2_9.c` / `misc.c`: **audio fix (see §8.3).**
- `win32/tools/recomp_w32.py` + `win32/win32.mk`: new `--starts FILE` / `STARTS`
  option to seed function entry points the discovery heuristics miss. **Needed for
  Shinovi:** the switch dispatcher at `0x6a9500` calls 14 functions reachable only
  through its inline jump table, which the discovery did not follow;
  `game-starts.txt` lists them.

### 8.2 Per-game results

| Game | Build | Frame | Notes |
|---|---|---|---|
| Estival Versus | `make -C GamePorts/Senran-Kagura-Estival-Versus-5f6480ef app` | **main menu** (`RT_SCREENSHOT=5000`) | Steam id 502500, offline flags; reaches `New Game`/`Settings`/`Exit` |
| Peach Beach Splash | `make -C GamePorts/Senran-Kagura-Peach-Beach-Splash-412f2bf6 app` | **main menu** (`RT_SCREENSHOT=2500`) | Steam id 696170, offline flags; reaches `Peach Menu`/`Settings` |
| Shinovi Versus | `make -C GamePorts/Senran-Kagura-Shinovi-Versus-c8a3f24c boot app` | **publisher splash + animated intro** (`RT_CAPTURE_AFTER=8`/`70`) | 235/235 imports; intro movie plays. The path to the *title menu* runs the game's own HCA audio decoder, which crashes once XAudio2 exists — see §8.3. |

Estival/PBS needed a real `D3DX11CompileFromMemory` and
`D3DX11CreateTextureFromMemory`; their generated `game.c` sets the Steam app ID and
offline flags. The first present is black — capture a later present.

### 8.3 Shinovi Versus audio (COM-created XAudio2)

The game's CRIWARE layer creates XAudio2 with
`CoCreateInstance(CLSID_XAudio2 {5A508685-A254-4FBA-9B82-9A24B00306AF})`, not the
`XAudio2Create` export, so the 32-bit `ole32_CoCreateInstance` (which answered
`REGDB_E_CLASSNOTREG`) silenced it. Fixed:

- `win32/runtime/xaudio2_9.c`: added `xaudio2_cocreate()` (recognizes
  `CLSID_XAudio2` and the `DB05EA35` debug variant, accepts IID `IXAudio2`/`IUnknown`,
  hands out the existing engine object) — mirroring `runtime/xaudio2.c:852`.
- `win32/runtime/misc.c`: `ole32_CoCreateInstance` now calls `xaudio2_cocreate()`
  before the "not registered" fallback.
- **Bug found en route:** the 32-bit `IXAudio2` engine vtable was missing
  `GetDeviceCount`, `GetDeviceDetails` and `Initialize`, so every later slot was off
  by three. Added them (matching the 64-bit order).
- **Bug found en route:** `v_GetVoiceDetails` wrote 16 bytes into the 12-byte
  `XAUDIO2_VOICE_DETAILS`, smashing the caller's stack (a `__fastfail(STACK_COOKIE)`
  followed). Fixed.
- **Bug found en route:** the 32-bit audio callback used the Win64 convention
  (`this` as the first stack argument); Win32 interfaces are `__thiscall` (`this` in
  `ECX`). Fixed.
- `start_audio` now opens CoreAudio synchronously so the successful open is logged.

Verified log (`~/Library/Logs/SKShinoviVersus-recomp.log`):

```
[xaudio2] CoCreateInstance(CLSID_XAudio2) -> IXAudio2 0x1585ad0
[xaudio2] mastering voice: 2 ch 48000 Hz (CoreAudio)
[xaudio2] CoreAudio output opened: 48 kHz stereo (DefaultOutput)
[xaudio2] source voice: tag 0x3 6 ch 48000 Hz 32 bits (callback)
```

The old `[ole32] CoCreateInstance {5a508685-...} -> not registered` line is gone,
and engine + mastering voice + source voice + CoreAudio output are all confirmed
(also for Estival/PBS on the 64-bit path, whose logs already show
`[xaudio2] output: CoreAudio, 48 kHz stereo`). **Audible sound is not confirmed**:
right after the source voice is created, the game's HCA decoder thread crashes
(`[rt] signal 10 ... guest 0x30`, `F_60be3c`), which blocks playback. Disabling the
engine/voice callbacks (`RT_NO_ENGINE_CB=1`) does not change it, so it is not the
COM/XAudio2 path.

### 8.4 Scripted-input test harness (Part A)

The runtime now replays a timed input script into the *same* input state the shims serve, so an unattended run
can be driven from boot through the menus to gameplay with no macOS Accessibility or Screen-Recording grant.

- `win32/runtime/input_script.c` (new, in `W32_RT_C`): reads `RT_INPUT_SCRIPT` (a file, or the steps inline) and
  applies `key=`/`pad=`/`trigger=`/`axis=`/`stick=`/`shot=`/`log=` steps at their `t=` times. Keys go through
  `rt_input_key` (`cocoa32.m`: DirectInput state + `WM_KEY*` + `GetAsyncKeyState`); the controller becomes a
  virtual XInput pad in slot 0 (`misc.c`, merged with a real pad). `shot=` calls `rt_capture_request`
  (`d3d9_bridge.cpp`), which captures the next presented frame to an exact path; `$NAME`/`${NAME}` expand from
  the environment (so one script writes into a per-run `RT_CAPTURE_DIR`).
- `tools/test_harness.py` (new): builds a script, launches the app, classifies each captured BMP/PPM
  (black / blank / hud_only / flat / scene) from overall + centre + border statistics, and can stop as soon as a
  chosen label appears. `tests/test_harness.py` covers the builder and classifier.
- Per-game: `harness/run.py` + `harness/shinovi.script` in the project, and a `make harness` target. The wrapper
  runs the game from an `RT_GAME_DIR` *farm* (assets symlinked, a private `savedata/`) so scripted runs never
  write into the user's install folder (`game.c` honours `RT_GAME_DIR`; `docs/test-harness.md` has the format).
- Extra `RT_TRACE_SCENE` diagnostics in `d3d9_bridge.cpp`: per-frame draw/render-target/depth/viewport/shader
  summary, `SetRenderTarget`/`SetDepthStencilSurface` changes, RT resource creation, and the engine's render
  target globals (`[0x103a0f0]`, `[0x103a0c8]`).

### 8.5 Blank in-game 3D scene (Part B) — root cause and fix

Reproduction (harness, `--until hud_only`): with a save present, mashing START (pad Start + Return) skips the
intro, loads the save through the title menu, and enters a mission. From there the screen is black except a small
HUD — `s130.bmp`…`s190.bmp` classify as `hud_only`/`blank`.

Evidence (`RT_TRACE_SCENE=1`): the game's per-frame 3D pass (`F_41ceb0` → `BeginScene`, `GetRenderTarget`,
`SetRenderTarget(0, [0x103a0f0])`, `SetDepthStencilSurface([0x103a0c8])`) stopped drawing to its own target, and
where the engine's frame-begin bound `[0x103a0f0]` the bridge logged `SetRenderTarget(0) surface=0x0`. The engine
creates that render target in `F_41c8e0` with **`d3dx9_43.dll!D3DXCreateTexture(W=1920, H=1080, MipLevels=1,
Usage=D3DUSAGE_RENDERTARGET, Format=D3DFMT_R8G8B8(20), Pool=D3DPOOL_DEFAULT)`**, then `GetSurfaceLevel(0)`.

- **Root cause:** DXVK has **no `D3DFMT_R8G8B8` format at all** (`third_party/dxvk/src/d3d9/d3d9_format.cpp`:
  `case D3D9Format::R8G8B8: return {}; // Unsupported`). `D3D9CommonTexture::NormalizeTextureProperties` rejects
  it with `D3DERR_INVALIDCALL`, so the shim stored a NULL texture, `GetSurfaceLevel` was never reached,
  `[0x103a0f0]` was left 0, and every later `SetRenderTarget(0, NULL)` failed. Real Windows drivers accept
  R8G8B8 render targets (they promote them to a 32-bit format), so the game expects this to work.
- **Fix** (`win32/runtime/d3d9_bridge.cpp`, framework): `promote_unsupported()` rewrites
  `D3DFMT_R8G8B8 → D3DFMT_X8R8G8B8` for render-target/depth-stencil resources only (24-bit R8G8B8 has no
  CPU-visible layout to preserve; X8R8G8B8 is the same RGB with alpha forced to 1). Applied in
  `d3dx9_43_D3DXCreateTexture` (with an A8R8G8B8 fallback if a driver lacks X8R8G8B8 RTs) and in the generic
  `CreateTexture`/`CreateRenderTarget` forwarder, so any D3D9 game that sizes a target this way is covered.
  Lockable non-RT R8G8B8 textures are left alone (they would need 3-byte packing).

After the fix the same run shows `D3DXCreateTexture 1920x1080 ... fmt=20 (promoted) -> hr=0x00000000` with **0**
`SetRenderTarget` failures (was: every attempt failed), and the previously black frame renders a full 3D scene.
Remaining (not a regression): the harness reaches gameplay through menus non-deterministically; the blank
classification is the discriminator, and cutscene/menu timing shifts run to run.

