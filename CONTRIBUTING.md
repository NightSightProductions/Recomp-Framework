# Contributing to Recomp-Framework

Several games are built on this framework (DOOM, four Wolfenstein games, Resident Evil HD Remaster, Jurassic Park:
The Game), and each of their releases depends on it. These rules keep it working for all of them and keep the code
something a person can read and change.

## 1. Don't break the recomps built on it

- **New behaviour is opt-in.** A change that alters what an existing game sees (a different return value, a new
  default, a key the host now catches) goes behind a switch that defaults to off: a field in `RtGame` (`game.h`) or
  `Rt32Game` (`game32.h`), or a compile-time flag. Existing ports keep working without a change on their side.
  Examples: `windows_env`, `win32_cursors`, `steam_offline_logged_off`, `gl_fast_buffers`.
- **Translator changes keep the generated C.** A translator change that alters the C it writes for a game goes behind
  an option the game's Makefile turns on (`RECOMP_IR=1`, `RECOMP_CARRY_FLAGS=1`), unless it fixes a translation
  that was wrong. `check.py --translate` shows whether it does.
- **OS calls go through `host/`.** New runtime code that needs the OS (time, windows, sound, dialogs...) calls the
  `host/*.h` functions rather than macOS directly, so the runtimes can follow to other systems.
- **Add to structs at the end.** Ports fill `RtGame` with designated initializers; new fields go last and 0 means
  "as before".
- **Old translated code must still link.** When the translator starts writing a new table, the runtime provides a
  weak, empty default for it (see the end of `mac32/runtime/rt.c`).
- **Run the recomp check** before opening a pull request, and say in the pull request what it printed:

  ```
  tests/recomps/check.py            # compile check of every recomp, no game files needed
  tests/recomps/check.py --launch   # also builds and starts each game you have installed
  tests/recomps/check.py --translate  # a translator change: compares each installed game's C with main's
  tests/recomps/check.py --frames     # a renderer change: compares the frames each installed game renders
  ```

  A failure marked "also on main" was there before your change. A "NEW FAILURE" has to be fixed first.
- **No game-specific code in the framework.** Code that only one game needs lives in that game's repository (its
  `src/`, `--hle` entries, `native.txt`). Debugging aids written while chasing one game's bug are removed before the
  pull request, or kept in the game's repository.
- **New link dependencies are opt-in.** A library found on the build machine (Homebrew's FFmpeg, for example) is
  only used when asked for (`make FFMPEG=1`), because `make app` would otherwise ship a binary that needs it.

## 2. Write code a person can read

The framework has to stay workable without an AI assistant. Code that was generated has to read as if a careful
person wrote it.

- **One thing per line.** No chains of statements packed onto one line, no `if (...) { ...; ...; return; }` on a
  single line, no clever operator tricks where a plain `if` says the same thing.
- **Names that say what they are.** `bytes_left`, not `bl`; `steam_client_running`, not `S.o`. Short names are
  fine for loop counters and for the guest-register macros the translator uses everywhere (`A0`, `RET`).
- **Short functions.** A function does one job; when it needs a comment in the middle saying "now do the next
  thing", that part is its own function.
- **Comments say why.** What the code does should be readable from the code. A comment explains why it is done this
  way: the Windows behaviour it copies, the game that needs it, the bug it avoids.
- **No unverified code.** Don't submit code written from documentation that hasn't run. If a part can't be tested
  (no hardware, no game that uses it), say so in the pull request, not in a warning comment left in the code.
- **Follow the file's style.** Match the indentation and naming of the file you are editing. Don't reformat lines
  your change doesn't touch: the diff should only show the real change.

For example, instead of:

```c
int rt_steam_offline(void) { return app_id && (rt_game_env("STEAM_OFFLINE") || (steam_init_done && !S.online)); }
```

write:

```c
// The Steam layer runs offline: forced by <PREFIX>_STEAM_OFFLINE, or SteamAPI_Init found no Steam client.
int rt_steam_offline(void) {
    if (!app_id)
        return 0;   // no Steam app ID: the game runs as if Steam weren't installed, not "offline"
    if (rt_game_env("STEAM_OFFLINE"))
        return 1;
    return steam_init_done && !S.online;
}
```

The framework's code was rewritten to these rules, leaving the machine code of every file the same. A few places
keep short names or dense expressions on purpose: the memory accessors every translated instruction calls (`cpu.h`,
`rt.h`), the C the translators emit, and the few expressions whose readable form compiled differently. For a
rewrite of a file, `.clang-format` has the layout above (`clang-format -i file.c`, then fix by
hand what it can't judge, such as a comment left after a `}`), and `tests/same_code.py` shows that the rewrite left
the machine code unchanged: compile the file before and after with `-g0` and compare the two objects.

## 3. Pull requests

- **Small and focused.** One subject per pull request. A port's worth of framework changes is split into pull
  requests that can be reviewed one at a time.
- **Commit messages** follow the repository's style: `Area: what changed` (`Translator:`, `Runtime:`, `Steam:`,
  `win32:`, `mac32:`, `Vulkan:`), then a body that says why.
- **Say how it was tested:** which games, which macOS and Mac, what you checked, and what you couldn't test.
- **AI-assisted pull requests are welcome** under the same rules. Read `AGENTS.md` and point your assistant at it.
