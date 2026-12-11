"""`recomp modules`: the game's DLLs that are translated along with its executable.

A Windows game often keeps part of its code in DLLs beside the executable (SDL2.dll, a video codec, a script VM). The
runtime stands in for Windows' own DLLs, not for those: a call into one that isn't translated does nothing, and the
game usually stops soon after. This command shows which of the DLLs the game imports are in its folder, and adds
them to the project:

    recomp modules               the DLLs the game imports from its own folder, and which are translated
    recomp modules add sdl2      translate SDL2.dll with the game from the next build on
    recomp modules remove sdl2

What it adds is recorded in the project's recomp.json and written to modules.mk, which the project's Makefile
includes (win64/win64.mk has the rules: MODULES). Each DLL gets a place of its own in the runtime's DLL address
range.
"""
import json
import re
import struct
from pathlib import Path

from . import theme, workflow

FRAMEWORK = Path(__file__).resolve().parents[2]
RUNTIME_IMPORT = re.compile(r"^void I_(\w+?)_dll_", re.M)   # a Windows function the runtime implements
MODULES_FILE = "modules.mk"
INCLUDE_LINE = "-include %s" % MODULES_FILE
# the runtime's DLL address range (win64/runtime/rt.c: DLL_SEGMENT_BASE and DLL_SEGMENT_SIZE)
DLL_RANGE_START = 0x160000000
DLL_RANGE_SIZE = 0x4000000
DLL_ALIGNMENT = 0x100000   # each DLL starts on a megabyte

PE_MACHINE_AMD64 = 0x8664
IMPORT_DIRECTORY = 1         # its index among the optional header's data directories
IMPORT_DESCRIPTOR_SIZE = 20


class ModuleError(Exception):
    pass


# ---------- reading a DLL or executable ----------

class Image:
    """What this command needs from a PE file: its machine, its size when loaded and the DLLs it imports."""

    def __init__(self, path):
        self.path = Path(path)
        data = self.path.read_bytes()
        if data[:2] != b"MZ":
            raise ModuleError("%s is not a Windows program" % path)
        pe = struct.unpack_from("<I", data, 0x3C)[0]
        if data[pe:pe + 4] != b"PE\0\0":
            raise ModuleError("%s is not a Windows program" % path)
        self.machine, section_count = struct.unpack_from("<HH", data, pe + 4)
        optional_size = struct.unpack_from("<H", data, pe + 20)[0]
        optional = pe + 24
        self.is_64_bit = struct.unpack_from("<H", data, optional)[0] == 0x20B   # PE32+
        self.size_when_loaded = struct.unpack_from("<I", data, optional + 56)[0]
        directories = optional + (112 if self.is_64_bit else 96)
        import_rva = struct.unpack_from("<I", data, directories + 8 * IMPORT_DIRECTORY)[0]
        self.sections = []
        for k in range(section_count):
            section = optional + optional_size + 40 * k
            virtual_size, rva, raw_size, raw_offset = struct.unpack_from("<IIII", data, section + 8)
            self.sections.append((rva, max(virtual_size, raw_size), raw_offset))
        self.imports = self.read_imports(data, import_rva) if import_rva else []

    def file_offset(self, rva):
        for start, size, raw_offset in self.sections:
            if start <= rva < start + size:
                return raw_offset + rva - start
        raise ModuleError("%s: an address outside its sections" % self.path)

    def read_imports(self, data, import_rva):
        """The names of the DLLs in the import table, as the file spells them."""
        names = []
        position = self.file_offset(import_rva)
        while True:
            name_rva = struct.unpack_from("<I", data, position + 12)[0]
            if not name_rva:
                return names
            start = self.file_offset(name_rva)
            names.append(data[start:data.index(b"\0", start)].decode("ascii", "replace"))
            position += IMPORT_DESCRIPTOR_SIZE


def runtime_dlls():
    """The DLLs the win64 runtime stands in for itself (steam_api64, xaudio2_9redist...), by their C names."""
    names = set()
    for source in (FRAMEWORK / "win64" / "runtime").glob("*.[cm]"):
        names.update(name.lower() for name in RUNTIME_IMPORT.findall(source.read_text(errors="replace")))
    return names


def module_name(dll_file_name):
    """sdl2 for SDL2.dll: what the translator and the game's imports call the module."""
    return Path(dll_file_name).stem.lower()


# ---------- the project's modules ----------

