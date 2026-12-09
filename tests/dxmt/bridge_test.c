// The win64 runtime's Direct3D 11 bridge (win64/runtime/optional/d3d11_dxmt.c) without a game: this program makes
// the calls a recompiled game would, the way the translated code makes them (arguments in a CPU's registers and
// on a guest stack, a method called by the address in the object's vtable), and checks what comes back.
//
// What it doesn't cover: a window on the screen (the swap chain here presents to a Metal layer that no window
// shows), drawing with shaders (see d3d11_test.cpp), and the many methods it doesn't call, whose shims come from
// the same generator as the ones it does.
#include <CoreGraphics/CGGeometry.h>
#include <stddef.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
// the Windows headers first, as in the bridge: for the structures, and each method's place in its vtable
#define CINTERFACE
#define COBJMACROS
#include <d3d11_4.h>
#include <dxgi1_6.h>
#undef interface
#include "rt.h"

// ---------------- the runtime's side, as far as the bridge needs it ----------------

void rt_log(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vfprintf(stderr, format, arguments);
    va_end(arguments);
}

int (*rt_unknown_call)(CPU *c, uint64_t target);

// The Objective-C runtime, declared here: its own headers define BOOL differently from the Windows headers.
void objc_msgSend(void);
void *sel_registerName(const char *name);
void *objc_getClass(const char *name);

// The runtime's window system gives the bridge a window's Metal layer. Here there is one window, with this
// handle, and its layer is in no window at all.
#define THE_WINDOW 0x10042ull
static void *the_layer;

void *rt_window_metal_layer(uint64_t hwnd) {
    return hwnd == THE_WINDOW ? the_layer : NULL;
}

// It also tells the bridge the window's size and the monitors (window.c, display.c). Here: a window that draws
// 800x450 pixels, and one monitor with three modes, the last of them its current one.
#define THE_MONITOR 0x4D4F4E0000000001ull
#define WINDOW_WIDTH 800
#define WINDOW_HEIGHT 450

typedef struct {
    uint32_t width, height, hertz;
} TestMode;
static const TestMode the_modes[] = { { 1280, 720, 60 }, { 1920, 1080, 60 }, { 2560, 1440, 120 } };
#define MODE_COUNT 3

int rt_window_client_size(uint64_t hwnd, int *width, int *height) {
    if (hwnd != THE_WINDOW)
        return 0;
    *width = WINDOW_WIDTH;
    *height = WINDOW_HEIGHT;
    return 1;
}

uint64_t rt_monitor_handle(int index) {
    return index == 0 ? THE_MONITOR : 0;
}

int rt_monitor_index(uint64_t monitor) {
    return monitor == THE_MONITOR ? 0 : -1;
}

int rt_monitor_rect(uint64_t monitor, int32_t rect[4]) {
    if (monitor != THE_MONITOR)
        return 0;
    rect[0] = 0;
    rect[1] = 0;
    rect[2] = (int32_t)the_modes[MODE_COUNT - 1].width;
    rect[3] = (int32_t)the_modes[MODE_COUNT - 1].height;
    return 1;
}

int rt_monitor_mode(uint64_t monitor, int number, uint32_t *width, uint32_t *height, uint32_t *hertz) {
    if (monitor != THE_MONITOR || number < -1 || number >= MODE_COUNT)
        return 0;
    const TestMode *mode = &the_modes[number == -1 ? MODE_COUNT - 1 : number];
    *width = mode->width;
    *height = mode->height;
    *hertz = mode->hertz;
    return 1;
}

void I_d3d11_dll_D3D11CreateDevice(CPU *c);
void I_dxgi_dll_CreateDXGIFactory1(CPU *c);

// ---------------- calling like the game ----------------

#define MOST_ARGUMENTS 12
#define RETURN_ADDRESS 0x1400abcdefull   // what a call pushes; nothing returns to it here

static uint64_t guest_stack[8192];
static CPU cpu;
static int problems;

