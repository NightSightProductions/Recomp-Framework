"""The interactive menu: `recomp` with no command, on a terminal.

↑/↓ (or k/j) move, Enter picks, q or Esc goes back. Every screen is also a command (`recomp new`, `recomp doctor`
...), so scripts never need the menu.
"""
import argparse
import os
import shlex
import sys
from pathlib import Path

from . import (debug, doctor, gamelog, graphics, host, ide, installation, installer, modules, project,
               studio, switches, theme, workflow)

UP, DOWN, ENTER, BACK = "up", "down", "enter", "back"

HIDE_CURSOR = "\033[?25l"
SHOW_CURSOR = "\033[?25h"
CLEAR_SCREEN = "\033[2J\033[H"
CLEAR_TO_END = "\033[J"


def interactive():
    """Whether a menu can run: keys come from, and the screen is, a terminal."""
    return sys.stdin.isatty() and sys.stdout.isatty()


# ---------- keys ----------

def read_key():
    """One key press as UP, DOWN, ENTER, BACK or the character typed."""
    key = host.read_raw_key()
    if key in (b"\x1b[A", b"\x1bOA"):
        return UP
    if key in (b"\x1b[B", b"\x1bOB"):
        return DOWN
    if key == b"\x1b":   # Esc alone
        return BACK
    if key.startswith(b"\x1b"):   # another key's escape sequence
        return ""
    if key in (b"\r", b"\n"):
        return ENTER
    if key in (b"q", b"Q", b"\x03", b"\x04"):   # q, Ctrl-C, Ctrl-D
        return BACK
    if key == b"k":
        return UP
    if key == b"j":
        return DOWN
    return key.decode(errors="replace")


# ---------- screens ----------

def screen(subtitle):
    """Start a fresh screen with the banner."""
    sys.stdout.write(CLEAR_SCREEN)
    theme.banner(subtitle)


def choose(options, heading=None, selected=0):
    """A list to pick from: options are (label, description) pairs. Returns the index picked, or None for back."""
    if heading:
        theme.kicker(heading)
    sys.stdout.write(HIDE_CURSOR)
    try:
        while True:
            _draw_options(options, selected)
            key = read_key()
            if key == UP:
                selected = (selected - 1) % len(options)
            elif key == DOWN:
                selected = (selected + 1) % len(options)
            elif key == ENTER:
                return selected
            elif key == BACK:
                return None
            elif key.isdigit() and 1 <= int(key) <= len(options):
                return int(key) - 1
            sys.stdout.write("\033[%dF" % len(options))   # back to the first option, to draw the list again
    finally:
        sys.stdout.write(SHOW_CURSOR)
        sys.stdout.flush()


def _draw_options(options, selected):
    label_width = max(len(label) for label, _ in options)
    for index, (label, description) in enumerate(options):
        padded = label.ljust(label_width)
        if index == selected:   # the site's active item: bright text, marked in the primary colour
            line = theme.paint("▸ ", theme.PRIMARY, bold=True) + theme.paint(padded, theme.TEXT, bold=True)
            line += "  " + theme.paint(description, theme.ACCENT)
        else:
            line = "  " + theme.paint(padded, theme.MUTED) + "  " + theme.paint(description, theme.MUTED)
        sys.stdout.write("\r  " + line + "\033[K\n")
    sys.stdout.flush()


def ask(question, default=""):
    """A line of text; Enter alone keeps the default."""
    hint = theme.paint(" [%s]" % default, theme.MUTED) if default else ""
    try:
        answer = input("  " + theme.paint(question, theme.TEXT, bold=True) + hint + theme.paint(" › ", theme.PRIMARY))
    except EOFError:
        return default
    return answer.strip() or default


def ask_path(question, default=""):
    """A path, typed or dragged in from Finder (Terminal quotes it or escapes its spaces)."""
    answer = ask(question, default)
    if not answer:
        return ""
    try:
        parts = shlex.split(answer)
    except ValueError:
        parts = [answer]
    return os.path.expanduser(parts[0] if len(parts) == 1 else answer)


def wait_for_enter():
    print()
    theme.note("Press Enter to go back to the menu")
    while read_key() not in (ENTER, BACK):
        pass


# ---------- the menu's pages ----------

