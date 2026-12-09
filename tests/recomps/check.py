#!/usr/bin/env python3
"""Check that recomps built on the framework still build and run with this checkout of it.

Usage:
  tests/recomps/check.py                     NightSightProductions' games (tests/recomps/nightsight.json)
  tests/recomps/check.py --recomp ~/MyGame-Recomp --recomp https://github.com/someone/Other-Recomp.git
                                             your own projects instead: a local checkout or a git URL
  tests/recomps/check.py --only DOOM-Recomp  some of the games only

  --full             also translate, build and package each game that is installed in a Steam library
  --translate        --full, then check that each game translates to the same C with the baseline framework
  --launch           --full, then start each built game for LAUNCH_SECONDS
  --frames           --full, then compare frames the game renders with the baseline framework's (projects that
                     declare "frames" in their recomp.json)
  --baseline main    what a failure is compared with: the framework's main branch (the default, for pull requests
                     to the framework), or "pinned": the framework commit each project's submodule points at (for a
                     project deciding whether to update the framework)
  --kosmickrisp DIR  a KosmicKrisp build (the Vulkan driver) to bundle with the Vulkan games; kept for later runs

A project describes itself in a recomp.json at its root (see tests/recomps/README.md). For each project, its
committed main branch is cloned or updated in .recomp-check/work/, and its framework/ submodule is replaced with a
link to the framework being tested. Then:
  compile  `make runtime`: the framework's runtime and the project's own source files, no game files needed
  full     the project's scripts/build.sh with the game folder: translate the game, compile it, package the app
  translate  translate the game again with the baseline framework and compare the generated C, file by file
  launch   start the app with a scratch home folder (your saves, settings, logs and Steam Cloud are never touched)
           and Steam offline; it passes when the game is still running with no [fatal] in its log
  frames   start the app the same way with the project's frame-capture settings, do the same with the game built
           on the baseline framework (each twice, to learn how much two runs of the same build differ), and
           compare the captured images

A failing step runs again against the baseline. The report says whether this checkout broke it ("NEW FAILURE") or
it fails on the baseline too. The translate and frames steps are comparisons with the baseline themselves:
"DIFFERS" when the generated C, or a rendered frame, changed. Logs are in .recomp-check/logs/. The exit status is
1 when there is a new failure or a difference.
"""
import argparse
import hashlib
import json
import os
import shutil
import signal
import struct
import subprocess
import sys
import time
import zlib
from dataclasses import dataclass, field
from pathlib import Path

FRAMEWORK = Path(__file__).resolve().parents[2]   # the checkout being tested
CHECK_DIR = FRAMEWORK / ".recomp-check"
NIGHTSIGHT_LIST = Path(__file__).with_name("nightsight.json")
MAIN_BRANCH = "origin/main"
baseline = "main"                 # --baseline: "main" or "pinned"
LAUNCH_SECONDS = 45
COMPARING_STEPS = {"translate", "frames"}   # steps that compare with the baseline themselves
# frames: how far a captured image may be from the baseline's, as a multiple of the difference between two runs
# of the same build, and the least difference that counts at all (mean difference per colour value, 0-255)
FRAME_NOISE_FACTOR = 1.5
FRAME_LEAST_DIFFERENCE = 0.01
JOBS = os.cpu_count() or 8


@dataclass
class Recomp:
    """One project, as its recomp.json describes it."""
    repository: str                # git URL or local path of the project
    name: str
    target: str                    # framework target: "win64", "win32" or "mac32"
    game_folder: str               # the game's folder in steamapps/common (or a path under it)
    game_file: str                 # a file in that folder that shows the game is installed
    env_prefix: str = ""           # rt_game.env_prefix: <PREFIX>_GAME_DIR, <PREFIX>_STEAM_OFFLINE, ...
    compile_targets: list = field(default_factory=lambda: ["runtime"])
    translate_targets: list = field(default_factory=lambda: ["gen"])   # what `make` runs to translate the game
    launch: bool = True            # false: the game can't be started unattended yet
    frames: dict = None            # how to capture frames: {"env": {...}, "files": "<glob below the home folder>"}

    @classmethod
    def from_manifest(cls, manifest, repository):
        known = {f for f in cls.__dataclass_fields__ if f != "repository"}
        return cls(repository=repository, **{key: value for key, value in manifest.items() if key in known})


