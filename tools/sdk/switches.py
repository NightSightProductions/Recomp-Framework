"""`recomp switches`: the runtimes' debug switches, the RT_* (and mac32's RT32_*) environment variables.

They are read with getenv() all over the runtimes, and each is explained by a comment next to it in the source. This
finds them there, so the list is always the one the framework has: each switch with the comment that explains it
and where it is read.
"""
import json
import re
import shutil
import textwrap
from pathlib import Path

from . import theme, workflow

FRAMEWORK = Path(__file__).resolve().parents[2]
# where each target's runtime is; host/ is used by all of them
RUNTIME_FOLDERS = {
    "win64": ["win64/runtime"],
    "win32": ["win32/runtime"],
    "mac32": ["mac32/runtime"],
    "every target": ["host"],
}
# win64/runtime/gamepad.m is compiled into win32 too
SHARED_FILES = {"win64/runtime/gamepad.m": "win64 and win32"}
SOURCE_SUFFIXES = {".c", ".m", ".cpp", ".mm", ".h"}
GETENV = re.compile(r'getenv\(\s*"((?:RT|RT32)_[A-Z0-9_]+)"\s*\)')
COMMENT = re.compile(r"//\s?(.*)$")
MAX_DESCRIPTION_LINES = 8
NEXT_SWITCH = re.compile(r"(RT|RT32)_[A-Z0-9_]+\s*[=:]")   # a comment line that starts explaining a switch
SEPARATOR = re.compile(r"^[-=*]{4,}")   # a ruler line ends a comment


class Switch:
    def __init__(self, name, target, path, line, description):
        self.name = name
        self.target = target
        self.path = path   # relative to the framework
        self.line = line
        self.description = description

    def as_dict(self):
        return {"name": self.name, "target": self.target, "file": self.path, "line": self.line,
                "description": self.description}


def comment_text(source_line):
    """The comment on a line of C, without ruler dashes around it ("---- RT_X: ... ----"), or None."""
    found = COMMENT.search(source_line)
    return found.group(1).strip().strip("-=").strip() if found else None


def comment_mentioning(lines, name, at_start):
    """The first comment that mentions name, with the comment lines that continue it. at_start: only a comment that
    begins with the name (the usual "RT_X=1: does this" form), given from the name on; otherwise any comment, whole."""
    for index, line in enumerate(lines):
        text = comment_text(line)
        if text is None or not re.search(r"\b%s\b" % name, text):
            continue
        if at_start != bool(re.match(r"%s\b" % name, text)):
            continue
        if at_start and re.match(r"%s\s*[),.;]" % name, text):
            continue   # "RT_X, and ...": the end of a sentence about something else
        if not at_start:
            index = start_of_comment(lines, index)
            text = comment_text(lines[index])
        parts = [without_name(text, name) if at_start else SEPARATOR.split(text)[0].strip()]
        for following in lines[index + 1:index + MAX_DESCRIPTION_LINES]:
            if not following.lstrip().startswith("//"):
                break
            continuation = comment_text(following)
            if not continuation or SEPARATOR.match(continuation) or NEXT_SWITCH.match(continuation):
                break   # a blank or ruler line, or the next switch's comment
            parts.append(continuation)
        return " ".join(part for part in parts if part)
    return None


def start_of_comment(lines, index):
    """The first line of the comment that lines[index] is part of, so a sentence is not shown from its middle."""
    start = index
    while start > 0 and index - start < MAX_DESCRIPTION_LINES // 2 and lines[start - 1].lstrip().startswith("//"):
        above = comment_text(lines[start - 1])
        if not above or SEPARATOR.match(above) or NEXT_SWITCH.match(above):
            break
        start -= 1
    return start


def without_name(text, name):
    """A comment's text from the switch's name on, without the name: "=1: does this" or "does this"."""
    text = text[len(name):]
    text = SEPARATOR.split(text)[0]
    return text.lstrip(":").strip()


def comment_on_line(lines, index):
    return comment_text(lines[index]) or None


def comment_above(lines, index):
    """The comment lines just above line index (the statement around the getenv)."""
    parts = []
    for above in range(index - 1, max(index - 1 - MAX_DESCRIPTION_LINES, -1), -1):
        if not lines[above].lstrip().startswith("//"):
            break
        parts.insert(0, comment_text(lines[above]))
    return " ".join(parts) or None


def describe(lines, header_lines, index, name):
    """What the comments say about name, read at lines[index]; header_lines: the file's own header, if it has one."""
    return (comment_mentioning(lines, name, at_start=True) or comment_mentioning(header_lines, name, at_start=True)
            or comment_on_line(lines, index) or comment_mentioning(lines, name, at_start=False)
            or comment_mentioning(header_lines, name, at_start=False) or comment_above(lines, index) or "")