def new_project_page():
    screen("New project")
    theme.kicker("The game")
    theme.note("Drag the game's executable (or a Mac game's .app) here, or press Enter to choose a target instead.")
    game_path = ask_path("Game")
    game = None
    target = None
    if game_path:
        try:
            game = project.read_game(game_path, None)
        except (project.ProjectError, OSError) as problem:
            print()
            theme.error(str(problem))
            wait_for_enter()
            return
        print()
        theme.item("target", game.target)
        theme.item("executable", game.executable)
        theme.item("Steam app ID", str(game.steam_app_id) if game.steam_app_id else "not found")
        print()
    else:
        print()
        names = sorted(project.TARGETS)
        picked = choose([(name, project.TARGETS[name]) for name in names], "Target")
        if picked is None:
            return
        target = names[picked]
        print()

    theme.kicker("The project")
    default_name = (game.steam_folder if game and game.steam_folder else "") or "My Game"
    name = ask("Name", default_name)
    default_folder = str(Path.home() / (project.identifier(name) + "-Recomp"))
    folder = ask_path("Folder", default_folder)
    print()
    framework_choices = [("submodule", "the framework as a git submodule (what a project ships with)"),
                         ("link", "a link to this framework checkout (to work on both together)")]
    picked = choose(framework_choices, "Framework")
    if picked is None:
        return
    print()
    if choose([("Create", folder), ("Cancel", "")], "Ready") != 0:
        return

    screen("New project")
    project.make_project(folder, name, target, game_path or None, None, framework_choices[picked][0], None)
    wait_for_enter()


def project_folder():
    """The project around the current folder, or one the user names; None to go back."""
    try:
        return workflow.find_project(None)
    except workflow.WorkflowError:
        pass
    theme.note("Not inside a project. Drag its folder here (the one with recomp.json).")
    folder = ask_path("Project")
    if not folder:
        return None
    try:
        return workflow.find_project(folder)
    except workflow.WorkflowError as problem:
        theme.error(str(problem))
        wait_for_enter()
        return None


def choose_graphics(folder, for_build):
    """The renderer to build or start the project with, as --graphics takes it ("" for the project's default);
    None to go back. Starting a choice that isn't built yet fails with a message saying so, so every choice is
    offered both times."""
    try:
        listed = graphics.describe(folder)
    except (graphics.GraphicsError, OSError, ValueError) as problem:
        theme.error(str(problem))
        wait_for_enter()
        return None
    options = [(entry["label"], "built" if entry["built"] else "not built") for entry in listed]
    picked = choose(options, "Graphics")
    if picked is None:
        return None
    entry = listed[picked]
    if entry["name"] == graphics.DEFAULT:
        return ""
    print()
    if entry["about"]:
        theme.note(entry["about"])
    if for_build or not entry["needs_path"]:
        return entry["name"]
    path = ask_path("Its file")
    if not path:
        return None
    return entry["name"] + "=" + path


def run_step(title, step):
    """A workflow step on its own screen, with its errors shown instead of ending the menu."""
    screen(title)
    try:
        step()
    except (workflow.WorkflowError, graphics.GraphicsError, host.Unsupported, OSError, ValueError,
            KeyError) as problem:
        theme.error(str(problem))
    wait_for_enter()


def build_page():
    screen("Build")
    folder = project_folder()
    if folder is None:
        return
    theme.note("The game's folder, or Enter to let the project's build script find it in the Steam library.")
    game = ask_path("Game folder")
    print()
    wanted_graphics = choose_graphics(folder, for_build=True)
    if wanted_graphics is None:
        return
    run_step("Build", lambda: workflow.build(folder, game or None, wanted_graphics or None))


def run_page():
    screen("Run")
    folder = project_folder()
    if folder is None:
        return
    ways = [("Here", "in this window, with the game's log shown as it runs"),
            ("As an app", "opened as from the desktop; the log goes to the game's log file")]
    picked = choose(ways, "Start the game")
    if picked is None:
        return
    print()
    wanted_graphics = choose_graphics(folder, for_build=False)
    if wanted_graphics is None:
        return
    print()
    huds = [("Off", ""),
            ("On", "macOS's Metal performance HUD over the game"),
            ("Full", "the HUD with every element it has: graphs, memory, shaders, the time of each pass")]
    hud_picked = choose(huds, "Metal HUD")
    if hud_picked is None:
        return
    hud = (graphics.HUD_OFF, graphics.HUD_ON, graphics.HUD_FULL)[hud_picked]
    run_step("Run", lambda: workflow.run(folder, [], detach=picked == 1, wanted_graphics=wanted_graphics or None,
                                         hud=hud))


def describe_module(dll):
    """A game DLL's line in the list: its state, and what Enter does with it."""
    if dll["change"] == "add":
        hint = "Enter translates it with the game"
    elif dll["change"] == "remove":
        hint = "Enter takes it out again"
    else:
        hint = dll["problem"]
    return "%s · %s" % (dll["state"], hint)


def change_module(folder, dll):
    """Add the DLL to the project's modules, or remove it, whichever it can take. False after an error, which is
    left on the screen."""
    try:
        if dll["change"] == "add":
            modules.add(folder, [dll["name"]])
        elif dll["change"] == "remove":
            modules.remove(folder, [dll["name"]])
        else:
            raise modules.ModuleError("%s can't be translated: %s" % (dll["file"], dll["problem"]))
    except (modules.ModuleError, OSError) as problem:
        print()
        theme.error(str(problem))
        return False
    return True