// Puts the arguments where a Win64 call has them: the first four in registers, the rest on the stack above the
// return address and the 32 bytes every caller leaves free.
static void place_arguments(int count, va_list arguments) {
    cpu.rsp = (uint64_t)(uintptr_t)&guest_stack[8192 - 2 * MOST_ARGUMENTS];
    uint64_t *stack = (uint64_t *)(uintptr_t)cpu.rsp;
    for (int position = 0; position < count; position++) {
        uint64_t value = va_arg(arguments, uint64_t);
        if (position == 0)
            cpu.rcx = value;
        else if (position == 1)
            cpu.rdx = value;
        else if (position == 2)
            cpu.r8 = value;
        else if (position == 3)
            cpu.r9 = value;
        else
            stack[position] = value;
    }
    cpu.rsp -= 8;
    *(uint64_t *)(uintptr_t)cpu.rsp = RETURN_ADDRESS;
}

// A call of one of the DLLs' exports. The translated code pops the return address itself afterwards.
static uint64_t call_export(void (*export)(CPU *c), int count, ...) {
    va_list arguments;
    va_start(arguments, count);
    place_arguments(count, arguments);
    va_end(arguments);
    export(&cpu);
    return cpu.rax;
}

// A call of the method at `offset` in the object's vtable: an address that is no guest function, which the
// translated code hands to call_ind_slow, and that to rt_unknown_call.
static uint64_t call_method(void *object, size_t offset, int count, ...) {
    va_list arguments;
    va_start(arguments, count);
    place_arguments(count, arguments);
    va_end(arguments);
    uint64_t stack_before = cpu.rsp;
    uint64_t target = *(uint64_t *)(*(char **)object + offset);
    if (!rt_unknown_call || !rt_unknown_call(&cpu, target)) {
        printf("FAILED the bridge doesn't know the function at vtable offset %zu\n", offset);
        problems++;
        return 0;
    }
    if (cpu.rsp != stack_before + 8) {
        printf("FAILED the call at vtable offset %zu left the stack pointer wrong\n", offset);
        problems++;
    }
    return cpu.rax;
}

#define P(pointer) ((uint64_t)(uintptr_t)(pointer))
#define METHOD(type, name) offsetof(type##Vtbl, name)

static void check(const char *what, int right) {
    printf("%s %s\n", right ? "ok    " : "FAILED", what);
    if (!right)
        problems++;
}

// ---------------- the tests ----------------

static ID3D11Device *device;
static ID3D11DeviceContext *context;

static void test_device(void) {
    D3D_FEATURE_LEVEL level = 0;
    uint64_t result =
        call_export(I_d3d11_dll_D3D11CreateDevice, 10, P(NULL), (uint64_t)D3D_DRIVER_TYPE_HARDWARE, P(NULL),
                    (uint64_t)0, P(NULL), (uint64_t)0, (uint64_t)D3D11_SDK_VERSION, P(&device), P(&level), P(&context));
    check("D3D11CreateDevice (ten arguments, six of them on the stack)", (uint32_t)result == 0 && device && context);
    if (!device)
        return;
    check("its feature level, written through a pointer", level >= D3D_FEATURE_LEVEL_11_0);

    uint64_t returned_level = call_method(device, METHOD(ID3D11Device, GetFeatureLevel), 1, P(device));
    check("ID3D11Device::GetFeatureLevel (a value returned)", (D3D_FEATURE_LEVEL)returned_level == level);

    uint64_t count = call_method(device, METHOD(ID3D11Device, AddRef), 1, P(device));
    uint64_t count_after = call_method(device, METHOD(ID3D11Device, Release), 1, P(device));
    check("AddRef and Release", count_after == count - 1);

    // an interface asked for by its ID, and a method only that interface has
    ID3D11Device1 *device1 = NULL;
    result =
        call_method(device, METHOD(ID3D11Device, QueryInterface), 3, P(device), P(&IID_ID3D11Device1), P(&device1));
    check("QueryInterface for ID3D11Device1", (uint32_t)result == 0 && device1);
    if (device1) {
        ID3D11DeviceContext1 *context1 = NULL;
        call_method(device1, METHOD(ID3D11Device1, GetImmediateContext1), 2, P(device1), P(&context1));
        check("ID3D11Device1::GetImmediateContext1 (an object handed back by a method that returns nothing)",
              context1 != NULL);
        if (context1) {
            uint64_t type = call_method(context1, METHOD(ID3D11DeviceContext1, GetType), 1, P(context1));
            check("a method of the object it handed back", type == D3D11_DEVICE_CONTEXT_IMMEDIATE);
            call_method(context1, METHOD(ID3D11DeviceContext1, Release), 1, P(context1));
        }
        call_method(device1, METHOD(ID3D11Device1, Release), 1, P(device1));
    }

    // an interface DXMT doesn't have: the failure must come back as one
    GUID nothing = { 0x12345678, 0x1234, 0x1234, { 1, 2, 3, 4, 5, 6, 7, 8 } };
    void *unknown = (void *)1;
    result = call_method(device, METHOD(ID3D11Device, QueryInterface), 3, P(device), P(&nothing), P(&unknown));
    check("QueryInterface for an interface that doesn't exist fails", (int32_t)result < 0);
}

