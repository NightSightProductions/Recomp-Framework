"""`recomp projects`: the projects the studio lists, and adding or removing one. --json gives each with its name,
target and built app, for the studio."""
import json
from pathlib import Path

from . import host, settings, theme, workflow


def describe_project(path):
    """A listed project's name, target and newest built app, as the studio shows it."""
    folder = Path(path)
    entry = {"path": path, "name": folder.name, "target": "?", "exists": folder.is_dir(), "built": None}
    if workflow.is_project(folder):
        details = workflow.describe(folder)
        entry["name"] = details.get("name", folder.name)
        entry["target"] = details.get("target", "?")
        try:
            entry["built"] = host.built_app(folder).name
        except (FileNotFoundError, host.Unsupported):
            pass
    return entry


def run(arguments):
    try:
        if arguments.action == "add":
            folder = str(workflow.find_project(arguments.path))
            paths = settings.load_projects()
            if folder not in paths:
                settings.save_projects(paths + [folder])
            theme.ok("added %s" % folder)
            return 0
        if arguments.action == "remove":
            settings.save_projects([path for path in settings.load_projects() if path != arguments.path])
            theme.ok("removed %s" % arguments.path)
            return 0
    except (workflow.WorkflowError, settings.SettingsError, OSError) as problem:
        theme.error(str(problem))
        return 1
    listed = [describe_project(path) for path in settings.load_projects()]
    if arguments.json:
        print(json.dumps(listed, indent=2))
        return 0
    theme.banner("Projects")
    for project in listed:
        print("  " + theme.paint(project["name"], theme.TEXT, bold=True) + "  " + theme.tag(project["target"]))
        theme.note("  " + project["path"] + ("" if project["exists"] else "  (missing)"))
    return 0


def add_command(commands):
    projects = commands.add_parser("projects", help="the projects the studio lists; add or remove one")
    projects.add_argument("action", nargs="?", choices=["list", "add", "remove"], default="list")
    projects.add_argument("path", nargs="?", help="the project's folder, for add and remove")
    projects.add_argument("--json", action="store_true", help="as JSON")
    projects.set_defaults(handler=run)
