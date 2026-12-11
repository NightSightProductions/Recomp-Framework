"""`recomp.py new`: a new game project from the templates in tools/sdk/templates.

Placeholders in the templates are @NAME@-style words. What can be read from the game (its target, executable
name, Steam folder and app ID, SHA-256, a mac32 binary's __text range) is read from it when the game is given.
"""
import hashlib
import os
import plistlib
import re
import shutil
import struct
import subprocess
from dataclasses import dataclass
from pathlib import Path

from . import ide, installation, theme, workflow

FRAMEWORK = Path(__file__).resolve().parents[2]
TEMPLATES = Path(__file__).resolve().parent / "templates"
TARGETS = {
    "win64": "64-bit Windows games (PE32+, x86-64)",
    "win32": "32-bit Windows games (PE32, i386)",
    "mac32": "32-bit Intel Mac games (Mach-O, i386)",
}

PE_MACHINE_I386 = 0x14C
PE_MACHINE_AMD64 = 0x8664
MACHO_MAGIC_32 = 0xFEEDFACE
FAT_MAGIC = 0xCAFEBABE
CPU_TYPE_I386 = 7
LC_SEGMENT = 0x1


class ProjectError(Exception):
    pass


@dataclass
class Game:
    """What is known about the game the project recompiles."""
    target: str
    executable: str = ""         # the executable's file name
    steam_folder: str = ""       # its folder in steamapps/common
    game_file: str = ""          # the executable's path inside that folder
    steam_app_id: int = 0
    sha256: str = ""
    app_bundle: str = ""         # mac32: the .app the executable is in
    prefs_domain: str = ""       # mac32: the original app's bundle ID
    text_low: str = "1000"       # mac32: the __text section's range, hex
    text_high: str = "2000"


# ---------- reading the game ----------

def target_of(executable):
    """win64, win32 or mac32 from the executable's header."""
    with open(executable, "rb") as f:
        head = f.read(4096)
    if head[:2] == b"MZ" and len(head) >= 0x40:
        pe_offset = struct.unpack_from("<I", head, 0x3C)[0]
        with open(executable, "rb") as f:
            f.seek(pe_offset)
            signature_and_machine = f.read(6)
        if signature_and_machine[:4] == b"PE\0\0":
            machine = struct.unpack_from("<H", signature_and_machine, 4)[0]
            if machine == PE_MACHINE_AMD64:
                return "win64"
            if machine == PE_MACHINE_I386:
                return "win32"
        raise ProjectError("%s is a Windows executable for a machine the framework doesn't translate" % executable)
    if len(head) >= 8 and struct.unpack_from("<I", head)[0] == MACHO_MAGIC_32:
        if struct.unpack_from("<i", head, 4)[0] == CPU_TYPE_I386:
            return "mac32"
    if len(head) >= 8 and struct.unpack_from(">I", head)[0] == FAT_MAGIC:
        count = struct.unpack_from(">I", head, 4)[0]
        for i in range(min(count, 16)):
            cpu_type = struct.unpack_from(">i", head, 8 + 20 * i)[0]
            if cpu_type == CPU_TYPE_I386:
                return "mac32"
    raise ProjectError("%s is not an executable the framework translates (%s)" % (executable, ", ".join(TARGETS)))


def text_range(binary):
    """A Mach-O i386 binary's __TEXT,__text section as (low, high) hex strings, read from its load commands (a thin
    binary, or the i386 slice of a universal one); None if there is none."""
    with open(binary, "rb") as f:
        data = f.read()
    offset = 0
    if struct.unpack_from(">I", data)[0] == FAT_MAGIC:
        count = struct.unpack_from(">I", data, 4)[0]
        for i in range(count):
            cpu_type, _, slice_offset = struct.unpack_from(">iiI", data, 8 + 20 * i)
            if cpu_type == CPU_TYPE_I386:
                offset = slice_offset
                break
        else:
            return None
    if struct.unpack_from("<I", data, offset)[0] != MACHO_MAGIC_32:
        return None
    command_count = struct.unpack_from("<I", data, offset + 16)[0]
    position = offset + 28   # the 32-bit mach_header's size
    for _ in range(command_count):
        command, size = struct.unpack_from("<II", data, position)
        if command == LC_SEGMENT:
            section_count = struct.unpack_from("<I", data, position + 48)[0]
            for k in range(section_count):
                section = position + 56 + 68 * k   # segment_command is 56 bytes, each section 68
                name = data[section:section + 16].rstrip(b"\0")
                segment = data[section + 16:section + 32].rstrip(b"\0")
                if name == b"__text" and segment == b"__TEXT":
                    address, length = struct.unpack_from("<II", data, section + 32)
                    return "%x" % address, "%x" % (address + length)
        position += size
    return None