def modules_page():
    """The game's own DLLs (recomp modules): the list with each one's state; Enter on one adds or removes it."""
    screen("Game DLLs")
    folder = project_folder()
    if folder is None:
        return
    selected = 0
    while True:
        screen("Game DLLs")
        try:
            dlls = modules.describe(folder)
        except (modules.ModuleError, workflow.WorkflowError, OSError, ValueError) as problem:
            theme.error(str(problem))
            wait_for_enter()
            return
        if not dlls:
            theme.note("The game imports no DLLs from its own folder.")
            wait_for_enter()
            return
        theme.note("The DLLs the game imports from its own folder. A call into one that isn't translated does nothing.")
        theme.note("A change here is picked up by the next build.")
        print()
        selected = choose([(dll["file"], describe_module(dll)) for dll in dlls], "Game DLLs", selected)
        if selected is None:
            return
        if not change_module(folder, dlls[selected]):
            wait_for_enter()


def log_page():
    screen("Log")
    folder = project_folder()
    if folder is None:
        return
    sessions = [("Latest session", "follows the log as the game writes it (Ctrl-C to come back)")]
    sessions += [(name, "") for name in ("The session before", "2 sessions before", "3 sessions before",
                                          "4 sessions before")]
    picked = choose(sessions, "The game's log")
    if picked is None:
        return
    arguments = argparse.Namespace(project=str(folder), previous=picked, follow=picked == 0)
    run_step("Log", lambda: gamelog.run(arguments))


def check_page():
    screen("Check")
    folder = project_folder()
    if folder is None:
        return
    kinds = [("Compile", "the project still compiles with this framework"),
             ("Launch", "also build and start the game, if it's installed")]
    picked = choose(kinds, "Check")
    if picked is None:
        return
    run_step("Check", lambda: workflow.check(folder, launch=picked == 1))


def ide_page():
    screen("Editor setup")
    folder = project_folder()
    if folder is None:
        return
    sys.stdout.write(CLEAR_SCREEN)   # ide prints its own banner
    ide.run(argparse.Namespace(project=str(folder)))
    wait_for_enter()


def debug_page():
    screen("Debug")
    folder = project_folder()
    if folder is None:
        return
    tools = [("Where", "a guest address's C, or a C line's guest function"),
             ("Crash", "run the game under lldb until it faults, and show where"),
             ("Switches", "the runtime's RT_* debug switches for this project's target, explained")]
    picked = choose(tools, "Debug")
    if picked is None:
        return
    if picked == 0:
        print()
        location = ask("Address or code_NNNN.c:LINE")
        if location:
            run_step("Where", lambda: debug.where(folder, location))
    elif picked == 1:
        run_step("Crash", lambda: debug.crash(folder, []))
    else:
        print()
        text = ask("Only those about (Enter for all)")
        sys.stdout.write(CLEAR_SCREEN)   # switches prints its own banner
        switches.run(argparse.Namespace(project=str(folder), target=None, all=False, filter=text or None,
                                        json=False))
        wait_for_enter()


def doctor_page():
    sys.stdout.write(CLEAR_SCREEN)   # doctor prints its own banner
    doctor.run(None)
    wait_for_enter()


def targets_page():
    screen("Targets")
    for name, description in project.TARGETS.items():
        print("  " + theme.tag(name) + "  " + description)
    wait_for_enter()


def install_page():
    screen("Install")
    installer.run(None, banner=False)
    wait_for_enter()


def help_page(usage):
    screen("Commands")
    theme.note("Everything in the menu is also a command, for scripts and for typing directly:")
    print()
    print(usage)
    wait_for_enter()


def run(usage):
    pages = [
        ("New project", "set up a recomp project from a game", new_project_page),
        ("Build", "translate, compile and package a project's app", build_page),
        ("Run", "start the app a project built", run_page),
        ("Game DLLs", "the game's own DLLs (SDL2.dll...) that are translated with it (win64)", modules_page),
        ("Log", "the log a project's game wrote when it last ran as an app", log_page),
        ("Check", "check a project against this framework", check_page),
        ("Debug", "find guest addresses in the C; catch a crash; debug switches", debug_page),
        ("Editor", "set a project up for VS Code, CLion, clangd...", ide_page),
        ("Doctor", "check that this computer can build recomps", doctor_page),
        ("Targets", "the platforms the framework recompiles from", targets_page),
        ("SDK", "this SDK's checkout, and the framework each project uses",
         lambda: run_step("SDK", lambda: installation.run(None))),
        ("Studio", "projects, builds, devices and the running game in one window",
         lambda: run_step("Studio", lambda: studio.run(None))),
        ("Install", "add the `recomp` command to your shell", install_page),
        ("Commands", "the same tools as typed commands", lambda: help_page(usage)),
        ("Quit", "", None),
    ]
    selected = 0
    try:
        while True:
            screen("Recompile games to native Apple Silicon")
            theme.note("↑/↓ move · Enter select · q quit")
            print()
            picked = choose([(label, description) for label, description, _ in pages], selected=selected)
            if picked is None or pages[picked][2] is None:
                break
            selected = picked
            pages[picked][2]()
    except KeyboardInterrupt:
        pass
    sys.stdout.write(SHOW_CURSOR)
    print()
    return 0
