"""`recomp graphics`, and the --graphics option of `recomp build` and `recomp run`: which renderer a game uses.

A graphics choice is a name with what it changes:

  make   variables for the project's build (win32's D3D9_BACKEND...). A choice that has any is built into a folder of
         its own, build-<name>/, next to the project's usual build/, so switching back and forth doesn't rebuild.
  build  another choice's name, to share that one's build folder (the two must have the same make variables).
  env    environment variables for the game when it starts (a debug switch, a driver's path...). A value may hold
         {path}: a file the developer names with the choice (--graphics custom-d3d9=/path/to/libd3d9.dylib).

`recomp run --hud` (or --full-hud) also turns on macOS's Metal performance HUD, whatever the choice.

The game also starts with RT_GRAPHICS=<name>, so a project that has two renderers in one build (its own Metal
renderer next to the game's Vulkan calls, say) can pick between them in its own code.

"default" is always there and changes nothing: the project as its own Makefile builds it, which is what a player
gets. Each target has the choices the framework itself knows (BUILT_IN), and a project adds its own, or replaces one
of those, in its recomp.json:

  "graphics": {
    "choices": {
      "shadow": { "label": "Metal renderer checked against DXVK", "make": { "D3D9_BACKEND": "dxvk" },
                  "env": { "RT_METAL_SHADOW": "1" } }
    }
  }
"""
import json
from dataclasses import dataclass, field

from . import theme, workflow

DEFAULT = "default"


@dataclass
class Choice:
    name: str
    label: str
    about: str = ""
    make: dict = field(default_factory=dict)
    env: dict = field(default_factory=dict)
    build: str = ""   # the choice whose build this one shares (the same make variables); empty: its own

    @property
    def needs_path(self):
        return any("{path}" in value for value in self.env.values())

    @property
    def build_folder(self):
        """The folder of the project its build goes to."""
        return "build-" + (self.build or self.name) if self.make else "build"


PROJECT_DEFAULT = Choice(DEFAULT, "Project default", "As the project's Makefile builds it: what a player gets.")

BUILT_IN = {
    "win32": [
        Choice("dxvk", "DXVK", "The game's own Direct3D 9 calls, on DXVK (Vulkan) and KosmicKrisp (Metal).",
               make={"D3D9_BACKEND": "dxvk"}),
        Choice("own", "The project's renderer",
               "No Direct3D 9 backend in the build: the project's code in src/ renders (on win32's Metal renderer).",
               make={"D3D9_BACKEND": "none"}),
        Choice("custom-d3d9", "A Direct3D 9 library of yours",
               "The game's Direct3D 9 calls go to the library you name (a d3d9 implementation built for macOS).",
               make={"D3D9_BACKEND": "dxvk"}, env={"RT_D3D9_LIBRARY": "{path}"}, build="dxvk"),
    ],
    "win64": [
        Choice("own", "The project's renderer",
               "The project's code in src/ renders (a native Metal renderer), not the game's Vulkan or OpenGL calls. "
               "The project picks it when the game starts with RT_GRAPHICS=own."),
        Choice("kosmickrisp", "KosmicKrisp",
               "The game's own Vulkan calls, on the Vulkan driver the app bundles. A project with a renderer of its "
               "own steps aside when the game starts with RT_GRAPHICS=kosmickrisp."),
        Choice("dxmt", "DXMT",
               "The game's Direct3D 11 calls, on DXMT (Metal). The first build downloads and builds DXMT and the "
               "LLVM libraries it needs. New: no game has been run on it yet.",
               make={"D3D11_BACKEND": "dxmt"}),
        Choice("custom-vulkan", "A Vulkan driver of yours",
               "The game's Vulkan calls go to the driver whose ICD file (.json) you name: MoltenVK, or your own.",
               env={"VK_DRIVER_FILES": "{path}"}),
    ],
    "mac32": [
        Choice("own", "The project's renderer",
               "The project's code in src/ renders, not the game's OpenGL calls. The project picks it when the game "
               "starts with RT_GRAPHICS=own."),
        Choice("opengl", "The game's OpenGL",
               "The game's own OpenGL calls, on the system's OpenGL. A project with a renderer of its own steps "
               "aside when the game starts with RT_GRAPHICS=opengl."),
    ],
}


class GraphicsError(Exception):
    pass


def from_project(name, entry):
    """A choice a project declares in its recomp.json."""
    if not isinstance(entry, dict):
        raise GraphicsError('recomp.json: the graphics choice "%s" must be an object' % name)
    make, env = entry.get("make", {}), entry.get("env", {})
    for what, variables in (("make", make), ("env", env)):
        if not isinstance(variables, dict) or not all(isinstance(value, str) for value in variables.values()):
            raise GraphicsError('recomp.json: "%s" of the graphics choice "%s" must map names to text' % (what, name))
    return Choice(name, entry.get("label", name), entry.get("about", ""), dict(make), dict(env),
                  entry.get("build", ""))


