# How Recomp-Framework works

The translators, the runtimes and how the repository is laid out. For porting a game, start with
[getting-started.md](getting-started.md).

## Pipeline (Windows x86-64)

```
Game.exe ──recomp64.py──▶ gen/code_*.c ──clang──▶ libgame.a ─┐
                          gen/tables.c                        ├──▶ boot ──make_app.py──▶ Game.app
game.c + win64/runtime/ ────────────clang──▶ runtime objects ─┘
```

1. **Translate.** `win64/tools/recomp64.py` reads the PE and writes one C function per guest function, plus tables of
   functions, imports and modules.
2. **Compile and link.** The generated C, the runtime and the game's `game.c` are linked into one arm64 binary. The
   guest image's address range is reserved inside the binary itself.
3. **Package.** `tools/make_app.py` builds a signed app bundle with the game's own icon and the bundled Vulkan driver.
   At launch the app finds the user's game folder by itself.

## Repository layout

| Path | Contents |
|---|---|
| `win64/` | The Windows x86-64 target |
| `win64/tools/recomp64.py` | The translator's command line |
| `win64/tools/translator/` | The translator: one module per instruction family |
| `win64/tools/pe.py` | PE reader: sections, imports, relocations, exception directory (`.pdata`) |
| `win64/tools/gen_vk.py` | Generates the Vulkan entry points from the Vulkan headers |
| `win64/tools/gen_gl.py` | Generates the OpenGL entry points from the macOS SDK's `OpenGL/gl3.h` |
| `win64/tools/gen_steam_slots.py` | Generates the per-slot stubs of the Steam interfaces (`runtime/steam_slots.h`) |
| `win64/runtime/` | The native runtime: execution core and the Windows platform layer |
| `win64/runtime/game.h` | The per-game settings interface |
| `win64/tests/` | Differential instruction fuzzer (`insn_fuzz.py`, MMX: `mmx_fuzz.py`), offline Vulkan shader harness |
| `win64/template/` | Skeleton of a game project |
| `win64/win64.mk` | Build rules included by game projects (`recomp.mk` includes it, for projects that use the old path) |
| `host/` | The layer between the runtimes and the OS, one header per concern (time, timers, waiting, windows, displays, screens and window placement (macOS only so far), sound, mouse, clipboard, dialogs, TLS, processes, hashing): `host/macos` (what the games use), `host/sdl3` (the start of Windows and Linux) and `host/ios` (experimental); `tests/host` checks them |
| `tools/ir/` | The start of a shared IR: an instruction's semantics written once and emitted as C for each target, used by a game that sets `RECOMP_IR=1` |
| `tools/make_app.py`, `tools/app_icon.py` | App bundle packaging |
| `tools/studio/` | Recomp Studio, the SDK's window (Dear ImGui on SDL3): projects, builds, exports, iOS devices, debug switches, traces and the running game in its viewport; `recomp studio` builds and opens it. macOS; Windows and Linux builds are experimental |
| `tools/recomp.py`, `tools/sdk/` | The SDK's command line (see [The SDK and Recomp Studio](sdk.md)) |
| `docs/` | This page and the others the [README](../README.md) lists |
| `.github/workflows/studio.yml` | Builds Recomp Studio for macOS, Windows and Linux, and attaches the builds to a version's release (`v1.0.0`) |
| `tools/nsr.py` | **NightSight Recomp (NSR)**: one Steam Play compatibility tool for every recomp (needs [NotProton](https://github.com/NotProtonNot/NotProton)). Each game's own Steam entry starts its app, with the Steam overlay and NotProton plugins; see [Steam Play](steam-play.md) |
| `win32/` | The 32-bit Windows target: its translator, runtime, DXVK and FFmpeg builds, template and build rules |
| `kosmickrisp/` | Build rules and patches for the KosmicKrisp Vulkan driver, shared by `win64` and `win32` |
| `dxmt/` | Build rules and patches for DXMT (Direct3D 11 and 10 on Metal) as native libraries, which `win64` can send a game's Direct3D 11 calls to (`D3D11_BACKEND = dxmt`); `tests/dxmt` tests the libraries and the bridge |
| `tests/recomps/` | Checks every recomp built on the framework against a change (see below) |
| `mac32/` | The 32-bit Intel Mac target: its translator, runtime, template and build rules (see below) |

## Translator

**Input:** a Windows x86-64 executable or DLL.

**Output:** C, where each guest function becomes `void F_<address>(CPU *c)`.

- **Instructions.** Instructions are decoded with Capstone and translated individually into C operating on the
  guest CPU state. Within a function, guest registers are cached in C locals; flags are written per instruction and the
  compiler removes the ones nothing reads. Packed SSE operations map to clang vector extensions, which compile to
  NEON. Supported: the general-purpose ISA, MMX, SSE through SSE4.2 (with SSSE3, POPCNT, CRC32 and the string
  compares), and a subset of x87. Not supported: AVX. The runtime's CPUID reports what the translator supports, so
  games choose matching code paths.
- **Function discovery.** Function starts are collected from:
  - the exception directory (`.pdata`), the entry point and exports;
  - direct call and tail-jump targets;
  - `lea`-referenced code;
  - code pointers in the relocation table;
  - leaf functions, scanned iteratively until no new starts appear.
- **Control flow.** Branches within a function become labels and `goto`s. Jump tables are recovered from their
  bounds checks, including two-level tables. Calls map onto native C calls; the guest return address is still pushed
  on the guest stack.
- **Indirect branches.** These resolve at run time through a guest-address → function table: a direct-mapped fast
  path, then a sorted fallback. Unresolved targets are reported with a backtrace.

| Option | |
|---|---|
| `--native FILE` | Replace guest functions with native implementations (`address name` per line). The translation is kept, and `RT_NATIVE_OFF` switches back to it. |
| `--patches FILE` | Replace single guest instructions with C (`address code`, registers as `C.<reg>`) |
| `--probes FILE` | Insert C before guest instructions, for in-game diagnostics |
| `--module NAME` | Translate a DLL as a loadable module |
| `--rebase HEX` | Translate a DLL at another base address (for DLLs with colliding preferred bases) |
| `--no-abi-trim` | Reload all registers after calls (for hand-written assembly that doesn't follow the Win64 ABI) |
| `--v8-builtins FILE` | The image holds V8's builtins, at the ranges FILE lists (`tools/v8_builtins.py` writes it): each is one function, entered wherever a branch goes into it |
| `--ir` | Translate the instructions the shared IR covers through it (`RECOMP_IR=1` in the game's Makefile) |
| `--carry-flags` | A jump into a function that reads the flags before setting them carries them there, for MSVC's cold blocks (`RECOMP_CARRY_FLAGS=1`) |
| `--only ADDR,...` | Translate selected functions only |

## Runtime

**Execution core** (`cpu.h`, `rt.c`, `teb.c`, `fiber.c`):
- **Memory.** Guest memory is identity-mapped: the executable is loaded at its preferred base (`0x140000000`) and
  translated DLLs rebased into `0x160000000`–`0x164000000` (`--rebase`; their usual base, `0x180000000`, is where
  arm64 macOS maps its shared cache), so guest pointers are host pointers.
- **Threads.** Each guest thread runs on a host thread with its own CPU state. `lock`-prefixed operations map to
  atomic builtins, and fibers are supported.
- **Memory ordering.** x86's TSO ordering is preserved by emitting guest loads and stores as acquire/release
  (`LDAPR`/`STLR`); stack accesses are exempt. Modules that only synchronize through OS objects can be built with
  `-DRT_TSO=0`. `-DRT_RELAX_FP` also exempts float and vector (SSE) accesses, which is safe when the game
  synchronizes through integer flags and locks; their acquire/release still orders the data around them.
  `PLAIN_MEMORY = file` (win64.mk) exempts every ordinary access of the functions listed in the file, for code that
  works on memory no other thread touches meanwhile, such as a decompressor's inner loops.
  `-DRT_ORDER_RELAXED` drops all ordering. It's unsafe, and only there to measure what ordering costs.
- **Profile-guided optimization.** `make app PGO=gen` builds an instrumented app, `make pgo-merge` merges the
  profiles recorded while playing, and `make app PGO=use` builds with them.

**Windows platform layer.** About 1,400 functions:

| Area | Implemented on |
|---|---|
| Files, memory, heaps, threads, synchronization, time (kernel32) | POSIX and Darwin |
| Windows, messages, input, display modes (user32) | Cocoa |
| XInput | GameController, with rumble through CoreHaptics |
| DirectInput 8 (keyboard, mouse) | AppKit events |
| Sockets (Winsock) | BSD sockets |
| WinHTTP | NSURLSession |
| bcrypt | CommonCrypto |
| Audio (WASAPI, XAudio2) | CoreAudio |
| Direct3D 11, DXGI | Opt-in (`D3D11_BACKEND = dxmt`): DXMT, a Direct3D 11 implementation on Metal, built as native libraries. The game holds DXMT's own objects and calls their methods through shims generated from the Direct3D headers (`tools/gen_d3d11.py`, `runtime/optional/d3d11_dxmt.c`); `D3DReflect` reads compiled shaders' layouts. DOOM + DOOM II runs on it, fullscreen included. A swap chain's exclusive fullscreen keeps a full-screen window and the display's mode |
| Vulkan | KosmicKrisp, Mesa's Vulkan driver for Metal, with Windows-only extensions translated (`VK_KHR_win32_surface` → Metal surface) |
| OpenGL (WGL) | macOS's OpenGL 4.1 core profile (`opengl.m`); the window's framebuffer is emulated over IOSurfaces and presented through Metal, query names are shared across contexts, legacy texture formats become swizzled R/RG |
| Steam API | The real `libsteam_api.dylib` (callbacks, matchmaking, P2P, stats and achievements), plus save sync to Steam Cloud |

On the graphics side, `spvfix.c` rewrites SPIR-V patterns that desktop drivers tolerate but Metal does not. The
bundled driver has five patches (`kosmickrisp/patches`):
- **0001:** vertex shaders keep IEEE float semantics.
- **0002:** when Steam's overlay is loaded, frames are presented through a Metal 3 command buffer, which is where
  the overlay hooks in. KosmicKrisp otherwise presents the Metal 4 way, which the overlay never sees.
- **0003:** reports `fillModeNonSolid`, which DXVK needs to create a device. Line and point polygon modes still
  draw filled.
- **0004:** an on-disk shader cache, so shaders compiled in one run load in the next.
- **0005:** a device pipeline cache, used when the game passes no `VkPipelineCache` and backed by the on-disk cache.

Translated game DLLs (video codecs, scripting engines…) are registered as modules and loaded through `LoadLibrary`.

## 32-bit Intel Mac games (`mac32/`)

A separate translator and runtime for i386 Mach-O executables. Games link against the Mac frameworks of their era
(Carbon/Cocoa, CoreFoundation, OpenGL, FMOD…), so the runtime implements those instead of Windows.

| Path | Contents |
|---|---|
| `mac32/tools/recomp32.py` | The translator's command line: i386 Mach-O → C (`recomp32.py BINARY LO HI OUTDIR [--hle FILE]`) |
| `mac32/tools/translator/` | The translator: one module per instruction family |
| `mac32/tools/macho.py` | Mach-O reader: segments, sections, function symbols, import stubs and pointers |
| `mac32/tools/eh32.py` | Reads `__eh_frame` and `__gcc_except_tab`, so translated code can throw and catch C++ exceptions |
| `mac32/tools/glgen.py` | Generates the OpenGL entry points from a signature table |
| `mac32/runtime/` | The 32-bit runtime and the Cocoa/OpenGL host |
| `mac32/template/`, `mac32/mac32.mk` | Starting point and build rules for a game project |

- **Execution.** Guest memory is a 4 GiB reservation, with guest address `a` at `M + a`. Guest pointers are 32-bit
  and the original data layouts are kept. Each guest thread has its own CPU state; x87 and SSE are both translated.
- **Symbols.** Mach-O binaries of this era usually keep their symbol table, which gives exact function boundaries
  and names. Imports resolve to native shims by symbol name (`I_<symbol>`).
- **Runtime:**

  | Area | |
  |---|---|
  | C library, threads, and the C++ runtime of GCC 4.2's libstdc++ (RTTI and `dynamic_cast`, iostreams, copy-on-write strings, exceptions) | `libc2.c`, `shims.c`, `sys.c`, `cxx.c`, `cxxstr.c`, `eh.c` |
  | CoreFoundation, CoreGraphics display modes and preferences, Carbon events, IOKit queries | `cf.c` |
  | Objective-C 1.0 message dispatch for the little Cocoa a game's wrapper code uses | `objc.c` |
  | Bink movies, decoded by FFmpeg with `make FFMPEG=1` (black frames otherwise) | `bink.c` |
  | OpenGL (legacy profile on CGL) with the engine's viewport mapped onto Retina drawables | `gl.c` + generated entry points |
  | FMOD Ex on CoreAudio, Ogg Vorbis through stb_vorbis | `fmod.c`, `vorbis.c` |
  | Steamworks of the period, offline (stats and achievements stored locally) | `steam.c` |
  | Game controllers through the GameController framework, in XInput's layout | `pad.m` |
  | The app host: window, OpenGL view, input, fullscreen, screenshots, scripted input, MetalFX upscaling, a statistics overlay, frame pacing | `host.m` |

- **Porting.** The host drives the game through a few hooks the game project implements (`mac32/runtime/game32.h`):
  start, frame, window size, quit, and input. They usually call the engine's own C entry points: the ones the
  original app's Cocoa code called. Engine functions that talked to the old OS are replaced natively through
  `--hle` (`address name` per line, implemented as `H_<name>`). A project can name the one executable it was made
  for (`exe_sha256` in `rt32_game`); the host then refuses other builds with a clear message.
- **Opt-in behaviour.** Off by default, so existing ports keep working as they did: `-DRT_TSO=1` (x86 store ordering
  for lock-free guest code), and in `rt32_game` `.gl_fast_buffers` (mapped buffers alias the driver's memory, dirty-page
  uploads, orphaning), `.gl_invariant_position`, `.metalfx` and `.cf_release` (real `CFRelease`).
- **Diagnostics.**
  - `RT32_SHOT`, `RT32_EXIT_AFTER`, `RT32_INPUT`: screenshots, timed exits and scripted input for automated runs.
  - `RT32_STRICT`: abort on unimplemented imports.
  - `RT32_WATCH`, `RT32_MEMWATCH`, and `-DMEMCHECK` builds: watch guest functions and guest memory writes.
  - `RT32_TRACE_GL`, `RT32_TRACE_FMOD`, `RT32_TRACE_FILES`: subsystem traces.
  - `RT32_HUD=1`: overlay with frame rate, frame time, GPU time and memory (F12 toggles it while `RT32_HUD` is set).
    With `.metalfx = 1` in `rt32_game`, F9 switches MetalFX upscaling on and off (`RT32_NO_METALFX=1` disables it).
  - `[frame]`, `[hitch+]`, `[slowcall]`, `[shader]` log lines: where frame time goes, with GPU time from a timer
    query. `RT32_PACE=display` paces frames from the display (variable refresh), `RT32_WARM=1` draws once with
    each shader program when it is validated.

## Limitations

- Windows: no AVX.
- 32-bit Mac: i386 executables with OpenGL; Carbon-only games need more platform coverage.
- Code generated or modified at run time (JIT, packers, self-modifying code), DRM and kernel-level anti-cheat are out
  of scope for static recompilation.
- Windows API coverage reflects the games ported so far, and grows with each port.
