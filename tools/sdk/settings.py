"""The SDK's own settings and the studio's list of projects, kept in host.data_folder().

`recomp settings` shows and changes the settings; the project manager's SDK page does the same. Both files are
JSON, so a person can read and edit them too.
"""
import json

from . import host, theme

SETTINGS_FILE = host.data_folder() / "settings.json"
PROJECTS_FILE = host.data_folder() / "projects.json"

# name: what it is for
KEYS = {
    "editor": "the editor `recomp ide --open` and Launch IDE use (default: the first one installed)",
    "projects_folder": "where the project manager suggests putting new projects",
}


class SettingsError(Exception):
    pass


def read_json(path, default):
    try:
        return json.loads(path.read_text())
    except (OSError, ValueError):
        return default


def write_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, indent=2) + "\n")


# ---------- settings ----------

def load():
    values = read_json(SETTINGS_FILE, {})
    if not isinstance(values, dict):
        return {}
    return {key: value for key, value in values.items() if key in KEYS and isinstance(value, str)}


def get(key):
    return load().get(key, "")


def change(key, value):
    """Sets key to value; an empty value goes back to the default."""
    if key not in KEYS:
        raise SettingsError("no setting %r: one of %s" % (key, ", ".join(KEYS)))
    if key == "editor" and value and value not in dict(host.EDITORS):
        raise SettingsError("unknown editor %r: one of %s" % (value, ", ".join(dict(host.EDITORS))))
    values = load()
    if value:
        values[key] = value
    else:
        values.pop(key, None)
    write_json(SETTINGS_FILE, values)


# ---------- the project manager's projects ----------

def load_projects():
    try:
        return [entry["path"] for entry in read_json(PROJECTS_FILE, [])]
    except (KeyError, TypeError):
        return []


def save_projects(paths):
    write_json(PROJECTS_FILE, [{"path": path} for path in paths])


# ---------- recomp settings ----------

def run(arguments):
    theme.banner("Settings")
    try:
        if arguments.key is not None and (arguments.value is not None or arguments.unset):
            change(arguments.key, "" if arguments.unset else arguments.value)
            theme.ok("%s %s" % (arguments.key, "back to its default" if arguments.unset else "= " + arguments.value))
            return 0
        if arguments.key is not None and arguments.key not in KEYS:
            raise SettingsError("no setting %r: one of %s" % (arguments.key, ", ".join(KEYS)))
    except (SettingsError, OSError) as problem:
        theme.error(str(problem))
        return 1
    values = load()
    for key, purpose in KEYS.items():
        if arguments.key in (None, key):
            theme.item(key, values.get(key) or "(default)", width=16)
            theme.note(" " * 18 + purpose)   # under the value
    print()
    theme.note("in %s" % SETTINGS_FILE)
    return 0
