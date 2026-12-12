# Recomp-Framework

Recomp-Framework turns games made for other platforms into native apps for Apple Silicon Macs.

It reads a game's executable and translates its machine code, ahead of time, into C, then compiles that for arm64
and links it with a runtime that provides the system the game was written for. The result is an ordinary Mac app:
no emulator, no Rosetta and no Wine while it runs. Players bring their own copy of the game, which supplies the data.

It can recompile:

- **64-bit Windows games**, with Vulkan, OpenGL or Direct3D 11 graphics
- **32-bit Windows games**, with Direct3D 9
- **32-bit Intel Mac games** (2006–2019), which stopped running when macOS dropped 32-bit apps

macOS on Apple Silicon is the supported platform. **Windows, Linux and iOS are experimental**: a 64-bit Windows game
can be built as an iOS app, and Recomp Studio runs on Windows and Linux, but the games' runtimes don't run on Windows
or Linux yet.

## Games built on it

DOOM, DOOM Eternal, the Wolfenstein games, Resident Evil HD Remaster, Silent Hill 2 and more: see
[our list of recomps and ports](https://docs.google.com/document/d/1T5h23svjohl8Kbk38woHjOOD4cAT2F2aFOGR7zff6Y4/edit?usp=sharing),
with what's in progress and planned.

## Getting started

You need an Apple Silicon Mac, Apple's Command Line Tools (`xcode-select --install`) and git. Then:

```
git clone https://github.com/NightSightProductions/Recomp-Framework.git
Recomp-Framework/tools/recomp.py install      # adds a `recomp` command
recomp new MyGame-Recomp --game "/path/to/MyGame.exe"
cd MyGame-Recomp
recomp build
```

`recomp new` reads the game's executable and sets up a project for it. From there, the
[getting started guide](docs/getting-started.md) walks through porting it, from the first build to shipping it.

**Recomp Studio** does the same in one window: your projects, builds, logs and traces, with the game playing inside
it. Run `recomp studio`, or download it from the
[Releases](https://github.com/NightSightProductions/Recomp-Framework/releases) page (macOS; Windows and Linux are
experimental).

## Learn more

- [Getting started](docs/getting-started.md): porting a game with the SDK
- [The SDK and Recomp Studio](docs/sdk.md): every `recomp` command
- [How it works](docs/how-it-works.md): the translators, the runtimes and the repository's layout
- [Porting by hand](docs/porting-by-hand.md): a project without the SDK, and a game's settings
- [32-bit Windows games](docs/win32.md): the win32 target's build variables, opt-in behaviours and renderer settings
- [Diagnostics](docs/diagnostics.md): debugging a port, and checking that a change breaks no game
- [Steam Play](docs/steam-play.md): starting a port from the game's own Steam entry
- [iOS](docs/ios.md) (experimental) and [Recomp Launcher](docs/recomp-launcher.md)
- [Contributing](CONTRIBUTING.md)

## Community

- **[Discord](https://discord.com/invite/GKacpbpyQb)**: questions, discussion and what we're working on
- [GitHub issues](https://github.com/NightSightProductions/Recomp-Framework/issues): bugs and feature requests
- Want to join the team? [Apply here](https://forms.gle/2UDAjXxsnvd3gDVaA)
- Support our work on [Patreon](https://www.patreon.com/NightSightFunding) or
  [Ko-fi](https://ko-fi.com/nightsightproductions)

## Thanks

Recomp-Framework stands on the work of these projects:

- [Capstone](https://www.capstone-engine.org) decodes the games' machine code, and
  [LIEF](https://lief.re) reads their executables
- [Mesa](https://mesa3d.org)'s [KosmicKrisp](https://docs.mesa3d.org/drivers/kosmickrisp.html) runs Vulkan on Metal
- [DXMT](https://github.com/3Shain/dxmt) runs Direct3D 11 on Metal, built with [LLVM](https://llvm.org)
- [DXVK](https://github.com/doitsujin/dxvk) runs Direct3D 9 games' rendering on Vulkan, and
  [dxbc-spirv](https://github.com/doitsujin/dxbc-spirv) and [SPIRV-Cross](https://github.com/KhronosGroup/SPIRV-Cross)
  turn their shaders into Metal for native renderers
- [FFmpeg](https://ffmpeg.org) decodes the games' videos
- [Dear ImGui](https://github.com/ocornut/imgui) and [SDL](https://libsdl.org) make Recomp Studio, with the Roboto
  and Cousine fonts
- The [Vulkan headers](https://github.com/KhronosGroup/Vulkan-Headers) (Khronos) and
  [stb_vorbis](https://github.com/nothings/stb) (Sean Barrett)
- [NotProton](https://github.com/NotProtonNot/NotProton) switches on Steam Play for Mac, which NSR uses
- yoshisuga's iOS port of DOOM, the start of the iOS KosmicKrisp build

## License

Recomp-Framework is NightSightProductions' own tool, and MIT licensed: see [LICENSE](LICENSE). The projects above
keep their own licences: the Vulkan headers (Apache-2.0 or MIT) and stb_vorbis (public domain or MIT) are bundled,
Mesa is MIT, and DXMT (LGPL 2.1) ships as separate libraries in the apps that use it.