static ID3D11Texture2D *make_texture(DXGI_FORMAT format, D3D11_USAGE usage, UINT bind, UINT cpu_access) {
    D3D11_TEXTURE2D_DESC description = { 0 };
    description.Width = 64;
    description.Height = 64;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = format;
    description.SampleDesc.Count = 1;
    description.Usage = usage;
    description.BindFlags = bind;
    description.CPUAccessFlags = cpu_access;
    ID3D11Texture2D *texture = NULL;
    uint64_t result =
        call_method(device, METHOD(ID3D11Device, CreateTexture2D), 4, P(device), P(&description), P(NULL), P(&texture));
    if ((uint32_t)result != 0)
        return NULL;
    return texture;
}

static void test_clear_and_read_back(void) {
    ID3D11Texture2D *target =
        make_texture(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0);
    ID3D11Texture2D *staging = make_texture(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ);
    check("ID3D11Device::CreateTexture2D", target && staging);
    if (!target || !staging)
        return;

    D3D11_TEXTURE2D_DESC description = { 0 };
    call_method(target, METHOD(ID3D11Texture2D, GetDesc), 2, P(target), P(&description));
    check("ID3D11Texture2D::GetDesc (a structure filled in)",
          description.Width == 64 && description.Format == DXGI_FORMAT_R8G8B8A8_UNORM);

    ID3D11RenderTargetView *view = NULL;
    uint64_t result =
        call_method(device, METHOD(ID3D11Device, CreateRenderTargetView), 4, P(device), P(target), P(NULL), P(&view));
    check("ID3D11Device::CreateRenderTargetView", (uint32_t)result == 0 && view);
    if (!view)
        return;

    const float orange[4] = { 1.0f, 0.5f, 0.0f, 1.0f };
    call_method(context, METHOD(ID3D11DeviceContext, ClearRenderTargetView), 3, P(context), P(view), P(orange));
    call_method(context, METHOD(ID3D11DeviceContext, CopyResource), 3, P(context), P(staging), P(target));

    D3D11_MAPPED_SUBRESOURCE mapped = { 0 };
    result = call_method(context, METHOD(ID3D11DeviceContext, Map), 6, P(context), P(staging), (uint64_t)0,
                         (uint64_t)D3D11_MAP_READ, (uint64_t)0, P(&mapped));
    check("ID3D11DeviceContext::Map (six arguments, two of them on the stack)", (uint32_t)result == 0 && mapped.pData);
    if (mapped.pData) {
        const unsigned char *pixel = (const unsigned char *)mapped.pData + 32 * mapped.RowPitch + 32 * 4;
        // a colour of 0.5 may round to 127 or 128
        check("the cleared colour, read back",
              pixel[0] == 255 && (pixel[1] == 127 || pixel[1] == 128) && pixel[2] == 0 && pixel[3] == 255);
        call_method(context, METHOD(ID3D11DeviceContext, Unmap), 3, P(context), P(staging), (uint64_t)0);
    }

    // the object a getter hands back: the view's texture
    ID3D11Resource *resource = NULL;
    call_method(view, METHOD(ID3D11RenderTargetView, GetResource), 2, P(view), P(&resource));
    check("ID3D11RenderTargetView::GetResource", resource == (ID3D11Resource *)target);
    if (resource)
        call_method(resource, METHOD(ID3D11Resource, Release), 1, P(resource));

    call_method(view, METHOD(ID3D11RenderTargetView, Release), 1, P(view));
    call_method(staging, METHOD(ID3D11Texture2D, Release), 1, P(staging));
    call_method(target, METHOD(ID3D11Texture2D, Release), 1, P(target));
}

