# Getting started: recompiling a game with the SDK

This guide takes a game from its original executable to a native Apple Silicon app, using the SDK's `recomp`
command. It assumes you can read C and are comfortable in a terminal; it doesn't assume you know the framework.

What you get: the game's machine code translated to C ahead of time, compiled for arm64 and linked against a
runtime that stands in for the operating system the game was written for (Windows, or the Mac OS of 2010). Nothing
from the game goes into your project or your app's repository: every build is made from the player's own copy.

## 1. Install

You need an Apple Silicon Mac, Apple's Command Line Tools (`xcode-select --install`) and git.

```
git clone https://github.com/NightSightProductions/Recomp-Framework.git   # third-party code is fetched when a build needs it
cd Recomp-Framework
tools/recomp.py install     # adds a `recomp` command (a link in ~/.local/bin)
recomp doctor               # checks the tools a build needs
```

`recomp` with no command opens a menu with everything below (↑/↓ and Enter); every menu item is also a command.
`recomp studio` opens Recomp Studio, the SDK's window: the first time, it builds the app into
`~/Applications/Recomp Studio.app`, where Launchpad and Spotlight find it from then on. macOS asks once whether it may
open files in the folder that holds the framework (Documents, say); allow it. The studio runs the same `recomp`
commands as the command line and shows their output in its Output Log. `recomp sdk` shows which framework commit
each project builds with, and `recomp settings` sets your editor and where new projects go (the studio's Tools menu
has *SDK Status*). On Windows and Linux the studio builds as an experimental program (`tools/studio/Makefile` says
what it needs there).

## 2. Pick your target

| Target | Games | Executable |
|---|---|---|
| `win64` | 64-bit Windows games | PE32+ x86-64 `.exe` (and its DLLs) |
| `win32` | 32-bit Windows games | PE32 i386 `.exe` |
| `mac32` | 32-bit Intel Mac games (macOS stopped running them in 10.15) | i386 Mach-O inside a `.app` |

You don't have to choose: `recomp new` reads it from the executable.

## 3. Create the project

```
recomp new ~/MyGame-Recomp --game "~/Library/Application Support/Steam/steamapps/common/My Game/MyGame.exe"
```

