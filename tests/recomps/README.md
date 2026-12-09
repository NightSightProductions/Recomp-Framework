# Checking recomps against a framework change

`check.py` builds recomp projects against this checkout of the framework, and optionally builds and starts the
games, so a framework change can't silently break a game built on it.

```
tests/recomps/check.py                          # NightSightProductions' games (nightsight.json)
tests/recomps/check.py --recomp ~/MyGame-Recomp # your own project (a local checkout or a git URL; repeatable)
tests/recomps/check.py --full                   # also translate, build and package each installed game
tests/recomps/check.py --launch                 # also start each built game for 45 s
tests/recomps/check.py --translate              # also check that each game translates to the same C as on main
tests/recomps/check.py --frames                 # also check that each game renders the same frames as on main
tests/recomps/check.py --baseline pinned        # compare with the framework commit your project uses
```

Run with no options before every pull request to the framework, and with `--translate` when you change a
translator: a change that isn't meant to change the generated code (a refactor) must report the same C
for every game ("DIFFERS" means it changed). As a project owner, run
`--recomp <your project> --launch --baseline pinned` to see whether updating your project's framework submodule to
this version would break your game: "NEW FAILURE" means it would.

Your project's committed main branch is used (cloned into `.recomp-check/work/`); your own checkout is never changed.
The games run with a scratch home folder and Steam offline, so your saves, settings and Steam Cloud aren't touched.

## What a project needs

- the framework as a `framework/` submodule, and a Makefile that includes the framework's build rules
  (`framework/win64/win64.mk`, `framework/win32/win32.mk` or `framework/mac32/mac32.mk`; `framework/recomp.mk`
  still works for win64), so `make runtime` works;
- `scripts/build.sh <game folder>`, which translates the game, compiles it and packages `build/<Name>.app`
  (`--full`);
- a `recomp.json` at its root.

## recomp.json

```json
{
  "name": "MyGame-Recomp",
  "target": "win64",
  "game_folder": "My Game",
  "game_file": "MyGame.exe",
  "env_prefix": "MYGAME"
}
```

| Field | |
|---|---|
| `name` | The project's name, used in the report and log names |
| `target` | The framework target it uses: `win64` (64-bit Windows games), `win32` or `mac32` |
| `game_folder` | The game's folder in a Steam library's `steamapps/common` (or a path below it, such as an `.app`) |
| `game_file` | A file in that folder that shows the game is installed: usually the executable |
| `env_prefix` | Optional: `rt_game.env_prefix`, so the launch can set `<PREFIX>_GAME_DIR`, `<PREFIX>_STEAM_OFFLINE`, `<PREFIX>_LOCAL_SAVES` and `<PREFIX>_CLOUD` |
| `compile_targets` | Optional: what `make` builds for the compile check (default `["runtime"]`). A `"$(VARIABLE)"` entry is expanded through your Makefile |
| `translate_targets` | Optional: the `make` targets that translate the game, for `--translate` (default `["gen"]`). Their output must be in folders named `gen*` |
| `launch` | Optional: `false` when the game can't be started unattended yet |
| `frames` | Optional, for `--frames`: how the game captures frames. `env`: the environment variables that make it write them; `files`: where they land, as a pattern below the home folder |

## Comparing frames

`--frames` is for changes that keep a game's behaviour but can't be shown to keep its machine code (splitting a long
function in a renderer, for one). The game is started with your project's capture settings, twice built on this
checkout and twice built on the baseline, and the captured files are compared by name:

```json
"frames": { "env": { "MYGAME_DUMP_FRAMES": "300,600,900" }, "files": "Library/Application Support/MyGame/dump/*.ppm" }
```

Binary PPM images (`P6`) and PNG images (8 bits per colour value, with or without alpha) are compared pixel by
pixel. Two runs of a game are rarely identical (timing, animations),
so a frame may differ from the baseline's by one and a half times what two runs of the same build differ from
each other; the log lists each frame's numbers. Any other kind of file has to be byte for byte the same. Pick frames
that show the same thing in every run (a title screen, a fixed menu): the steadier they are, the smaller the change
the check can see.

Games found in other places than a Steam library (GOG, CrossOver bottles) are not checked with `--full` yet.
