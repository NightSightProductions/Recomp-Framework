#!/usr/bin/env python3
"""Scripted-input test harness for Recomp-Framework ports.

Launches a port (a dev binary or a .app bundle) with an ``RT_INPUT_SCRIPT`` that drives it past menus and
cutscenes without a person, captures frames at chosen script steps, and classifies each frame (black / blank /
hud-only / flat / scene) so a run can stop automatically when it reaches gameplay.

The runtime side does the input and the capture: see ``win32/runtime/input_script.c`` (32-bit) and
``runtime/window.c`` (64-bit, ``RT_INPUT_SCRIPT``), and the capture hooks ``RT_CAPTURE_FRAME`` /
``rt_capture_request``. Input is injected *inside* the process (DirectInput/XInput state), so it needs no macOS
Accessibility or Screen-Recording permission -- unlike CGEvent or ``screencapture``.

Typical use::

    python3 tools/test_harness.py --app build/MyGame.app/Contents/MacOS/MyGame \\
        --script mygame.script --capture-dir /tmp/frames --until scene --timeout 180

Library use::

    from test_harness import analyze, run
    result = run(app, script_file="mygame.script", capture_dir="/tmp/frames",
                 until="scene", timeout=180)
    for frame in result.frames: print(frame)
"""
from __future__ import annotations

import argparse
import os
import signal
import struct
import subprocess
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path

# ---------------------------------------------------------------- script builder

# names accepted by input_script.c (keep in sync)
KEYS = ["return", "esc", "space", "tab", "backspace", "up", "down", "left", "right"]
PAD_BUTTONS = ["a", "b", "x", "y", "start", "back", "lb", "rb", "lthumb", "rthumb",
               "pup", "pdown", "pleft", "pright"]


class Script:
    """Builds an ``RT_INPUT_SCRIPT`` in the runtime's line format."""

    def __init__(self, origin: float = 0.0):
        self.t = origin
        self.lines: list[str] = []

    def _at(self, t: float) -> float:
        t = max(t, self.t)
        self.t = t
        return t

    def comment(self, text: str) -> "Script":
        self.lines.append(f"# {text}")
        return self

    def key(self, name: str, at: float | None = None, hold_ms: int = 60) -> "Script":
        at = self._at(self.t if at is None else at)
        self.lines.append(f"t={at:.3f} key={name} press hold={hold_ms}")
        self.t = at
        return self

    def key_down(self, name: str, at: float | None = None) -> "Script":
        at = self._at(self.t if at is None else at)
        self.lines.append(f"t={at:.3f} key={name} down")
        self.t = at
        return self

    def key_up(self, name: str, at: float | None = None) -> "Script":
        at = self._at(self.t if at is None else at)
        self.lines.append(f"t={at:.3f} key={name} up")
        self.t = at
        return self

    def pad(self, name: str, at: float | None = None, hold_ms: int = 80) -> "Script":
        at = self._at(self.t if at is None else at)
        self.lines.append(f"t={at:.3f} pad={name} press hold={hold_ms}")
        self.t = at
        return self

    def trigger(self, which: str, value: int, at: float | None = None) -> "Script":
        at = self._at(self.t if at is None else at)
        self.lines.append(f"t={at:.3f} trigger={which} {value}")
        self.t = at
        return self

    def axis(self, which: str, value: int, at: float | None = None) -> "Script":
        at = self._at(self.t if at is None else at)
        self.lines.append(f"t={at:.3f} axis={which} {value}")
        self.t = at
        return self

    def shot(self, path: str, at: float | None = None, note: str = "") -> "Script":
        at = self._at(self.t if at is None else at)
        self.lines.append(f"t={at:.3f} shot={path}" + (f"   # {note}" if note else ""))
        self.t = at
        return self

    def log(self, text: str, at: float | None = None) -> "Script":
        at = self._at(self.t if at is None else at)
        self.lines.append(f"t={at:.3f} log={text}")
        self.t = at
        return self

    def wait(self, seconds: float) -> "Script":
        self.t += seconds
        return self

    def text(self) -> str:
        return "\n".join(self.lines) + "\n"

    def write(self, path: str | os.PathLike) -> str:
        Path(path).write_text(self.text())
        return str(path)


# ---------------------------------------------------------------- frame analysis

