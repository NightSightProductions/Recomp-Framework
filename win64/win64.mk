# Build rules for 64-bit Windows games (the win64 target). A game project's Makefile sets a few variables and
# includes this file (or framework/recomp.mk, which includes it):
#
#   FW        = path/to/Recomp-Framework
#   GAME_EXE  = orig.exe                  # the game's Windows executable (a symlink to the user's copy)
#   APP_NAME  = MyGame                    # the app's executable name; APP_FILE / APP_DISPLAY (default APP_NAME):
#                                         # the .app's file name and the name shown in the menu bar and Dock
#   BUNDLE_ID = com.example.mygame-recomp
#   GAME_SRC  = game.c                    # game.c (the RtGame settings) plus any game-specific runtime code
#   NATIVE    = native.txt                # optional: guest functions replaced by native ones (addr name)
#   PATCHES   = patches.txt               # optional: guest instructions replaced by C (addr code)
#   include $(FW)/win64/win64.mk
#
# Targets: gen (translate the exe), boot (link the runtime + translated game), runtime (compile check of the
# runtime alone), app (the .app bundle),
# kosmickrisp (build the Vulkan driver from Mesa), fuzz (differential instruction test), clean.
# Extra translated DLLs: see MODULE_RULES at the end.

CC        ?= clang
PYTHON    ?= python3
ARCH      ?= -arch arm64
MACOS_MIN ?= 26.0
GEN_DIR   ?= gen
BUILD     ?= build
APP_NAME  ?= Game
APP_FILE  ?= $(APP_NAME)
APP_DISPLAY ?= $(APP_NAME)
BUNDLE_ID ?= com.example.game-recomp
APP_CATEGORY ?= public.app-category.games
APP_FLAGS ?=
GAME_SRC  ?= game.c
NATIVE    ?=
PATCHES   ?=
EXTRA_LIBS ?=
EXTRA_LIBS_FORCE ?=
# MODULES: the game's DLLs that are translated with it, by name (sdl2 for SDL2.dll). For each, <name>_FILE is the
# DLL's path from the executable's folder and <name>_OPTS its translator options (--rebase). `recomp modules` writes
# these into the project's modules.mk; see "the game's DLLs" at the end.
MODULES ?=
EXTRA_LIBS_FORCE += $(foreach module,$(MODULES),$(BUILD)/lib$(module).a)
W64       = $(FW)/win64

# PLATFORM (macos; ios and ios-simulator are experimental, see docs/ios.md) and the $(TARGET_FLAGS) that select it
include $(FW)/host/platform.mk

# -I$(FW): the host layer's headers, included as "host/time.h"...
FW_INC     = -I$(W64)/runtime -I$(FW) -I$(FW)/third_party/vulkan/include
WARN       = -Wno-unused-variable -Wno-unused-but-set-variable -Wno-unused-label
CFLAGS    ?= -O1 -g $(TARGET_FLAGS) $(WARN) $(FW_INC)
# translated code: -O2 so clang's loop vectorizer turns per-lane XMM loops back into NEON.
# Conditional jumps come out as `if ((sf==of))` (the condition table keeps each condition parenthesized for use
# inside other expressions); clang flags every one with -Wparentheses-equality, about 20,000 lines per build.
GEN_WARN   = $(WARN) -Wno-parentheses-equality
GEN_CFLAGS ?= -O2 -g $(TARGET_FLAGS) $(GEN_WARN) -I$(W64)/runtime

