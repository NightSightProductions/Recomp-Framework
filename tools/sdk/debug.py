"""`recomp where` and `recomp crash`: between guest addresses and the generated C.

Every translator writes a guest function as `void F_<address>(CPU *c)` and a jump target inside it as the label
`L_<address>:;`; win32 also tags each instruction's line with `/*@<address>*/`. Those marks are all this needs, so it
works on any project's gen*/ folders without the translator.
"""
import re
import subprocess
from dataclasses import dataclass
from pathlib import Path

from . import host, theme, workflow

FUNCTION = re.compile(r"^void F_([0-9a-f]+)\(CPU")
MARK = re.compile(r"\bL_([0-9a-f]+):;|/\*@([0-9a-f]+)\*/")
C_LOCATION = re.compile(r"(code_\d+\.c):(\d+)")
LISTS = ("native.txt", "patches.txt", "hle.txt", "tools/native.txt", "tools/patches.txt", "tools/hle.txt")


@dataclass
class Function:
    address: int
    file: Path
    line: int


def code_files(project):
    files = sorted(project.glob("gen*/code_*.c"))
    if not files:
        raise workflow.WorkflowError("no translated code (gen*/code_*.c) in %s: translate the game first" % project)
    return files


def functions(project):
    """Every translated function's address and where it starts, sorted by address. grep reads the hundreds of
    megabytes of a big game's C far faster than Python would."""
    # -H: the file's name on every line, even when there is only one file
    command = ["grep", "-H", "-n", "-E", "^void F_[0-9a-f]+\\(CPU"] + [str(f) for f in code_files(project)]
    listing = subprocess.run(command, capture_output=True, text=True).stdout
    found = []
    for entry in listing.splitlines():
        path, line, text = entry.split(":", 2)
        match = FUNCTION.match(text)
        if match:
            found.append(Function(int(match.group(1), 16), Path(path), int(line)))
    return sorted(found, key=lambda function: function.address)


def body(function):
    """The function's lines: from its first line to the next function's (or the file's end)."""
    lines = function.file.read_text(errors="replace").splitlines()
    end = len(lines)
    for index in range(function.line, len(lines)):
        if FUNCTION.match(lines[index]):
            end = index
            break
    return lines, function.line - 1, end


def nearest_mark(lines, start, end, address):
    """(line index, marked address) of the mark for address, or of the closest one before it; None if none."""
    best = None
    for index in range(start, end):
        for match in MARK.finditer(lines[index]):
            marked = int(match.group(1) or match.group(2), 16)
            if marked == address:
                return index, marked
            if marked < address and (best is None or marked > best[1]):
                best = (index, marked)
    return best


def listed_in(project, address):
    """The project's native/patch/HLE lines for address."""
    hits = []
    for name in LISTS:
        path = project / name
        if not path.is_file():
            continue
        for line in path.read_text(errors="replace").splitlines():
            words = line.split()
            if words and not words[0].startswith("#"):
                try:
                    if int(words[0], 16) == address:
                        hits.append("%s: %s" % (name, line.strip()))
                except ValueError:
                    pass
    return hits


def show_context(lines, index, project, path):
    theme.note("%s:%d" % (path.relative_to(project), index + 1))
    for number in range(max(index - 2, 0), min(index + 3, len(lines))):
        text = lines[number].strip()
        if len(text) > 110:
            text = text[:107] + "..."
        marker = theme.paint("▸", theme.PRIMARY) if number == index else " "
        print("    %s %s" % (marker, theme.paint(text, theme.TEXT if number == index else theme.MUTED)))


def where_address(project, address):
    table = functions(project)
    containing = None
    for function in table:
        if function.address > address:
            break
        containing = function
    if containing is None:
        raise workflow.WorkflowError("0x%x is below every translated function" % address)
    lines, start, end = body(containing)
    offset = address - containing.address
    theme.kicker("Guest address")
    theme.item("address", "0x%x" % address)
    theme.item("function", "F_%x%s" % (containing.address, " + 0x%x" % offset if offset else ""))
    mark = nearest_mark(lines, start, end, address)
    if mark is None:
        theme.note("No address marks inside this function; it starts here:")
        show_context(lines, start, project, containing.file)
    else:
        index, marked = mark
        if marked == address:
            theme.item("instruction", "found")
        else:
            theme.item("instruction", "not marked; the closest mark before it is 0x%x" % marked)
        show_context(lines, index, project, containing.file)
    for hit in listed_in(project, address):
        theme.ok("replaced: " + hit)


