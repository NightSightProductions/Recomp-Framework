"""What the SDK does differently on each host OS, in one place.

The framework builds on macOS today; Windows and Linux hosts come later.
Everything else in tools/sdk goes through here for: reading a key press, the built app and how to start it, the
debugger, opening files, the doctor's tools, and where `recomp install` puts the command. A new host adds its branch
to each function; until then a function says plainly that the host isn't supported yet.
"""
import os
import platform
import shutil
import subprocess
import sys
from pathlib import Path

NAME = {"Darwin": "macos", "Windows": "windows", "Linux": "linux"}.get(platform.system(), platform.system().lower())
MACOS = NAME == "macos"
WINDOWS = NAME == "windows"


class Unsupported(Exception):
    """Something the SDK can't do on this host yet."""


# ---------- key presses (the menu) ----------

def read_raw_key():
    """One key press as bytes, without waiting for Enter: an arrow key comes back as its whole escape sequence."""
    if WINDOWS:
        import msvcrt
        key = msvcrt.getch()
        if key in (b"\x00", b"\xe0"):   # arrow keys: a prefix, then H (up) or P (down)
            return {b"H": b"\x1b[A", b"P": b"\x1b[B"}.get(msvcrt.getch(), b"")
        return key
    import select
    import termios
    import tty
    descriptor = sys.stdin.fileno()
    saved = termios.tcgetattr(descriptor)
    try:
        tty.setraw(descriptor)
        key = os.read(descriptor, 1)
        # an arrow key sends Esc [ A at once: read what is already waiting, without blocking for a lone Esc
        while key.startswith(b"\x1b") and select.select([descriptor], [], [], 0.03)[0]:
            key += os.read(descriptor, 1)
        return key
    finally:
        termios.tcsetattr(descriptor, termios.TCSADRAIN, saved)


# ---------- the built app ----------

def built_app(project, folder="build"):
    """The newest app the project's build made in this build folder of it."""
    build = Path(project) / folder
    if MACOS:
        apps = sorted(build.glob("*.app"), key=lambda app: app.stat().st_mtime, reverse=True)
        if not apps:
            raise FileNotFoundError("no app in %s yet: build the project first" % build)
        return apps[0]
    raise Unsupported("running a built game on %s isn't supported yet" % NAME)


def ios_bundle_id(app):
    """An iOS app's bundle ID (its Info.plist is at the top of the app, not in Contents/)."""
    import plistlib
    return plistlib.loads((app / "Info.plist").read_bytes())["CFBundleIdentifier"]


def ios_executable_name(app):
    """The name of an iOS app's program: the process name a profiler attaches to."""
    import plistlib
    return plistlib.loads((app / "Info.plist").read_bytes())["CFBundleExecutable"]


def run_in_ios_simulator(app, arguments, environment=None, simulator="booted"):
    """Install an app built for the iOS Simulator into a simulator (by default the one that is running; a named one
    that is shut down is started first) and start it there, its output on this terminal. The environment variables
    are added to the app's."""
    if not MACOS:
        raise Unsupported("the iOS Simulator only runs on a Mac")
    if simulator != "booted":
        # "already booted" is an error status from simctl too, so its status isn't checked; the install says
        subprocess.run(["xcrun", "simctl", "boot", simulator], capture_output=True)
        subprocess.run(["open", "-a", "Simulator"])
    installed = subprocess.run(["xcrun", "simctl", "install", simulator, str(app)])
    if installed.returncode != 0:
        if simulator == "booted":
            raise Unsupported('no iOS simulator is running: start one first (xcrun simctl boot "iPhone 17", or '
                              "open Xcode's Simulator app), or name one with --device")
        raise Unsupported("couldn't install into the simulator %s (see above)" % simulator)
    # simctl hands the app the variables it finds here with this prefix
    for_app = {"SIMCTL_CHILD_" + name: value for name, value in (environment or {}).items()}
    command = ["xcrun", "simctl", "launch", "--console-pty", "--terminate-running-process", simulator,
               ios_bundle_id(app)]
    return subprocess.run(command + arguments, env=dict(os.environ, **for_app)).returncode


