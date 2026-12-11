# @NAME@ on Recomp-Framework (framework/, target mac32): a 32-bit Intel Mac game recompiled to native arm64.
#   make gen           translate orig.bin -> gen/*.c
#   make -j8 build     build build/@APP_NAME@
#   make package       build/@NAME@.app
#   make runtime       compile the framework's runtime and src/ without the game (a quick check)
FW          = framework
BUILD       = build
GAME_BIN    = orig.bin
# the __text section's range (otool -l orig.bin)
TEXT_LO     = @TEXT_LO@
TEXT_HI     = @TEXT_HI@
HLE         = hle.txt
APP_NAME    = @APP_NAME@
BUNDLE_NAME = @NAME@
BUNDLE_ID   = @BUNDLE_ID@
GAME_SRC    = src/game32.c
include $(FW)/mac32/mac32.mk

build: app
package: bundle
.PHONY: build package
