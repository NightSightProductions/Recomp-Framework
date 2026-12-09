"""`recomp ide --xcode`: an Xcode project for a recomp project.

Xcode doesn't read compile_commands.json, so this writes <name>.xcodeproj from the same compile commands
(ide.compile_entries) with two targets:
  Build  an external build: `recomp build`, as on the command line and in the project manager;
  Index  never built: every source file with the exact flags its Makefile compiles it with, so Xcode's index
         (completion, jump to definition, the issue navigator's live checks) sees the code as the build does.
The scheme builds Build and runs the app it packages, under Xcode's debugger. The project holds this machine's
absolute paths, like compile_commands.json, so it stays out of git.
"""
import hashlib
import re
import shutil
import sys
from pathlib import Path

from . import host, workflow

# compile_commands arguments Xcode supplies itself (the source file after -c, the object file, the architecture),
# each followed by its value
DROPPED_FLAGS = {"-c", "-o", "-arch"}
PATH_FLAGS = ("-I", "-iquote", "-isystem", "-F", "-include")


def object_id(*names):
    """A stable 24-digit identifier for an object in project.pbxproj, so regenerating doesn't reshuffle it."""
    return hashlib.md5("/".join(names).encode()).hexdigest()[:24].upper()


def quote(value):
    """A value as project.pbxproj writes it: bare when it is a plain word, else in quotes."""
    text = str(value)
    if re.fullmatch(r"[A-Za-z0-9_./$]+", text):
        return text
    return '"' + text.replace("\\", "\\\\").replace('"', '\\"') + '"'


def file_flags(entry, project):
    """The flags of one compile command, as Xcode's per-file COMPILER_FLAGS: no compiler, file, output or
    architecture; include paths made absolute (Xcode compiles from its own folder)."""
    words = entry["arguments"][1:]
    flags = []
    deployment_target = None
    index = 0
    while index < len(words):
        word = words[index]
        index += 1
        if word in DROPPED_FLAGS:
            index += 1   # and its value
            continue
        if word.startswith("-mmacosx-version-min="):
            deployment_target = word.split("=", 1)[1]
            continue
        flag = next((prefix for prefix in PATH_FLAGS if word.startswith(prefix)), None)
        if flag and word == flag and index < len(words):   # "-I dir"
            word = flag + words[index]
            index += 1
        if flag:
            path = word[len(flag):]
            if not Path(path).is_absolute():
                path = str((project / path).resolve())
            word = flag + path
        flags.append(word)
    return flags, deployment_target


def shell_join(flags):
    return " ".join(flag if re.fullmatch(r"[A-Za-z0-9_./=+:,@%-]+", flag) else "'%s'" % flag.replace("'", "'\\''")
                    for flag in flags)


def app_path(project):
    """The app the build packages: the newest one built, else build/<APP_NAME>.app from the Makefile."""
    try:
        return workflow.newest_app(project)
    except (workflow.WorkflowError, host.Unsupported):
        pass
    makefile = project / "Makefile"
    found = re.search(r"^APP_NAME\s*[:?]?=\s*(.+)$", makefile.read_text(), re.M) if makefile.is_file() else None
    return project / "build" / (found.group(1).strip() + ".app") if found else None


def pbxproj(project, name, entries):
    """The text of project.pbxproj."""
    objects = []
    sources = []
    deployment_target = "13.0"
    for entry in sorted(entries, key=lambda entry: entry["file"]):
        path = entry["file"]
        flags, target = file_flags(entry, project)
        deployment_target = target or deployment_target
        sources.append((object_id("file", path), object_id("build", path), path, shell_join(flags)))

    for file_id, build_id, path, flags in sources:
        objects.append("%s = {isa = PBXFileReference; lastKnownFileType = %s; name = %s; path = %s; "
                       "sourceTree = \"<absolute>\"; };"
                       % (file_id, file_type(path), quote(Path(path).name), quote(path)))
        objects.append("%s = {isa = PBXBuildFile; fileRef = %s; settings = {COMPILER_FLAGS = %s; }; };"
                       % (build_id, file_id, quote(flags)))

    groups = group_by_folder(project, sources)
    main_group = object_id("group", "main")
    group_ids = []
    for folder, file_ids in groups:
        group_id = object_id("group", folder)
        group_ids.append(group_id)
        objects.append("%s = {isa = PBXGroup; children = (%s); name = %s; sourceTree = \"<group>\"; };"
                       % (group_id, ", ".join(file_ids), quote(folder)))
    objects.append("%s = {isa = PBXGroup; children = (%s); sourceTree = \"<group>\"; };"
                   % (main_group, ", ".join(group_ids)))

    python = shutil.which("python3") or sys.executable
    recomp = project / "framework" / "tools" / "recomp.py"
    build_target = object_id("target", "Build")
    index_target = object_id("target", "Index")
    index_phase = object_id("phase", "Index sources")
    index_product = object_id("product", "Index")
    objects.append("%s = {isa = PBXFileReference; explicitFileType = archive.ar; includeInIndex = 0; "
                   "path = libIndex.a; sourceTree = BUILT_PRODUCTS_DIR; };" % index_product)
    objects.append("%s = {isa = PBXLegacyTarget; buildArgumentsString = %s; buildConfigurationList = %s; "
                   "buildPhases = (); buildToolPath = %s; buildWorkingDirectory = %s; dependencies = (); "
                   "name = Build; passBuildSettingsInEnvironment = 0; productName = Build; };"
                   % (build_target, quote("%s build" % recomp), object_id("configurations", "Build"),
                      quote(python), quote(str(project))))
    objects.append("%s = {isa = PBXSourcesBuildPhase; buildActionMask = 2147483647; files = (%s); "
                   "runOnlyForDeploymentPostprocessing = 0; };"
                   % (index_phase, ", ".join(build_id for _, build_id, _, _ in sources)))
    objects.append("%s = {isa = PBXNativeTarget; buildConfigurationList = %s; buildPhases = (%s); buildRules = (); "
                   "dependencies = (); name = Index; productName = Index; productReference = %s; "
                   "productType = \"com.apple.product-type.library.static\"; };"
                   % (index_target, object_id("configurations", "Index"), index_phase, index_product))

    index_settings = {"SDKROOT": "macosx", "ARCHS": "arm64", "MACOSX_DEPLOYMENT_TARGET": deployment_target,
                      "PRODUCT_NAME": "Index", "CLANG_ENABLE_MODULES": "NO", "CLANG_ENABLE_OBJC_ARC": "NO",
                      "GCC_TREAT_WARNINGS_AS_ERRORS": "NO", "ALWAYS_SEARCH_USER_PATHS": "NO",
                      "CODE_SIGNING_ALLOWED": "NO"}
    for owner, settings in (("Build", {"PRODUCT_NAME": "Build"}), ("Index", index_settings),
                            ("Project", {"SDKROOT": "macosx"})):
        configuration = object_id("configuration", owner)
        written = " ".join("%s = %s;" % (key, quote(value)) for key, value in sorted(settings.items()))
        objects.append("%s = {isa = XCBuildConfiguration; buildSettings = {%s }; name = Debug; };"
                       % (configuration, written))
        objects.append("%s = {isa = XCConfigurationList; buildConfigurations = (%s); "
                       "defaultConfigurationIsVisible = 0; defaultConfigurationName = Debug; };"
                       % (object_id("configurations", owner), configuration))

    root = object_id("project", name)
    objects.append("%s = {isa = PBXProject; buildConfigurationList = %s; compatibilityVersion = \"Xcode 14.0\"; "
                   "mainGroup = %s; projectDirPath = %s; projectRoot = \"\"; targets = (%s, %s); };"
                   % (root, object_id("configurations", "Project"), main_group, quote(str(project)),
                      build_target, index_target))
    body = "\n".join("\t\t" + line for line in objects)
    return ("// !$*UTF8*$!\n{\n\tarchiveVersion = 1;\n\tclasses = {};\n\tobjectVersion = 56;\n\tobjects = {\n"
            "%s\n\t};\n\trootObject = %s;\n}\n" % (body, root))


