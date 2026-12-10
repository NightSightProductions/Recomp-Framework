# One-command game builds

On this Apple Silicon Mac:

```sh
/Users/chris/Projects/Recomp-Framework/port-game "/Users/chris/games/My Game"
```

The command detects the Windows executable and x86/x64 architecture, creates a
project under `../GamePorts`, installs pinned Python dependencies into a local
venv, translates, builds graphics dependencies, packages, and prints a `file://`
app link. Original game data stays in place; the generated app points there.

Options:

- `--open`: open the finished app.
- `--exe "bin/Game.exe"`: select an executable when there are several.
- `--output /path/to/project`: choose the project directory (spaces are allowed).
- `--jobs 8`: limit parallel compiler jobs.
- `--steam-app-id 12345`: set the app ID when creating the project.
- `--inspect`: identify the executable without creating or building anything.
- `--strict-imports`: stop before packaging if the runtime is missing game imports.
- `--allow-imports FILE`: list imports that are safe to leave unimplemented.

## Missing-function precheck

Every port prints an import report before packaging and before launch:

```
SKBurstReNewal.exe: 382/385 imports implemented
Unimplemented imports (would call unimpl_import):
  kernel32.dll (1): WritePrivateProfileSectionA
  ...
Define these shims (or mark them optional with --allow):
  I_kernel32_dll_WritePrivateProfileSectionA
```

The translator emits a **weak** `I_<dll>_<name>` stub for every import; a shim the
runtime (or the game's own `game.c`, or a translated module) defines with the same
name is strong and overrides it. The precheck compares the executable's imports
against those real definitions, so "missing" means the call would hit
`unimpl_import` — returning 0, or aborting under `RT_STRICT=1`.

Run it directly or through make, after `make gen` (and any `gen-<module>`):

```sh
make -C /path/to/project precheck
tools/precheck.py GAME.exe --project /path/to/project [--json] [--strict]
```

`make precheck PRECHECK_FLAGS=--strict` fails the build on any missing import.
The report groups by DLL and names the exact symbol to implement; `RT_STRICT=1`
is the launch-time backstop if something slips through.

Rerunning rebuilds the managed project and preserves its Makefile, game.c,
native.txt and patches.txt. Configuration options such as Steam app ID apply
when game.c is first created; edit that file for subsequent changes.
Existing unmanaged output directories are rejected. Build failures stop the
command and show the last log lines; the complete log is `build.log`.

## Current coverage

- x86: framework Win32 runtime with native DXVK D3D9, FFmpeg, KosmicKrisp.
- x64: framework runtime; D3D11 imports add translated DXVK modules (DXVK 2.7.1
  Windows x64 `d3d11.dll`/`dxgi.dll`, fetched once into the shared cache), plus the
  translated VC++ 2012 CRT modules.
- Reuses the KosmicKrisp driver from a shared cache, building it once with
  `make kosmickrisp` when it is not there yet; its Homebrew/Vulkan SDK prerequisites
  must already be installed. A cache override is `$RECOMP_CACHE` (default
  `~/Library/Caches/recomp-framework`). Build folders may contain spaces.
- Other guest DLLs, custom image bases, unimplemented APIs/instructions and
  game-specific compatibility fixes still require porting work. Successful
  packaging is reported as a build, not a verified playable port.
- The Win32 and x64 runtimes share GameController polling but have separate
  COM/DirectInput layers; the x64 WMI fixes do not automatically cover Win32.

Validated: `Senran Kagura Shinovi Versus/SKShinoviVersus.exe` is PE32 x86 and
completed translation, dependency builds, compilation and app packaging.
Gameplay has not been verified.
