# KosmicKrisp (Mesa's Vulkan driver for Metal) built from source with the framework's patches (kosmickrisp/patches).
# Shared by the win64 target (win64/win64.mk) and the win32 target (win32/win32.mk, for its DXVK d3d9 backend).
# Needs FW, BUILD, MACOS_MIN. `make kosmickrisp` stages the driver, loader and ICD json in $(BUILD)/kosmickrisp.
# Needs: brew install llvm libclc spirv-llvm-translator; the Vulkan SDK in /usr/local (static SPIRV-Tools).
# With PLATFORM=ios it builds the iOS driver instead (at the end), from a Mesa of its own: the Mac's isn't touched.
MESA_DIR ?= external/mesa
MESA_REF ?= main
KK_STAGE = $(BUILD)/kosmickrisp
ifeq ($(filter ios ios-simulator,$(PLATFORM)),)
# The driver targets the app's minimum macOS, like the runtime: without it, clang targets the build Mac's macOS,
# its @available(macOS 27, *) checks compile to "always", and on macOS 26 Metal throws on the first texture view
# (-[MTLTextureViewDescriptor setMinLOD:]: unrecognized selector). Meson keeps these from the first setup:
# remove $(MESA_DIR)/build after changing MACOS_MIN.
KK_MIN = -mmacosx-version-min=$(MACOS_MIN)
kosmickrisp:
	@test -d $(MESA_DIR) || git clone --depth 1 --branch $(MESA_REF) https://gitlab.freedesktop.org/mesa/mesa.git $(MESA_DIR)
	@test -x external/mesa-venv/bin/python || { /opt/homebrew/bin/python3 -m venv external/mesa-venv && external/mesa-venv/bin/pip install -q mako packaging pyyaml; }
	@test -d $(MESA_DIR)/build || MACOSX_DEPLOYMENT_TARGET=$(MACOS_MIN) PATH="/opt/homebrew/opt/llvm/bin:$(CURDIR)/external/mesa-venv/bin:$$PATH" meson setup $(MESA_DIR)/build $(MESA_DIR) \
	    --prefix="$(CURDIR)/external/kk-install" --buildtype=release -Db_ndebug=true -Dplatforms=macos -Dvulkan-drivers=kosmickrisp \
	    -Dgallium-drivers= -Dopengl=false -Dzstd=disabled --prefer-static --pkg-config-path=/usr/local/lib/pkgconfig \
	    -Dc_args=$(KK_MIN) -Dcpp_args=$(KK_MIN) -Dobjc_args=$(KK_MIN) -Dc_link_args=$(KK_MIN) -Dcpp_link_args=$(KK_MIN) -Dobjc_link_args=$(KK_MIN)
	@patches="$$(cd $(FW)/kosmickrisp/patches && pwd -P)"; for p in "$$patches"/*.patch; do \
	    git -C $(MESA_DIR) apply --reverse --check "$$p" 2>/dev/null && continue; \
	    git -C $(MESA_DIR) apply "$$p" && echo "applied $$(basename $$p)" || exit 1; \
	done
	MACOSX_DEPLOYMENT_TARGET=$(MACOS_MIN) PATH="/opt/homebrew/opt/llvm/bin:$(CURDIR)/external/mesa-venv/bin:$$PATH" ninja -C $(MESA_DIR)/build install
	rm -rf $(KK_STAGE) && mkdir -p $(KK_STAGE)/drirc.d
	cp external/kk-install/lib/libvulkan_kosmickrisp.dylib $(KK_STAGE)/
	cp /usr/local/lib/libvulkan.1.dylib $(KK_STAGE)/
	printf '{\n    "file_format_version": "1.0.1",\n    "ICD": { "library_path": "./libvulkan_kosmickrisp.dylib", "api_version": "1.4.0" }\n}\n' > $(KK_STAGE)/kosmickrisp_icd.json
	cp $(MESA_DIR)/src/util/00-mesa-defaults.conf $(MESA_DIR)/src/kosmickrisp/vulkan/00-kk-defaults.conf $(KK_STAGE)/drirc.d/
	git -C $(MESA_DIR) log -1 --format='mesa %H (%cd)' > $(KK_STAGE)/VERSION
	cp $(MESA_DIR)/docs/license.rst $(KK_STAGE)/LICENSE-mesa.rst
	printf 'libvulkan_kosmickrisp.dylib: KosmicKrisp from Mesa (https://mesa3d.org), MIT license, see LICENSE-mesa.rst.\nlibvulkan.1.dylib: the Khronos Vulkan loader (https://github.com/KhronosGroup/Vulkan-Loader), Apache-2.0 license.\n' > $(KK_STAGE)/THIRD_PARTY.txt
	@cat $(KK_STAGE)/VERSION

else ifeq ($(PLATFORM),ios-simulator)
kosmickrisp:
	@echo "KosmicKrisp isn't built for the iOS Simulator: build it for a device (PLATFORM=ios)"; exit 1

else
# ---- KosmicKrisp for iOS (PLATFORM=ios; experimental, see docs/ios.md) ----
# Everything has a folder of its own, so the Mac's driver, its Mesa checkout and its build stay as they are:
#   external/mesa-ios           Mesa at the Mac checkout's commit (a local clone of it), or else a clone of MESA_REF
#   external/kk-ios-host-tools  the compilers Mesa runs while it builds (mesa_clc...), built for this Mac
#   external/kk-ios-install     the iOS driver, as Meson installs it
# The patches are the Mac's (kosmickrisp/patches) and then kosmickrisp/patches-ios. iOS has no Vulkan loader and no
# ICD files: the app carries the driver alone in its Frameworks folder and the runtime opens it itself
# (win64/runtime/vulkan_ios.m). The stage is $(BUILD)/kosmickrisp, which make_ios_app.py bundles.
KK_IOS_MESA    = external/mesa-ios
KK_IOS_TOOLS   = $(CURDIR)/external/kk-ios-host-tools
KK_IOS_INSTALL = $(CURDIR)/external/kk-ios-install
KK_IOS_PATH    = $(KK_IOS_TOOLS)/bin:/opt/homebrew/opt/llvm/bin:/opt/homebrew/opt/bison/bin:$(CURDIR)/external/mesa-venv/bin:$$PATH
KK_IOS_OPTIONS = --buildtype=release -Db_ndebug=true -Dplatforms=macos -Dvulkan-drivers=kosmickrisp \
                 -Dgallium-drivers= -Dopengl=false -Dzstd=disabled -Dglx=disabled -Degl=disabled -Dgbm=disabled
MACOS_SDKROOT  = SDKROOT="$$(xcrun --sdk macosx --show-sdk-path)"
kosmickrisp:
	@test -d $(KK_IOS_MESA) || { \
	    if test -d $(MESA_DIR)/.git; then \
	        git clone -q --no-checkout $(MESA_DIR) $(KK_IOS_MESA) && \
	        git -C $(KK_IOS_MESA) checkout -q "$$(git -C $(MESA_DIR) rev-parse HEAD)"; \
	    else \
	        git clone --depth 1 --branch $(MESA_REF) https://gitlab.freedesktop.org/mesa/mesa.git $(KK_IOS_MESA); \
	    fi; }
	@test -x external/mesa-venv/bin/python || { /opt/homebrew/bin/python3 -m venv external/mesa-venv && external/mesa-venv/bin/pip install -q mako packaging pyyaml; }
	@for folder in "$(FW)/kosmickrisp/patches" "$(FW)/kosmickrisp/patches-ios"; do \
	    patches="$$(cd "$$folder" && pwd -P)"; \
	    for p in "$$patches"/*.patch; do \
	        git -C $(KK_IOS_MESA) apply --reverse --check "$$p" 2>/dev/null && continue; \
	        git -C $(KK_IOS_MESA) apply "$$p" && echo "applied $$(basename $$p)" || exit 1; \
	    done; \
	done
	@# the build-time compilers, for this Mac
	@test -d $(KK_IOS_MESA)/build-host || $(MACOS_SDKROOT) PATH="$(KK_IOS_PATH)" meson setup $(KK_IOS_MESA)/build-host \
	    $(KK_IOS_MESA) --prefix="$(KK_IOS_TOOLS)" $(KK_IOS_OPTIONS) --prefer-static \
	    --pkg-config-path=/usr/local/lib/pkgconfig -Dinstall-mesa-clc=true -Dinstall-precomp-compiler=true
	$(MACOS_SDKROOT) PATH="$(KK_IOS_PATH)" ninja -C $(KK_IOS_MESA)/build-host install
	@# the driver, for iOS
	sed -e "s|@IOS_MIN@|$(IOS_MIN)|g" -e "s|@IOS_SDK@|$(IOS_SDK)|g" $(FW)/kosmickrisp/ios-arm64.cross.in \
	    > $(KK_IOS_MESA)/ios-arm64.cross
	@test -d $(KK_IOS_MESA)/build-ios || PATH="$(KK_IOS_PATH)" meson setup $(KK_IOS_MESA)/build-ios $(KK_IOS_MESA) \
	    --cross-file $(KK_IOS_MESA)/ios-arm64.cross --prefix="$(KK_IOS_INSTALL)" $(KK_IOS_OPTIONS) -Dllvm=disabled \
	    -Dmesa-clc=system -Dprecomp-compiler=system -Dspirv-tools=disabled
	PATH="$(KK_IOS_PATH)" ninja -C $(KK_IOS_MESA)/build-ios install
	rm -rf $(KK_STAGE) && mkdir -p $(KK_STAGE)
	cp "$(KK_IOS_INSTALL)/lib/libvulkan_kosmickrisp.dylib" $(KK_STAGE)/
	git -C $(KK_IOS_MESA) log -1 --format='mesa %H (%cd), for iOS' > $(KK_STAGE)/VERSION
	cp $(KK_IOS_MESA)/docs/license.rst $(KK_STAGE)/LICENSE-mesa.rst
	printf 'libvulkan_kosmickrisp.dylib: KosmicKrisp from Mesa (https://mesa3d.org), MIT license, see LICENSE-mesa.rst.\n' > $(KK_STAGE)/THIRD_PARTY.txt
	@cat $(KK_STAGE)/VERSION
endif