def sha256_of(path):
    digest = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def steam_location(path):
    """(steamapps folder, folder in common, path inside it) when path is in a Steam library, else None."""
    parts = Path(path).resolve().parts
    for i in range(len(parts) - 2):
        if parts[i] == "steamapps" and parts[i + 1] == "common":
            steamapps = Path(*parts[:i + 1])
            return steamapps, parts[i + 2], str(Path(*parts[i + 3:]))
    return None


def steam_app_id(steamapps, install_folder):
    """The app ID whose appmanifest installs into steamapps/common/<install_folder>, or 0."""
    for manifest in steamapps.glob("appmanifest_*.acf"):
        text = manifest.read_text(errors="replace")
        folder = re.search(r'"installdir"\s+"([^"]*)"', text)
        app_id = re.search(r'"appid"\s+"(\d+)"', text)
        if folder and app_id and folder.group(1) == install_folder:
            return int(app_id.group(1))
    return 0


def read_game(game_path, target):
    """A Game from the executable (or a mac32 .app) at game_path; target, when given, must match it."""
    path = Path(game_path).expanduser()
    app_bundle = ""
    prefs_domain = ""
    if path.suffix == ".app" and path.is_dir():
        info_path = path / "Contents" / "Info.plist"
        if not info_path.is_file():
            raise ProjectError("%s has no Contents/Info.plist: not a complete app" % path)
        info = plistlib.loads(info_path.read_bytes())
        app_bundle = path.name
        prefs_domain = info.get("CFBundleIdentifier", "")
        path = path / "Contents" / "MacOS" / info["CFBundleExecutable"]
    if not path.is_file():
        raise ProjectError("%s was not found" % path)

    detected = target_of(path)
    if target and target != detected:
        raise ProjectError("%s is a %s executable, not %s" % (path.name, detected, target))
    game = Game(target=detected, executable=path.name, sha256=sha256_of(path))

    if detected == "mac32":
        if not app_bundle:
            bundle = next((parent for parent in path.parents if parent.suffix == ".app"), None)
            if bundle:
                app_bundle = bundle.name
                info = bundle / "Contents" / "Info.plist"
                if info.is_file():
                    prefs_domain = plistlib.loads(info.read_bytes()).get("CFBundleIdentifier", "")
        game.app_bundle = app_bundle or path.name + ".app"
        game.prefs_domain = prefs_domain
        found = text_range(str(path))
        if found:
            game.text_low, game.text_high = found

    location = steam_location(path)
    if location:
        steamapps, folder, inside = location
        game.steam_folder = folder
        game.game_file = inside
        game.steam_app_id = steam_app_id(steamapps, folder)
    return game


# ---------- writing the project ----------

def identifier(name):
    """A name with only letters and digits, for file and binary names."""
    return re.sub(r"[^A-Za-z0-9]", "", name) or "Game"


def placeholders(name, game, bundle_id):
    app_name = identifier(name)
    slug = re.sub(r"[^a-z0-9]+", "-", name.lower()).strip("-") + "-recomp"
    executable = game.executable or (app_name + (".exe" if game.target != "mac32" else ""))
    steam_folder = game.steam_folder or name
    app_bundle = game.app_bundle or app_name + ".app"
    if game.game_file:
        game_file = game.game_file
    elif game.target == "mac32":
        game_file = "%s/Contents/MacOS/%s" % (app_bundle, executable)
    else:
        game_file = executable
    if game.target == "mac32" and game.sha256:
        exe_sha_line = '.exe_sha256 = "%s",   // refuse other builds of the game' % game.sha256
    else:
        exe_sha_line = '// .exe_sha256 = "<shasum -a 256 of the game binary>",   // refuse other builds of the game'
    layout_rows = {
        "win64": "| `native.txt`, `patches.txt` | Guest functions and instructions the project replaces with C |",
        "win32": "| `native.txt`, `patches.txt` | Guest functions and instructions the project replaces with C |",
        "mac32": "| `hle.txt` | Guest functions the project replaces with native ones (`H_<name>` in `src/game32.c`) |",
    }
    return {
        "NAME": name,
        "PROJECT": app_name + "-Recomp",
        "APP_NAME": app_name,
        "SLUG": slug,
        "ENV_PREFIX": app_name.upper(),
        "TARGET": game.target,
        "EXE": executable,
        "EXE_STEM": Path(executable).stem,
        "STEAM_FOLDER": steam_folder,
        "STEAM_APP_ID": str(game.steam_app_id),
        "GAME_FILE": game_file,
        "GAME_SHA256": game.sha256,
        "GAME_IMAGE": "orig.bin" if game.target == "mac32" else "orig.exe",
        "BUNDLE_ID": bundle_id or "com.example." + slug,
        "APP_BUNDLE": app_bundle,
        "PREFS_DOMAIN": game.prefs_domain or "com.example." + app_name,
        "TEXT_LO": game.text_low,
        "TEXT_HI": game.text_high,
        "EXE_SHA_LINE": exe_sha_line,
        "LAYOUT_ROWS": layout_rows[game.target],
        # win32 builds DXVK, FFmpeg and the shader converter with meson, ninja and cmake
        "BUILD_TOOLS": " meson ninja cmake" if game.target == "win32" else "",
    }


