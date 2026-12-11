# Diagnostics and the recomp check

Finding what a game does wrong, and checking that a change breaks no game.

## Diagnostics (Windows x86-64)

| Setting | |
|---|---|
| `RT_NATIVE_OFF=all` or a list of addresses | Use the translated originals instead of native replacements |
| `--probes` / `rt_watch_set`, `rt_watch` | In-game logging at chosen instructions; `mprotect` watchpoints that identify writers to a buffer |
| `RT_WATCHDOG=seconds` | Periodic dump of what each guest thread is executing |
| `RT_VK_DUMP=dir` | Shaders, pipelines and per-frame snapshots (F9), including indirect-draw arguments read back from the GPU; F10 hides pipelines one at a time |
| `RT_VK_REPLACE=dir` | Replace shaders by hash with custom SPIR-V |
| `RT_FPS`, `RT_SCREENSHOT=n` with `RT_SCREENSHOT_FILE` | Frame-rate log; capture of frame *n* |
| `RT_MAX_FPS=n` | Frame cap for Vulkan games (unset or `0` = uncapped, unless the game sets a default): presents are spaced at least 1/n s apart in every vsync mode |
| `RT_GPU_CAPTURE=seconds[:path]` | Metal GPU capture (`.gputrace`, opens in Xcode) of one frame presented that many seconds after launch |
| `RT_HTTP_TRACE`, `RT_QUERY_STATS`, `RT_YIELD_STATS`, `RT_VK_FORMATS`, `RT_LIST_MODES` | Subsystem traces |
| `RT_GL_CHECK=1`, `RT_GL_SHADERS=dir`, `RT_GL_SCREENSHOT=n` with `RT_GL_SCREENSHOT_FILE` | OpenGL games: `glGetError` after every call (logged once per function and error), shader dumps, capture of frame *n* |
| `RT_NET_TRACE=1`, `RT_AUDIO_TRACE=1` | Socket setup and first receives; XAudio2 voices, routing and output level |
| `RT_HAPTICS=off` | Controller rumble through CoreHaptics: `off` never touches it (pad input keeps working). With a controller connected, a live haptic client can send `gamecontrollerd` into a busy loop at ~190% CPU and the game degrades frame by frame; measure with `log stream --predicate 'process == "gamecontrollerd"'` or `ps` |
| `win64/tests/vs_probe.c` | Runs a captured vertex shader on the driver offline and reads back its outputs |

## Checking the recomps built on it

`tests/recomps/check.py` builds every NightSightProductions recomp (DOOM, the Wolfenstein games, Resident Evil HD
Remaster, Jurassic Park) against this checkout, uncommitted changes included:

```
tests/recomps/check.py             # compile check of each recomp's runtime and sources, no game files needed
tests/recomps/check.py --full      # also translate, build and package each game installed in a Steam library
tests/recomps/check.py --launch    # then start each built game for 45 s (scratch home folder, Steam offline)
tests/recomps/check.py --translate # a translator change: each game's generated C must match main's
tests/recomps/check.py --frames    # a renderer change: the frames each game renders must match main's
```

A failing step is run again against `origin/main`, so the report tells a change that broke a game ("NEW FAILURE")
from something that was broken before. Checkouts, builds and logs are kept in `.recomp-check/`. Run it before every
pull request (see `CONTRIBUTING.md`).