// ClearDepthStencilView(view, flags, FLOAT depth, UINT8 stencil): the depth is the call's fourth argument, which
// Win64 passes in xmm3 and not in r9.
static void test_float_argument(void) {
    ID3D11Texture2D *depth = make_texture(DXGI_FORMAT_D32_FLOAT, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL, 0);
    ID3D11Texture2D *staging = make_texture(DXGI_FORMAT_D32_FLOAT, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ);
    check("depth textures", depth && staging);
    if (!depth || !staging)
        return;
    ID3D11DepthStencilView *view = NULL;
    uint64_t result =
        call_method(device, METHOD(ID3D11Device, CreateDepthStencilView), 4, P(device), P(depth), P(NULL), P(&view));
    check("ID3D11Device::CreateDepthStencilView", (uint32_t)result == 0 && view);
    if (!view)
        return;

    cpu.xmm[3].f[0] = 0.25f;
    call_method(context, METHOD(ID3D11DeviceContext, ClearDepthStencilView), 5, P(context), P(view),
                (uint64_t)D3D11_CLEAR_DEPTH, (uint64_t)0xdeadbeef /* r9: not where a float is */, (uint64_t)0);
    call_method(context, METHOD(ID3D11DeviceContext, CopyResource), 3, P(context), P(staging), P(depth));

    D3D11_MAPPED_SUBRESOURCE mapped = { 0 };
    result = call_method(context, METHOD(ID3D11DeviceContext, Map), 6, P(context), P(staging), (uint64_t)0,
                         (uint64_t)D3D11_MAP_READ, (uint64_t)0, P(&mapped));
    check("mapping the depth copy", (uint32_t)result == 0 && mapped.pData);
    if (mapped.pData) {
        float cleared_to;
        memcpy(&cleared_to, (const char *)mapped.pData + 32 * mapped.RowPitch + 32 * 4, sizeof cleared_to);
        printf("       depth read back: %g\n", cleared_to);
        check("ClearDepthStencilView's depth, a float argument in xmm3", cleared_to == 0.25f);
        call_method(context, METHOD(ID3D11DeviceContext, Unmap), 3, P(context), P(staging), (uint64_t)0);
    }
    call_method(view, METHOD(ID3D11DepthStencilView, Release), 1, P(view));
    call_method(staging, METHOD(ID3D11Texture2D, Release), 1, P(staging));
    call_method(depth, METHOD(ID3D11Texture2D, Release), 1, P(depth));
}

