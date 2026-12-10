#!/usr/bin/env python3
"""Create and build a game project: python3 tools/port_game.py '/path/to/game'."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import urllib.request

FW = Path(__file__).resolve().parents[1]

# Tested external inputs that no game project should carry itself: the DXVK Windows x64 modules (the projects live
# under folders whose names contain spaces, and shipping 7 MB of DLLs in each one is pointless) and the KosmicKrisp
# stage (building Mesa takes many minutes; every port reuses the same driver). Both are fetched/built once into a
# cache shared by all ports, overridable with $RECOMP_CACHE.
DXVK_VERSION = "2.7.1"
DXVK_URL = ("https://github.com/doitsujin/dxvk/releases/download/v%s/dxvk-%s.tar.gz" %
            (DXVK_VERSION, DXVK_VERSION))
CACHE_ROOT = Path(os.environ.get("RECOMP_CACHE") or (Path.home() / "Library/Caches/recomp-framework"))


def pe_machine(path):
    with path.open("rb") as f:
        if f.read(2) != b"MZ":
            raise ValueError("Not a Windows executable: " + str(path))
        f.seek(60)
        offset = struct.unpack("<I", f.read(4))[0]
        f.seek(offset)
        if f.read(4) != b"PE\0\0":
            raise ValueError("Invalid PE header: " + str(path))
        return struct.unpack("<H", f.read(2))[0]


def choose_exe(folder, specified=None):
    if specified:
        p = (folder / specified).resolve()
        if not p.is_file():
            raise ValueError("Executable not found: " + str(p))
        return p
    candidates = []
    for p in folder.rglob("*"):
        if p.suffix.lower() != ".exe":
            continue
        if any(re.search(r"redist|unins|setup|installer|crash|launcher", part, re.I)
               for part in p.relative_to(folder).parts):
            continue
        try:
            if pe_machine(p) in (0x14c, 0x8664):
                candidates.append(p)
        except (ValueError, struct.error):
            continue
    if len(candidates) == 1:
        return candidates[0]
    if not candidates:
        raise ValueError("No supported Windows executable found.")
    print("Select the game executable:")
    for i, p in enumerate(candidates, 1):
        print("  %d. %s" % (i, p.relative_to(folder)))
    if not sys.stdin.isatty():
        raise ValueError("Multiple executables: run again with --exe 'relative/path.exe'.")
    choice = int(input("Number: "))
    if choice < 1 or choice > len(candidates):
        raise ValueError("Invalid executable selection.")
    return candidates[choice - 1]


def run(command, cwd, log, env):
    print("  " + " ".join(str(x) for x in command), flush=True)
    with log.open("ab") as out:
        out.write(("\n$ " + repr(command) + "\n").encode())
        out.flush()
        result = subprocess.run([str(x) for x in command], cwd=cwd, env=env,
                                stdout=out, stderr=subprocess.STDOUT)
    if result.returncode:
        tail = log.read_text(errors="replace").splitlines()[-25:]
        raise RuntimeError("Command failed (exit %d):\n%s\nFull log: %s" %
                           (result.returncode, "\n".join(tail), log))


def run_visible(command, cwd, log, env):
    """Run a command, streaming combined output to the console and the build log."""
    print("  " + " ".join(str(x) for x in command), flush=True)
    with log.open("ab") as out:
        out.write(("\n$ " + repr(command) + "\n").encode())
        out.flush()
        line = b""
        process = subprocess.Popen([str(x) for x in command], cwd=cwd, env=env,
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        while True:
            chunk = process.stdout.read(1)
            if not chunk:
                break
            sys.stdout.buffer.write(chunk)
            sys.stdout.buffer.flush()
            out.write(chunk)
            out.flush()
        return process.wait()


def cstr(value):
    return json.dumps(str(value), ensure_ascii=True)


# Modules the 64-bit runtime translates from real DLLs rather than shimming natively. The rebase addresses keep
# them clear of the game (0x140000000) and each other in the guest DLL window (0x160000000-0x164000000).
DXVK_MODULES = (("d3d11", "dxvk-x64/d3d11.dll", "gen_d3d11", "160000000"),
                ("dxgi", "dxvk-x64/dxgi.dll", "gen_dxgi", "161400000"))
CRT_MODULES = (("msvcr110", "crt110/msvcr110.dll", "gen_msvcr110", "162000000"),
               ("msvcp110", "crt110/msvcp110.dll", "gen_msvcp110", "162800000"))


def needed_modules(imports):
    """Translated guest modules a 64-bit game's import table needs. The VC++ 2012 CRT (msvcr110/msvcp110) is
    translated from the real DLLs; DXVK provides d3d11/dxgi. Returns [(name, dll, gendir, rebase, extra), ...]."""
    lower = {i.lower() for i in imports}
    modules = []
    if "d3d11.dll" in lower:
        modules += [m + ("",) for m in DXVK_MODULES]
    if "msvcr110.dll" in lower and "msvcp110.dll" in lower:
        modules += [m + (" --table-targets",) if m[0] == "msvcr110" else m + ("",) for m in CRT_MODULES]
    return modules


def module_fragment(imports):
    """Makefile fragment for the translated modules `imports` needs (empty when none)."""
    modules = needed_modules(imports)
    if not modules:
        return ""
    lines = ["APP_FLAGS += --resource modules"]
    for name, dll, gendir, rebase, extra in modules:
        lines.append("$(eval $(call MODULE_RULES,%s,%s,%s,--rebase %s%s))" % (name, dll, gendir, rebase, extra))
    libs = " ".join("$(BUILD)/lib%s.a" % m[0] for m in modules)
    lines.append("EXTRA_LIBS_FORCE += " + libs)
    lines.append("$(BUILD)/boot: " + libs)
    return "\n".join(lines) + "\n"


def makefile_text(appname, slug, bits, imports, ffmpeg_out=None, game_data=None, app_sign=None):
    """The managed project Makefile. PYTHON is quoted so a project directory containing spaces still runs the
    venv interpreter as one word in the framework's recipes. A 32-bit build points FFMPEG_OUT at a space-free
    shared directory (ffmpeg's configure takes --prefix unquoted and records absolute paths). GAME_DATA makes the
    app bundle the game folder (a self-contained port); APP_SIGN chooses the (fast) signing mode."""
    prefix = ""
    if bits == 32 and ffmpeg_out:
        prefix += "FFMPEG_OUT = %s\n" % ffmpeg_out
    if game_data:
        prefix += "GAME_DATA = %s\n" % game_data
    if app_sign:
        prefix += "APP_SIGN = %s\n" % app_sign
    text = prefix + """FW = %s
GAME_EXE = orig.exe
APP_NAME = %s
BUNDLE_ID = com.recomp.%s
GAME_SRC = game.c
NATIVE = native.txt
PATCHES = patches.txt
PYTHON = "$(CURDIR)/.venv/bin/python"
MACOS_MIN = 26.0
KK_VULKAN = $(HOME)/VulkanSDK/macOS
KK_PKGCONFIG = $(KK_VULKAN)/lib/pkgconfig:/opt/homebrew/lib/pkgconfig
include $(FW)/%s
""" % (FW, appname, slug.lower(), "win32/win32.mk" if bits == 32 else "recomp.mk")
    if bits == 64:
        text += module_fragment(imports)
    return text


def game_source_64(folder_name, exe_name, slug, appname, prefix, steam_app_id):
    """game.c for a 64-bit self-contained port: rt_game.bundle_data makes runtime/boot.c read the game folder from
    <app>/Contents/Resources/game, resolved relative to the executable (no external Windows install)."""
    return '''#include "game.h"
// Self-contained port: the game data and exe ship in the app bundle and are read from <app>/Contents/Resources/game
// (rt_game.bundle_data), so there is no dependency on an external Windows install.
const RtGame rt_game = {
    .name = %s, .exe = %s, .win_dir = "C:\\\\Games\\\\Game",
    .data_name = %s, .log_name = %s, .env_prefix = %s,
    .steam_folder = %s, .steam_app_id = %d, .computer_name = "MAC",
    .win32_cursors = 1,
    // offline copy: no Steam client, logged off as Steam in offline mode, and no web requests
    .steam_offline_logged_off = 1, .offline_no_http = 1,
    .bundle_data = 1
};
''' % (cstr(folder_name), cstr(exe_name), cstr(slug), cstr(appname + "-recomp"), cstr(prefix),
       cstr(folder_name), steam_app_id)


def game_source_32(folder_name, exe_name, slug, appname, steam_app_id):
    """game.c for a 32-bit self-contained port: rt_resolve_bundle_dir sets rt_game_dir to
    <app>/Contents/Resources/game from the executable, and the image loads from there too."""
    return '''#include "rt32.h"
#include <sys/stat.h>
#include <unistd.h>
void rt_init(const char *);
void rt_run(void);
void rt_resolve_bundle_dir(void);
int main(int argc, char **argv) {
    rt_game.name = %s;
    rt_game.exe = %s;
    rt_game.steam_app_id = %d;
    rt_game.bundle_data = 1;
    // Self-contained port: the game data and exe live in the bundle; resolve the folder from the executable.
    rt_resolve_bundle_dir();
    rt_game.image = %s;
    snprintf(rt_data_dir, sizeof rt_data_dir, "%%s/Library/Application Support/%s", getenv("HOME"));
    mkdir(rt_data_dir, 0755);
    chdir(rt_game_dir);
    rt_log_to_file(%s);
    rt_init(NULL);
    rt_run();
    return 0;
}
''' % (cstr(folder_name), cstr(exe_name), steam_app_id, cstr("game/" + exe_name), slug, cstr(appname + "-recomp"))


def shared_cache(root=None):
    """The shared inputs directory (override with $RECOMP_CACHE). Created on demand."""
    cache = Path(root) if root else CACHE_ROOT
    cache.mkdir(parents=True, exist_ok=True)
    return cache


def _download(url, dest):
    with urllib.request.urlopen(url) as response, open(dest, "wb") as out:
        shutil.copyfileobj(response, out)


def dxvk_x64_inputs(cache, log=None, opener=None):
    """The tested DXVK Windows x64 d3d11.dll/dxgi.dll (DXVK 2.7.1), fetched into the cache on first use.

    Returns the directory holding the pair. `opener` copies the release tarball to a path (urllib by default) and is
    injectable so tests run without the network."""
    dest = Path(cache) / "dxvk-x64"
    if all((dest / (name + ".dll")).is_file() for name in ("d3d11", "dxgi")):
        return dest
    dest.mkdir(parents=True, exist_ok=True)
    tarball = Path(cache) / ("dxvk-%s.tar.gz" % DXVK_VERSION)
    (opener or _download)(DXVK_URL, tarball)
    with tarfile.open(tarball, "r:gz") as tar:
        for name in ("d3d11", "dxgi"):
            member = tar.extractfile("dxvk-%s/x64/%s.dll" % (DXVK_VERSION, name))
            if member is None:
                raise RuntimeError("dxvk-%s/x64/%s.dll is missing from %s" % (DXVK_VERSION, name, DXVK_URL))
            with (dest / (name + ".dll")).open("wb") as out:
                shutil.copyfileobj(member, out)
    if log:
        with log.open("ab") as out:
            out.write(("fetched DXVK %s from %s\n" % (DXVK_VERSION, DXVK_URL)).encode())
    return dest


def kosmickrisp_stage(project, cache, log, env):
    """Ensure the project has $(BUILD)/kosmickrisp: reuse a cached driver, else build Mesa once.

    The Mesa recipe runs in the framework root, whose path contains no spaces, so `make kosmickrisp` is not affected
    by the (spaced) project directory; the finished stage is cached and copied into the project."""
    stage = Path(project) / "build/kosmickrisp"
    if (stage / "libvulkan_kosmickrisp.dylib").is_file():
        return stage
    cached = Path(cache) / "kosmickrisp"
    if (cached / "libvulkan_kosmickrisp.dylib").is_file():
        shutil.copytree(cached, stage, dirs_exist_ok=True)
        return stage
    sdk = os.path.expanduser("~/VulkanSDK/macOS")
    run(["make", "-f", str(FW / "kosmickrisp.mk"), "FW=" + str(FW), "BUILD=build", "MACOS_MIN=26.0",
         "KK_VULKAN=" + sdk, "KK_PKGCONFIG=%s/lib/pkgconfig:/opt/homebrew/lib/pkgconfig" % sdk,
         "kosmickrisp"], FW, log, env)
    built = FW / "build/kosmickrisp"
    if not (built / "libvulkan_kosmickrisp.dylib").is_file():
        raise RuntimeError("make kosmickrisp did not produce " + str(built))
    shutil.copytree(built, cached, dirs_exist_ok=True)
    shutil.copytree(built, stage, dirs_exist_ok=True)
    return stage


def find_redist(folder, bits):
    """The game's bundled VC++ redistributable installer, if present."""
    name = "vcredist_x64.exe" if bits == 64 else "vcredist_x86.exe"
    matches = sorted(folder.glob("_CommonRedist/**/" + name)) + sorted(folder.glob("**/" + name))
    return matches[0] if matches else None


def _is_cab(path):
    try:
        with path.open("rb") as f:
            return f.read(4) == b"MSCF"
    except OSError:
        return False


def extract_crt_dlls(redist, dest):
    """Extract msvcr110.dll/msvcp110.dll from a VC++ 2012 vcredist bootstrapper with 7z.

    The bootstrapper is a WiX Burn bundle: a PE containing several embedded MSCF cabinets and MSIs, of which 7z
    only sees the first. Walk every MSCF offset and recurse into nested cabinets until both DLLs are found.
    Returns {name: Path} for whichever of the two DLLs were found."""
    seven = shutil.which("7z") or shutil.which("7za")
    if not seven or redist is None or not redist.is_file():
        return {}
    data = redist.read_bytes()
    work = Path(tempfile.mkdtemp(prefix="crt-extract-"))
    dest.mkdir(parents=True, exist_ok=True)
    try:
        stack = []
        for i, m in enumerate(re.finditer(b"MSCF", data)):
            cab = work / ("bundle_%d.cab" % i)
            cab.write_bytes(data[m.start():])
            stack.append(cab)
        found = {}
        while stack:
            arc = stack.pop()
            outdir = work / (arc.parent.name + "_" + arc.stem + ".x")
            outdir.mkdir(parents=True, exist_ok=True)
            subprocess.run([seven, "x", "-y", "-o" + str(outdir), str(arc)],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            for f in outdir.rglob("*"):
                if not f.is_file():
                    continue
                low = f.name.lower()
                for want in ("msvcr110", "msvcp110"):
                    if want in low and want not in found:
                        found[want] = f
                if _is_cab(f):
                    stack.append(f)
        out = {}
        for name, src in found.items():
            target = dest / (name + ".dll")
            shutil.copy2(src, target)
            out[name] = target
        return out
    finally:
        shutil.rmtree(work, ignore_errors=True)


def provide_crt_dlls(folder, bits, project, cache, log, env):
    """Copy msvcr110/msvcp110 into <project>/crt110, from the game's own vcredist first, then the shared cache."""
    dest = project / "crt110"
    dest.mkdir(exist_ok=True)
    got = extract_crt_dlls(find_redist(folder, bits), dest) if bits == 64 else {}
    cached = Path(cache) / "crt110"
    for name in ("msvcr110", "msvcp110"):
        if not (dest / (name + ".dll")).is_file() and (cached / (name + ".dll")).is_file():
            shutil.copy2(cached / (name + ".dll"), dest / (name + ".dll"))
            got[name] = dest / (name + ".dll")
    missing = [n for n in ("msvcr110", "msvcp110") if not (dest / (n + ".dll")).is_file()]
    if missing:
        raise RuntimeError("Missing the VC++ 2012 CRT DLLs %s; put them in %s or install 7z with a vcredist." %
                           (", ".join(missing), dest))
    cached.mkdir(parents=True, exist_ok=True)   # remember a verified pair for the next port
    for name in ("msvcr110", "msvcp110"):
        if not (cached / (name + ".dll")).is_file():
            shutil.copy2(dest / (name + ".dll"), cached / (name + ".dll"))
    return got


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("--exe", help="Executable relative to the game folder")
    parser.add_argument("--output", type=Path, help="New project directory")
    parser.add_argument("--jobs", type=int, default=min(os.cpu_count() or 4, 12))
    parser.add_argument("--steam-app-id", type=int, default=0)
    parser.add_argument("--strict-imports", action="store_true",
                        help="Stop before packaging if the runtime is missing game imports")
    parser.add_argument("--allow-imports", type=Path, help="File of optional imports to ignore in the precheck")
    parser.add_argument("--inspect", action="store_true", help="Identify executable without building")
    parser.add_argument("--open", action="store_true", help="Open the app after packaging")
    args = parser.parse_args()
    folder = args.folder.expanduser().resolve()
    if not folder.is_dir():
        raise ValueError("Game folder not found: " + str(folder))
    exe = choose_exe(folder, args.exe)
    machine = pe_machine(exe)
    if machine not in (0x14c, 0x8664):
        raise ValueError("Only Windows x86 and x64 executables are supported.")
    bits = 32 if machine == 0x14c else 64
    print("Game: %s\nExecutable: %s\nBuild path: %d-bit Windows → Apple Silicon" %
          (folder.name, exe, bits))
    if args.inspect:
        return
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        raise ValueError("Builds require an Apple Silicon Mac.")
    if args.jobs < 1:
        raise ValueError("--jobs must be positive")
    slug = re.sub(r"[^a-zA-Z0-9]+", "-", folder.name).strip("-") or "Game"
    identity = hashlib.sha256(str(exe).encode()).hexdigest()[:8]
    project = (args.output or FW.parent / "GamePorts" / (slug + "-" + identity)).expanduser().resolve()
    # Build folders may contain spaces (e.g. the full game title): the managed Makefile quotes the venv
    # interpreter and tools/precheck.py gets a quoted --project, so no path here must be space-free.
    manifest = project / "port.json"
    if project.exists() and not manifest.exists():
        raise ValueError("Output already exists and is not managed by this script: " + str(project))
    if manifest.exists() and json.loads(manifest.read_text())["exe"] != str(exe):
        raise ValueError("Output belongs to a different game.")
    project.mkdir(parents=True, exist_ok=True)
    cache = shared_cache()
    log = project / "build.log"
    env = dict(os.environ)
    env["PATH"] = "/opt/homebrew/bin:/opt/homebrew/opt/llvm/bin:" + env.get("PATH", "")
    for tool in ("make", "clang", "git"):
        if not shutil.which(tool, path=env["PATH"]):
            raise ValueError("Missing tool: " + tool + ". Install Xcode Command Line Tools.")
    python = project / ".venv/bin/python"
    if not python.exists():
        run(["/usr/bin/python3", "-m", "venv", project / ".venv"], project, log, env)
    check = subprocess.run([str(python), "-c",
                            "import capstone,lief; assert capstone.__version__ == '5.0.6'; assert lief.__version__.startswith('0.16.6')"],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if check.returncode:
        run([python, "-m", "pip", "install", "capstone==5.0.6", "lief==0.16.6"], project, log, env)
    report = subprocess.check_output([str(python), "-c",
        "import lief,json,sys; p=lief.parse(sys.argv[1]); print(json.dumps({'imports':[i.name.lower() for i in p.imports], 'base':p.optional_header.imagebase}))",
        str(exe)], env=env, text=True)
    info = json.loads(report)
    imports = info["imports"]
    if bits == 64 and info["base"] != 0x140000000:
        raise ValueError("This x64 image needs a custom guest image layout (base %s)." % hex(info["base"]))
    manifest.write_text(json.dumps({"exe": str(exe), "bits": bits, "imports": imports}, indent=2))
    original = project / "orig.exe"
    if not original.exists():
        original.symlink_to(exe)
    appname = re.sub(r"[^a-zA-Z0-9]", "", exe.stem) or "Game"
    prefix = appname.upper()
    game = project / "game.c"
    if not game.exists():
        if bits == 32:
            game.write_text(game_source_32(folder.name, exe.name, slug, appname, args.steam_app_id))
        else:
            game.write_text(game_source_64(folder.name, exe.name, slug, appname, prefix, args.steam_app_id))
    for name in ("native.txt", "patches.txt"):
        (project / name).touch(exist_ok=True)
    makefile = project / "Makefile"
    if not makefile.exists():
        # A self-contained port: the app bundles the game folder and reads it relative to itself (rt_game.bundle_data).
        text = makefile_text(appname, slug, bits, imports,
                             ffmpeg_out=str(cache / "ffmpeg") if bits == 32 else None,
                             game_data="%s=game" % folder, app_sign="code")
        if bits == 64:
            modules = needed_modules(imports)
            if any(m[0] in ("d3d11", "dxgi") for m in modules):
                # The tested DXVK 2.7.1 Windows x64 inputs, never the game's replacement DLLs.
                source = dxvk_x64_inputs(cache, log, env)
                (project / "dxvk-x64").mkdir(exist_ok=True)
                for name in ("d3d11", "dxgi"):
                    shutil.copy2(source / (name + ".dll"), project / "dxvk-x64" / (name + ".dll"))
            if any(m[0] in ("msvcr110", "msvcp110") for m in modules):
                provide_crt_dlls(folder, bits, project, cache, log, env)
            # the runtime maps translated DLLs from Contents/Resources/modules (APP_FLAGS --resource modules)
            if modules:
                (project / "modules").mkdir(exist_ok=True)
                for name, dll, gendir, rebase, extra in modules:
                    shutil.copy2(project / dll, project / "modules" / (name + ".dll"))
        makefile.write_text(text)
    print("Project: %s\nBuild log: %s" % (project, log), flush=True)
    # Reuse the cached KosmicKrisp driver; build it once in the framework root if it is not there yet.
    kosmickrisp_stage(project, cache, log, env)
    run(["make", "gen"], project, log, env)
    gen_modules = ["gen-" + m[0] for m in needed_modules(imports)] if bits == 64 else []
    if gen_modules:
        run(["make"] + gen_modules, project, log, env)
    # Report game imports the runtime does not implement, before packaging/launching.
    precheck = [python, FW / "tools/precheck.py", exe, "--framework", FW, "--project", project]
    if args.allow_imports:
        precheck += ["--allow", args.allow_imports.expanduser().resolve()]
    if args.strict_imports:
        precheck.append("--strict")
    if run_visible(precheck, project, log, env) and args.strict_imports:
        raise RuntimeError("Unimplemented imports found (--strict-imports); see the report above and build.log.")
    if bits == 32:
        run(["make", "ffmpeg", "dxvk"], project, log, env)
    run(["make", "-j%d" % args.jobs, "app"], project, log, env)
    app = project / "build" / (appname + ".app")
    if not (app / "Contents/MacOS" / appname).is_file():
        raise RuntimeError("Build finished without the expected app: " + str(app))
    print("\nApp built (gameplay not yet verified):\n" + app.as_uri())
    print("Open: " + "open " + repr(str(app)))
    if args.open:
        subprocess.run(["open", str(app)], check=True)


if __name__ == "__main__":
    try:
        main()
    except (ValueError, RuntimeError, OSError, subprocess.CalledProcessError) as error:
        print("\nPort stopped: " + str(error), file=sys.stderr)
        sys.exit(1)
    except KeyboardInterrupt:
        print("\nBuild interrupted; rerun the same command to retry.", file=sys.stderr)
        sys.exit(130)
