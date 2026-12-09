# Recomp Launcher

[Recomp Launcher](https://recomplauncher.com) installs, updates and starts recompiled games for players. A game
supports it with one file in its release, `recomplauncher.json`, described in the launcher's
[SDK guide](https://recomplauncher.com/sdk). The framework does two things for a win64 game that opts in. Both are
experimental: no game has been through the launcher yet.

## In the game

Set `.recomp_launcher = 1` in the game's `src/game.c`. When the launcher starts the game (it sets
`RECOMPLAUNCHER=1`):

- the game folder the player chose in the launcher comes first. The manifest passes it as `<env_prefix>_GAME_DIR`.
  A folder the game remembered from an earlier run comes after it, and the launcher's choice isn't remembered;
- the game's data (saves, settings, the other drives) goes in the launcher's folder for the game,
  `RECOMPLAUNCHER_DATA`, unless `<env_prefix>_DATA_DIR` is set.

Started any other way, the game behaves as before.

## In the release

Put `recomplauncher.json` at the top of the project. `recomp export` (for the Mac) then also makes
`export/<App>-<version>-macos-arm64.zip`, with the app and the manifest at its top: the form the launcher reads from
a GitHub release. The version is the app's `CFBundleShortVersionString`.

A manifest for a game whose `env_prefix` is `MYGAME`, whose app is `MyGame.app` and whose Windows executable is
`MyGame.exe`:

```json
{
  "$schema": "https://recomplauncher.com/schema/recomplauncher.json",
  "format": 1,
  "repo": "you/mygame-recomp",
  "inputs": [
    {
      "id": "game",
      "label": "Your MyGame folder from Steam: the one that contains MyGame.exe.",
      "formats": [{ "type": "folder", "requires": ["MyGame.exe"] }]
    }
  ],
  "start": {
    "program": ["MyGame.app"],
    "env": { "MYGAME_GAME_DIR": "{input:game}" }
  },
  "saves": ["{data}/c/users/Player/Saved Games"],
  "system": { "macos": { "version": "13", "graphics": { "metal": "3" } } }
}
```

Check the field names against the launcher's schema before a release: the launcher is young and its format may
change. Where a game keeps its saves depends on the game; `saves` lists them under `{data}`.