# ---------------- running commands ----------------

def run(cmd, log, cwd=None, env=None):
    """Run a command with its output appended to `log`. Returns True when it succeeded."""
    log.parent.mkdir(parents=True, exist_ok=True)
    with open(log, "a") as out:
        out.write(f"\n$ {' '.join(str(part) for part in cmd)}\n")
        out.flush()
        result = subprocess.run([str(part) for part in cmd], cwd=cwd, env=env, stdout=out, stderr=subprocess.STDOUT)
    return result.returncode == 0


def git(*args, cwd=None):
    return subprocess.run(["git", *args], cwd=cwd, capture_output=True, text=True)


def short_name(repository):
    """DOOM-Recomp from https://github.com/NightSightProductions/DOOM-Recomp.git or ~/src/DOOM-Recomp"""
    return Path(repository.rstrip("/")).name.removesuffix(".git")


# ---------------- which recomps ----------------

def load_recomps(sources):
    """The projects to check. `sources`: git URLs or local paths, or None for NightSightProductions' games."""
    if sources:
        entries = [{"repository": source} for source in sources]
    else:
        entries = json.loads(NIGHTSIGHT_LIST.read_text())["recomps"]
    recomps = []
    for entry in entries:
        repository = entry["repository"]
        if not repository.startswith(("http", "git@")):
            repository = str(Path(repository).expanduser().resolve())
        checkout = clone_or_update(repository, "current", CHECK_DIR / "logs" / "checkouts.log")
        manifest_file = checkout / "recomp.json" if checkout else None
        if manifest_file and manifest_file.exists():
            manifest = json.loads(manifest_file.read_text())   # the project's own description wins
        elif "name" in entry:
            manifest = entry
        else:
            sys.exit(f"{repository} has no recomp.json: see tests/recomps/README.md")
        recomps.append(Recomp.from_manifest(manifest, repository))
    return recomps


# ---------------- checkouts ----------------

def clone_or_update(repository, variant, log):
    """The project's committed main branch in .recomp-check/work/<variant>/<name>. Build output from earlier runs is
    kept, so later runs only rebuild what changed."""
    work = CHECK_DIR / "work" / variant / short_name(repository)
    if not (work / ".git").exists():
        work.parent.mkdir(parents=True, exist_ok=True)
        if not run(["git", "clone", "-q", repository, work], log):
            return None
    else:
        run(["git", "fetch", "-q", "origin"], log, cwd=work)
        run(["git", "checkout", "-q", "--force", "--detach", "origin/HEAD"], log, cwd=work)
    return work


def link_framework(work, framework):
    """Replace the project's framework/ submodule with a link to `framework`."""
    link = work / "framework"
    if link.is_symlink():
        link.unlink()
    elif link.exists():
        shutil.rmtree(link)
    link.symlink_to(framework)


def pinned_commit(work):
    """The framework commit the project's submodule points at."""
    tree = git("ls-tree", "HEAD", "framework", cwd=work).stdout.split()
    return tree[2] if len(tree) >= 3 else None


def baseline_ref(work):
    """The framework commit a step is compared with: the framework's main branch, or the one the project pins."""
    return MAIN_BRANCH if baseline == "main" else pinned_commit(work)


def framework_at(ref):
    """A worktree of the framework at `ref` (a branch or a commit) in .recomp-check/framework-<ref>. Its own
    submodules (win32's third_party/) are linked to this checkout's when they are at the same commit."""
    git("fetch", "-q", "origin", cwd=FRAMEWORK)
    commit = git("rev-parse", ref, cwd=FRAMEWORK).stdout.strip()
    path = CHECK_DIR / f"framework-{ref.replace('/', '-')}"
    if not (path / ".git").exists():
        git("worktree", "add", "--detach", str(path), commit, cwd=FRAMEWORK)
    else:
        git("checkout", "-q", "--force", "--detach", commit, cwd=path)
    for line in git("submodule", "status", cwd=path).stdout.splitlines():
        sub_commit, sub = line[1:].split()[:2]
        mine = FRAMEWORK / sub
        mine_commit = git("rev-parse", "HEAD", cwd=mine).stdout.strip() if (mine / ".git").exists() else ""
        target = path / sub
        if mine_commit == sub_commit:
            if target.is_symlink():
                continue
            if target.is_dir():
                shutil.rmtree(target)
            target.symlink_to(mine)
        else:
            git("submodule", "update", "--init", sub, cwd=path)
    return path