def where_c_line(project, file_name, line_number):
    matches = list(project.glob("gen*/" + file_name))
    if not matches:
        raise workflow.WorkflowError("no gen*/%s in %s" % (file_name, project))
    path = matches[0]
    lines = path.read_text(errors="replace").splitlines()
    index = min(line_number, len(lines)) - 1
    function_index = next((i for i in range(index, -1, -1) if FUNCTION.match(lines[i])), None)
    theme.kicker("Generated C")
    theme.item("line", "%s:%d" % (file_name, line_number))
    if function_index is None:
        theme.note("not inside a translated function")
        return
    function_address = int(FUNCTION.match(lines[function_index]).group(1), 16)
    theme.item("function", "F_%x" % function_address)
    mark = nearest_mark(lines, function_index, index + 1, 1 << 64)   # the last mark at or before the line
    if mark:
        theme.item("guest address", "0x%x (the last mark at or before this line)" % mark[1])
    show_context(lines, index, project, path)


def where(project_folder, location):
    project = workflow.find_project(project_folder)
    in_c = C_LOCATION.search(location)
    if in_c:
        where_c_line(project, in_c.group(1), int(in_c.group(2)))
    else:
        where_address(project, int(location, 16))   # with or without 0x


def crash(project_folder, game_arguments):
    """Run the built app under a debugger until it faults, then show its backtrace in guest terms."""
    project = workflow.find_project(project_folder)
    workflow.show_project(project, workflow.describe(project))
    executable = host.app_executable(workflow.newest_app(project))
    command = host.debugger_command(executable, game_arguments)
    theme.note("running %s under %s until it stops..." % (executable.name, command[0]))
    print()
    output = subprocess.run(command, cwd=project, capture_output=True, text=True, stdin=subprocess.DEVNULL).stdout
    stops = [line.strip() for line in output.splitlines() if "stop reason" in line]
    frames = {}   # by number: lldb shows the stopped frame once when it stops and again in the backtrace
    for line in output.splitlines():
        number = re.match(r"\s*\*?\s*frame #(\d+)", line)
        if number:
            frames.setdefault(int(number.group(1)), line.strip())
    frames = [frames[number] for number in sorted(frames)]
    if not stops:
        theme.ok("the game exited without a fault")
        return 0
    theme.kicker("Stopped")
    theme.note(stops[0])
    print()
    theme.kicker("Backtrace")
    for frame in frames:
        function = re.search(r"`(F_[0-9a-f]+|[A-Za-z_]\w*)", frame)
        location = C_LOCATION.search(frame)
        name = function.group(1) if function else "?"
        where_text = "%s:%s" % (location.group(1), location.group(2)) if location else ""
        colour = theme.ACCENT if name.startswith("F_") else theme.MUTED
        label = theme.paint(name.ljust(22), colour, bold=name.startswith("F_"))
        print("  " + label + theme.paint(where_text, theme.MUTED))
    first_guest = next((C_LOCATION.search(frame) for frame in frames if C_LOCATION.search(frame)), None)
    if first_guest:
        print()
        where_c_line(project, first_guest.group(1), int(first_guest.group(2)))
    return 1


def handle(arguments):
    theme.banner("Where" if arguments.command == "where" else "Crash")
    try:
        if arguments.command == "where":
            where(arguments.project, arguments.location)
            return 0
        game_arguments = [argument for argument in arguments.game_arguments if argument != "--"]
        return crash(arguments.project, game_arguments)
    except (workflow.WorkflowError, host.Unsupported, OSError, ValueError) as problem:
        theme.error(str(problem))
        return 1
