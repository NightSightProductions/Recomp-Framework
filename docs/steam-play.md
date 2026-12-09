# Steam Play: NightSight Recomp (NSR)

Starting a recomp from the game's own Steam entry.

Steam for Mac has Steam Play compatibility tools switched off; [NotProton](https://github.com/NotProtonNot/NotProton)
switches them on. `tools/nsr.py` registers one tool, **NightSight Recomp (NSR)**, for any number of recomps. Choose it
for a game (Properties > Compatibility > Force the use of a specific Steam Play compatibility tool) and Play on the
game's own library entry starts the native app on the Windows release Steam installed, with playtime, presence and
the Steam overlay.

```
python3 tools/nsr.py install
python3 tools/nsr.py add --appid 379720 --app /Applications/DOOM.app --pass-paths --exe 'doomx64*.exe' --force-exe DOOMx64vk.exe
python3 tools/nsr.py list
```

- `--pass-paths` starts the app as `app <exe> <game folder>`, which Recomp-Framework apps take (with `rt_game.image`,
  the bundled image replaces the exe Steam passes); without it the app only gets the game's own arguments.
- `--exe` is the exe Steam starts as the game (anything else it runs first, such as redistributable installers,
  finishes at once); `--force-exe` always passes one exe from the game folder.
- NotProton plugins in `~/Library/Application Support/notproton/plugins/*.conf` that are switched on for the game are
  applied as NotProton's own launcher does: `inject` loads the plugin's dylib after Steam's overlay, `env` lines and
  `NOTPROTON_ENV_<NAME>` options set variables, and `depends`, `requires` and `tools` (the tool's name is `nsr_proton`;
  `nsr`, its earlier name, matches too) are honoured.
- A game's environment (plugin switches such as `NOTPROTON_<ID>=1`, runtime settings) is set with
  `nsr.py set-env --appid <id> NAME=value ...` and kept in games.conf. Leave the game's Steam launch options empty:
  Steam for Mac starts a launch with options as `env VAR=value <tool>`, which fails ("OS Error 260") for any
  compatibility tool other than NotProton's own.
- The tool's ID is `nsr_proton`. Steam for Mac maps a game's Steam Auto-Cloud rules for Windows paths (Saved Games,
  Documents, AppData) into the tool's prefix, `steamapps/compatdata/<appid>/pfx/drive_c/users/steamuser`, only for a
  tool whose name contains "proton", and skips every rule otherwise. A port whose Windows release syncs saves with
  Auto-Cloud saves into that prefix to share them with Windows. `nsr.py install` moves an install from before this
  (ID `nsr`) over: its games, and Steam's per-game tool choices when Steam is closed.
- Each launch is logged to `~/Library/Logs/nsr_proton.log`. Games live in `compatibilitytools.d/nsr_proton/games.conf`,
  one line each.
