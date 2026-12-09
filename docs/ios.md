# iOS (experimental)

A win64 project can be built as an iOS app, for an iPhone or iPad or for Xcode's iOS Simulator. Recompiled code is
ordinary arm64 code, so it needs no JIT and no special entitlement to run on iOS. This is new and mostly untested:
read "What has and hasn't been run" before you count on it. macOS builds are not affected: everything here only
happens when a build names another platform.

## Building

```
recomp build --platform ios-simulator      # into build-ios-simulator/
recomp build --platform ios                # into build-ios/
```

or, in the project's folder, `make -j8 build PLATFORM=ios BUILD=build-ios` and then `make package PLATFORM=ios
BUILD=build-ios`. A build for another platform has a folder of its own, so the Mac build stays as it is. The
translated C in `gen/` is the same for every platform; only the compiling differs.

`recomp run --platform ios-simulator` installs the app into the simulator that is running (start one with
`xcrun simctl boot "iPhone 17"`, or open Xcode's Simulator app) and starts it with its output on the terminal.

For a device the app has to be signed with your Apple developer identity and a provisioning profile that allows
its bundle ID:

```
make package PLATFORM=ios BUILD=build-ios IOS_SIGN="Apple Development: You (TEAMID)" \
     IOS_PROFILE=~/profiles/mygame.mobileprovision IOS_ENTITLEMENTS=entitlements.plist
