// Smoke test for the native DXVK d3d9 build on macOS with the host WSI: an AppKit window with a CAMetalLayer,
// a D3D9 device on Vulkan (KosmicKrisp), clear + present 60 frames. Passes when every call succeeds.
//   build: clang++ -std=c++17 with DXVK's include/, include/native/windows and include/native/directx, plus
//   dxvk_smoke_window.mm (the AppKit half), linked against libdxvk_d3d9.dylib (win32/dxvk.mk)
#include <cstdio>
#include <cstdlib>
#include <windows.h>
#include <d3d9.h>
#include "native/wsi/native_host.h"

extern "C" void *smoke_window(int w, int h);
extern "C" void *smoke_layer(void);
extern "C" void smoke_pump(void);
static void window_size(void *, uint32_t *w, uint32_t *h) {
    *w = 640;
    *h = 360;
}
static void *metal_layer(void *) {
    return smoke_layer();
}
static int is_window(void *hwnd) {
    return hwnd != nullptr;
}

#define CHECK(call)                                                                                                    \
    do {                                                                                                               \
        HRESULT result_ = (call);                                                                                      \
        if (FAILED(result_)) {                                                                                         \
            printf("FAIL %s -> 0x%08x\n", #call, (unsigned)result_);                                                   \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (0)

int main() {
    setenv("DXVK_WSI_DRIVER", "Host", 0);
    void *window = smoke_window(640, 360);
    DxvkHostWsiCallbacks callbacks = {};
    callbacks.version = 1;
    callbacks.get_window_size = window_size;
    callbacks.get_metal_layer = metal_layer;
    callbacks.is_window = is_window;
    dxvk_host_wsi_set_callbacks(&callbacks);
    IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d) {
        printf("Direct3DCreate9 failed\n");
        return 1;
    }
    D3DADAPTER_IDENTIFIER9 id = {};
    CHECK(d3d->GetAdapterIdentifier(0, 0, &id));
    printf("adapter: %s (%s)\n", id.Description, id.Driver);
    D3DPRESENT_PARAMETERS params = {};
    params.BackBufferWidth = 640;
    params.BackBufferHeight = 360;
    params.BackBufferFormat = D3DFMT_X8R8G8B8;
    params.BackBufferCount = 1;
    params.SwapEffect = D3DSWAPEFFECT_DISCARD;
    params.hDeviceWindow = (HWND)window;
    params.Windowed = TRUE;
    params.EnableAutoDepthStencil = TRUE;
    params.AutoDepthStencilFormat = D3DFMT_D24S8;
    IDirect3DDevice9 *device = nullptr;
    CHECK(d3d->CreateDevice(0, D3DDEVTYPE_HAL, (HWND)window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &params, &device));
    for (int frame = 0; frame < 60; frame++) {
        smoke_pump();
        CHECK(
            device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, D3DCOLOR_XRGB(frame * 4, 40, 120), 1.0f, 0));
        CHECK(device->BeginScene());
        CHECK(device->EndScene());
        CHECK(device->Present(nullptr, nullptr, nullptr, nullptr));
    }
    device->Release();
    d3d->Release();
    printf("OK: 60 frames presented through DXVK d3d9\n");
    return 0;
}
