# Instructions for AI coding agents

You are changing Recomp-Framework, a static recompiler and runtime that several shipped games depend on. Read
`CONTRIBUTING.md` first: its rules apply to you in full. This file adds what an agent tends to get wrong.

## Before you change anything

- Find out which target your change touches: `win64/` (64-bit Windows games:
  DOOM, the Wolfenstein games), `win32/` (32-bit Windows games: Resident Evil HD Remaster), or `mac32/` (32-bit Intel
  Mac games: Jurassic Park). `win64/runtime/gamepad.m` and `host/` (the OS layer: `host/macos` is what the games
  run on) are shared by all of them; `tools/` holds the SDK (`recomp.py`, `sdk/`) and Recomp Studio (`studio/`).
- Read the code around your change and the comments that explain it. Many odd-looking lines copy a specific Windows
  behaviour a game relies on. Don't "simplify" them away.

## While you change it

- **Keep every existing game's behaviour.** Anything a running game would notice goes behind a switch that defaults
  to off (an `RtGame`/`Rt32Game` field or a compile-time flag). That includes performance features, new defaults,
  shader rewrites, new keyboard shortcuts and memory-ordering changes, however safe they look to you.
- **Write for a human reader.** One statement per line, descriptive names, short functions, comments that say why.
  Don't compress code to save lines.
- **Only what was asked.** No drive-by reformatting, no renaming outside your change, no leftover debugging switches,
  experiment flags or verbose logging from your investigation.
- **No game-specific code.** If only one game needs it, it belongs in that game's repository.
- **No unverified claims.** Don't write code from documentation and leave it untested; don't mark code as "tested"
  unless you ran it. Say plainly what you couldn't run.

## Before you finish

1. Build what you changed, and run the recomp check:
   ```
   tests/recomps/check.py             # every recomp must still compile; needs no game files
   ```
   The other modes go further with the games installed on the machine, and skip the ones that aren't ("no game"):
   ```
   tests/recomps/check.py --launch    # build and start each installed game
   tests/recomps/check.py --translate # a translator change: each installed game's generated C must stay the same
                                      # unless the change is meant to change it
   tests/recomps/check.py --frames    # a renderer change that can't keep the machine code: the frames must stay
                                      # the same
   ```
   Nobody is expected to own every game: run what the machine has, and say in the pull request which games the
   check could only compile. A "NEW FAILURE" means your change broke a game. Fix it; don't work around the check.
2. Re-read your diff as a reviewer would: is every line needed, readable, and opt-in where it changes behaviour?
3. In the pull request, list what you ran and its output, and what you couldn't test.
