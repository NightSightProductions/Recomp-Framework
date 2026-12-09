"""`recomp build`, `recomp run` and `recomp check`: the everyday steps on a project.

A project is the folder with a recomp.json (the one given, or the nearest one above the current folder). The
commands only start the project's own tools: scripts/build.sh, the app it packaged, and the framework's recomp check.
"""
import json
import os
import subprocess
import sys
from pathlib import Path

from . import host, theme

FRAMEWORK = Path(__file__).resolve().parents[2]


class WorkflowError(Exception):
    pass


def is_project(folder):
    """A recomp.json, or (for projects from before it) a Makefile next to a framework/ folder."""
    return (folder / "recomp.json").is_file() or ((folder / "Makefile").is_file() and (folder / "framework").is_dir())


def find_project(start):
    """The project folder: start itself, or the nearest folder above it."""
    folder = Path(start or ".").expanduser().resolve()
    for candidate in [folder, *folder.parents]:
        if is_project(candidate):
            return candidate
    raise WorkflowError("no project (recomp.json, or a Makefile and framework/) in %s or above it" % folder)


def target_from_makefile(project):
    makefile = (project / "Makefile").read_text(errors="replace")
    for target in ("win64", "win32", "mac32"):
        if "/%s/%s.mk" % (target, target) in makefile:
            return target
    return "win64" if "recomp.mk" in makefile else "?"


def describe(project):
    """The project's recomp.json; without one, its folder's name and the target its Makefile includes."""
    path = project / "recomp.json"
    settings = json.loads(path.read_text()) if path.is_file() else {"target": target_from_makefile(project)}
    settings.setdefault("name", project.name)
    return settings


def show_project(project, settings):
    print("  " + theme.paint(settings["name"], theme.TEXT, bold=True) + "  " + theme.tag(settings.get("target", "?")))
    theme.note(str(project))
    print()


def stream(command, folder, extra_environment=None):
    """Run command in folder with its output going straight to the terminal; its exit status. The variables of
    extra_environment are added to this process's environment for it."""
    settings = ["%s=%s" % pair for pair in (extra_environment or {}).items()]
    theme.note("$ " + " ".join(settings + command))
    print()
    sys.stdout.flush()
    try:
        return subprocess.run(command, cwd=folder, env=dict(os.environ, **(extra_environment or {}))).returncode
    except KeyboardInterrupt:
        return 130


def newest_app(project, build_folder="build"):
    try:
        return host.built_app(project, build_folder)
    except FileNotFoundError as missing:
        raise WorkflowError(str(missing))


def show_graphics(choice):
    """Say which graphics choice a command uses, unless it is the project's own."""
    if choice.name != "default":
        theme.note("graphics: %s (%s), in %s/" % (choice.name, choice.label, choice.build_folder))


# ---------- the commands ----------

def warn_about_untranslated_dlls(project):
    """A game that calls into one of its own DLLs that isn't translated usually stops there: say so at the build."""
    from . import modules
    if describe(project).get("target") != "win64":
        return
    left_out = modules.not_translated(project)
    if left_out:
        theme.note("The game imports DLLs from its folder that aren't translated: %s."
                   % ", ".join(dll["file"] for dll in left_out))
        theme.note("Calls into them do nothing. `recomp modules` lists them; `recomp modules add NAME` adds one.")


def framework_ready(project, target):
    """Whether framework/ has the makefile the project's Makefile includes from it (framework/win64/win64.mk); when
    it doesn't, says why and how to fix it. A project from before that layout includes the framework's recomp.mk
    instead: it builds with the framework it has, and isn't checked."""
    from . import installation
    makefile = project / "Makefile"
    if not makefile.is_file():
        return True
    if installation.layout_file(target) not in makefile.read_text(errors="replace"):
        return True
    return not installation.report_layout_problem(project, target)


def show_platform(platform):
    """Say which platform a command is for, unless it is the Mac."""
    from . import platforms
    if platform != platforms.DEFAULT:
        theme.note("platform: %s, %s" % (platform, platforms.EXPERIMENTAL.get(platform, platforms.LABELS[platform])))


