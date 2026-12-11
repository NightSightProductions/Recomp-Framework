"""`recomp update`: newer versions of the framework this command runs from, and of Recomp Studio.

Nothing changes until asked. `recomp update` (--json for the studio) only looks; `recomp update framework` and
`recomp update studio --into PATH` install.

The framework updates as git does: its branch is fast-forwarded to its upstream, then its submodules follow. A
checkout with local changes, without an upstream, or whose history has diverged from it is left alone, with the
reason. Game projects keep the framework they pin (their own framework/ submodule): moving one to a newer framework
stays a step of its own.

The studio updates from the newest GitHub release with a version tag (v1.0.0; .github/workflows/studio.yml):
the package for this OS replaces the app (macOS) or the folder (Windows, Linux) the studio runs from. A studio
built from a checkout by `recomp studio` has no version; it follows the framework instead, and is rebuilt when the
framework changes.
"""
import json
import os
import shutil
import subprocess
import tarfile
import tempfile
import urllib.request
import zipfile
from pathlib import Path

from . import host, theme

FRAMEWORK = Path(__file__).resolve().parents[2]
# RECOMP_UPDATE_REPO: another GitHub repository to take studio releases from (a fork)
RELEASES_REPO = os.environ.get("RECOMP_UPDATE_REPO", "NightSightProductions/Recomp-Framework")
STUDIO_TAG_PREFIX = "v"   # a version tag: v1.0.0
REQUEST_SECONDS = 15


class UpdateError(Exception):
    pass


# ---------------- the framework ----------------

def git(*arguments, check=True):
    return subprocess.run(["git", "-C", str(FRAMEWORK)] + list(arguments), capture_output=True, text=True,
                          check=check)


def framework_status(fetch=True):
    """Where the framework's checkout stands against its upstream: {path, branch, upstream, behind, ahead, dirty,
    can_update, reason}. fetch: ask the upstream for news first (needs the network)."""
    status = {"path": str(FRAMEWORK), "branch": "", "upstream": "", "behind": 0, "ahead": 0, "dirty": False,
              "can_update": False, "reason": ""}
    if not (FRAMEWORK / ".git").exists():
        status["reason"] = "the framework isn't a git checkout"
        return status
    status["branch"] = git("rev-parse", "--abbrev-ref", "HEAD").stdout.strip()
    upstream = git("rev-parse", "--abbrev-ref", "--symbolic-full-name", "@{upstream}", check=False)
    if upstream.returncode != 0:
        status["reason"] = "the branch %s has no upstream to update from" % status["branch"]
        return status
    status["upstream"] = upstream.stdout.strip()
    if fetch:
        fetched = git("fetch", "--quiet", check=False)
        if fetched.returncode != 0:
            status["reason"] = "couldn't reach the upstream: %s" % fetched.stderr.strip()
            return status
    counts = git("rev-list", "--left-right", "--count", "HEAD...@{upstream}").stdout.split()
    status["ahead"] = int(counts[0])
    status["behind"] = int(counts[1])
    status["dirty"] = bool(git("status", "--porcelain", "--untracked-files=no").stdout.strip())
    if status["behind"] == 0:
        status["reason"] = "up to date"
    elif status["dirty"]:
        status["reason"] = "the checkout has local changes"
    elif status["ahead"] > 0:
        status["reason"] = "the branch has commits of its own the upstream doesn't have"
    else:
        status["can_update"] = True
    return status


def update_framework():
    status = framework_status()
    if not status["can_update"]:
        raise UpdateError("the framework isn't updated: %s" % status["reason"])
    theme.note("%d new commits from %s" % (status["behind"], status["upstream"]))
    subprocess.run(["git", "-C", str(FRAMEWORK), "merge", "--ff-only", "@{upstream}"], check=True)
    subprocess.run(["git", "-C", str(FRAMEWORK), "submodule", "update", "--init", "--recursive"], check=True)
    theme.ok("the framework is up to date")


# ---------------- the studio ----------------

def studio_package_name():
    """The name .github/workflows/studio.yml gives this OS's package."""
    if host.MACOS:
        return "RecompStudio-macos-arm64.zip"
    if host.WINDOWS:
        return "RecompStudio-windows-x64.zip"
    return "RecompStudio-linux-x64.tar.gz"


def version_numbers(version):
    """"1.2.10" as (1, 2, 10), for comparing; a part that isn't a number counts as 0."""
    numbers = []
    for part in version.split("."):
        numbers.append(int(part) if part.isdigit() else 0)
    return tuple(numbers)


def fetch_json(url):
    request = urllib.request.Request(url, headers={"Accept": "application/vnd.github+json",
                                                   "User-Agent": "recomp-update"})
    with urllib.request.urlopen(request, timeout=REQUEST_SECONDS) as response:
        return json.load(response)


def latest_studio_release():
    """The newest studio release on GitHub: {version, tag, url (this OS's package), notes}, or None."""
    releases = fetch_json("https://api.github.com/repos/%s/releases?per_page=30" % RELEASES_REPO)
    newest = None
    for release in releases:
        tag = release.get("tag_name", "")
        if release.get("draft") or not tag.startswith(STUDIO_TAG_PREFIX):
            continue
        version = tag[len(STUDIO_TAG_PREFIX):]
        if newest and version_numbers(version) <= version_numbers(newest["version"]):
            continue
        package = next((asset for asset in release.get("assets", []) if asset["name"] == studio_package_name()),
                       None)
        if package:
            newest = {"version": version, "tag": tag, "url": package["browser_download_url"],
                      "notes": release.get("body") or ""}
    return newest