From the executable it reads the target, the Steam folder and app ID (from the library's `appmanifest` files),
the executable's SHA-256 (the build script then refuses other releases) and, for mac32, the code section's range.
The project it writes:

| File | What you do with it |
|---|---|
| `src/game.c` (`src/game32.c` for mac32) | The game's settings for the runtime: its name, where it thinks it's installed, its Steam app ID, the save and log folders. win32 projects also have `main()` here; mac32 projects implement the hooks the host calls each frame |
| `native.txt` | Guest functions you replace with your own C (`address N_name`) |
| `patches.txt` | Single guest instructions you replace (`address C code`, or win32's `address @call N_name`) |
| `hle.txt` (mac32) | Engine functions replaced natively (`address name`, implemented as `H_<name>` in `src/game32.c`) |
| `Makefile` | The project's settings; the rules come from `framework/<target>/<target>.mk` |
| `scripts/build.sh` | The player's build: checks the game, installs the translator's Python packages in `.venv`, translates, compiles, packages |
| `recomp.json` | Describes the project to the framework's recomp check |

`framework/` is a git submodule. While you work on the framework and a game together, `--framework link` makes it
a link to your checkout instead.

`recomp new` also writes `compile_commands.json` and `.vscode/` (step 7). Try the build without the game first:

```
cd ~/MyGame-Recomp
make runtime     # compiles the runtime and src/
```

## 4. First build

```
recomp build                 # or: recomp build "/path/to/the game folder"
```

This translates the game (one `F_<address>` C function per guest function, in `gen/code_*.c`), compiles it and
packages `build/<Name>.app`. A big game takes some minutes; later builds only recompile what changed. The translator lists the
instructions it doesn't support yet (`UNSUPPORTED: {...}`): those code paths stop the game if they run. win64 games
often list AVX instructions, which is expected; the runtime reports no AVX, so a game's AVX paths don't run.

## 5. The porting loop

```
recomp run          # in this terminal, with the log as it runs
recomp run --open   # as from Finder; the log goes to ~/Library/Logs/<log name>.log
recomp log -f       # that log, as the game writes it (--previous 1-4: the sessions before)
```

In the studio, *Play* starts the game in its viewport, and the **Game Log** panel follows the log as it grows.

### The game's own DLLs

A Windows game often keeps part of its code in DLLs next to the executable (SDL2.dll, a video codec, a script VM).
The runtime stands in for Windows' DLLs, not for those: a call into one that isn't translated does nothing, and the
game usually stops soon after (the log says `unimplemented import sdl2.dll!...`). A build ends with a note when the
game imports such DLLs. For a win64 project:

```
recomp modules                          # the DLLs the game imports from its own folder, and their state
recomp modules add sdl2                 # translate SDL2.dll with the game, from the next build on
recomp modules remove sdl2
```

The list is kept in `recomp.json` and written to `modules.mk`, which the project's Makefile includes. A DLL you'd
sooner replace than translate (an online service, say) is answered from the project's `src/` instead.

The same list is in the menu (`recomp`, *Game DLLs*: Enter on a DLL adds or removes it) and in the studio, where a
win64 project's Details panel has a **Game DLLs** section with each DLL's state and an Add or Remove button.

### Switching the renderer

A project can be built and run with more than one renderer, to compare them or to bring up your own next to one
that already works:

```
recomp graphics                         # the choices this project has
recomp build --graphics dxvk            # build it with one of them
recomp run --graphics dxvk              # and start that build
recomp run --graphics custom-d3d9=/path/to/libd3d9.dylib   # a choice that needs a file of yours
```

`default` is the project as its Makefile builds it, which is what a player gets. A choice that changes the build
(win32's `dxvk` and `own`, win64's `dxmt`) is built into a folder of its own, `build-<name>/`, so switching back and
forth doesn't rebuild; a choice that only changes how the game starts (a driver or library of yours) reuses a build. The
studio has the same list in its toolbar, next to *Build* and *Play*. A project adds its own choices in
`recomp.json`:

`recomp run --hud` starts the game with macOS's Metal performance HUD over it, and `--full-hud` with every element
the HUD has (frame graphs, memory, shaders, the time of each render pass). They go with any graphics choice that
draws with Metal, and the studio has them as *Metal HUD* in the Details panel's *Run* section.

```json
"graphics": { "choices": {
  "shadow": { "label": "Metal renderer checked against DXVK",
              "make": { "D3D9_BACKEND": "dxvk" }, "env": { "RT_METAL_SHADOW": "1" } } } }
```

Every choice but `default` also starts the game with `RT_GRAPHICS=<name>`. A project that has two renderers in one
build reads it to pick between them: a win64 game with its own Metal renderer uses that for `own`, and lets the
game's Vulkan calls through for `kosmickrisp`:

```c
const char *graphics = getenv("RT_GRAPHICS");
int use_my_renderer = !graphics || !strcmp(graphics, "own");   // the default: what the project ships with
```

`make` holds variables for the build, `env` environment variables for the game (`{path}` stands for the file named
with the choice), and `build` names another choice whose build folder to share.

A first run rarely gets far. The log says why, and each kind of message has its own fix:

| In the log | Means | Fix |
|---|---|---|
| `[rt] unimplemented import NAME` | The game called an OS function the runtime doesn't have yet | Implement it in the framework's runtime (`win64/runtime/`, `win32/runtime/`, `mac32/runtime/`) as a pull request, so every game gets it |
| `[com] unimplemented Class::Method` (win32) | A COM method the runtime stubs | The same, in `win32/runtime/com32.c` |
| A crash | Usually the game reached code that depends on something the runtime does differently | `recomp crash` (step 6) |
| The game runs but something is wrong | Engine behaviour that needs the platform it was made for | Replace the function: `native.txt`/`hle.txt` and a C function in `src/` |

Set `RT_STRICT=1` (win32, win64) or `RT32_STRICT=1` (mac32) to stop at the first unimplemented import instead of
continuing. A replacement from `native.txt` can be switched back off at run time with `RT_NATIVE_OFF=all` or a list
of addresses, to tell whether it's the cause of a problem.

What goes where: code any game would need belongs in the framework; code only this game needs stays in its project
(`CONTRIBUTING.md` has the rules for framework changes: existing games keep working, new behaviour is opt-in).

## 6. Debugging

```
recomp crash                     # run under lldb until it faults; the backtrace as guest functions
recomp where 0x140102744         # a guest address: its function, its line of C, whether you replaced it
recomp where code_0053.c:32871   # a line of generated C: its guest function and address
recomp switches [TEXT]           # the runtime's RT_* debug switches for your target, each explained
```

Guest addresses are what a disassembler (Ghidra, IDA, Binary Ninja) shows for the original executable, so you can
read a function there and its translation side by side. Each target also has diagnostic settings (watchpoints,
traces, screenshots, GPU captures), set as environment variables: `recomp switches` lists them from the runtime's
source, with the comment that explains each.

## 7. Your editor

```
recomp ide             # again after translating, so the generated code is included
recomp ide --xcode     # also an Xcode project: Build runs recomp build, Run starts the app
recomp ide --open Zed  # open the project in an editor (default: the first one installed)
```

`compile_commands.json` gives clangd (VS Code, Zed, Vim, Emacs), CLion and the VS Code C/C++ extension each file's
exact flags, so completion and go-to-definition work across the runtime, your code and the translated game.
`.vscode/tasks.json` has build (⇧⌘B), run and check tasks. In the studio, the toolbar's editor button opens the project
in the editor you pick (VS Code, Cursor, Windsurf, VSCodium, Zed, CLion or Sublime Text, whichever are installed).

## 8. Keeping it working

The framework changes under your game. Before you update your project's `framework/` submodule:

```
recomp check            # does the project still compile with this framework?
recomp check --launch   # also build it and start it (a scratch home folder, Steam offline)
```

`check` compares against the framework commit your project uses, and reports a `NEW FAILURE` when the newer one
breaks your game. Framework developers run the same check over every known game before each change
(`tests/recomps/`); add your project's repository to it with `--recomp`.

When the game itself is updated, its executable's SHA-256 changes and `scripts/build.sh` stops with a message
instead of building from code your native replacements and patches weren't written for.

## 9. Shipping

Publish the project (your `src/`, lists, Makefile and scripts), never the game's files or the generated code.
Players run `scripts/build.sh` on their own copy. The framework's `tools/nsr.py` registers the app with Steam as a
Steam Play tool, so the game's own Steam entry starts it (see the README's *Steam Play* section).

`recomp export` builds the app and packages it for players into the project's `export/` folder: for the Mac, the
app in a zip (not notarized: `xcrun notarytool` with your Apple ID does that). `recomp platforms` lists every
platform an export has and whether the project can be exported for it; in the studio they are under the toolbar's
*Platforms* button and *Build > Package Project*. Windows and Linux are listed but can't be exported yet: the
runtimes don't run there.

A win64 project can also be built as an iOS app (`recomp build --platform ios`, or `recomp export --platform ios`
for an .ipa). That is experimental: [ios.md](ios.md) says what is there and what isn't.

## Examples

Real projects on the framework, each showing a different approach:

| Project | Target | What to look at |
|---|---|---|
| [DOOM-Recomp](https://github.com/NightSightProductions/DOOM-Recomp) | win64 | Native replacements for an engine's hot paths, two editions of one game (Steam and GOG) told apart by hash, translated DLLs, Steam Cloud saves |
| [Wolfenstein-TNO-Recomp](https://github.com/NightSightProductions/Wolfenstein-TNO-Recomp) and its sequels | win64 | One engine, several games |
| [RE1-Remake-Recomp](https://github.com/NightSightProductions/RE1-Remake-Recomp) | win32 | Replacing the game's Direct3D 9 renderer with a native Metal one, removing DRM at build time, patches that call native code |
| [JPTG-Recomp](https://github.com/NightSightProductions/JPTG-Recomp) | mac32 | Driving an engine through the host's hooks, HLE replacements of the engine's OS code |
