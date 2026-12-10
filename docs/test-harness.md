# Scripted-input test harness

A framework-level, permission-free way to drive a port through menus and capture frames unattended. Two halves:

- **In the runtime** (32-bit: `win32/runtime/input_script.c`; 64-bit: `runtime/window.c`): `RT_INPUT_SCRIPT`
  replays timed key/controller steps into the *same* input state the shims already serve. Keys go through
  DirectInput (`dinput8.c`) and the window messages / `GetAsyncKeyState` state (`cocoa32.m`); controller state
  becomes a virtual XInput pad in slot 0 (`misc.c`). Because it is injected inside the process, it needs **no**
  macOS Accessibility or Screen-Recording permission (unlike `CGEvent`/`screencapture`).
- **In Python** (`tools/test_harness.py`): builds a script, launches the app, watches the capture directory,
  classifies each frame (black / blank / hud_only / flat / scene), and can stop as soon as gameplay appears.

## `RT_INPUT_SCRIPT` format

Times are seconds since launch (`t=`), `#` starts a comment. `$NAME` / `${NAME}` expand from the environment,
so one script can write into a per-run directory:

```
t=1.500 key=return down          key down     names: return esc space tab backspace up down left right a..z 0..9
t=1.700 key=return up            key up       (or a raw macOS virtual key code number)
t=2.000 key=return press         down, hold, up (hold=<ms>, default 60)
t=2.500 pad=a down               controller   a b x y start back lb rb lthumb rthumb pup pdown pleft pright
t=2.700 pad=a up
t=3.000 trigger=lt 200           analog trigger 0..255
t=3.200 axis=lx 24000            thumbstick axis, signed 16-bit (lx ly rx ry); stick=ly 0.5 takes -1..1
t=4.000 shot=$RT_CAPTURE_DIR/play.bmp   capture the next presented frame
t=4.100 log=reached-gameplay     a marker line in the log
```

`RT_INPUT_SCRIPT` may also be the steps inline (separated by `;` or newlines).

## Frame captures

- `RT_CAPTURE_FRAME=<path.bmp>` with `RT_CAPTURE_AFTER=<seconds>[,<seconds>...]` (32-bit D3D9): time-based
  captures; with more than one time each is written as `<name>_<t>.bmp`.
- `shot=` steps call `rt_capture_request(path)` (declared `extern "C"` in `d3d9_bridge.cpp`), which captures the
  next present to that exact path -- step-aligned rather than wall-clock.
- 64-bit D3D11 uses `RT_SCREENSHOT` / `RT_SCREENSHOT_FILE` (binary PPM) and `RT_GPU_CAPTURE`.

## Frame classification

The Python analyser reads a BMP/PPM and reports the overall mean, stddev and non-black percentage plus the same
for the centre quadrant and the border. The label is a heuristic:

| label | meaning |
|---|---|
| `black` | effectively nothing on screen |
| `blank` | a flat fill everywhere (e.g. a clear colour) |
| `hud_only` | the centre is empty but the edges have content -- HUD/2D only, 3D scene missing |
| `flat` | a uniform non-black fill with no detail |
| `scene` | a detailed image (menu, cutscene or gameplay) |

## Usage

Framework CLI:

```sh
python3 tools/test_harness.py --app build/MyGame.app/Contents/MacOS/MyGame \
    --script my.script --capture-dir /tmp/frames --until scene --after 30 --timeout 180
```

Per-game wrapper (this repo's Shinovi Versus): `make harness` or `python3 harness/run.py`; the sequence lives in
`harness/shinovi.script`. The wrapper runs the game from an `RT_GAME_DIR` clone (assets symlinked, a private
`savedata/`) so scripted runs never write into the user's install folder.

## Tests

`tests/test_harness.py` covers the script builder and the frame classifier (synthetic BMP/PPM); no game or
display needed.
