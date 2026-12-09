"""`recomp sdk`: this SDK's checkout, and the framework each of the project manager's projects builds with.

A project's framework/ is a git submodule pinned to one commit (what it ships with) or a link to a checkout (for
working on both). Seeing which commit each project is on, and whether it is this SDK's, tells a developer which
projects a framework change reaches and which still need their submodule moved.
"""
import subprocess
from pathlib import Path

from . import settings, theme, workflow

FRAMEWORK = Path(__file__).resolve().parents[2]


def git(folder, *arguments):
    """git's output in folder, or "" when it fails (not a checkout, git missing)."""
    try:
        result = subprocess.run(["git", "-C", str(folder)] + list(arguments), capture_output=True, text=True,
                                timeout=20)
    except (OSError, subprocess.TimeoutExpired):
        return ""
    return result.stdout.strip() if result.returncode == 0 else ""


def checkout(folder):
    """The commit a framework checkout is on: its hash, branch, date and subject, and its uncommitted changes."""
    changed = git(folder, "status", "--porcelain", "--untracked-files=no")
    return {
        "path": str(folder),
        "commit": git(folder, "rev-parse", "HEAD"),
        "branch": git(folder, "branch", "--show-current"),
        "date": git(folder, "log", "-1", "--format=%cs"),
        "subject": git(folder, "log", "-1", "--format=%s"),
        "changed_files": len(changed.splitlines()) if changed else 0,
    }


def pinned_commit(project):
    """The framework commit the project's own last commit records for its submodule; "" for none."""
    entry = git(project, "ls-tree", "HEAD", "framework").split()   # 160000 commit <hash> framework
    return entry[2] if len(entry) >= 3 and entry[1] == "commit" else ""


def project_framework(project, this_sdk):
    """How the project at project has its framework, and whether it is this SDK (this_sdk: its commit). kind is
    link, submodule, missing (a submodule not checked out yet: pinned says at which commit) or copy (files that
    aren't a git checkout)."""
    framework = Path(project) / "framework"
    if framework.is_symlink():
        target = framework.resolve()
        return {"kind": "link", "path": str(target), "same_as_sdk": target == FRAMEWORK}
    if (framework / ".git").exists():
        details = checkout(framework)
        return dict(details, kind="submodule", same_as_sdk=bool(this_sdk) and details["commit"] == this_sdk)
    if framework.is_dir() and any(framework.iterdir()):
        return {"kind": "copy", "path": str(framework), "same_as_sdk": False}
    return {"kind": "missing", "pinned": pinned_commit(project), "same_as_sdk": False}


def describe():
    """This SDK and the project manager's projects, for `recomp sdk` and the project manager's SDK page."""
    sdk = checkout(FRAMEWORK)
    projects = []
    for path in settings.load_projects():
        entry = {"path": path, "name": Path(path).name}
        if workflow.is_project(Path(path)):
            entry["name"] = workflow.describe(Path(path)).get("name", entry["name"])
            entry["framework"] = project_framework(path, sdk["commit"])
        projects.append(entry)
    return {"sdk": sdk, "projects": projects}


def framework_summary(framework):
    if framework["kind"] == "link":
        return "link to %s" % framework["path"]
    if framework["kind"] == "copy":
        return "a copy of the framework, not a git checkout"
    if framework["kind"] == "missing":
        pinned = " (pinned at %s)" % framework["pinned"][:10] if framework["pinned"] else ""
        return "framework/ not checked out%s: git submodule update --init" % pinned
    summary = "submodule at %s (%s)" % (framework["commit"][:10], framework["date"])
    return summary + ("" if framework["same_as_sdk"] else ", not this SDK's commit")


# ---------- a framework this SDK's projects can build with ----------

def layout_file(target):
    """The makefile a project of this target includes from its framework: win64/win64.mk for win64."""
    return "%s/%s.mk" % (target, target)


def layout_problem(project, target):
    """Why the project can't build with its framework/, as lines to show: what is wrong, then the ways to fix it.
    Empty when framework/ has the target's makefile. Without this, make only says "framework/win64/win64.mk: No such
    file or directory", which doesn't tell a developer that the submodule is on a framework from before that
    layout."""
    folder = Path(project) / "framework"
    wanted = layout_file(target)
    if (folder / wanted).is_file():
        return []
    framework = project_framework(project, "")
    link_to_sdk = "or replace framework/ with a link to this SDK's checkout: %s" % FRAMEWORK
    if framework["kind"] == "missing":
        pinned = " (pinned at %s)" % framework["pinned"][:10] if framework["pinned"] else ""
        return ["the project's framework isn't checked out: %s is empty or missing%s" % (folder, pinned),
                "check it out, in the project's folder: git submodule update --init",
                link_to_sdk]
    if framework["kind"] == "link":
        return ["the project's framework, %s, is a link to %s, which has no %s: a framework from before that layout, "
                "or not a framework checkout" % (folder, framework["path"], wanted),
                "update that checkout to a newer framework commit",
                "or point the link at this SDK's checkout: %s" % FRAMEWORK]
    if framework["kind"] == "copy":
        return ["the project's framework, %s, is a copy without %s: a framework from before that layout, or an "
                "incomplete one" % (folder, wanted),
                "replace it with a newer framework",
                link_to_sdk]
    return ["the project's framework, %s, is at commit %s (%s): a version of the framework without %s, which %s "
            "projects build with" % (folder, framework["commit"][:10], framework["date"], wanted, target),
            "move the submodule to a newer framework commit, in the project's folder: git -C framework fetch, then "
            "git -C framework checkout <commit>",
            link_to_sdk]


def report_layout_problem(project, target):
    """Show layout_problem()'s lines; whether there was a problem."""
    lines = layout_problem(project, target)
    if not lines:
        return False
    theme.error(lines[0])
    for line in lines[1:]:
        theme.note(line)
    return True


def run(arguments):
    theme.banner("SDK")
    details = describe()
    sdk = details["sdk"]
    theme.kicker("This SDK")
    theme.item("Folder", sdk["path"])
    if sdk["commit"]:
        theme.item("Commit", "%s on %s, %s" % (sdk["commit"][:10], sdk["branch"] or "no branch", sdk["date"]))
        theme.item("", sdk["subject"])
        if sdk["changed_files"]:
            theme.item("Changes", "%d files changed since that commit" % sdk["changed_files"])
    else:
        theme.item("Commit", "not a git checkout")
    print()
    theme.kicker("Projects")
    if not details["projects"]:
        theme.note("none yet: the studio (recomp studio) lists the projects it knows")
    for project in details["projects"]:
        framework = project.get("framework")
        theme.item(project["name"], framework_summary(framework) if framework else "not a recomp project any more")
    return 0
