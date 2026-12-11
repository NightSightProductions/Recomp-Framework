# The compiled part of the host layer (host/<os>/*.c and *.m; the interfaces are host/*.h). win64.mk, win32.mk and
# mac32.mk include this file and link $(HOST_OBJ) into their runtime; the objects are compiled with the target's CC
# and CFLAGS.
# A piece not every target uses (and whose OS libraries only those targets link) goes in HOST_EXTRA, which the target
# sets before including this file: win64's TLS (tls.c, Security.framework), and win64's and win32's windows (window.m,
# which needs the runtime's host_app_pixel_space).
#
# HOST_OS=sdl3 (opt-in; needs SDL 3 and pkg-config) takes the pieces host/sdl3/ has from there, on SDL: the clocks,
# timers, the clipboard, displays, sound output, windows, mouse capture, dialogs, wait-on-address and SHA-256. It is
# the layer the Windows and Linux ports will run on; on a Mac it is for testing it. The pieces SDL has no call for
# (the process queries, TLS) still come from HOST_NATIVE, and so does any piece a target names in HOST_KEEP_NATIVE
# before including this file.
#
# PLATFORM = ios or ios-simulator (host/platform.mk; experimental): the native layer is host/ios/, which has the
# pieces that are UIKit's on an iPhone (the app, windows, dialogs, the clipboard, the display, the mouse). The others
# are the macOS files, which iOS shares.
HOST_NATIVE = $(if $(PLATFORM_IS_IOS),ios,macos)
HOST_OS    ?= $(HOST_NATIVE)
# embed.m: the connection to the SDK's studio (RT_EMBED, host/embed.h), which mouse.c and window.m use
HOST_SRC = timer.c process.c display.c audio.c mouse.c hash.c clipboard.m dialog.m embed.m $(HOST_EXTRA)
ifeq ($(HOST_NATIVE),ios)
# app.m: the UIKit app that starts the game's main() on a thread of its own; touch_controls.m: its on-screen
# controller, when the app has it on
HOST_SRC += app.m touch_controls.m
endif
HOST_OBJ = $(patsubst %.m,$(BUILD)/host/%.o,$(patsubst %.c,$(BUILD)/host/%.o,$(HOST_SRC)))
HOST_HDR = $(wildcard $(FW)/host/*.h $(FW)/host/$(HOST_NATIVE)/*.h $(FW)/host/$(HOST_OS)/*.h)
ifeq ($(HOST_NATIVE),ios)
HOST_HDR += $(wildcard $(FW)/host/macos/*.h)
endif
HOST_LIBS =

ifeq ($(HOST_OS),sdl3)
# SDL's header folder is searched after every other one (-idirafter, not -I): a package manager's include folder
# holds other libraries too, and must not come before the ones a target bundles (win32's FFmpeg).
CFLAGS    += -DHOST_SDL3 $(shell pkg-config --cflags-only-other sdl3) \
             $(subst -I,-idirafter ,$(shell pkg-config --cflags-only-I sdl3))
HOST_LIBS  = $(shell pkg-config --libs sdl3)
# wait.c: SDL's wait-on-address is compiled code (the macOS one is a header)
HOST_SRC += wait.c
HOST_SDL3_PIECES = $(filter-out $(HOST_KEEP_NATIVE),timer display audio clipboard window mouse dialog hash wait)
HOST_SDL3_OBJ    = $(filter $(HOST_SDL3_PIECES:%=$(BUILD)/host/%.o),$(HOST_OBJ))
# a rule for these objects by name, which make takes before the native pattern rules below
$(HOST_SDL3_OBJ): $(BUILD)/host/%.o: $(FW)/host/sdl3/%.c $(HOST_HDR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
endif

$(BUILD)/host/%.o: $(FW)/host/$(HOST_NATIVE)/%.c $(HOST_HDR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/host/%.o: $(FW)/host/$(HOST_NATIVE)/%.m $(HOST_HDR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -fobjc-arc -c $< -o $@
ifeq ($(HOST_NATIVE),ios)
# a piece host/ios/ doesn't have: the macOS file (make tries the rules above first)
$(BUILD)/host/%.o: $(FW)/host/macos/%.c $(HOST_HDR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/host/%.o: $(FW)/host/macos/%.m $(HOST_HDR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -fobjc-arc -c $< -o $@
endif
