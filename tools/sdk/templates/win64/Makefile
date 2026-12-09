# @NAME@ on Recomp-Framework (framework/, target win64): a 64-bit Windows game recompiled to native arm64 macOS.
#   make gen           translate orig.exe -> gen/*.c
#   make -j8 build     build build/boot
#   make package       build/@APP_NAME@.app
#   make runtime       compile the framework's runtime and src/ without the game (a quick check)
FW        = framework
BUILD     = build
GAME_EXE  = orig.exe
APP_NAME  = @APP_NAME@
APP_DISPLAY = @NAME@
BUNDLE_ID = @BUNDLE_ID@
GAME_SRC  = src/game.c
NATIVE    = native.txt
PATCHES   = patches.txt
# the game's DLLs that are translated with it: written by `recomp modules`
-include modules.mk
include $(FW)/win64/win64.mk

build: $(BUILD)/boot
package: app
.PHONY: build package