def run_on_ios_device(app, device, arguments, environment=None):
    """Install an app built for iOS on a paired iPhone or iPad (by its UDID) and start it there, its output on this
    terminal until it ends. The app has to be signed for the device (docs/ios.md)."""
    if not MACOS:
        raise Unsupported("iOS devices can only be used from a Mac")
    installed = subprocess.run(["xcrun", "devicectl", "device", "install", "app", "--device", device, str(app)])
    if installed.returncode != 0:
        raise Unsupported("couldn't install %s on the device (see above). A device only takes an app signed for "
                          "it: IOS_SIGN and IOS_PROFILE in docs/ios.md" % app.name)
    # devicectl hands the app the variables it finds here with this prefix
    for_app = {"DEVICECTL_CHILD_" + name: value for name, value in (environment or {}).items()}
    command = ["xcrun", "devicectl", "device", "process", "launch", "--device", device, "--terminate-existing",
               "--console", ios_bundle_id(app)]
    return subprocess.run(command + arguments, env=dict(os.environ, **for_app)).returncode


def app_executable(app):
    """The program inside the app, to run in the terminal or a debugger."""
    if MACOS:
        import plistlib
        info = plistlib.loads((app / "Contents" / "Info.plist").read_bytes())
        return app / "Contents" / "MacOS" / info["CFBundleExecutable"]
    return app


def open_app(app, arguments, environment=None):
    """Start the app the way the desktop would (its output goes to the game's log file, not the terminal), with
    these environment variables added to the desktop's."""
    if MACOS:
        command = ["open", str(app)]
        for name, value in (environment or {}).items():
            command += ["--env", "%s=%s" % (name, value)]
        command += ["--args"] + arguments if arguments else []
        return subprocess.run(command).returncode
    raise Unsupported("opening a built game on %s isn't supported yet" % NAME)


# Editors recomp ide sets a project up for (compile_commands.json, or for Xcode its own project): the name each
# host's desktop knows it by, and its command.
EDITORS = [("Visual Studio Code", "code"), ("Cursor", "cursor"), ("Windsurf", "windsurf"), ("VSCodium", "codium"),
           ("Zed", "zed"), ("CLion", "clion"), ("Sublime Text", "subl"), ("Xcode", "xed")]


def installed_editors():
    """The names of the EDITORS on this computer."""
    found = []
    for name, command in EDITORS:
        if MACOS:
            folders = [Path("/Applications"), Path.home() / "Applications"]
            present = any((folder / (name + ".app")).is_dir() for folder in folders)
        else:
            present = shutil.which(command) is not None
        if present:
            found.append(name)
    return found


def open_in_editor(name, folder):
    """Opens folder in the editor called name (one of EDITORS), without waiting for it. (For Xcode, folder is the
    project's .xcodeproj.)"""
    commands = dict(EDITORS)
    if name not in commands:
        raise ValueError("unknown editor %r: one of %s" % (name, ", ".join(commands)))
    if MACOS:
        subprocess.run(["open", "-a", name, str(folder)], check=True)
    else:
        subprocess.Popen([commands[name], str(folder)])


def game_log_folder():
    """Where a game's runtime writes its log when it runs as an app."""
    if MACOS:
        return Path.home() / "Library" / "Logs"
    raise Unsupported("game logs on %s aren't supported yet" % NAME)


def debugger_command(executable, arguments):
    """A command that runs the program until it faults, prints a backtrace and quits; lldb where there is one."""
    if shutil.which("lldb"):
        # -k: run only when the process stops on a crash; --batch would otherwise wait at lldb's prompt
        return ["lldb", "--batch", "-o", "process handle SIGBUS -s true -p false",
                "-o", "process handle SIGSEGV -s true -p false", "-o", "run",
                "-k", "bt 16", "-k", "process kill", "-k", "quit",
                "--", str(executable)] + arguments
    raise Unsupported("no lldb on this %s machine" % NAME)


