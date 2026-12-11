"""`recomp.py install`: a `recomp` command in a folder on PATH, running this checkout's tools/recomp.py.

It follows the checkout, so pulling the framework updates the command. The default folder needs no administrator
rights (host.command_folder); the shell may need it added to PATH, which is shown, not done.
"""
import os
from pathlib import Path

from . import host, theme

RECOMP = Path(__file__).resolve().parents[1] / "recomp.py"


def on_path(folder):
    entries = os.environ.get("PATH", "").split(os.pathsep)
    return any(entry and Path(entry).expanduser().resolve() == folder.resolve() for entry in entries)


def run(arguments, banner=True):
    if banner:
        theme.banner("Install")
    folder = Path(arguments.dir).expanduser() if arguments and arguments.dir else host.command_folder()
    try:
        command = host.write_command(folder, RECOMP)
    except OSError as problem:
        theme.error(str(problem))
        return 1
    theme.ok("%s → %s" % (command, RECOMP))
    print()
    if on_path(folder):
        theme.note("Type `recomp` in a new terminal window for the menu, or `recomp --help` for the commands.")
    else:
        theme.kicker("One more step")
        theme.note("%s isn't on your PATH yet. Add it, then open a new terminal window:" % folder)
        print()
        print("    " + host.path_hint(folder))
    return 0
