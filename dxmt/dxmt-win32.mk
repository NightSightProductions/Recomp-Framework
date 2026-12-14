# DXMT's 32-bit Windows DLLs (d3d11.dll, dxgi.dll, winemetal.dll), for a win32 game with D3D11_BACKEND = dxmt: the game
# project translates them as MODULES, and their Metal calls reach the native winemetal.dylib (`make dxmt`) through
# win32/runtime/winemetal32.c. Needs FW, BUILD; included by win32/win32.mk after dxmt.mk.
# `make dxmt-win32` builds them in $(DXMT_WIN32_BUILD), from the submodule with the framework's patches, as DXMT's own
# CI builds its win32 DLLs: MinGW i686 and Wine's headers and tools from DXMT's Wine toolchain (downloaded once to
# $(DXMT_WINE), SHA-256 checked). Wine's msvcp140.dll from that toolchain is $(DXMT_WINE_MSVCP140).
# Needs: brew install mingw-w64 meson ninja.
#
# WMT_ACCESSIBLE_HIGH_PART=0x100: the high half of a 64-bit pointer the 32-bit DLLs hand the Mac side, so a guest
# address becomes the host address of guest memory (GUEST_BASE, patch 0002).
DXMT_WIN32_BUILD   = $(BUILD)/dxmt-win32
DXMT_WINE_VERSION ?= v8.16-3shain
DXMT_WINE_URL      = https://github.com/3Shain/wine/releases/download/$(DXMT_WINE_VERSION)/wine.tar.gz
DXMT_WINE_SHA256  ?= 289c7f19e270a3d3d0a6fdb07691b176c70a0795f6811e5255cba82425de4f10
DXMT_WINE          = $(BUILD)/toolchains/wine
DXMT_WINE_TARBALL  = $(BUILD)/toolchains/wine-$(DXMT_WINE_VERSION).tar.gz
DXMT_WINE_MSVCP140 = $(DXMT_WINE)/lib/wine/i386-windows/msvcp140.dll
DXMT_WIN32_DLLS    = $(DXMT_WIN32_BUILD)/src/d3d11/d3d11.dll $(DXMT_WIN32_BUILD)/src/dxgi/dxgi.dll \
                     $(DXMT_WIN32_BUILD)/src/winemetal/winemetal.dll
DXMT_WIN32_ARGS    = -DWMT_ACCESSIBLE_HIGH_PART=0x100

dxmt-win32:
	@command -v i686-w64-mingw32-gcc >/dev/null || { echo "error: no MinGW i686 compiler: brew install mingw-w64" >&2; exit 1; }
	@test -f $(DXMT_DIR)/meson.build || git -C $(FW) submodule update --init third_party/dxmt
	@test -f $(DXMT_DIR)/include/native/directx/d3d11.h || \
	    git -C $(DXMT_DIR) submodule update --init --depth 1 include/native/directx
	@test -d $(DXMT_WINE)/lib/wine/i386-windows || { \
	    test -f $(DXMT_WINE_TARBALL) || { mkdir -p $(dir $(DXMT_WINE_TARBALL)) && \
	        curl -fL --proto '=https' -o $(DXMT_WINE_TARBALL).part $(DXMT_WINE_URL) && \
	        mv $(DXMT_WINE_TARBALL).part $(DXMT_WINE_TARBALL); } && \
	    { echo "$(DXMT_WINE_SHA256)  $(DXMT_WINE_TARBALL)" | shasum -a 256 -c - >/dev/null || \
	        { echo "error: $(DXMT_WINE_TARBALL) isn't the expected toolchain (SHA-256 differs)" >&2; exit 1; }; } && \
	    mkdir -p $(DXMT_WINE) && tar -xzf $(DXMT_WINE_TARBALL) -C $(DXMT_WINE); }
	@$(DXMT_APPLY_PATCHES)
	@test -d $(DXMT_WIN32_BUILD) || meson setup $(DXMT_WIN32_BUILD) $(DXMT_DIR) \
	    --cross-file "$$(cd $(DXMT_DIR) && pwd -P)/build-win32.txt" -Dwine_install_path="$$(cd $(DXMT_WINE) && pwd -P)" \
	    --buildtype=release -Dc_args=$(DXMT_WIN32_ARGS) -Dcpp_args=$(DXMT_WIN32_ARGS)
	ninja -C $(DXMT_WIN32_BUILD)
	@ls $(DXMT_WIN32_DLLS)
.PHONY: dxmt-win32
