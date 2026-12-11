"""`recomp log`: the log a project's game writes when it runs as an app (from the desktop, Steam or `recomp run`).

Each target's runtime writes it to the host's log folder (host.game_log_folder) as <name>.log, after moving the
previous sessions' logs along to <name>.prev.log, .prev2 ... .prev4 (a game that restarts itself spans several
sessions). The name is the project's own: `.log_name = "..."` in a win64 or mac32 project's settings, or
`rt_log_to_file("...")` in a win32 project's game code. The project manager shows the same log as it grows.
"""
import re
import sys
import time
from pathlib import Path

from . import host, theme, workflow

NAME_PATTERNS = [re.compile(r'\.log_name\s*=\s*"([^"]+)"'), re.compile(r'rt_log_to_file\(\s*"([^"]+)"')]
SESSIONS = ["", ".prev", ".prev2", ".prev3", ".prev4"]   # the latest session first
SOURCE_SUFFIXES = (".c", ".m", ".cpp", ".mm")


def log_name(project):
    """The name the project's game gives its log, from its source in src/."""
    for source in sorted(Path(project, "src").rglob("*")):
        if source.suffix not in SOURCE_SUFFIXES:
            continue
        text = source.read_text(errors="replace")
        for pattern in NAME_PATTERNS:
            found = pattern.search(text)
            if found:
                return found.group(1)
    raise workflow.WorkflowError("no log name in %s: a win64 or mac32 project sets .log_name, a win32 one calls "
                                 "rt_log_to_file()" % Path(project, "src"))


def log_path(project, session=0):
    """The log of a session: 0 the latest, 1 the one before ... 4."""
    return host.game_log_folder() / (log_name(project) + SESSIONS[session] + ".log")


def sessions(project):
    """(session, path, modification time) for each session's log that exists, the latest first."""
    found = []
    for session in range(len(SESSIONS)):
        path = log_path(project, session)
        if path.is_file():
            found.append((session, path, path.stat().st_mtime))
    return found


def read_from(path, offset, limit=1 << 20):
    """The text of path from byte offset on, at most limit bytes (the last ones, when there are more), and the size
    the file had. A file shorter than offset is a new session: it is read from the start."""
    size = path.stat().st_size
    if offset > size:
        offset = 0
    start = max(offset, size - limit)
    with path.open("rb") as log:
        log.seek(start)
        data = log.read(size - start)
    return data.decode("utf-8", errors="replace"), size, start > offset


def follow(path):
    """Print the log as it's written, through the game's later sessions: each starts by moving the log aside and
    writing a new one (a new file, which may be missing for a moment)."""
    offset = 0
    identity = None
    while True:
        try:
            file_identity = path.stat().st_ino
            if identity is not None and file_identity != identity:
                print("\n--- a new session ---\n", flush=True)
                offset = 0
            identity = file_identity
            text, offset, _ = read_from(path, offset, limit=1 << 40)
            sys.stdout.write(text)
            sys.stdout.flush()
        except FileNotFoundError:
            pass   # between moving the last session's log aside and starting the new one
        time.sleep(0.5)


def run(arguments):
    try:
        project = workflow.find_project(arguments.project)
        path = log_path(project, arguments.previous)
    except (workflow.WorkflowError, host.Unsupported, OSError) as problem:
        theme.error(str(problem))
        return 1
    if not path.is_file() and not arguments.follow:
        hint = ": run the game as an app first (recomp run)" if arguments.previous == 0 else ""
        theme.error("no log at %s%s" % (path, hint))
        return 1
    theme.note(str(path))
    try:
        if arguments.follow:
            follow(path)
        text, _, _ = read_from(path, 0, limit=1 << 40)
        sys.stdout.write(text)
        return 0
    except KeyboardInterrupt:
        print()
        return 0