def choices(project):
    """Every choice of the project, the default first: {name: Choice}."""
    details = workflow.describe(project)
    found = {DEFAULT: PROJECT_DEFAULT}
    for choice in BUILT_IN.get(details.get("target"), []):
        found[choice.name] = choice
    declared = details.get("graphics", {}).get("choices", {})
    for name, entry in declared.items():
        if name == DEFAULT:
            raise GraphicsError('recomp.json: "default" is the project as it is; give the graphics choice another name')
        found[name] = from_project(name, entry)
    return found


def pick(project, wanted, for_build=False):
    """The choice named by `wanted` ("name", or "name=path" for one that needs a file) and its path.
    Nothing wanted: the default. A build doesn't need the file, only starting the game does."""
    name, _, path = (wanted or DEFAULT).partition("=")
    available = choices(project)
    if name not in available:
        raise GraphicsError('no graphics choice "%s" here; there are: %s' % (name, ", ".join(available)))
    choice = available[name]
    if for_build:
        return choice, path
    if choice.needs_path and not path:
        raise GraphicsError('"%s" needs a file: --graphics %s=/path/to/it' % (name, name))
    if path and not choice.needs_path:
        raise GraphicsError('"%s" takes no file' % name)
    return choice, path


# The game is told which choice it was started with, so a project that has more than one renderer in a build can
# pick between them (getenv in its own code). Not set for the default: the project then does what it ships with.
CHOICE_VARIABLE = "RT_GRAPHICS"


def game_environment(choice, path):
    """The environment variables the choice sets for the game."""
    if choice.name == DEFAULT:
        return {}
    environment = {CHOICE_VARIABLE: choice.name}
    environment.update({name: value.replace("{path}", path) for name, value in choice.env.items()})
    return environment


# macOS's Metal performance HUD, drawn over anything that presents with Metal (a project's own renderer, DXMT,
# Vulkan on KosmicKrisp). The system reads these when the game starts; they go with any graphics choice.
HUD_OFF, HUD_ON, HUD_FULL = "", "on", "full"
HUD_ENVIRONMENT = {"MTL_HUD_ENABLED": "1"}
# every element the HUD has, and the time each render pass takes
FULL_HUD_ENVIRONMENT = {
    "MTL_HUD_ENABLED": "1",
    "MTL_HUD_ENCODER_TIMING_ENABLED": "1",
    "MTL_HUD_ELEMENTS": "rosetta,layersize,layerscale,memory,fps,frameinterval,gputime,thermal,frameintervalgraph,"
                        "presentdelay,frameintervalhistogram,metalcpu,gputimeline,shaders,framenumber,disk,fpsgraph,"
                        "toplabeledcommandbuffers,toplabeledencoders",
}


def hud_environment(hud):
    """The environment variables for the Metal HUD: HUD_OFF, HUD_ON or HUD_FULL."""
    if hud == HUD_FULL:
        return dict(FULL_HUD_ENVIRONMENT)
    if hud == HUD_ON:
        return dict(HUD_ENVIRONMENT)
    return {}


def make_flags(choice):
    """The choice's build variables as make reads them from MAKEFLAGS: like variables on its command line, they win
    over the project's Makefile. Empty for a choice that builds as the project does."""
    if not choice.make:
        return ""
    variables = dict(choice.make, BUILD=choice.build_folder)
    for name, value in variables.items():
        if any(character.isspace() for character in name + value):
            raise GraphicsError('the build variable %s of "%s" has a space in it' % (name, choice.name))
    return " ".join("%s=%s" % (name, value) for name, value in variables.items())


# ---------- the command ----------

def describe(project):
    """The project's choices as plain data (for --json and the project manager)."""
    listed = []
    for choice in choices(project).values():
        built = any((project / choice.build_folder).glob("*.app"))
        listed.append({"name": choice.name, "label": choice.label, "about": choice.about, "make": choice.make,
                       "env": choice.env, "needs_path": choice.needs_path, "build_folder": choice.build_folder,
                       "built": built})
    return listed


def run(arguments):
    try:
        project = workflow.find_project(arguments.project)
        listed = describe(project)
    except (workflow.WorkflowError, GraphicsError, OSError, ValueError) as problem:
        if arguments.json:
            print(json.dumps({"error": str(problem)}))
        else:
            theme.error(str(problem))
        return 1
    if arguments.json:
        print(json.dumps(listed, indent=2))
        return 0
    theme.banner("Graphics")
    workflow.show_project(project, workflow.describe(project))
    for entry in listed:
        state = "built" if entry["built"] else "not built"
        print("  " + theme.paint(entry["name"], theme.PRIMARY, bold=True) + "  " + entry["label"] +
              "  " + theme.tag(entry["build_folder"] + "/, " + state))
        if entry["about"]:
            theme.note("  " + entry["about"])
        changes = ["%s=%s" % pair for pair in entry["make"].items()] + ["%s=%s" % pair for pair in entry["env"].items()]
        if changes:
            theme.note("  " + "  ".join(changes))
        print()
    theme.note("recomp build --graphics NAME builds one, recomp run --graphics NAME starts it.")
    return 0