# ---------- the doctor ----------

def required_tools():
    """(command, why) for the tools a build needs on this host."""
    common = [("clang", "compiles the runtime and the translated game"), ("make", "runs the build rules"),
              ("git", "the framework is a submodule of each project"), ("python3", "runs the translators")]
    if MACOS:
        return common + [("codesign", "signs the app")]
    return common


def platform_problem():
    """Why this host can't build recomps, or None."""
    if not MACOS:
        return "the framework builds on macOS for now; %s hosts are planned" % NAME
    if platform.machine() != "arm64":
        return "%s: the framework builds for Apple Silicon (arm64) Macs" % platform.machine()
    return None


def platform_description():
    if MACOS:
        return "Apple Silicon (%s), macOS %s" % (platform.machine(), platform.mac_ver()[0])
    return "%s %s (%s)" % (NAME, platform.release(), platform.machine())


def optional_checks():
    """(name, present, what it gives, what happens without it) for this host's optional tools."""
    if MACOS:
        metal = subprocess.run(["xcrun", "-sdk", "macosx", "-f", "metal"], capture_output=True).returncode == 0
        return [("metal", metal, "precompiled shaders (Metal Toolchain)",
                 "shaders are compiled at the game's first launch instead")]
    return []


def install_hint():
    if MACOS:
        return "Install Apple's Command Line Tools: xcode-select --install"
    return "Install it with your system's package manager"


# ---------- recomp install ----------

def command_folder():
    """Where `recomp install` puts the command: a folder that needs no administrator rights."""
    if WINDOWS:
        return Path(os.environ.get("LOCALAPPDATA", Path.home() / "AppData" / "Local")) / "Programs" / "recomp"
    return Path.home() / ".local" / "bin"


def path_hint(folder):
    """How to add folder to PATH in this host's usual shell."""
    if WINDOWS:
        return 'setx PATH "%%PATH%%;%s"' % folder
    shell = Path(os.environ.get("SHELL", "/bin/zsh")).name
    profile = {"zsh": "~/.zshrc", "bash": "~/.bashrc", "fish": "~/.config/fish/config.fish"}.get(shell, "~/.profile")
    if shell == "fish":
        return "fish_add_path %s" % folder
    return "echo 'export PATH=\"%s:$PATH\"' >> %s" % (folder, profile)


def write_command(folder, script):
    """The `recomp` command in folder, running script: a link, or on Windows a .cmd that starts Python."""
    folder.mkdir(parents=True, exist_ok=True)
    if WINDOWS:
        command = folder / "recomp.cmd"
        command.write_text('@python "%s" %%*\r\n' % script)
        return command
    command = folder / "recomp"
    if command.is_symlink():
        command.unlink()
    elif command.exists():
        raise FileExistsError("%s already exists and isn't a link from an earlier install; not replacing it"
                              % command)
    command.symlink_to(script)
    return command


# ---------- the studio (recomp studio) ----------

def data_folder():
    """Where the SDK keeps its own settings, such as the studio's list of projects."""
    if MACOS:
        return Path.home() / "Library" / "Application Support" / "NightSight Recomp SDK"
    if WINDOWS:
        return Path(os.environ.get("APPDATA", Path.home() / "AppData" / "Roaming")) / "NightSight Recomp SDK"
    return Path(os.environ.get("XDG_CONFIG_HOME", Path.home() / ".config")) / "nightsight-recomp-sdk"


def studio_app_location():
    """Where `recomp studio` puts the studio's app: a folder the desktop's search and launcher look in, that needs no
    administrator rights. On Windows and Linux (experimental) it is a folder with the program and its fonts."""
    if MACOS:
        return Path.home() / "Applications" / "Recomp Studio.app"
    if WINDOWS:
        local = Path(os.environ.get("LOCALAPPDATA", Path.home() / "AppData" / "Local"))
        return local / "Programs" / "Recomp Studio"
    data = Path(os.environ.get("XDG_DATA_HOME", Path.home() / ".local" / "share"))
    return data / "recomp-studio"


