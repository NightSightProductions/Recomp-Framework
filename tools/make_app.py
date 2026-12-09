#!/usr/bin/env python3
"""Package the recompiled game as a macOS app bundle.

usage: make_app.py BINARY GAME_EXE OUT.app [--name NAME] [--display-name NAME] [--bundle-id ID] [--category UTI]
                   [--version V] [--min-macos V]
                   [--resource FILE[=NAME]]... [--lib DYLIB]... [--icon IMAGE] [--no-vulkan]
  BINARY    the linked runtime + recompiled game (build/boot)
  GAME_EXE  the original Windows executable, used only for its icon
  --name    executable name (default: OUT.app's name)
  --display-name  the name shown in the menu bar, Dock and app switcher (default: --name); may contain characters a
                  file name can't, e.g. a colon, while OUT.app keeps a plain file name
  --resource  copy FILE (or a folder) into Contents/Resources (as NAME), e.g. the image named by rt_game.image
  --lib       copy DYLIB into Contents/Frameworks (signed), e.g. a d3d9 backend the runtime dlopens
  --icon      the app icon from IMAGE (any format sips reads; center-cropped to a square) instead of the exe's,
              for games whose exe icon is tiny
  --no-vulkan an OpenGL game: no Vulkan driver in the bundle
The app finds the game folder itself on launch (see win64/runtime/boot.c), so no game data goes in the bundle.
"""
import json
import os
import plistlib
import shutil
import subprocess
import sys
import tempfile

args = sys.argv[1:]


def opt(flag, default):
    """The value after flag, taken out of args; default if flag isn't there."""
    if flag not in args:
        return default
    index = args.index(flag)
    value = args[index + 1]
    del args[index:index + 2]
    return value


app_name = opt("--name", None)
display_name = opt("--display-name", None)
bundle_id = opt("--bundle-id", None)
category = opt("--category", "public.app-category.games")
version = opt("--version", "0.1")
min_macos = opt("--min-macos", "26.0")   # LSMinimumSystemVersion: what the binary was built for (MACOS_MIN)
resources = []
while "--resource" in args:
    resources.append(opt("--resource", None))
libs = []
while "--lib" in args:
    libs.append(opt("--lib", None))
icon_image = opt("--icon", None)
no_vulkan = "--no-vulkan" in args
if no_vulkan:
    args.remove("--no-vulkan")
binary = args[0]
game_exe = args[1]
app = args[2]
app_name = app_name or os.path.splitext(os.path.basename(app.rstrip("/")))[0]
display_name = display_name or app_name
bundle_id = bundle_id or "com.example." + "".join(char for char in app_name.lower() if char.isalnum()) + "-recomp"
here = os.path.dirname(os.path.abspath(__file__))
contents = os.path.join(app, "Contents")
macos = os.path.join(contents, "MacOS")
res = os.path.join(contents, "Resources")
if os.path.exists(app):
    shutil.rmtree(app)
os.makedirs(macos)
os.makedirs(res)

shutil.copy2(binary, os.path.join(macos, app_name))

# the KosmicKrisp Vulkan driver built from Mesa source (make kosmickrisp): driver, ICD json, loader, driconf XML
# code goes in Frameworks/kosmickrisp, data (ICD json, drirc.d, VERSION) in Resources/kosmickrisp (codesign
# rejects non-code files among the frameworks); the json points at the driver relative to itself
kosmickrisp = os.path.join(os.path.dirname(binary), "kosmickrisp")
for resource in resources:   # files or folders
    src, _, name = resource.partition("=")
    dst = os.path.join(res, name or os.path.basename(src.rstrip("/")))
    if os.path.isdir(src):
        shutil.rmtree(dst, ignore_errors=True)
        shutil.copytree(src, dst)
    else:
        shutil.copy2(src, dst)
for lib in libs:
    os.makedirs(os.path.join(contents, "Frameworks"), exist_ok=True)
    shutil.copy2(lib, os.path.join(contents, "Frameworks", os.path.basename(lib)))
if no_vulkan:
    pass
elif os.path.isdir(kosmickrisp):
    fw_dir = os.path.join(contents, "Frameworks", "kosmickrisp")
    res_dir = os.path.join(res, "kosmickrisp")
    os.makedirs(fw_dir)
    os.makedirs(res_dir)
    for file_name in os.listdir(kosmickrisp):
        src = os.path.join(kosmickrisp, file_name)
        if file_name.endswith(".dylib"):
            shutil.copy2(src, fw_dir)
        elif os.path.isdir(src):
            shutil.copytree(src, os.path.join(res_dir, file_name))
        elif file_name != "kosmickrisp_icd.json":
            shutil.copy2(src, res_dir)
    icd = {"file_format_version": "1.0.1",
           "ICD": {"library_path": "../../Frameworks/kosmickrisp/libvulkan_kosmickrisp.dylib", "api_version": "1.4.0"}}
    with open(os.path.join(res_dir, "kosmickrisp_icd.json"), "w") as f:
        json.dump(icd, f, indent=4)
    print("bundled", open(os.path.join(kosmickrisp, "VERSION")).read().strip())
