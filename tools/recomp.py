#!/usr/bin/env python3
"""The Recomp-Framework SDK's command line.

usage:
  tools/recomp.py            the menu (on a terminal): every command below, picked with the arrow keys
  tools/recomp.py new <path> --game <exe or .app> [--name "My Game"] [--bundle-id com.you.mygame-recomp]
                             [--framework submodule|link] [--framework-url URL]
  tools/recomp.py new <path> --target win64|win32|mac32 [...]   (without the game: fill in the names later)
  tools/recomp.py build [game folder]       in a project: translate, compile and package the app (scripts/build.sh)
  tools/recomp.py run [--open] [-- args]    start the app it built (--open: as from Finder)
  tools/recomp.py graphics                  the renderers the project can use (DXVK, its own, a library of yours...)
  tools/recomp.py modules [add|remove NAME] the game's own DLLs (SDL2.dll...) that are translated with it (win64)
  tools/recomp.py build|run --graphics NAME[=FILE]   build or start it with one of them
  tools/recomp.py run --hud | --full-hud    start it with macOS's Metal performance HUD (or all of its elements)
  tools/recomp.py check [--launch]          the framework's recomp check on the project (its committed main branch)
  tools/recomp.py ide                       compile_commands.json and VS Code tasks, for the editor of your choice
  tools/recomp.py ide --open [EDITOR]       open the project in an editor, set up for it first if it isn't yet
  tools/recomp.py ide --editors [--json]    the editors --open can use on this computer
  tools/recomp.py where <0x140001000 | code_0003.c:120>   a guest address's C, or a C line's guest function
  tools/recomp.py log [-f] [--previous N]   the log the game wrote when it ran as an app (-f: as it grows)
  tools/recomp.py crash [-- args]           run the app under a debugger until it faults; a guest backtrace
  tools/recomp.py switches [TEXT] [--target T | --all]   the runtimes' RT_* debug switches, explained
  tools/recomp.py trace [cpu|gpu|memory|system] [--seconds N] [--device ID]   a profiler's trace of the running game
  tools/recomp.py export [--platform NAME] [--no-build]   build and package the app for players (into export/)
  tools/recomp.py platforms  the platforms the project can be exported for, and why not
                             (these work on the project around the current folder, or -C <folder>)
  tools/recomp.py doctor     is this computer ready to build recomps?
  tools/recomp.py targets    the platforms the framework recompiles from
  tools/recomp.py sdk        this SDK's checkout, and the framework each project uses
  tools/recomp.py settings [key [value] | key --unset]   the default editor, where new projects go
  tools/recomp.py studio     projects, builds, devices, traces and the running game in one window
  tools/recomp.py projects [add|remove PATH] [--json]   the projects the studio lists
  tools/recomp.py devices    the iPhones, iPads and iOS simulators builds can run on (run --device ID)
  tools/recomp.py update [framework | studio --into APP] [--json]   newer versions of the framework and the studio
  tools/recomp.py install [--dir ~/.local/bin]   a `recomp` command for your shell, linked to this checkout

`new` writes a game project: Makefile, src/ (the game's settings for the runtime), the native and patch lists,
scripts/build.sh and recomp.json, with the framework as a git submodule in framework/ (--framework link: a link to
this checkout instead, for working on the framework and a game together). Given the game, it reads the target,
names, Steam folder and app ID and the executable's SHA-256 from it.

Only Python's standard library is used. NO_COLOR=1 turns the colours off.
"""
import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from sdk import (debug, devices, doctor, export, gamelog, graphics, ide, installation, installer,   # noqa: E402
                 menu, modules, platforms, project, projectlist, settings, studio, switches, theme, trace, update,
                 workflow)


def list_targets(arguments):
    theme.banner("Targets")
    for name, description in project.TARGETS.items():
        print("  " + theme.tag(name) + "  " + description)
    return 0