def target_of(path):
    relative = path.as_posix()
    if relative in SHARED_FILES:
        return SHARED_FILES[relative]
    for target, folders in RUNTIME_FOLDERS.items():
        if any(relative.startswith(folder + "/") for folder in folders):
            return target
    return "?"


def find_switches(framework=FRAMEWORK):
    """Every switch, once per target, at the first place it is read."""
    switches = {}
    for folders in RUNTIME_FOLDERS.values():
        for folder in folders:
            for path in sorted((framework / folder).rglob("*")):
                if path.suffix not in SOURCE_SUFFIXES or not path.is_file():
                    continue
                relative = path.relative_to(framework)
                lines = path.read_text(errors="replace").splitlines()
                header = path.with_suffix(".h")
                header_lines = []
                if path != header and header.is_file():
                    header_lines = header.read_text(errors="replace").splitlines()
                for index, line in enumerate(lines):
                    for found in GETENV.finditer(line):
                        name = found.group(1)
                        key = (target_of(relative), name)
                        if key not in switches:
                            switches[key] = Switch(name, key[0], relative.as_posix(), index + 1,
                                                   describe(lines, header_lines, index, name))
    return sorted(switches.values(), key=lambda switch: (switch.target, switch.name))


def applies_to(switch, target):
    return target is None or target in switch.target or switch.target == "every target"


def project_target(project_folder):
    """The target of the project around project_folder, or None outside a project."""
    try:
        return workflow.describe(workflow.find_project(project_folder)).get("target")
    except workflow.WorkflowError:
        return None


# "=1: does this", "=hex (MEMCHECK builds): does this", '="a:b" (diagnostic only): does this': the value, a note
# about it, then what it does
VALUE_FIRST = re.compile(r'=("[^"]*"|[^\s:]+)(\s*\([^)]*\))?:\s*(.*)$')


def usage_and_text(switch):
    """How the switch is set ("RT_X=1", or just the name) and what it does, from its description."""
    value_first = VALUE_FIRST.match(switch.description)
    if value_first:
        note = (value_first.group(2) or "").strip()
        return switch.name + "=" + value_first.group(1), (note + " " + value_first.group(3)).strip()
    return switch.name, switch.description


def example_setting(switches):
    """A switch as it is set, for the closing note: an on/off one if the list has one."""
    usages = [usage_and_text(switch)[0] for switch in switches]
    for usage in usages:
        if usage.endswith("=1"):
            return usage
    return usages[0] if "=" in usages[0] else usages[0] + "=1"


def show(switches):
    width = shutil.get_terminal_size((100, 20)).columns
    rows = [(switch,) + usage_and_text(switch) for switch in switches]
    usage_width = min(max((len(usage) for _, usage, _ in rows), default=0), 34)
    text_width = max(width - usage_width - 6, 30)
    indent = "  " + " " * usage_width + "  "
    target = None
    for switch, usage, text in rows:
        if switch.target != target:
            if target is not None:
                print()
            target = switch.target
            theme.kicker(target)
        description = textwrap.wrap(text, text_width, break_long_words=False)
        if not description:
            description = [theme.paint("(no comment in the source)", theme.MUTED)]
        usage_column = theme.paint(usage.ljust(usage_width), theme.TEXT, bold=True)
        if len(usage) > usage_width:
            print("  " + theme.paint(usage, theme.TEXT, bold=True))   # too long: the text starts on the next line
            usage_column = " " * usage_width
        print("  " + usage_column + "  " + description[0])
        for more in description[1:]:
            print(indent + more)
        print(indent + theme.paint("%s:%d" % (switch.path, switch.line), theme.MUTED))


def run(arguments):
    target = arguments.target
    if target is None and not arguments.all:
        target = project_target(arguments.project)
    switches = [switch for switch in find_switches() if applies_to(switch, target)]
    if arguments.filter:
        needle = arguments.filter.lower()
        switches = [switch for switch in switches
                    if needle in switch.name.lower() or needle in switch.description.lower()]
    if arguments.json:
        print(json.dumps([switch.as_dict() for switch in switches], indent=2))
        return 0
    theme.banner("Debug switches" + (" for " + target if target else ""))
    if not switches:
        theme.note("no switch matches")
        return 1
    show(switches)
    print()
    theme.note("Set one in the environment the game starts in, e.g. %s recomp run (not --open, which starts it\n"
               "  the way the desktop does, without your environment)." % example_setting(switches))
    return 0