else:
    print("note: no build/kosmickrisp (run `make kosmickrisp`); the app will use a system KosmicKrisp")

# DXMT's Direct3D 11 libraries (make dxmt), for a game built with the runtime's bridge to them: the libraries go in
# Frameworks/dxmt, their licences and VERSION in Resources/dxmt
dxmt = os.path.join(os.path.dirname(binary), "dxmt")
if os.path.isdir(dxmt):
    fw_dir = os.path.join(contents, "Frameworks", "dxmt")
    res_dir = os.path.join(res, "dxmt")
    os.makedirs(fw_dir)
    os.makedirs(res_dir)
    for file_name in os.listdir(dxmt):
        if file_name.endswith(".dylib"):
            shutil.copy2(os.path.join(dxmt, file_name), fw_dir)
        else:
            shutil.copy2(os.path.join(dxmt, file_name), res_dir)
    print("bundled", open(os.path.join(dxmt, "VERSION")).read().strip())

with open(os.path.join(contents, "Info.plist"), "wb") as f:
    plistlib.dump({
        "CFBundleName": display_name,
        "CFBundleDisplayName": display_name,
        "CFBundleExecutable": app_name,
        "CFBundleIdentifier": bundle_id,
        "CFBundleIconFile": app_name,
        "CFBundlePackageType": "APPL",
        "CFBundleShortVersionString": version,
        "CFBundleVersion": "1",
        "LSMinimumSystemVersion": min_macos,
        "LSApplicationCategoryType": category,
        "NSHighResolutionCapable": True,
        # online services of older games often use plain http://
        "NSAppTransportSecurity": {"NSAllowsArbitraryLoads": True},
        "NSSupportsAutomaticGraphicsSwitching": True,
    }, f)

# icon: the exe's own application icon -> .iconset -> .icns
with tempfile.TemporaryDirectory() as tmp:
    png = os.path.join(tmp, "icon.png")
    if icon_image:
        subprocess.run(["sips", "-s", "format", "png", icon_image, "--out", png], check=True, capture_output=True)
        dims = subprocess.run(["sips", "-g", "pixelWidth", "-g", "pixelHeight", png],
                              check=True, capture_output=True, text=True).stdout.split()
        width = int(dims[dims.index("pixelWidth:") + 1])
        height = int(dims[dims.index("pixelHeight:") + 1])
        side = min(width, height)
        subprocess.run(["sips", "--cropToHeightWidth", str(side), str(side), png], check=True, capture_output=True)
    else:
        subprocess.run([sys.executable, os.path.join(here, "app_icon.py"), game_exe, png], check=True)
    iconset = os.path.join(tmp, app_name + ".iconset")
    os.makedirs(iconset)
    for size in (16, 32, 64, 128, 256, 512):
        for scale in (1, 2):
            pixels = size * scale
            if scale == 2:
                name = "icon_%dx%d@2x.png" % (size, size)
            else:
                name = "icon_%dx%d.png" % (size, size)
            subprocess.run(["sips", "-z", str(pixels), str(pixels), png, "--out", os.path.join(iconset, name)],
                           check=True, capture_output=True)
    subprocess.run(["iconutil", "-c", "icns", iconset, "-o", os.path.join(res, app_name + ".icns")], check=True)
    shutil.copy2(png, os.path.join(res, app_name + ".png"))   # e.g. for a Steam library shortcut

# ad-hoc signatures: the bundled dylibs first, then the whole bundle (arm64 code must be signed to run)
for lib in libs:
    subprocess.run(["codesign", "--force", "--sign", "-", os.path.join(contents, "Frameworks", os.path.basename(lib))],
                   check=True, capture_output=True)
for folder in ("kosmickrisp", "dxmt"):
    fw_dir = os.path.join(contents, "Frameworks", folder)
    if os.path.isdir(fw_dir):
        for file_name in sorted(os.listdir(fw_dir)):
            if file_name.endswith(".dylib"):
                subprocess.run(["codesign", "--force", "--sign", "-", os.path.join(fw_dir, file_name)],
                               check=True, capture_output=True)
subprocess.run(["codesign", "--force", "--sign", "-", app], check=True, capture_output=True)
print("built", app)
