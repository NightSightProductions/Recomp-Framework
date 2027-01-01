# Builds DXMT (dxmt/dxmt.mk) and runs two programs on it:
#   make -C tests/dxmt          both
#   make -C tests/dxmt native   d3d11_test.cpp: a native Direct3D 11 program, for the libraries themselves
#   make -C tests/dxmt bridge   bridge_test.c: the win64 runtime's Direct3D 11 bridge, called as a game calls it
# The first run downloads the LLVM 15 source into dxmt/external and builds it, then DXMT (third_party/dxmt).
FW         = ../..
BUILD     ?= build
MACOS_MIN ?= 14.0

all: native bridge

include $(FW)/dxmt/dxmt.mk

DXMT_INC = -I$(DXMT_DIR)/include/native/windows -I$(DXMT_DIR)/include/native/directx

# DXMT_LOG_PATH: DXMT writes no log files
native: $(BUILD)/d3d11_test
	DXMT_LOG_PATH=none $<
bridge: $(BUILD)/bridge_test
	DXMT_LOG_PATH=none $<

# -w: the Windows headers DXMT ships warn under clang
$(BUILD)/d3d11_test: d3d11_test.cpp dxmt
	clang++ -std=c++20 -O1 -g -w -mmacosx-version-min=$(MACOS_MIN) $(DXMT_INC) d3d11_test.cpp \
	    $(DXMT_STAGE)/d3d11.dylib -Wl,-rpath,@loader_path/dxmt -o $@

# The bridge as the win64 runtime builds it (win64/win64.mk), with the test in place of the rest of the runtime.
# It finds the libraries in dxmt/ next to the executable, as a game's build folder has them.
BRIDGE     = $(FW)/win64/runtime/optional/d3d11_dxmt.c
BRIDGE_INC = -I$(FW) -I$(FW)/win64/runtime -I$(BUILD) -isystem $(DXMT_DIR)/include/native/windows \
             -isystem $(DXMT_DIR)/include/native/directx
$(BUILD)/d3d11_thunks.h: $(FW)/win64/tools/gen_d3d11.py dxmt
	python3 $(FW)/win64/tools/gen_d3d11.py $(DXMT_DIR)/include/native/directx $@
$(BUILD)/bridge_test: bridge_test.c $(BRIDGE) $(BUILD)/d3d11_thunks.h $(wildcard $(FW)/win64/runtime/*.h)
	clang -O1 -g -Wall -Wextra -mmacosx-version-min=$(MACOS_MIN) $(BRIDGE_INC) bridge_test.c $(BRIDGE) \
	    $(FW)/host/macos/process.c -framework QuartzCore -framework CoreGraphics -lobjc -o $@

clean:
	rm -rf $(BUILD)

.PHONY: all native bridge clean

.PHONY: gamepad
gamepad:
	@mkdir -p $(BUILD)
	clang -O1 -fobjc-arc -DRT_DXMT_GAMEPAD_RESCAN -I$(FW) -I$(FW)/win64/runtime \
	    gamepad_test.c gamepad_callbacks.m -framework Foundation -framework GameController -framework CoreHaptics \
	    -Wl,-dead_strip -o $(BUILD)/gamepad_test
	RT_INPUT_SCRIPT= $(BUILD)/gamepad_test