def parse(argv):
    parser = argparse.ArgumentParser(prog=Path(sys.argv[0]).name,
                                     description="NightSight Recomp SDK: set up and check recomp projects on "
                                     "Recomp-Framework.")
    commands = parser.add_subparsers(dest="command")

    new = commands.add_parser("new", help="create a game project")
    new.add_argument("path", help="the project's folder (created; must be empty)")
    new.add_argument("--game", help="the game's executable, or a mac32 game's .app")
    new.add_argument("--target", choices=sorted(project.TARGETS), help="needed only without --game")
    new.add_argument("--name", help='the game\'s name (default: the folder\'s, without "-Recomp")')
    new.add_argument("--bundle-id", help="the app's bundle ID (default com.example.<name>-recomp)")
    new.add_argument("--framework", choices=["submodule", "link"], default="submodule",
                     help="framework/ as a git submodule (default) or a link to this checkout")
    new.add_argument("--framework-url", help="the submodule's URL (default: this checkout's origin)")
    new.set_defaults(handler=project.run)

    build = commands.add_parser("build", help="translate, compile and package the project's app")
    build.add_argument("game", nargs="?", help="the game's folder (default: found by the project's build script)")
    run = commands.add_parser("run", help="start the app the project built")
    run.add_argument("--open", action="store_true", help="open it as from the desktop (its log goes to its log file)")
    run.add_argument("--hud", action="store_true", help="with macOS's Metal performance HUD over the game")
    run.add_argument("--full-hud", action="store_true",
                     help="with the Metal HUD and every element it has (graphs, memory, shaders, pass timing...)")
    run.add_argument("--device", metavar="ID",
                     help="with --platform ios: the iPhone or iPad to install on; with ios-simulator: the simulator "
                          "(default: the one running). `recomp devices` lists them")
    for command in (build, run):
        command.add_argument("--graphics", metavar="NAME[=FILE]",
                             help="with this graphics choice (see `recomp graphics`); a choice with build settings "
                                  "has a build folder of its own")
        command.add_argument("--platform", choices=platforms.ALL, default=platforms.DEFAULT,
                             help="for this platform (default macos; ios and ios-simulator are experimental, "
                                  "see docs/ios.md; windows and linux are planned), in a build folder of its own")
    graphics_choices = commands.add_parser("graphics", help="the renderers the project can be built and run with")
    graphics_choices.add_argument("--json", action="store_true", help="as JSON")
    run.add_argument("game_arguments", nargs=argparse.REMAINDER, help="after --: arguments for the game")
    game_modules = commands.add_parser("modules", help="the game's own DLLs that are translated with it (win64)")
    game_modules.add_argument("action", nargs="?", choices=["list", "add", "remove"], default="list")
    game_modules.add_argument("names", nargs="*", help="the DLLs to add or remove, e.g. sdl2")
    game_modules.add_argument("--json", action="store_true", help="list them as JSON")
    check = commands.add_parser("check", help="the framework's recomp check on the project")
    check.add_argument("--launch", action="store_true", help="also build and start the game, if it's installed")
    editor = commands.add_parser("ide", help="compile_commands.json and VS Code tasks for the project")
    editor.add_argument("--xcode", action="store_true", help="also write an Xcode project (<name>.xcodeproj)")
    editor.add_argument("--open", nargs="?", const="", metavar="EDITOR",
                        help='then open the project in an editor (default: the first one found), e.g. "Zed"')
    editor.add_argument("--editors", action="store_true", help="list the editors --open can use on this computer")
    editor.add_argument("--json", action="store_true", help="with --editors: as JSON")
    where = commands.add_parser("where", help="a guest address's C, or a C line's guest function")
    where.add_argument("location", help="a guest address (hex) or code_NNNN.c:LINE")
    crash = commands.add_parser("crash", help="run the app under a debugger until it faults; show where in the game")
    crash.add_argument("game_arguments", nargs=argparse.REMAINDER, help="after --: arguments for the game")
    log = commands.add_parser("log", help="the log the game wrote when it last ran as an app")
    log.add_argument("--previous", type=int, choices=range(0, 5), default=0, metavar="N",
                     help="the session N before the latest (1-4)")
    log.add_argument("-f", "--follow", action="store_true", help="keep printing what the game adds")
    debug_switches = commands.add_parser("switches", help="the runtimes' RT_* debug switches, explained")
    debug_switches.add_argument("filter", nargs="?", help="only the switches whose name or description has this text")
    debug_switches.add_argument("--target", choices=["win64", "win32", "mac32"],
                                help="one target's (default: the project's, inside one)")
    debug_switches.add_argument("--all", action="store_true", help="every target's, even inside a project")
    debug_switches.add_argument("--json", action="store_true", help="as JSON")
    for command in (build, run, check, editor, where, crash, log, debug_switches, graphics_choices, game_modules):
        command.add_argument("-C", "--project", help="the project's folder (default: the one around this folder)")
        command.set_defaults(handler=workflow.handle)
    editor.set_defaults(handler=ide.run)
    where.set_defaults(handler=debug.handle)
    crash.set_defaults(handler=debug.handle)
    log.set_defaults(handler=gamelog.run)
    debug_switches.set_defaults(handler=switches.run)
    graphics_choices.set_defaults(handler=graphics.run)
    game_modules.set_defaults(handler=modules.run)

    commands.add_parser("doctor", help="check this computer's build tools").set_defaults(handler=doctor.run)
    commands.add_parser("targets", help="list the targets").set_defaults(handler=list_targets)
    commands.add_parser("sdk", help="this SDK's checkout and the framework each project uses").set_defaults(
        handler=installation.run)
    options = commands.add_parser("settings", help="show or change the SDK's settings")
    options.add_argument("key", nargs="?", help="one of: " + ", ".join(settings.KEYS))
    options.add_argument("value", nargs="?", help="its new value")
    options.add_argument("--unset", action="store_true", help="put key back to its default")
    options.set_defaults(handler=settings.run)
    studio.add_command(commands)
    export.add_commands(commands)
    devices.add_command(commands)
    projectlist.add_command(commands)
    trace.add_command(commands)
    update.add_command(commands)
    install = commands.add_parser("install", help="add a `recomp` command to your shell")
    install.add_argument("--dir", help="the folder for the command (default ~/.local/bin)")
    install.set_defaults(handler=installer.run)
    return parser, parser.parse_args(argv)


def main(argv):
    parser, arguments = parse(argv)
    if arguments.command:
        return arguments.handler(arguments)
    if menu.interactive():
        return menu.run(__doc__.split("usage:\n", 1)[1].split("\n\n", 1)[0])
    parser.print_help()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