# Beside the studio's program on Windows and Linux: the Python and recomp.py it was built to start (a Mac app keeps
# them in its Info.plist).
STUDIO_SETTINGS_FILE = "studio-build.json"


STUDIO_FOLDER = Path(__file__).resolve().parents[1] / "studio"


def studio_sources():
    """The studio's sources (tools/studio/, shared by every OS, and its OS-specific folders), for knowing when its
    app is out of date."""
    return sorted(path for path in STUDIO_FOLDER.rglob("*")
                  if path.is_file() and (path.suffix in (".cpp", ".h", ".mm") or path.name == "Makefile"))


def build_studio_app(location, python, script):
    """Builds the studio with its Makefile (Dear ImGui on SDL3) and puts it, with its fonts, into the app at
    location, set to start script with python."""
    output = Path(__file__).resolve().parents[2] / "build" / "studio"
    jobs = str(os.cpu_count() or 4)
    # forward slashes: the paths become C strings, where a Windows backslash would start an escape
    subprocess.run(["make", "-C", str(STUDIO_FOLDER), "-j" + jobs, "OUT=%s" % output.as_posix(),
                    "PYTHON=%s" % Path(python).as_posix(), "SCRIPT=%s" % Path(script).as_posix()], check=True)
    if not MACOS:
        install_studio_folder(output, location, python, script)
        return
    executable = location / "Contents" / "MacOS" / "recomp-studio"
    resources = location / "Contents" / "Resources"
    executable.parent.mkdir(parents=True, exist_ok=True)
    resources.mkdir(parents=True, exist_ok=True)
    shutil.copy2(output / "recomp-studio", executable)
    for font in output.glob("*.ttf"):
        shutil.copy2(font, resources / font.name)
    write_app_bundle(location, "Recomp Studio", "com.nightsightproductions.recomp-studio", executable.name, python,
                     script)


def install_studio_folder(output, location, python, script):
    """Windows and Linux (experimental): the studio's program and fonts in a folder of their own, with the settings
    it was built with; on Linux also a launcher entry for the desktop's application menu."""
    import json
    program = "recomp-studio.exe" if WINDOWS else "recomp-studio"
    location.mkdir(parents=True, exist_ok=True)
    shutil.copy2(output / program, location / program)
    for font in output.glob("*.ttf"):
        shutil.copy2(font, location / font.name)
    shutil.copy2(STUDIO_FOLDER / "icon.png", location / "icon.png")
    settings = {"python": str(python), "script": str(script)}
    (location / STUDIO_SETTINGS_FILE).write_text(json.dumps(settings, indent=2))
    if not WINDOWS:
        applications = Path(os.environ.get("XDG_DATA_HOME", Path.home() / ".local" / "share")) / "applications"
        applications.mkdir(parents=True, exist_ok=True)
        entry = ["[Desktop Entry]", "Type=Application", "Name=Recomp Studio",
                 "Exec=\"%s\"" % (location / program), "Icon=%s" % (location / "icon.png"), "Categories=Development;"]
        (applications / "recomp-studio.desktop").write_text("\n".join(entry) + "\n")


def open_studio(location):
    """Starts the studio's app without waiting for it."""
    if MACOS:
        return open_app(location, [])
    program = location / ("recomp-studio.exe" if WINDOWS else "recomp-studio")
    subprocess.Popen([str(program)], cwd=str(location), start_new_session=True)
    return 0


