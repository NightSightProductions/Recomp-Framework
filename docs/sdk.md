# The SDK and Recomp Studio

The command line and the window for working on game projects.

`tools/recomp.py` (or `recomp`, after `tools/recomp.py install`) works on the game project around the current folder.
Run without a command, it opens a menu over the same tools. The main commands:

| Command | |
|---|---|
| `new`, `build`, `run`, `check` | Create a project from a game's executable, build its app, start it, run the recomp check on it |
| `graphics`, `modules`, `switches` | The renderers a project can be built with (`--graphics NAME`), the game's DLLs translated with it, the runtimes' `RT_*` debug switches explained |
| `log`, `where`, `crash`, `trace` | The game's log; a guest address's C and back; a fault's backtrace in guest terms; an Instruments trace |
| `ide` | `compile_commands.json`, VS Code tasks or an Xcode project, for the developer's own editor |
| `export`, `platforms` | The app packaged for players (a zip for the Mac, an .ipa for iOS; with a `recomplauncher.json`, the zip [Recomp Launcher](recomp-launcher.md) takes) |
| `devices` | iPhones, iPads and simulators to run an iOS build on (`run --device ID`) |
| `update` | Whether the framework's checkout is behind its upstream and a newer studio is released; `update framework` and `update studio` install them |
| `doctor`, `sdk`, `settings`, `projects` | The build tools, this checkout and the framework each project uses, the SDK's settings, the studio's project list |

**Recomp Studio** (`tools/studio/`, `recomp studio`) is one window, Dear ImGui on SDL3, over the same commands: the
projects, build and run, graphics choices, debug switches, logs, traces and iOS devices, with a win64 or win32 game
playing inside its viewport. A downloaded studio asks for a framework checkout when it first starts, or downloads one.
It checks for updates at start (Tools > *Check for Updates at Start*) and installs them with a button.

A win64 game can also be built as an **iOS** app (`recomp build --platform ios`), with optional on-screen touch
controls; it is experimental, see [docs/ios.md](ios.md).
