#!/usr/bin/env python3
"""Package the recompiled game as an iOS app bundle (experimental: see docs/ios.md).

usage: make_ios_app.py BINARY OUT.app [--name NAME] [--display-name NAME] [--bundle-id ID] [--version V]
                       [--platform ios|ios-simulator] [--min-ios V]
                       [--resource FILE[=NAME]]... [--lib DYLIB]... [--metal-hud] [--touch-controls]
                       [--icon IMAGE | --icon-from-exe GAME_EXE]
                       [--sign IDENTITY] [--profile FILE.mobileprovision] [--entitlements FILE.plist]
  BINARY   the linked runtime + recompiled game, built with PLATFORM=ios or ios-simulator (build/boot)
  --resource  a file or folder copied into the app, beside the binary
  --lib       a dynamic library copied into the app's Frameworks folder
  --metal-hud Metal's performance HUD is over the game whenever the app runs, however it was started
  --touch-controls  on-screen controller buttons and sticks while no controller is connected (host/ios/touch_controls.m)
  --icon      the app's icon from IMAGE (any format sips reads; square, and without transparency, which iOS shows
              as black)
  --icon-from-exe  the app's icon from the original Windows executable's own, as the Mac app has it
  --sign      a signing identity (as `security find-identity -p codesigning` lists them) for a device, with the
              provisioning profile that allows the bundle ID on it; without one the app is signed ad hoc, which the
              Simulator accepts and a device doesn't. Without --entitlements the app gets the ones every app needs
              (its ID, team and get-task-allow) from the profile

Unlike a Mac app's, an iOS bundle is flat: Info.plist and the binary are at its top. Without --icon or
--icon-from-exe the app has iOS's blank icon.
"""
import argparse
import json
import os
import plistlib
import shutil
import subprocess
import sys
import tempfile


def info_plist(name, display_name, bundle_id, version, platform, min_ios, metal_hud, touch_controls):
    landscape = ["UIInterfaceOrientationLandscapeLeft", "UIInterfaceOrientationLandscapeRight"]
    info = {
        "CFBundleName": display_name,
        "CFBundleDisplayName": display_name,
        "CFBundleExecutable": name,
        "CFBundleIdentifier": bundle_id,
        "CFBundlePackageType": "APPL",
        "CFBundleShortVersionString": version,
        "CFBundleVersion": "1",
        "CFBundleSupportedPlatforms": ["iPhoneSimulator" if platform == "ios-simulator" else "iPhoneOS"],
        "MinimumOSVersion": min_ios,
        "UIDeviceFamily": [1, 2],   # iPhone and iPad
        "UIRequiredDeviceCapabilities": ["arm64", "metal"],
        # the game's windows fill the screen, landscape only (host/ios/app.m)
        "UISupportedInterfaceOrientations": landscape,
        "UISupportedInterfaceOrientations~ipad": landscape,
        "UIRequiresFullScreen": True,
        "UIStatusBarHidden": True,
        "UILaunchScreen": {},   # without a launch screen iOS runs the app in a small, letterboxed screen
        # one scene, whose delegate host/ios/app.m names when it connects
        "UIApplicationSceneManifest": {"UIApplicationSupportsMultipleScenes": False},
        # a mouse or trackpad is reported as a pointer, not as a finger
        "UIApplicationSupportsIndirectInputEvents": True,
        # frame rates above 60 on a ProMotion iPhone
        "CADisableMinimumFrameDurationOnPhone": True,
        "GCSupportsControllerUserInteraction": True,
        # a game: iOS turns its Game Mode on while the app is in front (steadier CPU and GPU time, less background
        # work)
        "LSApplicationCategoryType": "public.app-category.games",
        "GCSupportsGameMode": True,
        # the app's Documents folder shows in the Files app and in the Finder: that is where the game's files go
        "UIFileSharingEnabled": True,
        "LSSupportsOpeningDocumentsInPlace": True,
        # online services of older games often use plain http://
        "NSAppTransportSecurity": {"NSAllowsArbitraryLoads": True},
    }
    if metal_hud:
        info["MetalHudEnabled"] = True
    if touch_controls:
        info["RecompTouchControls"] = True
    return info


def copy_into(source, folder, name=None):
    """Copies a file or folder into `folder` (as `name`), replacing what is there. Returns the copy's path."""
    target = os.path.join(folder, name or os.path.basename(source.rstrip("/")))
    if os.path.isdir(source):
        shutil.rmtree(target, ignore_errors=True)
        shutil.copytree(source, target)
    else:
        shutil.copy2(source, target)
    return target