# ---------------- the steps ----------------

def steam_libraries():
    """Steam library folders, from Steam's libraryfolders.vdf (the default library first)."""
    steam = Path.home() / "Library/Application Support/Steam"
    libraries = [steam]
    vdf = steam / "steamapps/libraryfolders.vdf"
    if vdf.exists():
        for line in vdf.read_text(errors="replace").splitlines():
            parts = line.strip().split('"')
            if len(parts) >= 4 and parts[1] == "path" and Path(parts[3]) not in libraries:
                libraries.append(Path(parts[3]))
    return libraries


def find_game(recomp):
    for library in steam_libraries():
        folder = library / "steamapps/common" / recomp.game_folder
        if (folder / recomp.game_file).exists():
            return folder
    return None


def make_targets(recomp, work):
    """`compile_targets`, with a $(VARIABLE) entry expanded through the project's own Makefile."""
    targets = []
    for target in recomp.compile_targets:
        if target.startswith("$(") and target.endswith(")"):
            helper = CHECK_DIR / "print-var.mk"
            helper.write_text("include Makefile\nprint-%:\n\t@echo $($*)\n")
            out = subprocess.run(["make", "-s", "-f", str(helper), f"print-{target[2:-1]}"], cwd=work,
                                 capture_output=True, text=True)
            targets += out.stdout.split()
        else:
            targets.append(target)
    return targets


def step_compile(recomp, work, game, log):
    # Some Makefiles run generator scripts with the project's .venv/bin/python (mac32's glgen.py). Those only need
    # the standard library; scripts/build.sh installs the translator's packages for a full build.
    if not (work / ".venv/bin/python").exists():
        if not run([sys.executable, "-m", "venv", ".venv"], log, cwd=work):
            return False
    return run(["make", "-s", f"-j{JOBS}", *make_targets(recomp, work)], log, cwd=work)


def step_full(recomp, work, game, log):
    kosmickrisp = CHECK_DIR / "kosmickrisp"
    if kosmickrisp.is_dir() and "kosmickrisp" in (work / "scripts/build.sh").read_text():
        prebuilt = work / "prebuilt/kosmickrisp"   # build.sh copies it into the app
        if prebuilt.exists():
            shutil.rmtree(prebuilt)
        shutil.copytree(kosmickrisp, prebuilt)
    # a scratch HOME: build scripts remember the game folder in the user's Application Support
    env = dict(os.environ, HOME=str(CHECK_DIR / "home" / recomp.name))
    return run(["bash", "scripts/build.sh", game], log, cwd=work, env=env)


def find_app_binary(work):
    apps = sorted((work / "build").glob("*.app"), key=lambda app: app.stat().st_mtime)
    if not apps:
        return None
    plist = apps[-1] / "Contents/Info.plist"
    name = subprocess.run(["/usr/libexec/PlistBuddy", "-c", "Print :CFBundleExecutable", str(plist)],
                          capture_output=True, text=True).stdout.strip()
    return apps[-1] / "Contents/MacOS" / name


def launch_environment(recomp, game, home):
    env = dict(os.environ, HOME=str(home), RT_STEAM_OFFLINE="1", RT_STEAM_LOCAL_SAVES="1")
    if recomp.env_prefix:
        prefix = recomp.env_prefix
        env[f"{prefix}_GAME_DIR"] = str(game)
        env[f"{prefix}_STEAM_OFFLINE"] = "1"
        env[f"{prefix}_LOCAL_SAVES"] = "1"
        env[f"{prefix}_CLOUD"] = "0"
    return env


