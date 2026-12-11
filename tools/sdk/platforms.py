"""The --platform option of `recomp build`, `recomp run` and `recomp export`: what the game is built for.

"macos" is the default and changes nothing. "ios" (an iPhone or iPad) and "ios-simulator" (Xcode's iOS Simulator)
are experimental, and only win64 projects have them; see docs/ios.md. "windows" and "linux" are planned: they are
listed so the studio and the command line show every platform an export will have, and say why they can't be built
yet. A build for another platform goes to a folder of its own, the graphics choice's folder with "-<platform>" after
it, next to the project's usual build.
"""
DEFAULT = "macos"
LABELS = {
    "macos": "Mac",
    "ios": "iPhone and iPad",
    "ios-simulator": "iOS Simulator",
    "windows": "Windows",
    "linux": "Linux",
}
EXPERIMENTAL = {
    "ios": "an iPhone or iPad (experimental)",
    "ios-simulator": "Xcode's iOS Simulator (experimental)",
}
# Why each planned platform can't be built yet.
PLANNED = {
    "windows": "host/sdl3 has the OS services, but games have no surface to draw on outside Apple hosts, and the "
               "process queries and TLS need a Windows version",
    "linux": "host/sdl3 has the OS services, but games have no surface to draw on outside Apple hosts, and the "
             "process queries and TLS need a Linux version",
}
NAMES = [DEFAULT] + list(EXPERIMENTAL)   # the platforms a build can be made for today
ALL = NAMES + list(PLANNED)
TARGETS_WITH_IOS = ("win64",)


class PlatformError(Exception):
    pass


def problem(platform, target):
    """Why a project of this target can't be built for the platform, or None when it can."""
    if platform in PLANNED:
        return "the runtimes don't run on %s yet: %s" % (LABELS[platform], PLANNED[platform])
    if platform != DEFAULT and target not in TARGETS_WITH_IOS:
        return "%s projects can't be built for %s yet: only %s projects can" % (target, platform,
                                                                                  ", ".join(TARGETS_WITH_IOS))
    return None


def check(platform, target):
    """Raises PlatformError when a project of this target can't be built for the platform."""
    reason = problem(platform, target)
    if reason:
        raise PlatformError(reason)


def describe(target):
    """Every platform, for a project of this target: its name, label, whether it can be built and why not."""
    described = []
    for name in ALL:
        reason = problem(name, target)
        described.append({
            "name": name,
            "label": LABELS[name],
            "available": reason is None,
            "experimental": name in EXPERIMENTAL,
            "reason": reason or "",
        })
    return described


def build_folder(graphics_folder, platform):
    """The project's folder a build of this graphics choice goes to on the platform."""
    if platform == DEFAULT:
        return graphics_folder
    return "%s-%s" % (graphics_folder, platform)


def make_flags(graphics_flags, graphics_folder, platform):
    """The MAKEFLAGS of a build for the platform: the graphics choice's own, with the platform and its folder."""
    if platform == DEFAULT:
        return graphics_flags
    kept = [flag for flag in graphics_flags.split() if not flag.startswith("BUILD=")]
    kept += ["PLATFORM=" + platform, "BUILD=" + build_folder(graphics_folder, platform)]
    return " ".join(kept)