def add_icon(app, image, exe, platform, min_ios):
    """Gives the app its icon: from an image, or from the Windows executable's own. iOS takes an app's icon from a
    compiled asset catalog, which Xcode's actool makes here from one 1024-pixel picture. Returns the Info.plist
    keys that name the icon."""
    here = os.path.dirname(os.path.abspath(__file__))
    with tempfile.TemporaryDirectory() as work:
        source = os.path.join(work, "source.png")
        if exe:
            subprocess.run([sys.executable, os.path.join(here, "app_icon.py"), exe, source], check=True,
                           capture_output=True)
        else:
            subprocess.run(["sips", "-s", "format", "png", image, "--out", source], check=True, capture_output=True)
        icon_set = os.path.join(work, "Assets.xcassets", "AppIcon.appiconset")
        os.makedirs(icon_set)
        subprocess.run(["sips", "-z", "1024", "1024", source, "--out", os.path.join(icon_set, "icon.png")],
                       check=True, capture_output=True)
        contents = {
            "images": [{"filename": "icon.png", "idiom": "universal", "platform": "ios", "size": "1024x1024"}],
            "info": {"author": "xcode", "version": 1},
        }
        with open(os.path.join(icon_set, "Contents.json"), "w") as f:
            json.dump(contents, f)
        partial = os.path.join(work, "icon-info.plist")
        command = ["xcrun", "actool", "--compile", app, "--app-icon", "AppIcon",
                   "--platform", "iphonesimulator" if platform == "ios-simulator" else "iphoneos",
                   "--minimum-deployment-target", min_ios, "--target-device", "iphone", "--target-device", "ipad",
                   "--output-partial-info-plist", partial, os.path.dirname(icon_set)]
        subprocess.run(command, check=True, capture_output=True)
        with open(partial, "rb") as f:
            return plistlib.load(f)


# The entitlements a device requires of every app, taken from the provisioning profile as Xcode does when the app
# asks for nothing more: without application-identifier the device refuses to install the app.
PROFILE_ENTITLEMENTS = ["application-identifier", "com.apple.developer.team-identifier", "get-task-allow"]


def entitlements_from_profile(profile, work):
    decoded = subprocess.run(["security", "cms", "-D", "-i", profile], check=True, capture_output=True).stdout
    granted = plistlib.loads(decoded)["Entitlements"]
    entitlements = {key: granted[key] for key in PROFILE_ENTITLEMENTS if key in granted}
    path = os.path.join(work, "entitlements.plist")
    with open(path, "wb") as f:
        plistlib.dump(entitlements, f)
    return path


def sign(path, identity, entitlements=None):
    command = ["codesign", "--force", "--sign", identity or "-"]
    if entitlements:
        command += ["--entitlements", entitlements]
    subprocess.run(command + [path], check=True, capture_output=True)


def main():
    parser = argparse.ArgumentParser(description="Package the recompiled game as an iOS app bundle.")
    parser.add_argument("binary")
    parser.add_argument("app")
    parser.add_argument("--name")
    parser.add_argument("--display-name")
    parser.add_argument("--bundle-id")
    parser.add_argument("--version", default="0.1")
    parser.add_argument("--platform", choices=["ios", "ios-simulator"], default="ios")
    parser.add_argument("--min-ios", default="18.0")
    parser.add_argument("--resource", action="append", default=[])
    parser.add_argument("--lib", action="append", default=[])
    parser.add_argument("--metal-hud", action="store_true")
    parser.add_argument("--touch-controls", action="store_true")
    parser.add_argument("--icon")
    parser.add_argument("--icon-from-exe")
    parser.add_argument("--sign")
    parser.add_argument("--profile")
    parser.add_argument("--entitlements")
    options = parser.parse_args()

    app = options.app.rstrip("/")
    name = options.name or os.path.splitext(os.path.basename(app))[0]
    display_name = options.display_name or name
    letters = "".join(char for char in name.lower() if char.isalnum())
    bundle_id = options.bundle_id or "com.example." + letters + "-recomp"

    if os.path.exists(app):
        shutil.rmtree(app)
    os.makedirs(app)
    shutil.copy2(options.binary, os.path.join(app, name))
    for resource in options.resource:
        source, _, resource_name = resource.partition("=")
        copy_into(source, app, resource_name or None)
    libraries = []
    for library in options.lib:
        frameworks = os.path.join(app, "Frameworks")
        os.makedirs(frameworks, exist_ok=True)
        libraries.append(copy_into(library, frameworks))
    with open(os.path.join(app, "Info.plist"), "wb") as f:
        info = info_plist(name, display_name, bundle_id, options.version, options.platform, options.min_ios,
                          options.metal_hud, options.touch_controls)
        if options.icon or options.icon_from_exe:
            info.update(add_icon(app, options.icon, options.icon_from_exe, options.platform, options.min_ios))
        plistlib.dump(info, f, fmt=plistlib.FMT_BINARY)
    if options.profile:
        shutil.copy2(options.profile, os.path.join(app, "embedded.mobileprovision"))

    # the bundled libraries first, then the whole bundle
    for library in libraries:
        sign(library, options.sign)
    with tempfile.TemporaryDirectory() as work:
        entitlements = options.entitlements
        if not entitlements and options.sign and options.profile:
            entitlements = entitlements_from_profile(options.profile, work)
        sign(app, options.sign, entitlements)

    print("built", app)
    if options.platform == "ios" and not options.sign:
        print("note: signed ad hoc, which no device accepts: pass IOS_SIGN and IOS_PROFILE to make (docs/ios.md), "
              "or sign the app with your own tools")


if __name__ == "__main__":
    main()