def start_game(recomp, work, game, log, home, extra_environment=None):
    """Start the project's app with `home` as its home folder, for LAUNCH_SECONDS or until it exits.
    Returns (it was still running at the end, what it logged), or None when there is no app."""
    binary = find_app_binary(work)
    if not binary:
        with open(log, "a") as out:
            out.write("no app in build/\n")
        return None
    if home.exists():
        shutil.rmtree(home)
    # the runtimes log to ~/Library/Logs when stderr isn't a terminal, but don't create the folder; nor do the games
    # create ~/Library/Application Support, where they keep their data (every real home has both)
    (home / "Library/Logs").mkdir(parents=True)
    (home / "Library/Application Support").mkdir()
    # the win64 runtime finds the game through <PREFIX>_GAME_DIR; win32 games take the folder as an argument
    args = [binary] if recomp.target == "win64" else [binary, game]
    environment = launch_environment(recomp, game, home)
    environment.update(extra_environment or {})
    with open(log, "a") as out:
        out.write(f"\n$ {binary} (HOME={home}, {LAUNCH_SECONDS} s)\n")
        out.flush()
        game_process = subprocess.Popen([str(arg) for arg in args], env=environment, stdout=out,
                                        stderr=subprocess.STDOUT, start_new_session=True)
        deadline = time.time() + LAUNCH_SECONDS
        while time.time() < deadline and game_process.poll() is None:
            time.sleep(0.25)
        still_running = game_process.poll() is None
        if still_running:
            os.killpg(game_process.pid, signal.SIGTERM)
            try:
                game_process.wait(10)
            except subprocess.TimeoutExpired:
                os.killpg(game_process.pid, signal.SIGKILL)
            out.write(f"still running after {LAUNCH_SECONDS} s\n")
        else:
            out.write(f"exited with status {game_process.returncode} before {LAUNCH_SECONDS} s\n")
    # when stderr isn't a terminal, the runtime writes its log to ~/Library/Logs: add it to this log
    game_log = "".join(f.read_text(errors="replace") for f in (home / "Library/Logs").glob("*.log"))
    with open(log, "a") as out:
        out.write(game_log)
    return still_running, game_log


def step_launch(recomp, work, game, log):
    started = start_game(recomp, work, game, log, CHECK_DIR / "home" / f"{recomp.name}-launch")
    if not started:
        return False
    still_running, game_log = started
    return still_running and "[fatal]" not in game_log


def generated_folders(work):
    """The folders the translator writes into: gen/, gen_bink/, gen_full/... (by convention, all named gen*)."""
    return sorted(folder for folder in work.iterdir() if folder.is_dir() and folder.name.startswith("gen"))


def file_hashes(folders, work):
    """{path relative to the project: sha-256} for every file in `folders`."""
    hashes = {}
    for folder in folders:
        for path in sorted(folder.rglob("*")):
            if path.is_file():
                hashes[str(path.relative_to(work))] = hashlib.sha256(path.read_bytes()).hexdigest()
    return hashes


def translate(recomp, work, game, log):
    env = dict(os.environ, HOME=str(CHECK_DIR / "home" / recomp.name), GAME_DIR=str(game))
    return all(run(["make", "-s", target], log, cwd=work, env=env) for target in recomp.translate_targets)


def step_translate(recomp, work, game, log):
    """The game translated with the baseline framework must give the same C, file by file, as the full step's
    translation with this checkout. The full step's output is put back afterwards, so the build stays this
    checkout's."""
    ours = generated_folders(work)
    our_hashes = file_hashes(ours, work)
    saved = CHECK_DIR / "translate" / recomp.name
    if saved.exists():
        shutil.rmtree(saved)
    saved.mkdir(parents=True)
    for folder in ours:
        shutil.move(folder, saved / folder.name)   # a move keeps the files' times, so make won't recompile them
    try:
        link_framework(work, framework_at(baseline_ref(work)))
        translated = translate(recomp, work, game, log)
        baseline_hashes = file_hashes(generated_folders(work), work)
    finally:
        for folder in generated_folders(work):
            shutil.rmtree(folder)
        for folder in saved.iterdir():
            shutil.move(folder, work / folder.name)
        link_framework(work, FRAMEWORK)
    if not translated:
        return "failed"
    different = sorted(path for path in our_hashes.keys() | baseline_hashes.keys()
                       if our_hashes.get(path) != baseline_hashes.get(path))
    with open(log, "a") as out:
        out.write(f"\n{len(our_hashes)} generated files, {len(different)} differ from the baseline's\n")
        out.writelines(f"  {path}\n" for path in different)
    return "differs" if different else "ok"


# ---------------- frames ----------------