def fill(text, values):
    def replace(match):
        return values[match.group(1)]
    return re.sub(r"@([A-Z0-9_]+)@", replace, text)


def copy_template(source_dir, destination, values, written):
    for source in sorted(source_dir.rglob("*")):
        if source.is_dir():
            continue
        relative = source.relative_to(source_dir)
        if relative.name == "gitignore":   # stored without the dot so it doesn't apply inside the framework
            relative = relative.with_name(".gitignore")
        target = destination / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(fill(source.read_text(), values))
        shutil.copymode(source, target)
        written.append(str(relative))


def framework_url():
    try:
        return subprocess.run(["git", "-C", str(FRAMEWORK), "remote", "get-url", "origin"], capture_output=True,
                              text=True, check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return ""


def add_framework(destination, mode, url):
    """framework/: a git submodule (what a project ships with) or a link to this checkout (for working on both)."""
    if mode == "link":
        (destination / "framework").symlink_to(FRAMEWORK)
        return "a link to %s" % FRAMEWORK
    url = url or framework_url()
    if not url:
        raise ProjectError("no framework URL: pass --framework-url, or --framework link")
    subprocess.run(["git", "-C", str(destination), "submodule", "add", "--quiet", url, "framework"], check=True)
    return "a git submodule of %s" % url


def create(destination, name, target, game_path, bundle_id, framework_mode, url):
    destination = Path(destination).expanduser().resolve()
    if destination.exists() and any(destination.iterdir()):
        raise ProjectError("%s already exists and isn't empty" % destination)
    if game_path:
        game = read_game(game_path, target)
    elif target:
        game = Game(target=target)
    else:
        raise ProjectError("give the game (--game) or the target (--target %s)" % "|".join(TARGETS))
    name = name or re.sub(r"[-_ ]?recomp$", "", destination.name, flags=re.I) or "My Game"
    values = placeholders(name, game, bundle_id)

    destination.mkdir(parents=True, exist_ok=True)
    written = []
    copy_template(TEMPLATES / "common", destination, values, written)
    copy_template(TEMPLATES / game.target, destination, values, written)
    subprocess.run(["git", "init", "--quiet", str(destination)], check=True)
    framework = add_framework(destination, framework_mode, url)
    return destination, game, values, written, framework


def run(arguments):
    theme.banner("New project")
    return make_project(arguments.path, arguments.name, arguments.target, arguments.game, arguments.bundle_id,
                        arguments.framework, arguments.framework_url)


def make_project(path, name, target, game_path, bundle_id, framework_mode, url):
    """Create the project and show what was made; 0 on success, 1 after an error. Used by the command and the menu."""
    try:
        destination, game, values, written, framework = create(path, name, target, game_path, bundle_id,
                                                               framework_mode, url)
    except (ProjectError, OSError, subprocess.CalledProcessError) as problem:
        theme.error(str(problem))
        return 1

    theme.kicker("Project")
    print("  " + theme.paint(values["NAME"], theme.TEXT, bold=True) + "  " + theme.tag(game.target))
    theme.note(str(destination))
    print()
    theme.kicker("The game")
    theme.item("executable", values["GAME_FILE"])
    theme.item("Steam folder", values["STEAM_FOLDER"])
    theme.item("Steam app ID", values["STEAM_APP_ID"] if game.steam_app_id else "unknown (0)")
    theme.item("SHA-256", game.sha256 or "not checked (no --game)")
    if game.target == "mac32":
        theme.item("__text", "%s .. %s" % (values["TEXT_LO"], values["TEXT_HI"]))
    print()
    theme.kicker("Files")
    for path in written:
        theme.ok(path)
    theme.ok("framework/  " + theme.paint(framework, theme.MUTED))
    # the submodule's URL may give a framework from before the layout the project's Makefile is written for
    if installation.layout_problem(destination, game.target):
        print()
        installation.report_layout_problem(destination, game.target)
        theme.note("The project's files are written; it builds once its framework has that file.")
        return 1
    try:
        count, _ = ide.set_up(destination)
        theme.ok("compile_commands.json, .vscode/  " + theme.paint("for your editor (%d files)" % count, theme.MUTED))
    except (OSError, ValueError, workflow.WorkflowError) as problem:   # the project itself is still fine
        theme.note("no editor files (%s); `recomp ide` in the project makes them" % problem)
    print()
    theme.kicker("Next")
    relative = os.path.relpath(destination)
    theme.note("cd %s" % (destination if relative.startswith("..") else relative))
    theme.note("make runtime                    compile the runtime and src/ (no game needed)")
    theme.note('scripts/build.sh "<game folder>"  translate, build and package the app')
    return 0