static void test_swap_chain(void) {
    the_layer = ((void *(*)(void *, void *))objc_msgSend)(objc_getClass("CAMetalLayer"), sel_registerName("layer"));
    check("a Metal layer to present to", the_layer != NULL);

    IDXGIFactory1 *factory = NULL;
    call_export(I_dxgi_dll_CreateDXGIFactory1, 2, P(&IID_IDXGIFactory1), P(&factory));
    if (!factory || !the_layer)
        return;

    DXGI_SWAP_CHAIN_DESC description = { 0 };
    description.BufferDesc.Width = 640;
    description.BufferDesc.Height = 480;
    description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    description.BufferCount = 2;
    description.OutputWindow = (HWND)(uintptr_t)THE_WINDOW;
    description.Windowed = TRUE;
    description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    IDXGISwapChain *swap_chain = NULL;
    uint64_t result = call_method(factory, METHOD(IDXGIFactory1, CreateSwapChain), 4, P(factory), P(device),
                                  P(&description), P(&swap_chain));
    check("IDXGIFactory::CreateSwapChain for the window", (uint32_t)result == 0 && swap_chain);
    if (swap_chain) {
        void *layer_device = ((void *(*)(void *, void *))objc_msgSend)(the_layer, sel_registerName("device"));
        check("the window's layer got the device DXMT renders on", layer_device != NULL);

        ID3D11Texture2D *back_buffer = NULL;
        result = call_method(swap_chain, METHOD(IDXGISwapChain, GetBuffer), 4, P(swap_chain), (uint64_t)0,
                             P(&IID_ID3D11Texture2D), P(&back_buffer));
        check("IDXGISwapChain::GetBuffer", (uint32_t)result == 0 && back_buffer);
        if (back_buffer) {
            D3D11_TEXTURE2D_DESC buffer_description = { 0 };
            call_method(back_buffer, METHOD(ID3D11Texture2D, GetDesc), 2, P(back_buffer), P(&buffer_description));
            check("the back buffer has the swap chain's size",
                  buffer_description.Width == 640 && buffer_description.Height == 480);
            ID3D11RenderTargetView *view = NULL;
            call_method(device, METHOD(ID3D11Device, CreateRenderTargetView), 4, P(device), P(back_buffer), P(NULL),
                        P(&view));
            const float blue[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
            int presented = 0;
            for (int frame = 0; view && frame < 3; frame++) {
                call_method(context, METHOD(ID3D11DeviceContext, ClearRenderTargetView), 3, P(context), P(view),
                            P(blue));
                result = call_method(swap_chain, METHOD(IDXGISwapChain, Present), 3, P(swap_chain), (uint64_t)0,
                                     (uint64_t)0);
                presented += (uint32_t)result == 0;
            }
            check("three frames cleared and presented", presented == 3);
            CGSize size = ((CGSize (*)(void *, void *))objc_msgSend)(the_layer, sel_registerName("drawableSize"));
            printf("       the layer's drawable size: %gx%g\n", size.width, size.height);
            check("the layer draws at the swap chain's size", size.width == 640 && size.height == 480);
            if (view)
                call_method(view, METHOD(ID3D11RenderTargetView, Release), 1, P(view));
            call_method(back_buffer, METHOD(ID3D11Texture2D, Release), 1, P(back_buffer));
        }
        call_method(swap_chain, METHOD(IDXGISwapChain, Release), 1, P(swap_chain));
    }

    // a swap chain made without a size takes the window's
    description.BufferDesc.Width = 0;
    description.BufferDesc.Height = 0;
    swap_chain = NULL;
    result = call_method(factory, METHOD(IDXGIFactory1, CreateSwapChain), 4, P(factory), P(device), P(&description),
                         P(&swap_chain));
    check("a swap chain with no size of its own", (uint32_t)result == 0 && swap_chain);
    if (swap_chain) {
        DXGI_SWAP_CHAIN_DESC made = { 0 };
        call_method(swap_chain, METHOD(IDXGISwapChain, GetDesc), 2, P(swap_chain), P(&made));
        printf("       its size: %ux%u\n", made.BufferDesc.Width, made.BufferDesc.Height);
        check("has the window's size",
              made.BufferDesc.Width == WINDOW_WIDTH && made.BufferDesc.Height == WINDOW_HEIGHT);
        call_method(swap_chain, METHOD(IDXGISwapChain, Release), 1, P(swap_chain));
    }
    call_method(factory, METHOD(IDXGIFactory1, Release), 1, P(factory));
}

// The guest's DXGI_OUTPUT_DESC: its name in 16-bit characters.
typedef struct {
    uint16_t DeviceName[32];
    RECT DesktopCoordinates;
    BOOL AttachedToDesktop;
    DXGI_MODE_ROTATION Rotation;
    HMONITOR Monitor;
} GuestOutputDescription;

static void test_output(IDXGIAdapter1 *adapter) {
    IDXGIOutput *output = NULL;
    uint64_t result = call_method(adapter, METHOD(IDXGIAdapter1, EnumOutputs), 3, P(adapter), (uint64_t)0, P(&output));
    check("IDXGIAdapter::EnumOutputs: the monitor", (uint32_t)result == 0 && output);
    IDXGIOutput *second = NULL;
    result = call_method(adapter, METHOD(IDXGIAdapter1, EnumOutputs), 3, P(adapter), (uint64_t)1, P(&second));
    check("and no second one", (uint32_t)result == (uint32_t)DXGI_ERROR_NOT_FOUND);
    if (!output)
        return;

    GuestOutputDescription description;
    memset(&description, 0xAA, sizeof description);
    result = call_method(output, METHOD(IDXGIOutput, GetDesc), 2, P(output), P(&description));
    char name[33] = "";
    for (int k = 0; k < 32 && description.DeviceName[k] && description.DeviceName[k] != 0xAAAA; k++)
        name[k] = (char)description.DeviceName[k];
    printf("       output: \"%s\", %dx%d\n", name, (int)description.DesktopCoordinates.right,
           (int)description.DesktopCoordinates.bottom);
    check("IDXGIOutput::GetDesc: its name, place and monitor handle",
          (uint32_t)result == 0 && !strcmp(name, "\\\\.\\DISPLAY1") && description.DesktopCoordinates.right == 2560 &&
              description.DesktopCoordinates.bottom == 1440 && (uint64_t)(uintptr_t)description.Monitor == THE_MONITOR);

    UINT count = 0;
    result = call_method(output, METHOD(IDXGIOutput, GetDisplayModeList), 5, P(output),
                         (uint64_t)DXGI_FORMAT_R8G8B8A8_UNORM, (uint64_t)0, P(&count), P(NULL));
    check("IDXGIOutput::GetDisplayModeList counts the modes", (uint32_t)result == 0 && count == MODE_COUNT);
    if (count == MODE_COUNT) {
        DXGI_MODE_DESC modes[MODE_COUNT];
        memset(modes, 0, sizeof modes);
        result = call_method(output, METHOD(IDXGIOutput, GetDisplayModeList), 5, P(output),
                             (uint64_t)DXGI_FORMAT_R8G8B8A8_UNORM, (uint64_t)0, P(&count), P(modes));
        int found = 0;
        for (UINT k = 0; k < count; k++) {
            printf("       mode: %ux%u at %u/%u Hz\n", modes[k].Width, modes[k].Height, modes[k].RefreshRate.Numerator,
                   modes[k].RefreshRate.Denominator);
            found += modes[k].Width == 2560 && modes[k].Height == 1440 && modes[k].RefreshRate.Numerator == 120;
        }
        check("and lists them", (uint32_t)result == 0 && found == 1);
    }
    call_method(output, METHOD(IDXGIOutput, Release), 1, P(output));
}

// The guest's DXGI_ADAPTER_DESC1: its name in 16-bit characters, where the host's structure has 32-bit ones.
typedef struct {
    uint16_t Description[128];
    UINT VendorId;
    UINT DeviceId;
    UINT SubSysId;
    UINT Revision;
    SIZE_T DedicatedVideoMemory;
    SIZE_T DedicatedSystemMemory;
    SIZE_T SharedSystemMemory;
    LUID AdapterLuid;
    UINT Flags;
} GuestAdapterDescription1;

static void test_dxgi(void) {
    IDXGIFactory1 *factory = NULL;
    uint64_t result = call_export(I_dxgi_dll_CreateDXGIFactory1, 2, P(&IID_IDXGIFactory1), P(&factory));
    check("CreateDXGIFactory1", (uint32_t)result == 0 && factory);
    if (!factory)
        return;
    IDXGIAdapter1 *adapter = NULL;
    result = call_method(factory, METHOD(IDXGIFactory1, EnumAdapters1), 3, P(factory), (uint64_t)0, P(&adapter));
    check("IDXGIFactory1::EnumAdapters1", (uint32_t)result == 0 && adapter);
    if (adapter) {
        // filled with a pattern, to see what the call wrote and that it wrote nothing past the guest's structure
        struct {
            GuestAdapterDescription1 description;
            uint64_t after;
        } guest;
        memset(&guest, 0xAA, sizeof guest);
        result = call_method(adapter, METHOD(IDXGIAdapter1, GetDesc1), 2, P(adapter), P(&guest.description));
        char name[129] = "";
        for (int k = 0; k < 128 && guest.description.Description[k]; k++)
            name[k] = guest.description.Description[k] < 128 ? (char)guest.description.Description[k] : '?';
        printf("       adapter: \"%s\", vendor 0x%04x, %llu MB\n", name, guest.description.VendorId,
               (unsigned long long)(guest.description.DedicatedVideoMemory >> 20));
        // every Mac this runs on has an Apple GPU; the name is checked to see that no character was dropped
        check("IDXGIAdapter1::GetDesc1 (a name in 16-bit characters)",
              (uint32_t)result == 0 && !strncmp(name, "Apple", 5) && guest.description.VendorId == 0x106b &&
                  guest.description.Flags != 0xAAAAAAAA);
        check("and nothing written after the guest's structure", guest.after == 0xAAAAAAAAAAAAAAAAull);
        test_output((IDXGIAdapter1 *)adapter);
        call_method(adapter, METHOD(IDXGIAdapter1, Release), 1, P(adapter));
    }
    call_method(factory, METHOD(IDXGIFactory1, Release), 1, P(factory));
}

int main(void) {
    test_device();
    if (device && context) {
        test_clear_and_read_back();
        test_float_argument();
        test_swap_chain();
    }
    test_dxgi();
    if (context)
        call_method(context, METHOD(ID3D11DeviceContext, Release), 1, P(context));
    if (device)
        call_method(device, METHOD(ID3D11Device, Release), 1, P(device));
    printf(problems ? "FAILED (%d)\n" : "all ok\n", problems);
    return problems ? 1 : 0;
}
