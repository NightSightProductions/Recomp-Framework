# vkd3d-shader (WineHQ's HLSL and DXBC shader compiler, LGPL 2.1+) built as a native library, for HLSL_COMPILER = vkd3d
# (d3dcompiler32.c, tools/hlsl_precompile.c). Needs FW, BUILD, MACOS_MIN. `make vkd3d` downloads the release, checks
# its SHA-256, and builds libvkd3d-shader.1.dylib (VKD3D_LIB) with its headers (VKD3D_INCLUDE); nothing else of vkd3d
# (its Direct3D 12 on Vulkan) is built.
# Needs: Bison 3 or newer (brew install bison: macOS's own 2.3 is too old; Homebrew's is used from where it is).
#
# The app carries the library as a separate file; THIRD_PARTY.txt and LICENSE-vkd3d next to it in $(VKD3D_STAGE)
# say what it is and where its source is.
VKD3D_VERSION ?= 1.19
VKD3D_SHA256  ?= 034613605baab8ba84674f8d272cf22b5e86bc6bc03fc5728ef9bce07308baa6
VKD3D_URL      = https://dl.winehq.org/vkd3d/source/vkd3d-$(VKD3D_VERSION).tar.xz
VKD3D_TARBALL  = $(BUILD)/vkd3d-download/vkd3d-$(VKD3D_VERSION).tar.xz
VKD3D_SRC      = $(BUILD)/vkd3d-src/vkd3d-$(VKD3D_VERSION)
VKD3D_BUILD    = $(BUILD)/vkd3d-build
VKD3D_STAGE    = $(BUILD)/vkd3d
VKD3D_INCLUDE ?= $(VKD3D_SRC)/include
VKD3D_LIB     ?= $(VKD3D_STAGE)/libvkd3d-shader.1.dylib
# vkd3d's headers for Vulkan and SPIR-V: the copies the framework already has
VKD3D_CPPFLAGS = -I$$(cd $(FW)/third_party/vulkan/include && pwd -P) \
                 -I$$(cd $(FW)/third_party/dxvk/include/spirv/include && pwd -P)
VKD3D_BISON    = $$(brew --prefix bison 2>/dev/null)/bin/bison

$(VKD3D_LIB):
	@$(VKD3D_BISON) --version 2>/dev/null | head -1 | grep -qE ' (3|[4-9])\.' || \
	    { echo "error: vkd3d needs Bison 3 or newer: brew install bison" >&2; exit 1; }
	@test -f $(VKD3D_TARBALL) || { mkdir -p $(dir $(VKD3D_TARBALL)) && \
	    curl -fL --proto '=https' -o $(VKD3D_TARBALL).part $(VKD3D_URL) && mv $(VKD3D_TARBALL).part $(VKD3D_TARBALL); }
	@echo "$(VKD3D_SHA256)  $(VKD3D_TARBALL)" | shasum -a 256 -c - >/dev/null || \
	    { echo "error: $(VKD3D_TARBALL) isn't the vkd3d $(VKD3D_VERSION) release (SHA-256 differs)" >&2; exit 1; }
	@test -f $(VKD3D_SRC)/configure || { mkdir -p $(BUILD)/vkd3d-src && tar -xJf $(VKD3D_TARBALL) -C $(BUILD)/vkd3d-src; }
	@test -f $(VKD3D_BUILD)/Makefile || { mkdir -p $(VKD3D_BUILD) && src="$$(cd $(VKD3D_SRC) && pwd -P)" && \
	    cd $(VKD3D_BUILD) && "$$src/configure" --disable-tests --disable-demos --disable-doxygen-doc \
	        --enable-shared --disable-static SONAME_LIBVULKAN=libvulkan.1.dylib \
	        CPPFLAGS="$(VKD3D_CPPFLAGS)" CFLAGS="-O2 -arch arm64 -mmacosx-version-min=$(MACOS_MIN)"; }
	$(MAKE) -C $(VKD3D_BUILD) BISON="$(VKD3D_BISON)" include/private/vkd3d_version.h \
	    libs/vkd3d-shader/hlsl.tab.h libs/vkd3d-shader/preproc.tab.h
	$(MAKE) -C $(VKD3D_BUILD) BISON="$(VKD3D_BISON)" libvkd3d-shader.la
	rm -rf $(VKD3D_STAGE) && mkdir -p $(VKD3D_STAGE)
	cp $(VKD3D_BUILD)/.libs/libvkd3d-shader.1.dylib $(VKD3D_STAGE)/
	cat $(VKD3D_SRC)/COPYING $(VKD3D_SRC)/LICENSE > $(VKD3D_STAGE)/LICENSE-vkd3d
	printf 'libvkd3d-shader.1.dylib: vkd3d-shader $(VKD3D_VERSION) (https://gitlab.winehq.org/wine/vkd3d), LGPL 2.1 or later, see LICENSE-vkd3d; built unchanged from %s (SHA-256 $(VKD3D_SHA256)).\n' '$(VKD3D_URL)' > $(VKD3D_STAGE)/THIRD_PARTY.txt
vkd3d: $(VKD3D_LIB)
.PHONY: vkd3d
