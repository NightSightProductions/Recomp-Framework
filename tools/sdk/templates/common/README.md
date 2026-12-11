# @NAME@ (@PROJECT@)

A static recompilation of @NAME@ to native arm64 macOS on
[Recomp-Framework](https://github.com/NightSightProductions/Recomp-Framework) (`framework/`, target `@TARGET@`).
Nothing from the game is stored here: the app is built from your own copy.

## Build

```
scripts/build.sh "/path/to/@STEAM_FOLDER@"
```

Without a path, the script looks in the Steam library (`steamapps/common/@STEAM_FOLDER@`). It checks the game,
translates its code to C, compiles it and packages the app in `build/`.

## Layout

| Path | |
|---|---|
| `Makefile` | The project's settings; the build rules come from `framework/@TARGET@/@TARGET@.mk` |
| `src/` | The game's settings for the runtime and any native code of the project's own |
@LAYOUT_ROWS@
| `recomp.json` | Describes the project to the framework's recomp check (`framework/tests/recomps/check.py`) |
