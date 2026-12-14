# DXMT (Direct3D 11 and 10 on Metal, third_party/dxmt, a git submodule) built as native libraries, with the
# framework's patch (dxmt/patches: it lets the program which loads DXMT be its window system). Needs FW, BUILD,
# MACOS_MIN. `make dxmt` stages d3d11.dylib, dxgi.dylib, d3d10core.dylib and winemetal.dylib (DXMT's Metal layer,
# which the other three load) in $(BUILD)/dxmt.
# Needs: brew install meson ninja cmake; Xcode's Metal toolchain (xcodebuild -downloadComponent MetalToolchain).
#
# The win64 target sends a game's Direct3D 11 calls to them when its Makefile says D3D11_BACKEND = dxmt
# (win64/win64.mk, runtime/optional/d3d11_dxmt.c). tests/dxmt tests the libraries and that bridge.
#
# DXMT is under the LGPL 2.1 (as FFmpeg is): an app carries its libraries as separate files with their licence,
# and the source they were built from is the submodule's commit with the patch here.
DXMT_DIR   = $(FW)/third_party/dxmt
DXMT_BUILD = $(BUILD)/dxmt-build
DXMT_STAGE = $(BUILD)/dxmt
# DXMT's shader converter is built on LLVM 15's bitcode writer and no other version's. Homebrew's llvm@15 isn't kept
# up to date for new macOS versions, so its libraries are built here, once: the parts of the LLVM source that build
# needs, and no tools. They are kept in the framework's folder, so every project on this checkout shares them.
DXMT_LLVM_REF ?= llvmorg-15.0.7
DXMT_LLVM_DIR ?= $(FW)/dxmt/external/llvm-15
# Meson wants the path absolute and normalized. The shell works it out, not make: a project's folder may have spaces
# in its name, which make's own path functions split at.
DXMT_LLVM = $$(cd $(DXMT_LLVM_DIR) && pwd -P)/install
# Like the runtime and KosmicKrisp, the libraries target the app's minimum macOS. Meson keeps these from the first
# setup: remove $(DXMT_BUILD) after changing MACOS_MIN.
DXMT_MIN = -mmacosx-version-min=$(MACOS_MIN)
# the framework's patches, each applied once (dxmt-win32.mk builds from the same patched source)
DXMT_APPLY_PATCHES = patches="$$(cd $(FW)/dxmt/patches && pwd -P)"; for p in "$$patches"/*.patch; do \
	    git -C $(DXMT_DIR) apply --reverse --check "$$p" 2>/dev/null && continue; \
	    git -C $(DXMT_DIR) apply "$$p" && echo "applied $$(basename $$p)" || exit 1; \
	done
dxmt:
	@test -f $(DXMT_DIR)/meson.build || git -C $(FW) submodule update --init third_party/dxmt
	@test -f $(DXMT_DIR)/include/native/directx/d3d11.h || \
	    git -C $(DXMT_DIR) submodule update --init --depth 1 include/native/directx
	@test -d $(DXMT_LLVM_DIR)/src || { \
	    git clone --depth 1 --branch $(DXMT_LLVM_REF) --filter=blob:none --sparse \
	        https://github.com/llvm/llvm-project.git $(DXMT_LLVM_DIR)/src && \
	    git -C $(DXMT_LLVM_DIR)/src sparse-checkout set llvm cmake third-party; }
	@test -f $(DXMT_LLVM_DIR)/install/lib/libLLVMBitWriter.a || { \
	    cmake -G Ninja -S $(DXMT_LLVM_DIR)/src/llvm -B $(DXMT_LLVM_DIR)/build -DCMAKE_INSTALL_PREFIX="$(DXMT_LLVM)" \
	        -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=$(MACOS_MIN) \
	        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DLLVM_TARGETS_TO_BUILD= -DLLVM_BUILD_TOOLS=Off \
	        -DLLVM_INCLUDE_TESTS=Off -DLLVM_INCLUDE_BENCHMARKS=Off -DLLVM_INCLUDE_EXAMPLES=Off \
	        -DLLVM_ENABLE_ZLIB=Off -DLLVM_ENABLE_ZSTD=Off -DLLVM_ENABLE_TERMINFO=Off -DLLVM_ENABLE_LIBXML2=Off && \
	    cmake --build $(DXMT_LLVM_DIR)/build --target install; }
	@$(DXMT_APPLY_PATCHES)
	@test -d $(DXMT_BUILD) || MACOSX_DEPLOYMENT_TARGET=$(MACOS_MIN) meson setup $(DXMT_BUILD) $(DXMT_DIR) \
	    --buildtype=release -Dnative_llvm_path="$(DXMT_LLVM)" \
	    -Dc_args=$(DXMT_MIN) -Dcpp_args=$(DXMT_MIN) -Dc_link_args=$(DXMT_MIN) -Dcpp_link_args=$(DXMT_MIN)
	MACOSX_DEPLOYMENT_TARGET=$(MACOS_MIN) meson compile -C $(DXMT_BUILD)
	rm -rf $(DXMT_STAGE) && mkdir -p $(DXMT_STAGE)
	cp $(DXMT_BUILD)/src/d3d11/d3d11.dylib $(DXMT_BUILD)/src/dxgi/dxgi.dylib $(DXMT_STAGE)/
	cp $(DXMT_BUILD)/src/d3d10/d3d10core.dylib $(DXMT_BUILD)/src/nativemetal/winemetal.dylib $(DXMT_STAGE)/
	git -C $(DXMT_DIR) log -1 --format='dxmt %H (%cd)' > $(DXMT_STAGE)/VERSION
	cp $(DXMT_DIR)/LICENSE $(DXMT_STAGE)/LICENSE-dxmt
	cat $(FW)/dxmt/patches/*.patch > $(DXMT_STAGE)/PATCHES
	cp $(DXMT_LLVM_DIR)/src/llvm/LICENSE.TXT $(DXMT_STAGE)/LICENSE-llvm.txt
	printf 'd3d11.dylib, dxgi.dylib, d3d10core.dylib, winemetal.dylib: DXMT (https://github.com/3Shain/dxmt), LGPL 2.1, see LICENSE-dxmt; built from the commit in VERSION with the patches in PATCHES.\nThey contain parts of LLVM (https://llvm.org), Apache-2.0 license with LLVM exceptions, see LICENSE-llvm.txt.\n' > $(DXMT_STAGE)/THIRD_PARTY.txt
	@cat $(DXMT_STAGE)/VERSION
.PHONY: dxmt
