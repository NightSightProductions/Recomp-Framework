# Builds tests/host/host_test.c against each version of the host layer and runs them:
#   make -C tests/host          both
#   make -C tests/host macos    the macOS version (the one the games run on)
#   make -C tests/host sdl3     the SDL3 version (needs SDL 3 and pkg-config)
#   make -C tests/host ios      the iOS version, in Xcode's iOS Simulator (experimental; not part of `all`). It
#                               needs a simulator that is running: xcrun simctl boot "iPhone 17"
FW     = ../..
BUILD ?= build
CC    ?= clang
CFLAGS = -O1 -g -Wall -Wextra -I$(FW)
# the pieces of the layer the test uses
MACOS_SRC  = $(addprefix $(FW)/host/macos/,timer.c display.c audio.c hash.c mouse.c window.m screen.m embed.m)
MACOS_LIBS = -framework CoreGraphics -framework CoreFoundation -framework AudioToolbox -framework CoreAudio \
             -framework AppKit -framework QuartzCore
SDL3_SRC   = $(addprefix $(FW)/host/sdl3/,timer.c display.c audio.c hash.c wait.c mouse.c window.c)

all: macos sdl3

macos: $(BUILD)/host_test_macos
	$<
# SDL_MAC_BACKGROUND_APP: SDL's video subsystem doesn't put the test in the Dock
sdl3: $(BUILD)/host_test_sdl3
	SDL_MAC_BACKGROUND_APP=1 $<

$(BUILD)/host_test_macos: host_test.c $(MACOS_SRC) $(wildcard $(FW)/host/*.h $(FW)/host/macos/*.h)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -fobjc-arc host_test.c $(MACOS_SRC) $(MACOS_LIBS) -o $@

$(BUILD)/host_test_sdl3: host_test.c $(SDL3_SRC) $(wildcard $(FW)/host/*.h $(FW)/host/sdl3/*.h)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -DHOST_SDL3 $(shell pkg-config --cflags sdl3) host_test.c $(SDL3_SRC) \
	    $(shell pkg-config --libs sdl3) -o $@

# iOS: the test is an app (UIKit needs a bundle), installed into the running simulator and started there with its
# output on this terminal. simctl doesn't pass the app's exit status on, so the last line of the output is checked.
IOS_SDK    = $(shell xcrun --sdk iphonesimulator --show-sdk-path)
IOS_FLAGS  = -target arm64-apple-ios18.0-simulator -isysroot $(IOS_SDK) -DHOST_IOS
IOS_SRC    = $(addprefix $(FW)/host/ios/,app.m dialog.m display.c mouse.c window.m touch_controls.m) \
             $(addprefix $(FW)/host/macos/,timer.c audio.c hash.c)
IOS_LIBS   = -framework CoreGraphics -framework CoreFoundation -framework AudioToolbox -framework AVFAudio \
             -framework UIKit -framework QuartzCore -framework Foundation \
             -framework UniformTypeIdentifiers -framework GameController -framework Metal \
             -weak_framework TouchController
IOS_APP    = $(BUILD)/HostTest.app
IOS_APP_ID = local.recomp.host-test

ios: $(BUILD)/host_test_ios
	python3 $(FW)/tools/make_ios_app.py $< $(IOS_APP) --bundle-id $(IOS_APP_ID) --platform ios-simulator
	xcrun simctl install booted $(IOS_APP)
	xcrun simctl launch --console-pty --terminate-running-process booted $(IOS_APP_ID) | tee $(BUILD)/ios.log
	@grep -q "all passed" $(BUILD)/ios.log

$(BUILD)/host_test_ios: host_test.c $(IOS_SRC) $(wildcard $(FW)/host/*.h $(FW)/host/ios/*.h $(FW)/host/macos/*.h)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(IOS_FLAGS) -fobjc-arc host_test.c $(IOS_SRC) $(IOS_LIBS) -o $@

clean:
	rm -rf $(BUILD)

.PHONY: all macos sdl3 ios clean