def read_ppm(data):
    """(width, height, pixel bytes) of a binary PPM image (P6, 8 bits per colour value), or None for anything else."""
    fields = data.split(None, 4)   # P6, width, height, the largest value, then the pixels
    if len(fields) < 5 or fields[0] != b"P6" or fields[3] != b"255":
        return None
    width, height = int(fields[1]), int(fields[2])
    pixels = fields[4]
    if len(pixels) != width * height * 3:
        return None
    return width, height, pixels


PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
PNG_BYTES_PER_PIXEL = {2: 3, 6: 4}   # by PNG colour type: RGB, RGB with alpha


def png_chunks(data):
    """The (type, content) of each chunk of a PNG file."""
    position = len(PNG_SIGNATURE)
    while position + 8 <= len(data):
        size, kind = struct.unpack(">I4s", data[position:position + 8])
        yield kind, data[position + 8:position + 8 + size]
        position += 12 + size   # the size, the type, the content and a checksum


def paeth(left, above, above_left):
    """PNG's Paeth predictor: whichever of the three neighbours is nearest to left + above - above_left."""
    estimate = left + above - above_left
    left_distance = abs(estimate - left)
    above_distance = abs(estimate - above)
    above_left_distance = abs(estimate - above_left)
    if left_distance <= above_distance and left_distance <= above_left_distance:
        return left
    if above_distance <= above_left_distance:
        return above
    return above_left


def png_unfilter(filter_type, line, above, pixel_size):
    """One line of a PNG's pixels from its filtered bytes and the line above it (zeros above the first line)."""
    if filter_type == 0:
        return bytearray(line)
    if filter_type == 2:   # each byte is stored as its difference from the byte above
        return bytearray((value + above_value) & 0xFF for value, above_value in zip(line, above))
    pixels = bytearray(line)
    for index in range(len(pixels)):
        left = pixels[index - pixel_size] if index >= pixel_size else 0
        if filter_type == 1:
            predicted = left
        elif filter_type == 3:
            predicted = (left + above[index]) // 2
        else:
            above_left = above[index - pixel_size] if index >= pixel_size else 0
            predicted = paeth(left, above[index], above_left)
        pixels[index] = (pixels[index] + predicted) & 0xFF
    return pixels


def read_png(data):
    """(width, height, pixel bytes) of a PNG image with 8 bits per colour value, RGB with or without alpha, not
    interlaced; None for anything else. Written out here so the check needs nothing but Python; a large image
    takes a few seconds."""
    if not data.startswith(PNG_SIGNATURE):
        return None
    header = None
    packed = bytearray()
    for kind, content in png_chunks(data):
        if kind == b"IHDR":
            header = struct.unpack(">IIBBBBB", content)
        elif kind == b"IDAT":
            packed += content
    if not header:
        return None
    width, height, bit_depth, colour_type, _compression, _filter_method, interlaced = header
    if bit_depth != 8 or colour_type not in PNG_BYTES_PER_PIXEL or interlaced:
        return None
    pixel_size = PNG_BYTES_PER_PIXEL[colour_type]
    line_size = width * pixel_size
    try:
        filtered = zlib.decompress(bytes(packed))
    except zlib.error:
        return None
    if len(filtered) != height * (1 + line_size):   # each line starts with the byte that names its filter
        return None
    pixels = bytearray()
    above = bytearray(line_size)
    for row in range(height):
        start = row * (1 + line_size)
        filter_type = filtered[start]
        if filter_type > 4:
            return None
        above = png_unfilter(filter_type, filtered[start + 1:start + 1 + line_size], above, pixel_size)
        pixels += above
    return width, height, bytes(pixels)


def read_image(data):
    """(width, height, pixel bytes) of a captured PPM or PNG image, or None when it is neither."""
    return read_ppm(data) or read_png(data)


def image_difference(first, second):
    """How far apart two captured files are: 0 when they are the same. For PPM or PNG images of the same size and
    kind of pixel, the mean difference per colour value (0-255); for anything else that isn't byte for byte the
    same, infinity."""
    if first == second:
        return 0.0
    first_image, second_image = read_image(first), read_image(second)
    if not first_image or not second_image or first_image[:2] != second_image[:2]:
        return float("inf")
    if len(first_image[2]) != len(second_image[2]):
        return float("inf")
    total = sum(abs(first - second) for first, second in zip(first_image[2], second_image[2]))
    return total / len(first_image[2])


