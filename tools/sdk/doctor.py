"""`recomp.py doctor`: is this computer ready to build recomps? What it checks depends on the host (host.py)."""
import shutil
import subprocess
import sys

from . import host, theme


def version_of(command):
    try:
        output = subprocess.run([command, "--version"], capture_output=True, text=True, timeout=10)
    except (OSError, subprocess.TimeoutExpired):
        return ""
    if output.returncode != 0:   # codesign has no --version
        return ""
    lines = (output.stdout or output.stderr).strip().splitlines()
    return lines[0] if lines else ""


def python_module_present(module):
    """Whether this Python can import module; projects install it in their own .venv anyway."""
    result = subprocess.run([sys.executable, "-c", "import " + module], capture_output=True)
    return result.returncode == 0


def run(arguments):
    theme.banner("Doctor")
    problems = 0

    theme.kicker("This computer")
    problem = host.platform_problem()
    if problem:
        theme.fail(problem)
        problems += 1
    else:
        theme.ok(host.platform_description())
    print()

    theme.kicker("Tools")
    for command, purpose in host.required_tools():
        if shutil.which(command):
            theme.ok("%-9s %s" % (command, theme.paint(version_of(command) or purpose, theme.MUTED)))
        else:
            theme.fail("%-9s not found: %s. %s" % (command, purpose, host.install_hint()))
            problems += 1
    for name, present, gives, without in host.optional_checks():
        if present:
            theme.ok("%-9s %s" % (name, theme.paint(gives, theme.MUTED)))
        else:
            theme.note("%-9s not installed: %s (optional)" % (name, without))
    print()

    theme.kicker("Python packages")
    for module in ("capstone", "lief"):
        if python_module_present(module):
            theme.ok(module)
        else:
            theme.note("%-9s not in this Python; each project's build script installs it in its .venv" % module)
    print()

    if problems:
        theme.error("%d problem%s to fix" % (problems, "" if problems == 1 else "s"))
        return 1
    print(theme.paint("Ready to build.", theme.PRIMARY, bold=True))
    return 0
