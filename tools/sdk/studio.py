"""`recomp studio`: the SDK's window (tools/studio/: Dear ImGui on SDL3, the same code on every OS) for projects,
builds, exports, devices, debug switches and traces, around a viewport with the running game.

It does everything through `recomp` commands, as the command line would. Its window shows the game it runs inside
its viewport: the studio starts the game with RT_EMBED (host/embed.h), and the game's frames and input go through
the studio's viewport; a game that goes fullscreen takes the studio's window fullscreen with it. Games whose runtime
doesn't embed yet (mac32), and every game on an OS the studio can't embed on yet, open in their own window as usual.
"""
import subprocess
import sys
from pathlib import Path

from . import host, theme

RECOMP = Path(__file__).resolve().parents[1] / "recomp.py"
EMBED_HEADER = Path(__file__).resolve().parents[2] / "host" / "embed.h"
ICON = Path(__file__).resolve().parents[1] / "studio" / "icon.png"


def out_of_date(location):
    if host.studio_app_settings(location) != (sys.executable, str(RECOMP)):
        return True
    built = max(path.stat().st_mtime for path in location.rglob("*"))
    sources = host.studio_sources() + [EMBED_HEADER, ICON]
    return any(source.stat().st_mtime > built for source in sources)


def run(arguments):
    try:
        location = host.studio_app_location()
    except host.Unsupported as problem:
        theme.error(str(problem))
        return 1
    theme.banner("Studio")
    if getattr(arguments, "rebuild", False) or out_of_date(location):
        theme.note("building the app...")
        try:
            host.build_studio_app(location, sys.executable, RECOMP)
        except (OSError, subprocess.CalledProcessError) as problem:
            theme.error("couldn't build the app: %s" % problem)
            return 1
    theme.ok(str(location))
    return host.open_studio(location)


def add_command(commands):
    studio = commands.add_parser("studio", help="the studio: projects, builds, devices and the game in one window")
    studio.add_argument("--rebuild", action="store_true", help="build the app again even if it is up to date")
    studio.set_defaults(handler=run)