@dataclass
class Frame:
    path: str
    width: int
    height: int
    mean: float
    stddev: float
    nonblack_pct: float
    center_mean: float
    center_stddev: float
    center_nonblack_pct: float
    border_nonblack_pct: float
    label: str

    def __str__(self) -> str:
        return (f"{Path(self.path).name:28} {self.width}x{self.height} "
                f"mean={self.mean:6.1f} sd={self.stddev:6.1f} nb={self.nonblack_pct:5.1f}% "
                f"ctr(sd={self.center_stddev:5.1f} nb={self.center_nonblack_pct:5.1f}%) -> {self.label}")


def _load_pixels(path: str) -> tuple[int, int, list[tuple[int, int, int]]]:
    """Return (w, h, rows) of RGB tuples, top row first, for a BMP or binary PPM."""
    data = Path(path).read_bytes()
    if data[:2] == b"BM":
        off = struct.unpack_from("<I", data, 10)[0]
        w = struct.unpack_from("<i", data, 18)[0]
        h = struct.unpack_from("<i", data, 22)[0]
        bpp = struct.unpack_from("<H", data, 28)[0]
        top_down = h < 0
        h = abs(h)
        step = bpp // 8
        rows = []
        for y in range(h):
            base = off + y * ((w * bpp + 31) // 32 * 4)
            row = []
            for x in range(w):
                i = base + x * step
                b, g, r = data[i], data[i + 1], data[i + 2]
                row.append((r, g, b))
            rows.append(row)
        if not top_down:
            rows.reverse()
        return w, h, rows
    if data[:2] == b"P6":
        # parse header tokens
        vals, i = [], 2
        while len(vals) < 3:
            while data[i : i + 1].isspace():
                i += 1
            if data[i : i + 1] == b"#":
                while data[i : i + 1] != b"\n":
                    i += 1
                continue
            j = i
            while not data[j : j + 1].isspace():
                j += 1
            vals.append(int(data[i:j]))
            i = j
        i += 1
        w, h = vals[0], vals[1]
        pix = data[i : i + w * h * 3]
        rows = [[tuple(pix[(y * w + x) * 3 : (y * w + x) * 3 + 3]) for x in range(w)] for y in range(h)]
        return w, h, rows
    raise ValueError(f"unsupported image format: {path}")


def _stats(samples) -> tuple[float, float, float]:
    n = len(samples)
    if not n:
        return 0.0, 0.0, 0.0
    mean = sum(samples) / n
    var = sum((v - mean) ** 2 for v in samples) / n
    nonblack = sum(1 for v in samples if v > 16) / n * 100.0
    return mean, var ** 0.5, nonblack


def analyze(path: str, step: int = 3) -> Frame:
    w, h, rows = _load_pixels(path)
    luma = [[(r * 299 + g * 587 + b * 114) // 1000 for (r, g, b) in row] for row in rows]
    flat = [v for row in luma for v in row]
    mean, sd, nb = _stats(flat)
    cx0, cy0, cx1, cy1 = w // 4, h // 4, 3 * w // 4, 3 * h // 4
    center = [luma[y][x] for y in range(cy0, cy1, step) for x in range(cx0, cx1, step)]
    cm, csd, cnb = _stats(center)
    border = [luma[y][x] for y in range(0, h, step) for x in range(0, w, step)
              if not (cy0 <= y < cy1 and cx0 <= x < cx1)]
    bnb = sum(1 for v in border if v > 16) / len(border) * 100.0 if border else 0.0
    if nb < 1.0:
        label = "black"
    elif cnb < 4.0:
        label = "hud_only" if bnb >= 2.0 else "blank"
    elif csd < 8.0:
        label = "flat"
    else:
        label = "scene"
    return Frame(path, w, h, mean, sd, nb, cm, csd, cnb, bnb, label)


# ---------------------------------------------------------------- runner

@dataclass
class Result:
    returncode: int
    frames: list[Frame] = field(default_factory=list)
    log: str = ""
    stopped: str = "exit"   # "exit" | "timeout" | "until" | "stop-file"
    elapsed: float = 0.0


def run(app: str, script_file: str | None = None, script_text: str | None = None,
        capture_dir: str = "/tmp/harness-frames", env: dict | None = None,
        timeout: float = 180.0, until: str | None = None, after: float = 0.0,
        stop_file: str | None = None, log_file: str | None = None,
        poll: float = 0.5, verbose: bool = False) -> Result:
    """Launch ``app`` with a script and capture frames until it exits or a stop condition fires.

    Stops early when a captured frame classifies as ``until`` (and at least ``after`` seconds have elapsed),
    or when ``stop_file`` appears.
    """
    capture_dir = str(capture_dir)
    os.makedirs(capture_dir, exist_ok=True)
    for old in Path(capture_dir).glob("*.bmp"):
        old.unlink()
    for old in Path(capture_dir).glob("*.ppm"):
        old.unlink()

    e = dict(os.environ)
    if script_text is not None:
        script_path = os.path.join(capture_dir, "script.txt")
        Path(script_path).write_text(script_text)
    else:
        script_path = script_file
    if script_path:
        e["RT_INPUT_SCRIPT"] = script_path
    e.setdefault("RT_LOG_STDERR", "0")
    if env:
        e.update(env)

    out = open(os.path.join(capture_dir, "run.out"), "wb")
    proc = subprocess.Popen([app], env=e, stdout=out, stderr=subprocess.STDOUT,
                            cwd=e.get("RT_HARNESS_CWD") or None, start_new_session=True)
    start = time.time()
    seen: set[str] = set()
    frames: list[Frame] = []
    stopped = "exit"
    try:
        while True:
            if proc.poll() is not None:
                stopped = "exit"
                break
            elapsed = time.time() - start
            for p in sorted(Path(capture_dir).glob("*.bmp")) + sorted(Path(capture_dir).glob("*.ppm")):
                if str(p) in seen:
                    continue
                seen.add(str(p))
                try:
                    f = analyze(str(p))
                except Exception as exc:  # partial write
                    seen.discard(str(p))
                    continue
                frames.append(f)
                if verbose:
                    print("  " + str(f), flush=True)
                if until and f.label == until and elapsed >= after:
                    stopped = "until"
                    proc.send_signal(signal.SIGTERM)
                    raise StopIteration
            if stop_file and os.path.exists(stop_file):
                stopped = "stop-file"
                raise StopIteration
            if elapsed > timeout:
                stopped = "timeout"
                raise StopIteration
            time.sleep(poll)
    except StopIteration:
        pass
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=8)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        out.close()

    log = ""
    if log_file and os.path.exists(log_file):
        log = Path(log_file).read_text(errors="replace")
    elif os.path.exists(os.path.join(capture_dir, "run.out")):
        log = Path(os.path.join(capture_dir, "run.out")).read_text(errors="replace")
    # re-scan anything captured between the last poll and exit
    for p in sorted(Path(capture_dir).glob("*.bmp")) + sorted(Path(capture_dir).glob("*.ppm")):
        if str(p) not in seen:
            try:
                frames.append(analyze(str(p)))
            except Exception:
                pass
    return Result(proc.returncode, frames, log, stopped, time.time() - start)


# ---------------------------------------------------------------- CLI

def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="Scripted-input test harness")
    ap.add_argument("--app", required=True, help="dev binary or .app/Contents/MacOS/<exe>")
    ap.add_argument("--script", help="RT_INPUT_SCRIPT file")
    ap.add_argument("--capture-dir", default="/tmp/harness-frames")
    ap.add_argument("--timeout", type=float, default=180)
    ap.add_argument("--until", help="stop when a captured frame classifies as this (scene/hud_only/blank/black/flat)")
    ap.add_argument("--after", type=float, default=0.0, help="with --until, minimum seconds before it may stop")
    ap.add_argument("--stop-file", help="stop when this file appears")
    ap.add_argument("--log-file", help="game log to read back")
    ap.add_argument("--env", action="append", default=[], metavar="K=V", help="extra environment (repeatable)")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args(argv)

    env = {}
    for kv in args.env:
        k, _, v = kv.partition("=")
        env[k] = v
    result = run(args.app, script_file=args.script, capture_dir=args.capture_dir, env=env,
                 timeout=args.timeout, until=args.until, after=args.after,
                 stop_file=args.stop_file, log_file=args.log_file, verbose=args.verbose)
    print(f"\nstopped: {result.stopped} after {result.elapsed:.1f}s, rc={result.returncode}")
    for f in result.frames:
        print("  " + str(f))
    counts: dict[str, int] = {}
    for f in result.frames:
        counts[f.label] = counts.get(f.label, 0) + 1
    print("labels:", counts)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