def capture_frames(recomp, work, game, log, label):
    """Run the game with the project's capture settings. Returns {file name: bytes} of what it captured."""
    home = CHECK_DIR / "home" / f"{recomp.name}-frames-{label}"
    if not start_game(recomp, work, game, log, home, recomp.frames.get("env", {})):
        return {}
    captured = {}
    for path in sorted(home.glob(recomp.frames["files"])):
        if path.is_file():
            captured[str(path.relative_to(home))] = path.read_bytes()
    with open(log, "a") as out:
        out.write(f"{label}: {len(captured)} captured files\n")
    return captured


def frame_verdict(name, ours, baseline, out):
    """Compare one captured file's runs (two with this checkout, two with the baseline), write the numbers to `out`
    and return whether it differs. It differs when the nearest pair of runs across the two builds is farther apart
    than FRAME_NOISE_FACTOR times what two runs of the same build are."""
    runs = ours + baseline
    if any(name not in run for run in runs):
        out.write(f"  {name}: not captured in every run\n")
        return True
    noise = max(image_difference(ours[0][name], ours[1][name]),
                image_difference(baseline[0][name], baseline[1][name]))
    allowed = max(noise * FRAME_NOISE_FACTOR, FRAME_LEAST_DIFFERENCE)
    difference = min(image_difference(mine[name], theirs[name]) for mine in ours for theirs in baseline)
    differs = difference > allowed
    verdict = "DIFFERS" if differs else "same"
    out.write(f"  {name}: {difference:.3f} ({allowed:.3f}; {noise:.3f}) {verdict}\n")
    return differs


def step_frames(recomp, work, game, log):
    """The frames the game renders with this checkout must match the ones it renders with the baseline framework.
    Games aren't exactly repeatable (timing, animations), so each build runs twice: a frame may differ from the
    baseline's by FRAME_NOISE_FACTOR times what two runs of the same build differ by."""
    ours = [capture_frames(recomp, work, game, log, f"current-{run}") for run in (1, 2)]
    baseline_work = clone_or_update(recomp.repository, "baseline", log)
    if not all(ours) or not baseline_work:
        return "failed"
    link_framework(baseline_work, framework_at(baseline_ref(work)))
    if not step_compile(recomp, baseline_work, game, log) or not step_full(recomp, baseline_work, game, log):
        return "failed"
    baseline = [capture_frames(recomp, baseline_work, game, log, f"baseline-{run}") for run in (1, 2)]
    if not all(baseline):
        return "failed"
    names = sorted(set().union(*(run.keys() for run in ours + baseline)))
    with open(log, "a") as out:
        out.write("\nframe: least difference from the baseline (allowed; between two runs of the same build)\n")
        different = [name for name in names if frame_verdict(name, ours, baseline, out)]
        out.write(f"{len(different)} of {len(names)} frames differ from the baseline's\n")
    return "differs" if different else "ok"


STEPS = {"compile": step_compile, "full": step_full, "translate": step_translate, "launch": step_launch,
         "frames": step_frames}


def check(recomp, steps, framework, variant):
    """Run `steps` for one project against one framework checkout.
    Returns {step: "ok", "failed", "no game" or "skipped"}."""
    logs = CHECK_DIR / "logs" / variant
    work = clone_or_update(recomp.repository, variant, logs / f"{recomp.name}-checkout.log")
    if not work:
        return {step: "failed" for step in steps}
    link_framework(work, framework)
    game = find_game(recomp)
    results = {}
    for step in steps:
        if step != "compile" and not game:
            results[step] = "no game"
            continue
        if step == "translate" and results.get("full") != "ok":
            results[step] = "skipped"
            continue
        if step == "launch" and (not recomp.launch or results.get("full") != "ok"):
            results[step] = "skipped"
            continue
        if step == "frames" and (not recomp.frames or results.get("full") != "ok"):
            results[step] = "skipped"
            continue
        log = logs / f"{recomp.name}-{step}.log"
        log.unlink(missing_ok=True)
        print(f"  {recomp.name}: {step}...", flush=True)
        started = time.time()
        outcome = STEPS[step](recomp, work, game, log)
        # the comparing steps tell "differs" from "failed"; the other steps pass or fail
        if isinstance(outcome, str):
            results[step] = outcome
        else:
            results[step] = "ok" if outcome else "failed"
        print(f"  {recomp.name}: {step} {results[step]} ({time.time() - started:.0f} s)", flush=True)
    return results