def game_executable(project):
    """The game's executable: the project's orig.exe link, which the first build makes."""
    link = project / "orig.exe"
    if not link.exists():
        raise ModuleError("the project has no orig.exe yet (a link to the game's executable): build it once first")
    return link.resolve()


def added_modules(project):
    """[{"name": "sdl2", "file": "SDL2.dll"}] from recomp.json."""
    return workflow.describe(project).get("modules", [])


def game_dlls(project):
    """The DLLs in the game's folder that the executable imports, or that one of those imports, in the order found:
    [{"name", "file", "size", "needed_by", "added", "in_runtime", "problem"}]. A DLL the runtime stands in for is
    listed, but what it imports is not followed: the game never runs its code."""
    executable = game_executable(project)
    folder = executable.parent
    in_folder = {entry.name.lower(): entry for entry in folder.iterdir() if entry.suffix.lower() == ".dll"}
    added = {module["name"] for module in added_modules(project)}
    in_runtime = runtime_dlls()
    found = {}
    to_read = [(executable.name, Image(executable))]
    while to_read:
        importer, image = to_read.pop(0)
        for imported in image.imports:
            dll = in_folder.get(imported.lower())
            if dll is None or dll.name.lower() in found:
                continue
            entry = {"name": module_name(dll.name), "file": dll.name, "needed_by": importer, "size": 0,
                     "added": module_name(dll.name) in added, "problem": "",
                     "in_runtime": re.sub(r"\W", "_", module_name(dll.name)) in in_runtime}
            try:
                dll_image = Image(dll)
                entry["size"] = dll_image.size_when_loaded
                if dll_image.machine != PE_MACHINE_AMD64:
                    entry["problem"] = "not a 64-bit x86 DLL"
                elif entry["added"] or not entry["in_runtime"]:
                    to_read.append((dll.name, dll_image))
            except (ModuleError, struct.error, ValueError) as problem:
                entry["problem"] = str(problem)
            found[dll.name.lower()] = entry
    return list(found.values())