# ---- profile-guided optimization ----
#   make app PGO=gen BUILD=build-pgo   instrumented build; play it (each run writes $(PGO_DIR)/*.profraw on exit)
#   make pgo-merge                     merge the runs into $(PGO_DATA)
#   make app PGO=use                   optimized build using the profile
PGO      ?=
PGO_DIR  ?= $(CURDIR)/pgo
PGO_DATA ?= $(PGO_DIR)/game.profdata
PGO_LDFLAGS =
ifeq ($(PGO),gen)
GEN_CFLAGS  += -fprofile-instr-generate
CFLAGS      += -fprofile-instr-generate
PGO_LDFLAGS  = -fprofile-instr-generate
endif
ifeq ($(PGO),use)
GEN_CFLAGS += -fprofile-instr-use=$(PGO_DATA) -Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled
CFLAGS     += -fprofile-instr-use=$(PGO_DATA) -Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled
endif
pgo-merge:
	xcrun llvm-profdata merge -o "$(PGO_DATA)" "$(PGO_DIR)"/*.profraw

TRANSLATE = $(PYTHON) $(W64)/tools/recomp64.py
# RECOMP_IR=1: translate through the shared IR (tools/ir) the instructions it covers, in the game and its DLLs; off
# by default while it grows
RECOMP_IR ?= 0
IR_OPTS = $(if $(filter 1,$(RECOMP_IR)),--ir)
# RECOMP_CARRY_FLAGS=1: a jump into a function that reads the flags before it sets them carries them there
# (tools/translator/carried_flags.py), for MSVC's cold blocks that jump back into hot code; off by default
RECOMP_CARRY_FLAGS ?= 0
CARRY_FLAGS_OPTS = $(if $(filter 1,$(RECOMP_CARRY_FLAGS)),--carry-flags)
# RECOMP_AVX=1: translate AVX/AVX2/FMA/F16C/BMI (tools/translator/avx.py), for a game compiled for AVX2; off by default
RECOMP_AVX ?= 0
AVX_OPTS = $(if $(filter 1,$(RECOMP_AVX)),--avx)
# RECOMP_LIVE_REGS=1: at calls and returns, store only the registers something reads (tools/translator/live_registers.py);
# for the game's executable, not its DLLs; off by default
RECOMP_LIVE_REGS ?= 0
LIVE_REGS_OPTS = $(if $(filter 1,$(RECOMP_LIVE_REGS)),--live-registers)
# PLAIN_MEMORY=file: functions whose loads and stores go without x86's memory order, one address a line. Only for code
# that works on memory no other thread touches meanwhile, such as a decompressor's inner loops; none by default
PLAIN_MEMORY ?=
PLAIN_MEMORY_OPTS = $(if $(PLAIN_MEMORY),--plain-memory $(PLAIN_MEMORY))
TRANSLATE_OPTS = $(if $(NATIVE),--native $(NATIVE)) $(if $(PATCHES),--patches $(PATCHES)) $(IR_OPTS) \
                 $(CARRY_FLAGS_OPTS) $(AVX_OPTS) $(LIVE_REGS_OPTS) $(PLAIN_MEMORY_OPTS)

# ---- translation of the game executable ----
gen:
	$(TRANSLATE) $(GAME_EXE) $(GEN_DIR) $(TRANSLATE_OPTS)

GEN_SRC = $(sort $(wildcard $(GEN_DIR)/code_*.c)) $(GEN_DIR)/tables.c
GEN_OBJ = $(patsubst %.c,$(BUILD)/%.o,$(GEN_SRC))
$(BUILD)/$(GEN_DIR)/%.o: $(GEN_DIR)/%.c $(W64)/runtime/cpu.h $(W64)/runtime/tables.h
	@mkdir -p $(dir $@)
	$(CC) $(GEN_CFLAGS) -c $< -o $@
$(BUILD)/libgame.a: $(GEN_OBJ)
	rm -f $@; ar rcs $@ $^

# ---- runtime ----
FW_RT_C = rt.c teb.c kernel32.c handles.c files.c vulkan.c display.c window.c bcrypt.c input.c xaudio2.c pdh.c \
          system.c dinput.c sockets.c wasapi.c fiber.c user32.c steam.c autocloud.c native.c spvfix.c setjmp.c \
          xreverb.c ucrt.c ucrt_stdio.c vcruntime.c msvcp.c cxxeh.c schannel.c cocoa.c iocp.c rawinput.c apiset.c \
          crypt32.c win32_more.c
# OpenSSL (static, Homebrew's openssl@3) for crypt32.c's certificates and Schannel's DTLS; without it they report
# "not supported"
OPENSSL ?= $(firstword $(wildcard /opt/homebrew/opt/openssl@3 /usr/local/opt/openssl@3))
# Homebrew's libraries are built for macOS only
ifneq ($(if $(PLATFORM_IS_IOS),,$(wildcard $(OPENSSL)/lib/libcrypto.a)),)
OPENSSL_CFLAGS = -DRT_OPENSSL -I$(OPENSSL)/include
OPENSSL_LIBS   = $(OPENSSL)/lib/libssl.a $(OPENSSL)/lib/libcrypto.a
endif
FW_RT_M = winhttp.m gamepad.m gpucapture.m opengl.m hidmouse.m
ifeq ($(PLATFORM_IS_IOS),1)
# iOS has no OpenGL and no IOKit HID: no_macos_only.c answers for the two files as "not available"
FW_RT_M := $(filter-out opengl.m hidmouse.m,$(FW_RT_M))
# no Vulkan loader there: vulkan.c opens the app's KosmicKrisp through vulkan_ios.m
FW_RT_M += vulkan_ios.m
FW_RT_C += no_macos_only.c
# the game folder is usually on another computer there: its directory listings are cached (listing_cache.c)
FW_RT_C += listing_cache.c
endif
RT_OBJ  = $(patsubst %.c,$(BUILD)/fw/%.o,$(FW_RT_C)) $(patsubst %.m,$(BUILD)/fw/%.o,$(FW_RT_M))
# Stand-ins a game picks for Windows libraries a Mac doesn't have (runtime/optional/<name>.c): amd_ags, cuda,
# geforce_experience, msdmo. Off by default: a game that defines these imports itself would link them twice.
FW_OPTIONAL ?=
# D3D11_BACKEND = dxmt: the game's Direct3D 11 and DXGI calls go to DXMT, a Direct3D 11 implementation on Metal
# (see "Direct3D 11 on DXMT" below). Empty: the game's own d3d11.dll and dxgi.dll, translated or stubbed, as before.
D3D11_BACKEND ?=
ifeq ($(D3D11_BACKEND),dxmt)
# and D3DReflect, through which engines read their compiled shaders' layout (runtime/optional/d3dcompiler_reflect.c)
FW_OPTIONAL += d3d11_dxmt d3dcompiler_reflect
# DXMT_GAMEPAD_RESCAN=1: send controller changes to the swap chain's top-level window.
ifeq ($(DXMT_GAMEPAD_RESCAN),1)
$(BUILD)/fw/window.o $(BUILD)/fw/gamepad.o: CFLAGS += -DRT_DXMT_GAMEPAD_RESCAN
endif
endif
RT_OBJ += $(patsubst %,$(BUILD)/fw/optional/%.o,$(FW_OPTIONAL))
HOST_EXTRA = tls.c window.m
include $(FW)/host/host.mk
RT_OBJ += $(HOST_OBJ)
GAME_OBJ = $(patsubst %.c,$(BUILD)/game/%.o,$(GAME_SRC))
FW_HDR  = $(wildcard $(W64)/runtime/*.h) $(HOST_HDR)

$(BUILD)/fw/%.o: $(W64)/runtime/%.c $(FW_HDR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/fw/crypt32.o $(BUILD)/fw/schannel.o: CFLAGS += $(OPENSSL_CFLAGS)
$(BUILD)/fw/%.o: $(W64)/runtime/%.m $(FW_HDR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -fobjc-arc -c $< -o $@
$(BUILD)/game/%.o: %.c $(FW_HDR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# The guest image range is reserved inside the executable as zero-fill segments (rt.c): the exe at its
# preferred base 0x140000000, translated DLLs at 0x160000000 (rebased: 0x180000000 is the arm64 shared cache's range).
ifeq ($(PLATFORM),macos)
LDFLAGS ?= $(ARCH) -Wl,-export_dynamic -Wl,-segaddr,__GUEST,0x140000000 -Wl,-segaddr,__GUESTDLL,0x160000000 \
           -framework CoreGraphics -framework CoreFoundation -framework AppKit -framework QuartzCore \
           -framework AudioToolbox -framework CoreAudio -framework GameController -framework CoreHaptics -framework Metal \
           -framework OpenGL -framework IOSurface -framework Security -framework IOKit
else
# iOS loads an app at a random address, so segments can't hold the guest ranges: rt.c maps them when the app starts
LDFLAGS ?= $(TARGET_FLAGS) -Wl,-export_dynamic \
           -framework CoreGraphics -framework CoreFoundation -framework Foundation -framework UIKit \
           -framework QuartzCore \
           -framework AudioToolbox -framework AVFAudio -framework GameController -framework CoreHaptics \
           -framework Metal -framework IOSurface -framework Security -framework UniformTypeIdentifiers \
           -weak_framework TouchController
endif

$(BUILD)/boot: $(BUILD)/libgame.a $(EXTRA_LIBS) $(EXTRA_LIBS_FORCE) $(RT_OBJ) $(GAME_OBJ) $(BUILD)/fw/boot.o $(W64)/runtime/boot-Info.plist
	$(CC) $(LDFLAGS) $(PGO_LDFLAGS) -Wl,-sectcreate,__TEXT,__info_plist,$(W64)/runtime/boot-Info.plist $(BUILD)/fw/boot.o $(RT_OBJ) $(GAME_OBJ) \
	    $(BUILD)/libgame.a $(EXTRA_LIBS) $(foreach l,$(EXTRA_LIBS_FORCE),-Wl,-force_load,$(l)) $(HOST_LIBS) \
	    $(OPENSSL_LIBS) -o $@
boot: $(BUILD)/boot
# the runtime alone (no translated game): a quick compile check
runtime: $(RT_OBJ) $(GAME_OBJ) $(BUILD)/fw/boot.o

# ---- the app ----
ifeq ($(PLATFORM_IS_IOS),1)
# IOS_SIGN: the signing identity for a device (`security find-identity -p codesigning`), with IOS_PROFILE its
# provisioning profile and IOS_ENTITLEMENTS an entitlements file. Without it the app is signed ad hoc, which is
# enough for the Simulator only.
IOS_SIGN ?=
IOS_PROFILE ?=
IOS_ENTITLEMENTS ?=
# the app's icon: an image, or (unset) the icon of the game's own executable, as the Mac app has it
IOS_ICON ?=
# IOS_TOUCH_CONTROLS=1: on-screen controller buttons and sticks while no controller is connected (off by default)
IOS_TOUCH_CONTROLS ?=
# KosmicKrisp for iOS, when `make kosmickrisp PLATFORM=ios` has staged it: the driver in the app's Frameworks, its
# licence beside the binary
IOS_KOSMICKRISP = $(wildcard $(BUILD)/kosmickrisp/libvulkan_kosmickrisp.dylib)
IOS_KOSMICKRISP_FLAGS = $(if $(IOS_KOSMICKRISP),--lib $(IOS_KOSMICKRISP) \
                        --resource $(BUILD)/kosmickrisp/LICENSE-mesa.rst \
                        --resource $(BUILD)/kosmickrisp/THIRD_PARTY.txt)
app: $(BUILD)/boot
	$(PYTHON) $(FW)/tools/make_ios_app.py $(BUILD)/boot "$(BUILD)/$(APP_FILE).app" --name "$(APP_NAME)" \
	    --display-name "$(APP_DISPLAY)" --bundle-id $(BUNDLE_ID) --platform $(PLATFORM) --min-ios $(IOS_MIN) \
	    $(if $(IOS_SIGN),--sign "$(IOS_SIGN)") $(if $(IOS_PROFILE),--profile "$(IOS_PROFILE)") \
	    $(if $(IOS_ENTITLEMENTS),--entitlements "$(IOS_ENTITLEMENTS)") \
	    $(if $(IOS_ICON),--icon "$(IOS_ICON)",--icon-from-exe $(GAME_EXE)) $(IOS_KOSMICKRISP_FLAGS) \
	    $(if $(IOS_TOUCH_CONTROLS),--touch-controls) $(IOS_APP_FLAGS)
else
app: $(BUILD)/boot
	$(PYTHON) $(FW)/tools/make_app.py $(BUILD)/boot $(GAME_EXE) "$(BUILD)/$(APP_FILE).app" --name "$(APP_NAME)" \
	    --display-name "$(APP_DISPLAY)" \
	    --bundle-id $(BUNDLE_ID) --category $(APP_CATEGORY) $(APP_FLAGS)
endif

# ---- Vulkan thunks (generated from the Vulkan headers) ----
$(W64)/runtime/vk_thunks.h: $(W64)/tools/gen_vk.py $(FW)/third_party/vulkan/include/vulkan/vulkan_core.h
	$(PYTHON) $(W64)/tools/gen_vk.py $(FW)/third_party/vulkan/include/vulkan/vulkan_core.h $@
$(BUILD)/fw/vulkan.o: $(W64)/runtime/vk_thunks.h

# ---- OpenGL thunks (generated from the macOS SDK's OpenGL/gl3.h) ----
GL3_H = $(shell xcrun --show-sdk-path)/System/Library/Frameworks/OpenGL.framework/Headers/gl3.h
$(W64)/runtime/gl_thunks.h: $(W64)/tools/gen_gl.py
	$(PYTHON) $(W64)/tools/gen_gl.py "$(GL3_H)" $@
$(BUILD)/fw/opengl.o: $(W64)/runtime/gl_thunks.h

# ---- instruction fuzzer: every instruction form the exe uses, translated vs. original x86 (under Rosetta) ----
fuzz:
	$(PYTHON) $(W64)/tests/insn_fuzz.py $(GAME_EXE) --trials 96

include $(FW)/kosmickrisp/kosmickrisp.mk

# ---- Direct3D 11 on DXMT (D3D11_BACKEND = dxmt) ----
# The bridge (runtime/optional/d3d11_dxmt.c) and its generated shims are compiled with DXMT's Direct3D headers, so
# DXMT is downloaded and built first (dxmt.mk; the first time takes a while, for LLVM). Its libraries are staged in
# $(BUILD)/dxmt, which make_app.py puts in the app.
include $(FW)/dxmt/dxmt.mk
DXMT_HEADERS = $(DXMT_DIR)/include/native
$(DXMT_STAGE)/VERSION:
	$(MAKE) dxmt
$(BUILD)/fw/optional/d3d11_thunks.h: $(W64)/tools/gen_d3d11.py $(DXMT_STAGE)/VERSION
	@mkdir -p $(dir $@)
	$(PYTHON) $(W64)/tools/gen_d3d11.py $(DXMT_HEADERS)/directx $@
$(BUILD)/fw/optional/d3d11_dxmt.o: $(BUILD)/fw/optional/d3d11_thunks.h
$(BUILD)/fw/optional/d3d11_dxmt.o: CFLAGS += -I$(BUILD)/fw/optional -isystem $(DXMT_HEADERS)/windows \
                                             -isystem $(DXMT_HEADERS)/directx

clean:
	rm -rf $(BUILD)

.PHONY: gen boot runtime app fuzz kosmickrisp clean pgo-merge

# ---- extra translated DLLs (game DLLs that contain code) ----
# $(call MODULE_RULES,name,dll,dir,extra translator options,extra cflags) defines `gen-<name>` and
# $(BUILD)/lib<name>.a; add the library to EXTRA_LIBS_FORCE. DLLs are translated rebased (--rebase <hex>) into
# the DLL range at 0x160000000-0x164000000: their usual preferred base, 0x180000000, is where arm64 macOS maps
# its shared cache. Example:
#   $(eval $(call MODULE_RULES,bink2w64,orig_bink.dll,gen_bink,--rebase 162000000 --no-abi-trim,-DRT_TSO=0))
#   EXTRA_LIBS_FORCE += $(BUILD)/libbink2w64.a
define MODULE_RULES
gen-$(1):
	$$(TRANSLATE) $(2) $(3) --module $(1) $(4) $$(IR_OPTS) $$(CARRY_FLAGS_OPTS) $$(AVX_OPTS)
$(1)_SRC = $$(sort $$(wildcard $(3)/code_*.c)) $(3)/tables.c
$(1)_OBJ = $$(patsubst %.c,$$(BUILD)/%.o,$$($(1)_SRC))
$$(BUILD)/$(3)/%.o: $(3)/%.c $$(W64)/runtime/cpu.h $$(W64)/runtime/tables.h
	@mkdir -p $$(dir $$@)
	$$(CC) $$(GEN_CFLAGS) $(5) -c $$< -o $$@
$$(BUILD)/lib$(1).a: $$($(1)_OBJ)
	rm -f $$@; ar rcs $$@ $$^
.PHONY: gen-$(1)
endef

# ---- the game's DLLs (MODULES) ----
# Each module is translated from orig_<name>.dll, a link to the DLL next to the game's executable (MODULE_EXE, by
# default GAME_EXE, is a link to that), into gen_<name>/. `make gen` translates them with the game. A project that
# translates a copy of the executable (an unwrapped one, say) sets MODULE_EXE to the link to the original.
MODULE_EXE ?= $(GAME_EXE)
define MODULE_FROM_GAME
orig_$(1).dll:
	ln -sf "$$$$(dirname "$$$$(readlink $$(MODULE_EXE) || echo $$(MODULE_EXE))")/$$($(1)_FILE)" $$@
gen-$(1): orig_$(1).dll
endef
$(foreach module,$(MODULES),$(eval $(call MODULE_FROM_GAME,$(module))))
$(foreach module,$(MODULES),$(eval $(call MODULE_RULES,$(module),orig_$(module).dll,gen_$(module),$($(module)_OPTS),$($(module)_CFLAGS))))
gen: $(addprefix gen-,$(MODULES))
