// A native Direct3D 11 program on DXMT, without a window: it draws into a texture and reads the result back.
// It shows that the libraries dxmt/dxmt.mk builds work on this Mac. bridge_test.c is the one that calls them as a
// recompiled game does.
#include <cstdio>
#include <cstdlib>
#include <d3d11.h>

static const UINT SIDE = 64;

static int failed(const char *what, HRESULT result) {
    if (SUCCEEDED(result))
        return 0;
    printf("FAILED %s: 0x%08x\n", what, (unsigned)result);
    return 1;
}

// One pixel of a mapped RGBA8 texture.
static const unsigned char *pixel_at(const D3D11_MAPPED_SUBRESOURCE &mapped, UINT x, UINT y) {
    return (const unsigned char *)mapped.pData + y * mapped.RowPitch + x * 4;
}

static int check_pixel(const char *what, const unsigned char *pixel, int red, int green, int blue) {
    // a colour of 0.5 may round to 127 or 128
    int right = abs(pixel[0] - red) <= 1 && abs(pixel[1] - green) <= 1 && abs(pixel[2] - blue) <= 1;
    printf("%s %s: %u %u %u %u\n", right ? "ok    " : "FAILED", what, pixel[0], pixel[1], pixel[2], pixel[3]);
    return right ? 0 : 1;
}

// What this doesn't test: drawing with shaders. Direct3D 11 takes shaders compiled to DXBC, which only Microsoft's
// fxc produces (dxc, which a Mac has with the Vulkan SDK, produces DXIL), so DXMT's shader converter, the part
// built on LLVM, isn't run here.

int main() {
    ID3D11Device *device = nullptr;
    ID3D11DeviceContext *context = nullptr;
    D3D_FEATURE_LEVEL level = (D3D_FEATURE_LEVEL)0;
    HRESULT result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                       &device, &level, &context);
    if (failed("D3D11CreateDevice", result))
        return 1;
    printf("ok     device, feature level 0x%x\n", (unsigned)level);

    D3D11_TEXTURE2D_DESC description = {};
    description.Width = SIDE;
    description.Height = SIDE;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *target = nullptr;
    if (failed("CreateTexture2D (render target)", device->CreateTexture2D(&description, nullptr, &target)))
        return 1;
    ID3D11RenderTargetView *view = nullptr;
    if (failed("CreateRenderTargetView", device->CreateRenderTargetView(target, nullptr, &view)))
        return 1;

    description.Usage = D3D11_USAGE_STAGING;
    description.BindFlags = 0;
    description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = nullptr;
    if (failed("CreateTexture2D (staging)", device->CreateTexture2D(&description, nullptr, &staging)))
        return 1;

    const float orange[4] = { 1.0f, 0.5f, 0.0f, 1.0f };
    context->ClearRenderTargetView(view, orange);
    context->CopyResource(staging, target);

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (failed("Map", context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)))
        return 1;
    int problems = check_pixel("cleared pixel", pixel_at(mapped, SIDE / 2, SIDE / 2), 255, 128, 0);
    context->Unmap(staging, 0);

    staging->Release();
    view->Release();
    target->Release();
    context->Release();
    device->Release();
    printf(problems ? "FAILED\n" : "all ok\n");
    return problems ? 1 : 0;
}