def with_addresses(project, modules):
    """Each module with the address it is translated for: one after the other in the runtime's DLL range."""
    folder = game_executable(project).parent
    address = DLL_RANGE_START
    placed = []
    for module in modules:
        size = Image(folder / module["file"]).size_when_loaded
        size = (size + DLL_ALIGNMENT - 1) // DLL_ALIGNMENT * DLL_ALIGNMENT
        if address + size > DLL_RANGE_START + DLL_RANGE_SIZE:
            raise ModuleError("%s doesn't fit: the runtime keeps %d MB for the game's DLLs, and the ones added need "
                              "more" % (module["file"], DLL_RANGE_SIZE // DLL_ALIGNMENT))
        placed.append(dict(module, address=address))
        address += size
    return placed


def write_modules_file(project, modules):
    lines = ["# Written by `recomp modules`: the game's DLLs that are translated with it (framework/win64/win64.mk,",
             "# MODULES). Change the list with that command; it writes this file again.",
             "MODULES = " + " ".join(module["name"] for module in modules)]
    for module in with_addresses(project, modules):
        lines.append("%s_FILE = %s" % (module["name"], module["file"]))
        lines.append("%s_OPTS = --rebase %x" % (module["name"], module["address"]))
    (project / MODULES_FILE).write_text("\n".join(lines) + "\n")


def include_in_makefile(project):
    """The project's Makefile reads modules.mk before the framework's rules. Returns whether the line was added."""
    makefile = project / "Makefile"
    text = makefile.read_text()
    if INCLUDE_LINE in text:
        return False
    lines = text.splitlines()
    for number, line in enumerate(lines):
        if line.startswith("include ") and line.rstrip().endswith(("win64/win64.mk", "recomp.mk")):
            lines.insert(number, INCLUDE_LINE)
            makefile.write_text("\n".join(lines) + "\n")
            return True
    raise ModuleError("the Makefile doesn't include the framework's win64 rules: add the line `%s` above the line "
                      "that does" % INCLUDE_LINE)


def ignore_links(project):
    """The links to the game's DLLs are the user's copy of the game, like orig.exe: never committed."""
    ignore = project / ".gitignore"
    text = ignore.read_text() if ignore.is_file() else ""
    if "orig_*.dll" not in text.split():
        ignore.write_text(text + ("" if text.endswith("\n") or not text else "\n") + "orig_*.dll\n")


def save(project, modules):
    path = project / "recomp.json"
    settings = json.loads(path.read_text()) if path.is_file() else workflow.describe(project)
    settings["modules"] = modules
    write_modules_file(project, modules)   # first: it refuses a list that doesn't fit
    path.write_text(json.dumps(settings, indent=2) + "\n")
    added_line = include_in_makefile(project)
    ignore_links(project)
    return added_line


def add(project, names):
    available = {dll["name"]: dll for dll in game_dlls(project)}
    modules = added_modules(project)
    for name in (name.lower() for name in names):
        name = module_name(name) if name.endswith(".dll") else name
        if name not in available:
            raise ModuleError("the game doesn't import a %s.dll from its folder (see `recomp modules`)" % name)
        if available[name]["problem"]:
            raise ModuleError("%s: %s" % (available[name]["file"], available[name]["problem"]))
        if not any(module["name"] == name for module in modules):
            modules.append({"name": name, "file": available[name]["file"]})
    return save(project, modules)


def remove(project, names):
    wanted = {module_name(name) if name.lower().endswith(".dll") else name.lower() for name in names}
    modules = added_modules(project)
    unknown = wanted - {module["name"] for module in modules}
    if unknown:
        raise ModuleError("not among the project's modules: %s" % ", ".join(sorted(unknown)))
    return save(project, [module for module in modules if module["name"] not in wanted])


def not_translated(project):
    """The game's DLLs a build leaves out, for the build's warning; empty when that can't be told yet."""
    try:
        return [dll for dll in game_dlls(project)
                if not dll["added"] and not dll["in_runtime"] and not dll["problem"]]
    except (ModuleError, OSError, struct.error, ValueError):
        return []


# ---------- what the command, the menu and the project manager show ----------

def state_of(dll):
    """A DLL's state in words: translated, can't, the runtime's own or not translated."""
    if dll["added"]:
        return "translated"
    if dll["problem"]:
        return "can't"
    if dll["in_runtime"]:
        return "the runtime's own"   # the framework's version of it answers the game
    return "not translated"


def change_for(dll):
    """What can be done with a DLL: "remove" it from the project's modules, "add" it, or "" when it can't be
    translated."""
    if dll["added"]:
        return "remove"
    if dll["problem"]:
        return ""
    return "add"


def require_win64(project):
    if workflow.describe(project).get("target") != "win64":
        raise ModuleError("only win64 projects translate the game's DLLs this way")


def describe(project):
    """game_dlls() of a win64 project, each with its "state" and the "change" it can take: what the menu and the
    studio list."""
    require_win64(project)
    return [dict(dll, state=state_of(dll), change=change_for(dll)) for dll in game_dlls(project)]


# ---------- the command ----------

def show(project):
    dlls = game_dlls(project)
    if not dlls:
        theme.note("The game imports no DLLs from its own folder.")
        return
    for dll in dlls:
        print("  " + theme.paint(dll["name"], theme.TEXT, bold=True) + "  " + theme.tag(state_of(dll)))
        details = "%s, %.1f MB, imported by %s" % (dll["file"], dll["size"] / 1e6, dll["needed_by"])
        theme.note("  " + details + (". " + dll["problem"] if dll["problem"] else ""))
    print()
    theme.note("recomp modules add NAME... translates them with the game; the next build picks them up.")
    theme.note("A call into a DLL that isn't translated does nothing, unless the project's src/ stands in for it.")


def run(arguments):
    if arguments.action == "list" and getattr(arguments, "json", False):
        try:
            print(json.dumps(describe(workflow.find_project(arguments.project)), indent=2))
            return 0
        except (ModuleError, workflow.WorkflowError, OSError) as problem:
            theme.error(str(problem))
            return 1
    theme.banner("Modules")
    try:
        project = workflow.find_project(arguments.project)
        workflow.show_project(project, workflow.describe(project))
        require_win64(project)
        if arguments.action == "list":
            show(project)
            return 0
        if not arguments.names:
            raise ModuleError("which DLLs? e.g. recomp modules %s sdl2" % arguments.action)
        change = add if arguments.action == "add" else remove
        added_line = change(project, arguments.names)
        if added_line:
            theme.note("Makefile: added `%s` above the framework's rules." % INCLUDE_LINE)
        names = ", ".join(module["name"] for module in added_modules(project)) or "none"
        theme.ok("modules: %s (%s). Build the project to translate them." % (names, MODULES_FILE))
        return 0
    except (ModuleError, workflow.WorkflowError, OSError) as problem:
        theme.error(str(problem))
        return 1
