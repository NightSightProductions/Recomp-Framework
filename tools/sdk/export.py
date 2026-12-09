"""`recomp export` and `recomp platforms`: a build of the project packaged to hand to players, per platform.

`recomp platforms` lists every platform an export has (Mac, iPhone and iPad, the iOS Simulator, and the planned
Windows and Linux), whether the project can be exported for it, and why not. `recomp export --platform NAME` builds
the project for it (as `recomp build --platform NAME`; --no-build packages the last build) and packages the app into
the project's export/ folder:

- macos: the .app in a zip, as the Finder's Compress makes it (the app isn't notarized: that needs the developer's
  Apple ID, `xcrun notarytool`);
- ios: an .ipa (the app in a Payload folder, zipped), which Xcode's Devices window, Apple Configurator and
  `xcrun devicectl device install app` install. Only an app signed for a device installs on it (docs/ios.md);
- ios-simulator: the .app in a zip, for `xcrun simctl install`.

A project with a recomplauncher.json (docs/recomp-launcher.md) also gets the Mac release in the form Recomp Launcher
reads: the .app and recomplauncher.json at the top of a zip named <App>-<version>-macos-arm64.zip.
"""
import json
import plistlib
import shutil
import subprocess
import tempfile
from pathlib import Path

from . import graphics, host, platforms, theme, workflow


def zip_folder(folder, archive, keep_mac_metadata=True):
    """A zip of folder (kept as the archive's top folder). keep_mac_metadata: macOS's resource forks and extended
    attributes go in as the Finder's Compress puts them (__MACOSX); an .ipa has none."""
    archive.unlink(missing_ok=True)
    metadata = ["--sequesterRsrc"] if keep_mac_metadata else ["--norsrc", "--noextattr", "--noqtn"]
    subprocess.run(["ditto", "-c", "-k"] + metadata + ["--keepParent", str(folder), str(archive)], check=True)


def is_signed_ad_hoc(app):
    """Whether the app has only an ad-hoc signature (which a device refuses)."""
    shown = subprocess.run(["codesign", "-dv", str(app)], capture_output=True, text=True)
    return "Signature=adhoc" in shown.stderr


def package(app, platform, archive_stem, folder):
    """The app packaged for players of the platform, in folder; returns the file made."""
    folder.mkdir(parents=True, exist_ok=True)
    if platform == "ios":
        archive = folder / (archive_stem + ".ipa")
        with tempfile.TemporaryDirectory() as staging:
            payload = Path(staging) / "Payload"
            payload.mkdir()
            shutil.copytree(app, payload / app.name, symlinks=True)
            zip_folder(payload, archive, keep_mac_metadata=False)
        if is_signed_ad_hoc(app):
            theme.note("the app is signed ad hoc, so no device will install it: build with IOS_SIGN and IOS_PROFILE "
                       "(docs/ios.md)")
        return archive
    archive = folder / (archive_stem + ".zip")
    zip_folder(app, archive)
    if platform == platforms.DEFAULT:
        theme.note("not notarized: Gatekeeper asks players to allow it. `xcrun notarytool submit` with your Apple "
                   "ID notarizes the zip")
    return archive


LAUNCHER_MANIFEST = "recomplauncher.json"


def app_version(app):
    with open(app / "Contents" / "Info.plist", "rb") as f:
        return plistlib.load(f).get("CFBundleShortVersionString", "0")


def package_for_recomp_launcher(app, manifest, folder):
    """The Mac app as a Recomp Launcher release, in folder; returns the file made."""
    with open(manifest) as f:
        if "start" not in json.load(f):
            raise workflow.WorkflowError("%s has no \"start\": the launcher wouldn't know what to run" % manifest)
    archive = folder / ("%s-%s-macos-arm64.zip" % (app.stem, app_version(app)))
    archive.unlink(missing_ok=True)
    with tempfile.TemporaryDirectory() as staging:
        shutil.copytree(app, Path(staging) / app.name, symlinks=True)
        shutil.copy2(manifest, Path(staging) / LAUNCHER_MANIFEST)
        command = ["ditto", "-c", "-k", "--norsrc", "--noextattr", "--noqtn", staging, str(archive)]
        subprocess.run(command, check=True)
    return archive


def export(arguments):
    project = workflow.find_project(arguments.project)
    settings = workflow.describe(project)
    platforms.check(arguments.platform, settings.get("target", "?"))
    if not host.MACOS:
        raise host.Unsupported("exports are made on a Mac for now")
    if not arguments.no_build:
        status = workflow.build(str(project), arguments.game, arguments.graphics, arguments.platform)
        if status != 0:
            return status
    choice, _ = graphics.pick(project, arguments.graphics, for_build=True)
    app = workflow.newest_app(project, platforms.build_folder(choice.build_folder, arguments.platform))
    stem = "%s-%s" % (app.stem, arguments.platform)
    if choice.name != "default":
        stem += "-" + choice.name
    folder = Path(arguments.out).expanduser().resolve() if arguments.out else project / "export"
    theme.note("packaging %s" % app)
    archive = package(app, arguments.platform, stem, folder)
    theme.ok("exported %s" % archive)
    manifest = project / LAUNCHER_MANIFEST
    if arguments.platform == platforms.DEFAULT and manifest.exists():
        theme.ok("exported %s (for Recomp Launcher)" % package_for_recomp_launcher(app, manifest, folder))
    return 0


def run_export(arguments):
    theme.banner("Export")
    try:
        return export(arguments)
    except (workflow.WorkflowError, graphics.GraphicsError, platforms.PlatformError, host.Unsupported,
            subprocess.CalledProcessError, OSError, json.JSONDecodeError) as problem:
        theme.error(str(problem))
        return 1


def run_platforms(arguments):
    try:
        project = workflow.find_project(arguments.project)
        target = workflow.describe(project).get("target", "?")
    except workflow.WorkflowError:
        target = "?"
    described = platforms.describe(target)
    if arguments.json:
        print(json.dumps(described, indent=2))
        return 0
    theme.banner("Platforms")
    for platform in described:
        label = platform["label"] + (" (experimental)" if platform["experimental"] else "")
        print("  " + theme.paint(platform["name"], theme.TEXT, bold=True) + "  " + label)
        if not platform["available"]:
            theme.note("  " + platform["reason"])
    return 0


def add_commands(commands):
    exporting = commands.add_parser("export", help="build the project and package it for players of a platform")
    exporting.add_argument("--platform", choices=platforms.ALL, default=platforms.DEFAULT,
                           help="for this platform (default macos; `recomp platforms` lists them)")
    exporting.add_argument("--graphics", metavar="NAME[=FILE]", help="with this graphics choice (`recomp graphics`)")
    exporting.add_argument("--no-build", action="store_true", help="package the last build as it is")
    exporting.add_argument("--out", metavar="FOLDER", help="where the package goes (default: the project's export/)")
    exporting.add_argument("-C", "--project", help="the project's folder (default: the one around this folder)")
    exporting.add_argument("game", nargs="?", help="the game's folder, for a build that needs it")
    exporting.set_defaults(handler=run_export)
    listing = commands.add_parser("platforms", help="the platforms a project can be exported for, and why not")
    listing.add_argument("--json", action="store_true", help="as JSON")
    listing.add_argument("-C", "--project", help="the project's folder (default: the one around this folder)")
    listing.set_defaults(handler=run_platforms)