def write_app_bundle(location, name, bundle_id, executable_name, python, script):
    """The rest of an app around its executable: Info.plist (with RecompPython and RecompScript), the SDK's icon
    and an ad-hoc signature."""
    import plistlib
    info = {
        "CFBundleName": name,
        "CFBundleDisplayName": name,
        "CFBundleIdentifier": bundle_id,
        "CFBundleExecutable": executable_name,
        "CFBundlePackageType": "APPL",
        "CFBundleShortVersionString": "1.0",
        "LSMinimumSystemVersion": "12.0",
        "NSHighResolutionCapable": True,
        "NSDocumentsFolderUsageDescription": "Your recomp projects may be in Documents.",
        "NSDesktopFolderUsageDescription": "Your recomp projects may be on the Desktop.",
        # a connected iPhone or iPad's screen, shown in the viewport, counts as a camera
        "NSCameraUsageDescription": "The studio shows a connected iPhone or iPad's screen in its viewport.",
        "RecompPython": str(python),
        "RecompScript": str(script),
    }
    make_icns(STUDIO_FOLDER / "icon.png",
              location / "Contents" / "Resources" / "AppIcon.icns")
    info["CFBundleIconFile"] = "AppIcon"
    (location / "Contents" / "Info.plist").write_bytes(plistlib.dumps(info))
    subprocess.run(["codesign", "--force", "--sign", "-", str(location)], check=True, capture_output=True)


def make_icns(png, icns):
    """A macOS icon file from a square PNG: each size the system asks for, made with sips, packed by iconutil."""
    import tempfile
    with tempfile.TemporaryDirectory() as folder:
        iconset = Path(folder) / "AppIcon.iconset"
        iconset.mkdir()
        for size in (16, 32, 128, 256, 512):
            for scale in (1, 2):
                name = "icon_%dx%d%s.png" % (size, size, "@2x" if scale == 2 else "")
                pixels = str(size * scale)
                subprocess.run(["sips", "-z", pixels, pixels, str(png), "--out", str(iconset / name)],
                               check=True, capture_output=True)
        icns.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(["iconutil", "-c", "icns", str(iconset), "-o", str(icns)], check=True)


def studio_app_settings(location):
    """The Python and recomp.py the app at location starts, or None when it isn't there."""
    if MACOS:
        import plistlib
        try:
            info = plistlib.loads((location / "Contents" / "Info.plist").read_bytes())
        except (OSError, plistlib.InvalidFileException):
            return None
        return info.get("RecompPython"), info.get("RecompScript")
    import json
    try:
        settings = json.loads((location / STUDIO_SETTINGS_FILE).read_text())
    except (OSError, ValueError):
        return None
    return settings.get("python"), settings.get("script")


def reveal(path):
    """Show a file or folder in the system's file manager."""
    if MACOS:
        subprocess.run(["open", "-R", str(path)])
    elif WINDOWS:
        subprocess.run(["explorer", "/select,", str(path)])
    else:
        subprocess.run(["xdg-open", str(Path(path).parent)])


# ---------- traces (recomp trace) ----------

# The kinds of trace `recomp trace` records, and each one's Instruments template on macOS.
TRACE_TEMPLATES = {
    "cpu": "Time Profiler",
    "gpu": "Metal System Trace",
    "memory": "Allocations",
    "system": "System Trace",
}


def running_processes(executable):
    """The process ids running this executable (its full path), oldest first."""
    if MACOS or not WINDOWS:
        found = subprocess.run(["pgrep", "-f", "-o", str(executable)], capture_output=True, text=True)
        return [int(pid) for pid in found.stdout.split()]
    raise Unsupported("finding a running game on %s isn't supported yet" % NAME)


def record_trace(process, kind, seconds, output, device=None):
    """Records a trace of a running process (its pid, or on a device its name) for some seconds into output; the
    command's own output shows. device: an iPhone, iPad or simulator's UDID, else this computer."""
    if not MACOS:
        raise Unsupported("traces on %s aren't supported yet" % NAME)
    command = ["xcrun", "xctrace", "record", "--template", TRACE_TEMPLATES[kind], "--attach", str(process),
               "--time-limit", "%ds" % seconds, "--output", str(output)]
    if device:
        command += ["--device", device]
    return subprocess.run(command).returncode


def open_trace(path):
    """Opens a recorded trace in the system's profiler (Instruments)."""
    if MACOS:
        subprocess.run(["open", str(path)])
    else:
        raise Unsupported("opening a trace on %s isn't supported yet" % NAME)