# ---------------- main ----------------

def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--recomp", action="append", metavar="PATH_OR_URL", help="a project to check (repeatable)")
    parser.add_argument("--only", nargs="+", metavar="NAME", help="only these projects")
    parser.add_argument("--full", action="store_true", help="also build each installed game")
    parser.add_argument("--translate", action="store_true",
                        help="also compare each installed game's translation with the baseline's (implies --full)")
    parser.add_argument("--launch", action="store_true", help="also start each built game (implies --full)")
    parser.add_argument("--frames", action="store_true",
                        help="also compare the frames each game renders with the baseline's (implies --full)")
    parser.add_argument("--baseline", choices=["main", "pinned"], default="main",
                        help="compare failures with the framework's main branch or each project's pinned commit")
    parser.add_argument("--kosmickrisp", metavar="DIR", help="a KosmicKrisp build to bundle with the Vulkan games")
    args = parser.parse_args()
    global baseline
    baseline = args.baseline

    steps = ["compile"]
    if args.full or args.translate or args.launch or args.frames:
        steps.append("full")
    if args.translate:
        steps.append("translate")
    if args.launch:
        steps.append("launch")
    if args.frames:
        steps.append("frames")
    CHECK_DIR.mkdir(exist_ok=True)
    if args.kosmickrisp:
        source = Path(args.kosmickrisp).expanduser().resolve()
        bundled = (CHECK_DIR / "kosmickrisp").resolve()
        # given the copy itself (.recomp-check/kosmickrisp), it is used as it is: removing it first would lose it
        if source != bundled:
            if bundled.exists():
                shutil.rmtree(bundled)
            shutil.copytree(source, bundled)

    # Submodules of submodules (dxbc-spirv's spirv_headers, dxvk's headers) are only there after a recursive init;
    # without them the win32 games' full build fails halfway through.
    missing = [line.split()[1] for line in git("submodule", "status", "--recursive", cwd=FRAMEWORK).stdout.splitlines()
               if line.startswith("-")]
    if missing:
        print("Some of the framework's submodules aren't checked out: " + ", ".join(missing))
        print("Run `git submodule update --init --recursive` first (in the framework).")
        return 2

    head = git("rev-parse", "--short", "HEAD", cwd=FRAMEWORK).stdout.strip()
    dirty = git("status", "--porcelain", cwd=FRAMEWORK).stdout.strip()
    print(f"Framework under test: {FRAMEWORK} ({head}{', with uncommitted changes' if dirty else ''})")
    recomps = [recomp for recomp in load_recomps(args.recomp) if not args.only or recomp.name in args.only]

    report = {}
    for recomp in recomps:
        print(f"{recomp.name}:", flush=True)
        results = check(recomp, steps, FRAMEWORK, "current")
        # the comparing steps compare with the baseline themselves
        failed = [step for step, result in results.items() if result == "failed" and step not in COMPARING_STEPS]
        on_baseline = {}
        if failed:
            work = CHECK_DIR / "work" / "current" / short_name(recomp.repository)
            ref = baseline_ref(work)
            print(f"  {recomp.name}: checking {', '.join(failed)} against the framework at {ref[:12]}...", flush=True)
            # every step up to the last failing one, since each step builds on the one before
            last = steps.index(failed[-1])
            on_baseline = check(recomp, steps[:last + 1], framework_at(ref), "baseline")
        report[recomp.name] = (results, on_baseline)

    print("\n" + f"{'Recomp':<27}" + "".join(f"{step:<26}" for step in steps))
    new_failure = False
    for name, (results, on_baseline) in report.items():
        cells = []
        for step in steps:
            if results[step] == "differs":
                cells.append(f"DIFFERS from {args.baseline}")
                new_failure = True
            elif results[step] != "failed" or step in COMPARING_STEPS:
                cells.append(results[step])
            elif on_baseline.get(step) == "failed":
                cells.append(f"fails (also on {args.baseline})")
            else:
                cells.append("NEW FAILURE")
                new_failure = True
        print(f"{name:<27}" + "".join(f"{cell:<26}" for cell in cells))
    print(f"\nLogs: {CHECK_DIR / 'logs'}")
    return 1 if new_failure else 0


if __name__ == "__main__":
    sys.exit(main())