def build(project_folder, game_folder, wanted_graphics=None, platform="macos"):
    from . import graphics, platforms
    project = find_project(project_folder)
    settings = describe(project)
    show_project(project, settings)
    if not framework_ready(project, settings.get("target", "?")):
        return 1
    platforms.check(platform, settings.get("target", "?"))
    choice, _ = graphics.pick(project, wanted_graphics, for_build=True)
    show_graphics(choice)
    show_platform(platform)
    script = project / "scripts" / "build.sh"
    if not script.is_file():
        raise WorkflowError("%s has no scripts/build.sh" % project)
    command = [str(script)] + ([str(Path(game_folder).expanduser())] if game_folder else [])
    # the choice's build variables reach every make the script runs through MAKEFLAGS
    flags = platforms.make_flags(graphics.make_flags(choice), choice.build_folder, platform)
    status = stream(command, project, {"MAKEFLAGS": flags} if flags else None)
    print()
    if status == 0:
        print(theme.paint("Built.", theme.PRIMARY, bold=True))
        warn_about_untranslated_dlls(project)
    else:
        theme.error("the build stopped (exit status %d)" % status)
    return status


def run_on_ios(project, choice, platform, game_arguments, environment, device=None):
    """Install and start the app built for an iOS platform: on a paired iPhone or iPad (by its UDID, from `recomp
    devices`), or in a simulator (the one that is running, or the one named)."""
    from . import platforms
    app = newest_app(project, platforms.build_folder(choice.build_folder, platform))
    if platform == "ios":
        if not device:
            raise WorkflowError("name the iPhone or iPad with --device (`recomp devices` lists them)")
        theme.ok("installing %s on %s" % (app.name, device))
        return host.run_on_ios_device(app, device, game_arguments, environment)
    theme.ok("starting %s in the iOS Simulator" % app.name)
    return host.run_in_ios_simulator(app, game_arguments, environment, device or "booted")


def run(project_folder, game_arguments, detach, wanted_graphics=None, hud="", platform="macos", device=None):
    from . import graphics, platforms
    project = find_project(project_folder)
    settings = describe(project)
    show_project(project, settings)
    platforms.check(platform, settings.get("target", "?"))
    choice, path = graphics.pick(project, wanted_graphics)
    show_graphics(choice)
    show_platform(platform)
    environment = graphics.game_environment(choice, path)
    if platform != platforms.DEFAULT:
        return run_on_ios(project, choice, platform, game_arguments, environment, device)
    environment.update(graphics.hud_environment(hud))
    if hud:
        theme.item("Metal HUD", "every element" if hud == graphics.HUD_FULL else "on")
    app = newest_app(project, choice.build_folder)
    if detach:   # as from the desktop: its log goes to the game's log file
        theme.ok("opening %s" % app.name)
        return host.open_app(app, game_arguments, environment)
    executable = host.app_executable(app)
    return stream([str(executable)] + game_arguments, project, environment)


def check(project_folder, launch):
    """The framework's recomp check on this project, against the framework commit it uses (--baseline pinned)."""
    project = find_project(project_folder)
    show_project(project, describe(project))
    command = [sys.executable, str(FRAMEWORK / "tests" / "recomps" / "check.py"), "--recomp", str(project),
               "--baseline", "pinned"]
    if launch:
        command.append("--launch")
    return stream(command, FRAMEWORK)


def handle(arguments):
    """The entry point of the three commands."""
    from . import graphics, platforms
    theme.banner(arguments.command.capitalize())
    try:
        if arguments.command == "build":
            return build(arguments.project, arguments.game, arguments.graphics, arguments.platform)
        if arguments.command == "run":
            game_arguments = [argument for argument in arguments.game_arguments if argument != "--"]
            if arguments.full_hud:
                hud = graphics.HUD_FULL
            elif arguments.hud:
                hud = graphics.HUD_ON
            else:
                hud = graphics.HUD_OFF
            return run(arguments.project, game_arguments, arguments.open, arguments.graphics, hud,
                       arguments.platform, arguments.device)
        return check(arguments.project, arguments.launch)
    except (WorkflowError, graphics.GraphicsError, platforms.PlatformError, host.Unsupported, OSError, ValueError,
            KeyError) as problem:
        theme.error(str(problem))
        return 1