```

Without `IOS_ENTITLEMENTS` the app is signed with the entitlements every app needs, from the profile (its ID, team
and `get-task-allow`), as Xcode does; a device refuses an app without them. Xcode makes the profile: a project with
automatic signing and the bundle ID, built once for a device with `xcodebuild -allowProvisioningUpdates`, registers
the ID on your team and downloads it.

`recomp run --platform ios --device ID` installs it on a paired iPhone or iPad and starts it, with its output on
the terminal (`recomp devices` lists the devices and simulators and their IDs; Xcode's Devices window pairs a new
one). `recomp export --platform ios` packages it as an .ipa, which Xcode's Devices window, Apple Configurator and
`xcrun devicectl device install app` install. Without `IOS_SIGN` the app is signed ad hoc, which only the Simulator
accepts. `IOS_MIN` (default 18.0) is the oldest iOS the app runs on, and
`IOS_APP_FLAGS` passes more options to `tools/make_ios_app.py` (`--resource`, `--lib`, and `--metal-hud`, which
puts Metal's performance HUD over the game whenever the app runs).

## Devices in the studio, and traces

The studio's **Devices** panel (next to the Outliner) lists the same devices and simulators. With one chosen:

- *Build and Run* builds the project for it (`recomp build --platform ios` or `ios-simulator`), installs the app and
  starts it, with the project's debug switches; the app's output goes to the Output Log.
- *Show Screen* shows the device's screen in the viewport, for a device connected with a cable. It is the Mac's
  screen capture of iOS devices, the one QuickTime Player's movie recording uses, so macOS asks once whether Recomp
  Studio may use a camera. The picture is the device's whole screen, as it is: the viewport only shows it, and
  touches stay on the device. A simulator shows in its own window.
- *Trace* records an Instruments trace of the project's game running there (`recomp trace KIND --device ID`), into
  the project's `build/traces/`.

## The game's files

Nothing from the game is in the app. On first start the app looks in its own Documents folder for the game folder
(the folder that holds the game's executable, or a folder inside Documents that does). Copy it there from a
computer: in the Files app under *On My iPhone*, or in the Finder with the device connected. If it isn't there, the
app explains this and then opens the Files picker, to choose a game folder that is already on the device.

## How it works

- `host/ios/` is the host layer on UIKit. iOS owns the main thread, so `host/ios/app.m` has the real `main()`,
  starts the app, and runs the runtime's `main()` (`boot.c`) on a thread of its own.
- A game window is a view with a Metal layer. It fills the screen at its own aspect ratio, on black, whatever
  position and size the game gave it, and its drawable has the pixels the game asked for. The app is landscape only.
- A finger is the mouse with the left button held; a second finger is the right button. A mouse, trackpad or
  hardware keyboard connected to an iPad works as on a Mac. Game controllers go through the same GameController code
  as on macOS.
- The guest image has to be at its Windows address (0x140000000). A Mac build keeps that range as a segment of the
  executable and restarts itself without address randomization. An iOS app can do neither, so the runtime maps the
  range (and the translated DLLs' range) when the app starts, before anything else can take it.
- macOS-only pieces are left out: OpenGL (`opengl.m`), raw mouse counts from IOKit (`hidmouse.m`), OpenSSL from
  Homebrew (certificates and DTLS report "not supported"), and Steam (no client: the Steam layer runs offline).

## What has and hasn't been run

Run, in the iOS Simulator on an Apple Silicon Mac:

- `make -C tests/host ios`: the host layer's tests as an iOS app. The app starts, the test's `main()` runs on its
  own thread, a window is made and shown with a Metal drawable of the right size, sound streams and queues play
  silence, timers, clocks, SHA-256 and wait-on-address pass.
- The win64 runtime compiles for both iOS platforms, and a game (DOOM 1 + 2) compiles, links and packages for
  both. Neither app was started.
- A throwaway program that maps the two guest ranges as the runtime does at startup got both, on five starts in
  the Simulator.

Not run:

- **Any game**, in the Simulator or on a device.
- **Most of it on a real device.** Whether the guest ranges are free when the app starts depends on where iOS puts
  its own memory: on an iPhone 16 Pro, DOOM + DOOM II's started in all but one of about ten launches. When they
  aren't free, the log says "guest image range ... is not free" and the game doesn't start.
- Touch, mouse, keyboard and controller input, dialogs, the Files picker and the clipboard: written, compiled, never
  used.
- Signing for a device: DOOM + DOOM II, signed with a free (personal) team's profile, installed and started on an
  iPhone 16 Pro.

## Graphics

This is the part a port has to solve for itself today:

- A project with **its own Metal renderer** gets the window's `CAMetalLayer` from the runtime as on macOS.
- **Vulkan games**: KosmicKrisp, built for iOS with `make kosmickrisp PLATFORM=ios BUILD=build-ios` (a device
  only, not the Simulator). It has folders of its own (`external/mesa-ios`, `external/kk-ios-host-tools`,
  `external/kk-ios-install`) and its own patches after the Mac's (`kosmickrisp/patches-ios`), so the Mac's driver
  and its Mesa checkout aren't touched. The next `make package PLATFORM=ios` puts the driver in the app's
  Frameworks folder. iOS has no Vulkan loader: the runtime opens the driver itself (`win64/runtime/vulkan_ios.m`),
  reports the GPU's memory heap as at most `RT_VRAM_MB` (default 2048) MB, holds GPU work while the app isn't
  active, gives each submit and present an autorelease pool, and answers the loader's own calls (no layers). This
  comes from yoshisuga's iOS port of DOOM (2016), which runs on an iPhone this way. In the framework, DOOM + DOOM II
  on an iPhone 16 Pro made its instance, device and swapchain on it and presented frames; what they showed wasn't
  looked at.
- **Direct3D 11 through DXMT**: DXMT's libraries are built for macOS only. A game with a Vulkan renderer as well
  builds without DXMT for iOS (DOOM + DOOM II: `D3D11_BACKEND = dxmt` only when `PLATFORM` is macos).
- **OpenGL**: iOS has none.

## Limits to know about

- iOS stops an app that uses too much memory, at a limit far below a Mac's. The *Increased Memory Limit* and
  *Extended Virtual Addressing* entitlements raise the limits on devices that support them; they go in the
  entitlements file you sign with.
- Address space is small without *Extended Virtual Addressing*, which Apple gives paid developer teams only (not a
  free personal team). On iOS 27 an app has what lies below 0x180000000, about 2 to 3 GB in a few pieces; iOS's
  shared libraries fill the space above that up to 0xFC0000000. A game that reserves one large block fails: V8 (in
  Coherent Gameface) asks for 8 GB for its pointer compression cage, so DOOM + DOOM II stops when its menus start.
- On-screen controls are off unless the game's Makefile sets `IOS_TOUCH_CONTROLS = 1` (`RT_TOUCH_CONTROLS=0` or `1`
  overrides it when the app starts). Apple's frameworks draw them: TouchController from iOS 26 on (two sticks, a
  direction pad, A, B, X, Y, shoulders, triggers, Menu and View), GCVirtualController before that (two sticks, A, B,
  X, Y and shoulders). The game reads them as a controller; they hide while a real controller is connected. Built,
  not run on a device. There is no on-screen keyboard yet.
- A held key is reported once (UIKit doesn't repeat it), mouse look with a connected mouse has no pointer lock yet,
  and a game's cursor images aren't shown.
- A game can't restart itself (some do, to switch renderer or mode), and an alert can't have checkboxes.
- The app's icon is the game executable's own, scaled up from 256 pixels, so it is soft on a phone's screen.
  `IOS_ICON=picture.png` gives it another (square, no transparency).
- win32 and mac32 projects can't be built for iOS yet: their makefiles and window code haven't been taken through
  it. win32 also keeps the guest's memory at the 1 TiB mark, which may be outside the address space iOS gives an app
  (not checked), and a mac32 game calls Mac APIs that iOS doesn't have.
- `recomp log`, `recomp crash` and the Metal HUD options are for Mac builds. An iOS app writes its log to
  `Library/Logs` inside its own container.
