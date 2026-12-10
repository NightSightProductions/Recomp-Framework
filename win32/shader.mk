# Native HLSL -> D3D9 bytecode compiler (LGPL-2.1-or-later).
VKD3D_SHADER_SRC = $(FW)/external/vkd3d-1.18
VKD3D_SHADER_BUILD = $(FW)/build/shader
VKD3D_SHADER_LIB = $(VKD3D_SHADER_BUILD)/.libs/libvkd3d-shader.a
VKD3D_BISON ?= /opt/homebrew/opt/bison/bin/bison
VKD3D_MAKE ?= gmake
$(VKD3D_SHADER_SRC)/configure:
	mkdir -p $(FW)/external
	curl -fL https://dl.winehq.org/vkd3d/source/vkd3d-1.18.tar.xz -o $(FW)/external/vkd3d-1.18.tar.xz
	echo "576284b5e66c1f10ef90e9d0408e8c920c4a84729e463071ed070662dc876b32  $(FW)/external/vkd3d-1.18.tar.xz" | shasum -a 256 -c -
	tar -xf $(FW)/external/vkd3d-1.18.tar.xz -C $(FW)/external
$(VKD3D_SHADER_BUILD)/Makefile: $(VKD3D_SHADER_SRC)/configure
	mkdir -p $(VKD3D_SHADER_BUILD)
	cd $(VKD3D_SHADER_BUILD) && $(VKD3D_SHADER_SRC)/configure --disable-tests --disable-doxygen-doc --disable-shared --without-opengl --without-xcb \
	    CPPFLAGS="-I$(KK_VULKAN)/include -I/opt/homebrew/include" LDFLAGS="-L$(KK_VULKAN)/lib"
$(VKD3D_SHADER_LIB): $(VKD3D_SHADER_BUILD)/Makefile
	$(VKD3D_MAKE) -C $(VKD3D_SHADER_BUILD) BISON=$(VKD3D_BISON) include/private/vkd3d_version.h libs/vkd3d-shader/hlsl.tab.h libs/vkd3d-shader/preproc.tab.h
	$(VKD3D_MAKE) -C $(VKD3D_SHADER_BUILD) -j12 BISON=$(VKD3D_BISON) libvkd3d-shader.la
$(BUILD)/w32/d3dx9_shader.o: $(W32)/runtime/d3dx9_shader.c $(W32_HDR) $(VKD3D_SHADER_LIB)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I$(VKD3D_SHADER_SRC)/include -c $< -o $@
