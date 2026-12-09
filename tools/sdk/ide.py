"""`recomp ide`: set a project up for the developer's own editor.

compile_commands.json is what clangd (VS Code, Zed, Vim, Emacs), CLion and the VS Code C/C++ extension read to
know each file's compiler flags. It comes from the project's own build rules: `make -B -n` prints every compile
command without running it. .vscode/ gets tasks that run the SDK's commands, and the C/C++ extension is pointed at
compile_commands.json.
"""
import json
import shlex
import subprocess
from pathlib import Path

from . import host, settings, theme, workflow, xcode

COMPILERS = {"cc", "c++", "clang", "clang++", "gcc", "g++"}
SOURCE_SUFFIXES = {".c", ".m", ".cpp", ".mm", ".cc"}


# the whole game (generated projects call it build; older ones boot), else the runtime alone
TARGETS = ("build", "boot", "runtime")


def compile_entries(project, target):
    """One compile_commands.json entry per source file make would compile for target. -k: a step that can't be
    dry-run before an earlier one has really run (FFmpeg's configure) doesn't hide the rest."""
    dry_run = subprocess.run(["make", "-B", "-n", "-k", target], cwd=project, capture_output=True, text=True)
    entries = {}
    for line in dry_run.stdout.splitlines():
        try:
            words = shlex.split(line)
        except ValueError:
            continue
        if not words or Path(words[0]).name not in COMPILERS or "-c" not in words:
            continue
        source = words[words.index("-c") + 1]
        if Path(source).suffix not in SOURCE_SUFFIXES:
            continue
        absolute = str((project / source).resolve())
        entries[absolute] = {"directory": str(project), "file": absolute, "arguments": words}
    return list(entries.values())


def vscode_tasks():
    recomp = "${workspaceFolder}/framework/tools/recomp.py"
    tasks = [
        ("recomp: build", [recomp, "build"], "build"),
        ("recomp: run", [recomp, "run"], None),
        ("recomp: compile check (no game)", ["make", "-j8", "runtime"], None),
        ("recomp: check against the framework", [recomp, "check"], "test"),
        ("recomp: refresh compile_commands.json", [recomp, "ide"], None),
    ]
    entries = []
    for label, command, group in tasks:
        task = {"label": label, "type": "shell", "command": command[0], "args": command[1:],
                "problemMatcher": ["$gcc"]}
        if group:
            task["group"] = {"kind": group, "isDefault": True}
        entries.append(task)
    return {"version": "2.0.0", "tasks": entries}


def write_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, indent=2) + "\n")


def ignore_in_git(project, pattern):
    """compile_commands.json and the Xcode project hold this machine's absolute paths: keep them out of git."""
    gitignore = project / ".gitignore"
    lines = gitignore.read_text().splitlines() if gitignore.is_file() else []
    if pattern not in lines:
        lines.append(pattern)
        gitignore.write_text("\n".join(lines) + "\n")


def set_up(project, with_xcode=False):
    """Write the editor files, and with_xcode an Xcode project; (number of compile entries, make target used)."""
    for target in TARGETS:
        entries = compile_entries(project, target)
        if entries:
            break
    else:
        raise workflow.WorkflowError("`make -n` shows no compile commands for %s in %s" % (", ".join(TARGETS), project))
    write_json(project / "compile_commands.json", entries)
    ignore_in_git(project, "compile_commands.json")
    if with_xcode:
        xcode.write_project(project, entries)
        ignore_in_git(project, "*.xcodeproj")
        ignore_in_git(project, "CompilationCache.noindex")   # Xcode's, made when it builds
    write_json(project / ".vscode" / "tasks.json", vscode_tasks())
    settings_path = project / ".vscode" / "settings.json"
    settings = json.loads(settings_path.read_text()) if settings_path.is_file() else {}
    settings["C_Cpp.default.compileCommands"] = "${workspaceFolder}/compile_commands.json"
    write_json(settings_path, settings)
    return len(entries), target


def launch(project, editor):
    """`recomp ide --open`: the project in an editor, set up for it first if it hasn't been yet."""
    installed = host.installed_editors()
    editor = editor or settings.get("editor")
    if not editor:
        if not installed:
            raise workflow.WorkflowError("no editor found; one of: %s" % ", ".join(name for name, _ in host.EDITORS))
        editor = installed[0]
    wants_xcode = editor == "Xcode"
    if not (project / "compile_commands.json").is_file() or (wants_xcode and not xcode_projects(project)):
        count, target = set_up(project, with_xcode=wants_xcode)
        theme.ok("set up for editors: %d files, from `make %s`" % (count, target))
    host.open_in_editor(editor, xcode_projects(project)[0] if wants_xcode else project)
    theme.ok("opened in %s" % editor)
    return 0


def xcode_projects(project):
    return sorted(project.glob("*.xcodeproj"))


def list_editors(as_json):
    """`recomp ide --editors`: the editors --open can use, with the one it uses without a name marked."""
    installed = host.installed_editors()
    if settings.get("editor") in installed:
        chosen = settings.get("editor")
    elif installed:
        chosen = installed[0]
    else:
        chosen = None
    if as_json:
        print(json.dumps({"installed": installed, "default": chosen}))
        return 0
    if not installed:
        theme.note("no editor found; --open knows: %s" % ", ".join(name for name, _ in host.EDITORS))
    for name in installed:
        print(name + (theme.paint("  (the default)", theme.MUTED) if name == chosen else ""))
    return 0


def run(arguments):
    if getattr(arguments, "editors", False):
        return list_editors(getattr(arguments, "json", False))
    theme.banner("Editor setup")
    opening = getattr(arguments, "open", None)
    try:
        project = workflow.find_project(arguments.project)
        workflow.show_project(project, workflow.describe(project))
        if opening is not None:
            return launch(project, opening)
        count, target = set_up(project, with_xcode=arguments.xcode)
    except (workflow.WorkflowError, OSError, ValueError, subprocess.CalledProcessError) as problem:
        theme.error(str(problem))
        return 1
    theme.ok("compile_commands.json  " + theme.paint("%d files, from `make %s`" % (count, target), theme.MUTED))
    theme.ok(".vscode/tasks.json     " + theme.paint("build, run and check tasks", theme.MUTED))
    theme.ok(".vscode/settings.json  " + theme.paint("C/C++ extension reads compile_commands.json", theme.MUTED))
    if arguments.xcode:
        theme.ok("%-22s " % xcode_projects(project)[0].name
                 + theme.paint("Xcode: Build runs recomp build, Run starts the app; Index has the flags", theme.MUTED))
    print()
    theme.note("clangd, CLion, Zed and Vim find compile_commands.json at the project's root by themselves.")
    theme.note("Run it again after translating the game, so the generated files are included.")
    return 0