def file_type(path):
    return {".c": "sourcecode.c.c", ".m": "sourcecode.c.objc", ".mm": "sourcecode.cpp.objcpp",
            ".cpp": "sourcecode.cpp.cpp", ".cc": "sourcecode.cpp.cpp"}.get(Path(path).suffix, "text")


def group_by_folder(project, sources):
    """[(folder shown in Xcode's navigator, [file ids])]: the project's own folders, and the framework's."""
    groups = {}
    framework = (project / "framework").resolve()
    for file_id, _, path, _ in sources:
        folder = Path(path).parent
        try:
            label = "framework/" + str(folder.relative_to(framework))
        except ValueError:
            try:
                label = str(folder.relative_to(project.resolve())) or "."
            except ValueError:
                label = str(folder)
        groups.setdefault(label, []).append(file_id)
    return sorted(groups.items())


def scheme(project, name, app):
    """A shared scheme: build with the Build target, run the app it packages."""
    build_target = object_id("target", "Build")
    reference = ('<BuildableReference BuildableIdentifier = "primary" BlueprintIdentifier = "%s" '
                 'BuildableName = "Build" BlueprintName = "Build" ReferencedContainer = "container:%s.xcodeproj">'
                 '</BuildableReference>' % (build_target, name))
    run = ""
    if app:
        run = ('<PathRunnable runnableDebuggingMode = "0" FilePath = "%s"></PathRunnable>' % app)
    return ('<?xml version="1.0" encoding="UTF-8"?>\n<Scheme LastUpgradeVersion = "1500" version = "1.7">\n'
            '<BuildAction parallelizeBuildables = "YES" buildImplicitDependencies = "YES"><BuildActionEntries>'
            '<BuildActionEntry buildForTesting = "NO" buildForRunning = "YES" buildForProfiling = "NO" '
            'buildForArchiving = "NO" buildForAnalyzing = "NO">%s</BuildActionEntry></BuildActionEntries>'
            '</BuildAction>\n'
            '<LaunchAction buildConfiguration = "Debug" selectedDebuggerIdentifier = '
            '"Xcode.DebuggerFoundation.Debugger.LLDB" selectedLauncherIdentifier = '
            '"Xcode.DebuggerFoundation.Launcher.LLDB" launchStyle = "0" useCustomWorkingDirectory = "NO" '
            'ignoresPersistentStateOnLaunch = "NO" debugDocumentVersioning = "YES" allowLocationSimulation = "NO">'
            '%s<MacroExpansion>%s</MacroExpansion></LaunchAction>\n</Scheme>\n' % (reference, run, reference))


def write_project(project, entries):
    """<name>.xcodeproj in project, for the compile entries; returns its path."""
    name = re.sub(r"[^A-Za-z0-9_-]", "", workflow.describe(project).get("name", project.name)) or "Recomp"
    bundle = project / (name + ".xcodeproj")
    (bundle / "xcshareddata" / "xcschemes").mkdir(parents=True, exist_ok=True)
    (bundle / "project.pbxproj").write_text(pbxproj(project, name, entries))
    (bundle / "xcshareddata" / "xcschemes" / (name + ".xcscheme")).write_text(scheme(project, name, app_path(project)))
    return bundle