def studio_status(current_version):
    """{current, latest, url, available, reason}: whether a newer studio than current_version is released."""
    status = {"current": current_version, "latest": "", "url": "", "available": False, "reason": ""}
    if not current_version:
        status["reason"] = "this studio was built from the framework, and follows it"
        return status
    try:
        latest = latest_studio_release()
    except (OSError, ValueError) as problem:
        status["reason"] = "couldn't ask GitHub: %s" % problem
        return status
    if not latest:
        status["reason"] = "no studio release for this system yet"
        return status
    status["latest"] = latest["version"]
    status["url"] = latest["url"]
    status["available"] = version_numbers(latest["version"]) > version_numbers(current_version)
    status["reason"] = "" if status["available"] else "up to date"
    return status


def unpack(archive, into):
    """The package's contents in into. On macOS ditto keeps the app's links and permissions as the zip has them."""
    if archive.name.endswith(".tar.gz"):
        with tarfile.open(archive) as packed:
            if hasattr(tarfile, "data_filter"):   # Python 3.12 and the security releases before it
                packed.extractall(into, filter="data")
            else:
                packed.extractall(into)
    elif host.MACOS:
        subprocess.run(["ditto", "-x", "-k", str(archive), str(into)], check=True)
    else:
        with zipfile.ZipFile(archive) as packed:
            packed.extractall(into)


def replace_app(target, new_studio):
    """macOS: the new app in place of the old one. The old one is moved aside first and only removed once the new one
    is in place; the running studio keeps the files it has open."""
    old_studio = target.with_name(target.name + ".old")
    shutil.rmtree(old_studio, ignore_errors=True)
    target.rename(old_studio)
    try:
        shutil.move(str(new_studio), str(target))
    except OSError:
        old_studio.rename(target)
        raise
    shutil.rmtree(old_studio, ignore_errors=True)


def replace_folder_files(target, new_studio):
    """Windows and Linux: each of the new folder's files in place of the old one's. Windows doesn't let a running
    program's folder be renamed, but does let its files be: each old file is renamed to *.old first, and the next
    update removes those."""
    for leftover in target.glob("*.old"):
        try:
            leftover.unlink()
        except OSError:
            pass   # still in use: the next update removes it
    for new_file in new_studio.iterdir():
        old_file = target / new_file.name
        if old_file.exists():
            aside = old_file.with_name(old_file.name + ".old")
            if aside.exists():
                aside.unlink()
            old_file.rename(aside)
        shutil.move(str(new_file), str(old_file))


def install_studio(target):
    """The newest studio release in place of target (the running studio's app or folder)."""
    target = Path(target)
    latest = latest_studio_release()
    if not latest:
        raise UpdateError("there's no studio release for this system")
    with tempfile.TemporaryDirectory() as work:
        archive = Path(work) / studio_package_name()
        theme.note("downloading Recomp Studio %s" % latest["version"])
        with urllib.request.urlopen(latest["url"], timeout=REQUEST_SECONDS) as response, open(archive, "wb") as out:
            shutil.copyfileobj(response, out)
        unpacked = Path(work) / "unpacked"
        unpack(archive, unpacked)
        new_studio = unpacked / ("Recomp Studio.app" if host.MACOS else "Recomp Studio")
        if not new_studio.exists():
            raise UpdateError("the package has no %s" % new_studio.name)
        if host.MACOS:
            replace_app(target, new_studio)
        else:
            replace_folder_files(target, new_studio)
    theme.ok("Recomp Studio %s is installed at %s" % (latest["version"], target))


# ---------------- the command ----------------

def run(arguments):
    try:
        if arguments.what == "framework":
            theme.banner("Update")
            update_framework()
            return 0
        if arguments.what == "studio":
            if not arguments.into:
                raise UpdateError("--into: the studio's app or folder to replace")
            theme.banner("Update")
            install_studio(arguments.into)
            return 0
        found = {"framework": framework_status(), "studio": studio_status(arguments.studio_version)}
        if arguments.json:
            print(json.dumps(found, indent=2))
            return 0
        theme.banner("Update")
        framework = found["framework"]
        if framework["can_update"]:
            theme.ok("framework: %d new commits (`recomp update framework`)" % framework["behind"])
        else:
            theme.note("framework: %s" % framework["reason"])
        studio = found["studio"]
        if studio["available"]:
            theme.ok("studio: %s is out (the studio's Update button installs it)" % studio["latest"])
        else:
            theme.note("studio: %s" % studio["reason"])
        return 0
    except (UpdateError, OSError, subprocess.CalledProcessError) as problem:
        theme.error(str(problem))
        return 1


def add_command(commands):
    update = commands.add_parser("update", help="newer versions of the framework and of the studio")
    update.add_argument("what", nargs="?", choices=["framework", "studio"],
                        help="install that update (without it: only look)")
    update.add_argument("--into", help="studio: the studio's app or folder to replace")
    update.add_argument("--studio-version", default="", help="the running studio's version, to compare")
    update.add_argument("--json", action="store_true", help="as JSON")
    update.set_defaults(handler=run)
