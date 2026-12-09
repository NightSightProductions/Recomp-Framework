# Recomp Studio: Dear ImGui (third_party/imgui) on SDL3, built by `recomp studio` (tools/sdk/studio.py) as
#   make -C tools/studio OUT=<folder> PYTHON=<python> SCRIPT=<tools/recomp.py>
# into OUT/recomp-studio, with the fonts it draws with beside it.
#
# macOS is the studio's home. Windows and Linux builds are experimental: the same code, with platform_none.cpp for
# what differs per OS (games open in windows of their own, no device screens). Windows builds in MSYS2's UCRT64
# shell (pacman -S mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-sdl3 mingw-w64-ucrt-x86_64-pkgconf make); Linux
# needs a C++17 compiler, make, pkg-config and SDL 3's development files.

FW     := $(abspath ../..)
IMGUI  := $(FW)/third_party/imgui
OUT    ?= build
PYTHON ?= python3
SCRIPT ?= $(FW)/tools/recomp.py

# SDL_STATIC=1: SDL 3 linked in (a static build of it on PKG_CONFIG_PATH), as the release builds are
# (.github/workflows/studio.yml), so the program needs nothing installed beside it
SDL_STATIC ?=
SDL_CFLAGS := $(shell pkg-config --cflags sdl3)
SDL_LIBS   := $(shell pkg-config --libs $(if $(SDL_STATIC),--static) sdl3)

# VERSION: a release's version, which its update check compares (empty: a studio that follows its framework)
VERSION ?=

CXXFLAGS := -std=c++17 -O2 -Wall -I. -I$(FW) -I$(IMGUI) -I$(IMGUI)/backends $(SDL_CFLAGS) \
            -DSTUDIO_PYTHON='"$(PYTHON)"' -DSTUDIO_SCRIPT='"$(SCRIPT)"' -DSTUDIO_VERSION='"$(VERSION)"'

STUDIO_SRC := main.cpp studio.cpp ui.cpp theme.cpp icons.cpp command.cpp json.cpp settings.cpp device_screen.cpp
IMGUI_SRC  := $(addprefix $(IMGUI)/,imgui.cpp imgui_draw.cpp imgui_tables.cpp imgui_widgets.cpp \
              misc/cpp/imgui_stdlib.cpp backends/imgui_impl_sdl3.cpp backends/imgui_impl_sdlgpu3.cpp)
FONTS      := $(IMGUI)/misc/fonts/Roboto-Medium.ttf $(IMGUI)/misc/fonts/Cousine-Regular.ttf

HOST_SYSTEM := $(shell uname -s)
EXE :=
ifeq ($(HOST_SYSTEM),Darwin)
PLATFORM_SRC := macos/platform_macos.mm macos/device_screen_macos.mm
LIBS := $(SDL_LIBS) -framework Cocoa -framework QuartzCore -framework AVFoundation -framework CoreMedia \
        -framework CoreMediaIO -framework CoreVideo
else ifneq ($(filter MINGW% MSYS%,$(HOST_SYSTEM)),)
PLATFORM_SRC := platform_none.cpp
LIBS := $(SDL_LIBS) $(if $(SDL_STATIC),-static-libgcc -static-libstdc++)
EXE := .exe
else
PLATFORM_SRC := platform_none.cpp
LIBS := $(SDL_LIBS)
endif

OBJ := $(patsubst %,$(OUT)/obj/%.o,$(notdir $(STUDIO_SRC) $(IMGUI_SRC) $(PLATFORM_SRC)))
vpath %.cpp . $(IMGUI) $(IMGUI)/backends $(IMGUI)/misc/cpp
vpath %.mm macos

all: $(OUT)/recomp-studio$(EXE) $(addprefix $(OUT)/,$(notdir $(FONTS)))

$(OUT)/recomp-studio$(EXE): $(OBJ)
	$(CXX) -o $@ $^ $(LIBS)

$(OUT)/obj/%.cpp.o: %.cpp $(wildcard *.h) | $(OUT)/obj
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/obj/%.mm.o: %.mm $(wildcard *.h) $(FW)/host/embed.h | $(OUT)/obj
	$(CXX) $(CXXFLAGS) -fobjc-arc -c $< -o $@

$(OUT)/%.ttf: $(IMGUI)/misc/fonts/%.ttf
	cp $< $@

$(OUT)/obj:
	mkdir -p $@

clean:
	rm -rf $(OUT)

.PHONY: all clean
