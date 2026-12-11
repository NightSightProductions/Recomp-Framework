# Porting a game by hand

[getting-started.md](getting-started.md) does all of this with the SDK's `recomp` command. This page is the same
setup without it, and the reference for a win64 game's settings (`RtGame`).

## Setting up the project

1. Copy `win64/template/` and point `FW` in its Makefile at this repository (or add the framework as a git submodule).
2. Fill in `game.c`. Every game-specific name the runtime needs is in the `RtGame` struct:

   | Field | Meaning |
   |---|---|
   | `name`, `exe` | Display name; the Windows executable's file name |
   | `win_dir` | Where the game believes it is installed (`C:\Games\MyGame`) |
   | `data_name`, `log_name` | `~/Library/Application Support/<data_name>` and `~/Library/Logs/<log_name>.log` |
   | `env_prefix` | Prefix of the runtime's environment settings (`<PREFIX>_GAME_DIR`, `<PREFIX>_DATA_DIR`, `<PREFIX>_STEAM_OFFLINE`, …) |
   | `steam_folder`, `steam_app_id` | Used to find the game in Steam libraries, and for the Steam bridge |
   | `relaunch_prefix` | Executables the game starts that should relaunch the app instead |
   | `extra_args` | Arguments always passed to the game |
   | `cloud_save_dir`, `cloud_prefix` | Optional Steam Cloud sync of a save folder |
   | `auto_cloud_folder`, `auto_cloud_create`, `auto_cloud_carry`, `auto_cloud_needs_nsr`, `auto_cloud_merge` | Optional: saves shared with the Windows version through Steam Auto-Cloud. The guest's `Saved Games\<auto_cloud_folder>` becomes a link into the compatibility tool's prefix, which Steam for Mac syncs (`runtime/autocloud.c`); `<PREFIX>_LOCAL_SAVES=1` keeps saves local |
   | `image` | Optional executable image in the app's `Resources`, loaded instead of the game folder's exe (e.g. a DRM-free copy made at build time; `make_app.py --resource`) |
   | `gl_extensions` | OpenGL games: extra names for `GL_EXTENSIONS` the engine checks for |
   | `steam_offline_logged_off`, `offline_no_http` | Opt-in, for when the Steam layer runs offline: `BLoggedOn` reports false (as Steam in offline mode does), and WinHTTP reports itself unavailable, so the game makes no web requests |
   | `check_game_files`, `exe_sha256`, `steam_require_ownership` | Optional: at startup, the game's executable and translated DLLs must match the SHA-256 the translator recorded, so a game update stops with a message instead of running mismatched code; or the loaded image must have the SHA-256 given; the game only starts for a Steam account that owns it |
   | `recomp_launcher` | Optional: started by [Recomp Launcher](recomp-launcher.md), the game uses the game and data folders the launcher gives |

   `win64/runtime/game.h` lists every field, each with what it does; the rest are opt-in fixes a particular engine
   needs.

3. Link the game's executable as `orig.exe`, then run `make kosmickrisp` (once), `make gen` and `make app`.
4. Run `make fuzz`. It checks the translator against the original instructions, run under Rosetta as the
   reference, for most instruction forms the executable uses. It skips `rep` string instructions, AVX and x87.
5. Add DLLs that contain code with `MODULE_RULES` (see `win64/win64.mk`).
6. Implement missing Windows functions as the game needs them. Calls to unimplemented imports are logged. For
   vendor libraries a Mac doesn't have, the framework has stand-ins a game turns on in its Makefile, e.g.
   `FW_OPTIONAL = amd_ags cuda`: `amd_ags` (AMD GPU Services), `cuda` (the CUDA 4.0 runtime with no device),
   `geforce_experience` (GfeSDK) and `msdmo` (`runtime/optional/`).
7. Optionally register the app with NSR, so it starts from the game's own Steam entry (see below).

Requirements:
- An Apple Silicon Mac with macOS 26 or newer.
- Xcode Command Line Tools.
- Python 3 with `capstone==5.0.6` and `lief==0.16.6`.
- To build the Vulkan driver: Homebrew `llvm`, `libclc` and `spirv-llvm-translator`, plus the Vulkan SDK.
