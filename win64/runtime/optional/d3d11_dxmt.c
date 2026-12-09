// d3d11.dll and dxgi.dll on DXMT, a Direct3D 11 implementation for Metal built as native libraries (dxmt/dxmt.mk),
// for a game that imports them (D3D11_BACKEND = dxmt in its Makefile).
//
// The game gets DXMT's own objects. A Direct3D object is a pointer to a table of functions (its vtable), and the
// game calls a method by calling the function in the table. DXMT's tables hold arm64 functions, which the runtime
// doesn't know as guest code: such a call ends in rt_unknown_call (rt.c), which this file answers. For every
// object the game is handed, the bridge has "adopted" its vtable: it knows each function in it and the shim that
// calls it with a Win64 call's arguments. The shims are generated from the Direct3D headers (tools/gen_d3d11.py,
// which also explains what they translate); the few that need more are written here.
//
// What the bridge doesn't do:
// - Exclusive fullscreen: a swap chain asked to go fullscreen stays a window, and a display's mode is never changed.
//   A game's full-screen window (as SDL2 makes one) works, being an ordinary window.
// - Objects the game implements and hands to Direct3D (an IUnknown for SetPrivateDataInterface): DXMT would call
//   guest code as if it were arm64.
// - Handles: a HANDLE argument or result (shared resources, a swap chain's frame latency event) is passed through
//   as the number it is, and DXMT's native build has no Windows handles behind it.
// - An interface asked for by an IID that isn't in the headers the shims come from: the call says so in the log
//   and the game then calls a function the bridge doesn't know.
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wchar.h>
// the Windows headers first: rt.h's short macro names (A0, G, PTR...) must not reach them
#define CINTERFACE
#define COBJMACROS
#include <d3d11_4.h>
#include <d3d11sdklayers.h>
#include <dxgi1_6.h>
#undef interface   // the Windows headers' word for struct; here it is a name
#include "host/process.h"
#include "rt.h"

// ---------------- reading a Win64 call ----------------

// Where argument `position` of the call is (This is 0): its register, or its 8 bytes on the guest's stack.
static void *argument_slot(CPU *c, int position) {
    switch (position) {
    case 0:
        return &c->rcx;
    case 1:
        return &c->rdx;
    case 2:
        return &c->r8;
    case 3:
        return &c->r9;
    default:
        return PTR(c->rsp + 8 + 8 * (uint64_t)position);
    }
}

// The argument's bytes. Win64 passes a value of 1, 2, 4 or 8 bytes in the slot and any other by a pointer in it.
static void *argument_bytes(CPU *c, int position, size_t size) {
    void *slot = argument_slot(c, position);
    if (size == 1 || size == 2 || size == 4 || size == 8)
        return slot;
    return *(void **)slot;
}

#define ARGUMENT(type, position) (*(type *)argument_bytes(c, position, sizeof(type)))
// a float among the first four arguments is in the xmm register of its position
#define ARGUMENT_IN_XMM(type, position) (*(type *)&c->xmm[position])

#define RETURN(result)                                                                                                 \
    do {                                                                                                               \
        _Static_assert(sizeof(result) <= 8, "a result this large is returned through a pointer");                      \
        c->rax = 0;                                                                                                    \
        memcpy(&c->rax, &(result), sizeof(result));                                                                    \
    } while (0)
#define RETURN_IN_XMM(result) (c->xmm[0].f[0] = (result))

// Guest text has 16-bit characters and the host's wchar_t has 32: a copy for the call, to free(). NULL stays NULL.
static wchar_t *bridge_wide_text(const uint16_t *text) {
    if (!text)
        return NULL;
    size_t length = 0;
    while (text[length])
        length++;
    wchar_t *wide = malloc((length + 1) * sizeof *wide);
    for (size_t k = 0; k <= length; k++)
        wide[k] = text[k];
    return wide;
}

// ---------------- the functions the bridge knows ----------------

typedef void (*BridgeShim)(CPU *c, uint64_t target);

typedef struct {
    const char *name;   // "ID3D11Device::CreateBuffer"
    BridgeShim shim;
} BridgeMethod;

typedef struct BridgeInterface {
    const char *name;
    GUID iid;
    const BridgeMethod *methods;   // in vtable order
    int method_count;
} BridgeInterface;

// An arm64 function of DXMT's and the shim that calls it. The table is only added to; `address` is written last,
// so a game thread can look a function up while another adopts an object.
typedef struct {
    _Atomic uint64_t address;
    BridgeShim shim;
    const char *name;
} KnownFunction;

#define KNOWN_SLOTS 16384   // a power of two; the headers have about 2000 methods
static KnownFunction known[KNOWN_SLOTS];
static int known_count;

// A vtable whose functions are all known for an interface, so adopting another object of its kind is one lookup.
typedef struct {
    _Atomic(void *) vtable;
    const BridgeInterface *interface;
} AdoptedTable;

#define ADOPTED_SLOTS 4096
static AdoptedTable adopted[ADOPTED_SLOTS];
static int adopted_count;

static pthread_mutex_t adopt_lock = PTHREAD_MUTEX_INITIALIZER;

static size_t slot_of(uint64_t value, size_t slots) {
    return (size_t)((value >> 3) * 0x9E3779B97F4A7C15ull >> 40) & (slots - 1);
}

static KnownFunction *find_known(uint64_t address) {
    for (size_t slot = slot_of(address, KNOWN_SLOTS);; slot = (slot + 1) & (KNOWN_SLOTS - 1)) {
        uint64_t there = atomic_load(&known[slot].address);
        if (there == address)
            return &known[slot];
        if (!there)
            return NULL;
    }
}

// With adopt_lock held.
static void learn_function(uint64_t address, const BridgeMethod *method) {
    KnownFunction *function = find_known(address);
    if (function) {
        // One function in two tables is normal (an interface and the one it extends). With two different shims
        // it isn't: the second would read the call's arguments the wrong way.
        if (function->shim != method->shim)
            rt_log("[d3d11] one function is both %s and %s; calls to it are made as %s\n", function->name, method->name,
                   function->name);
        return;
    }
    if (known_count == KNOWN_SLOTS / 2) {
        rt_log("[d3d11] too many Direct3D functions (raise KNOWN_SLOTS)\n");
        abort();
    }
    size_t slot = slot_of(address, KNOWN_SLOTS);
    while (atomic_load(&known[slot].address))
        slot = (slot + 1) & (KNOWN_SLOTS - 1);
    known[slot].shim = method->shim;
    known[slot].name = method->name;
    atomic_store(&known[slot].address, address);
    known_count++;
}

static int is_adopted(void *vtable, const BridgeInterface *interface) {
    size_t slot = slot_of((uint64_t)(uintptr_t)vtable ^ (uint64_t)(uintptr_t)interface, ADOPTED_SLOTS);
    for (;; slot = (slot + 1) & (ADOPTED_SLOTS - 1)) {
        void *there = atomic_load(&adopted[slot].vtable);
        if (!there)
            return 0;
        if (there == vtable && adopted[slot].interface == interface)
            return 1;
    }
}

// Makes the functions of the object's vtable callable by the game, as the methods of `interface`.
static void adopt_object(void *object, const BridgeInterface *interface) {
    void **vtable = *(void ***)object;
    if (is_adopted(vtable, interface))
        return;
    pthread_mutex_lock(&adopt_lock);
    if (!is_adopted(vtable, interface)) {
        for (int k = 0; k < interface->method_count; k++)
            learn_function((uint64_t)(uintptr_t)vtable[k], &interface->methods[k]);
        if (adopted_count == ADOPTED_SLOTS / 2) {
            rt_log("[d3d11] too many kinds of Direct3D object (raise ADOPTED_SLOTS)\n");
            abort();
        }
        size_t slot = slot_of((uint64_t)(uintptr_t)vtable ^ (uint64_t)(uintptr_t)interface, ADOPTED_SLOTS);
        while (atomic_load(&adopted[slot].vtable))
            slot = (slot + 1) & (ADOPTED_SLOTS - 1);
        adopted[slot].interface = interface;
        atomic_store(&adopted[slot].vtable, vtable);
        adopted_count++;
    }
    pthread_mutex_unlock(&adopt_lock);
}

// The objects a call handed back in objects[0..count), each NULL or an `interface`.
static void bridge_adopt(void **objects, unsigned count, const BridgeInterface *interface) {
    if (!objects)
        return;
    for (unsigned k = 0; k < count; k++)
        if (objects[k])
            adopt_object(objects[k], interface);
}

static void bridge_adopt_by_iid(const GUID *iid, void **object);

// The game called `target`, an address that is no guest function. Answers whether it was one of DXMT's.
static int call_known_function(CPU *c, uint64_t target) {
    KnownFunction *function = find_known(target);
    if (!function)
        return 0;
    function->shim(c, target);
    c->rsp += 8;   // the return address the game's call pushed
    return 1;
}

#include "d3d11_thunks.h"

static void bridge_adopt_by_iid(const GUID *iid, void **object) {
    if (!object || !*object)
        return;
    size_t interface_count = sizeof bridge_interfaces / sizeof bridge_interfaces[0];
    for (size_t k = 0; k < interface_count; k++)
        if (!memcmp(iid, &bridge_interfaces[k]->iid, sizeof *iid)) {
            adopt_object(*object, bridge_interfaces[k]);
            return;
        }
    rt_log("[d3d11] the game was given an interface the bridge has no shims for: "
           "{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}\n",
           (unsigned)iid->Data1, iid->Data2, iid->Data3, iid->Data4[0], iid->Data4[1], iid->Data4[2], iid->Data4[3],
           iid->Data4[4], iid->Data4[5], iid->Data4[6], iid->Data4[7]);
}

// ---------------- descriptions with text ----------------
// DXGI_ADAPTER_DESC (and 1, 2, 3) and DXGI_OUTPUT_DESC (and 1) start with a name in WCHARs. The host's WCHAR is
// 32 bits and the guest's 16, so the host's structures are larger: DXMT fills one of its own and the guest's gets
// the name, and then what follows it as it is (both have it at a multiple of 8 bytes, so it is laid out the same).
//
// The name itself is stored in two ways. An output's is text in the host's WCHARs. An adapter's is the graphics
// device's name as UTF-16, which DXMT's native build writes into the start of its wider array as it is
// (dxgi_adapter.cpp): those bytes are already what the guest reads. (A name set with DXMT's dxgi.customDeviceDesc
// option is in host WCHARs instead, and would reach the game cut off after its first character.)
typedef enum { NAME_IN_HOST_WCHARS, NAME_IN_UTF16 } NameKind;

static void copy_description(void *guest, const void *host, size_t host_size, size_t characters, NameKind kind) {
    uint16_t *guest_name = guest;
    if (kind == NAME_IN_UTF16) {
        memcpy(guest_name, host, characters * sizeof *guest_name);
    } else {
        const wchar_t *host_name = host;
        for (size_t k = 0; k < characters; k++)
            guest_name[k] = (uint16_t)host_name[k];
    }
    size_t host_name_size = characters * sizeof(wchar_t);
    memcpy(guest_name + characters, (const char *)host + host_name_size, host_size - host_name_size);
}

#define DESCRIPTION_SHIM(shim, type, characters, kind)                                                                 \
    static void shim(CPU *c, uint64_t target) {                                                                        \
        type description;                                                                                              \
        memset(&description, 0, sizeof description);                                                                   \
        void *guest = ARGUMENT(void *, 1);                                                                             \
        HRESULT result = ((HRESULT (*)(void *, type *))target)(ARGUMENT(void *, 0), guest ? &description : NULL);      \
        if (SUCCEEDED(result) && guest)                                                                                \
            copy_description(guest, &description, sizeof description, characters, kind);                               \
        RETURN(result);                                                                                                \
    }

DESCRIPTION_SHIM(T_IDXGIAdapter_GetDesc, DXGI_ADAPTER_DESC, 128, NAME_IN_UTF16)
DESCRIPTION_SHIM(T_IDXGIAdapter1_GetDesc1, DXGI_ADAPTER_DESC1, 128, NAME_IN_UTF16)
DESCRIPTION_SHIM(T_IDXGIAdapter2_GetDesc2, DXGI_ADAPTER_DESC2, 128, NAME_IN_UTF16)
DESCRIPTION_SHIM(T_IDXGIAdapter4_GetDesc3, DXGI_ADAPTER_DESC3, 128, NAME_IN_UTF16)
DESCRIPTION_SHIM(T_IDXGIOutput_GetDesc, DXGI_OUTPUT_DESC, 32, NAME_IN_HOST_WCHARS)
DESCRIPTION_SHIM(T_IDXGIOutput6_GetDesc1, DXGI_OUTPUT_DESC1, 32, NAME_IN_HOST_WCHARS)

// ---------------- DXMT's libraries ----------------

typedef HRESULT (*CreateDeviceFunction)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *, UINT,
                                        UINT, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
typedef HRESULT (*CreateDeviceAndSwapChainFunction)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
                                                    const D3D_FEATURE_LEVEL *, UINT, UINT, const DXGI_SWAP_CHAIN_DESC *,
                                                    IDXGISwapChain **, ID3D11Device **, D3D_FEATURE_LEVEL *,
                                                    ID3D11DeviceContext **);
typedef HRESULT (*CreateFactoryFunction)(REFIID, void **);
typedef HRESULT (*CreateFactory2Function)(UINT, REFIID, void **);

static CreateDeviceFunction host_create_device;
static CreateDeviceAndSwapChainFunction host_create_device_and_swap_chain;
static CreateFactoryFunction host_create_factory;
static CreateFactoryFunction host_create_factory1;
static CreateFactory2Function host_create_factory2;
static pthread_once_t libraries_once = PTHREAD_ONCE_INIT;

// The folder with DXMT's libraries: RT_DXMT_DIR, the app bundle's Contents/Frameworks/dxmt, or dxmt/ next to the
// executable (a build folder).
static int find_dxmt_folder(char *folder, size_t size) {
    const char *named = getenv("RT_DXMT_DIR");
    if (named && *named) {
        snprintf(folder, size, "%s", named);
        return 1;
    }
    char executable[PATH_MAX];
    if (!host_executable_path(executable, sizeof executable))
        return 0;
    char *slash = strrchr(executable, '/');
    if (!slash)
        return 0;
    *slash = 0;
    const char *places[] = { "/../Frameworks/dxmt", "/dxmt" };
    for (size_t k = 0; k < sizeof places / sizeof places[0]; k++) {
        char library[PATH_MAX];
        snprintf(library, sizeof library, "%s%s/d3d11.dylib", executable, places[k]);
        if (!access(library, R_OK)) {
            snprintf(folder, size, "%s%s", executable, places[k]);
            return 1;
        }
    }
    return 0;
}

static void *open_library(const char *folder, const char *name) {
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", folder, name);
    void *library = dlopen(path, RTLD_NOW | RTLD_GLOBAL);
    if (!library)
        rt_log("[d3d11] %s\n", dlerror());
    return library;
}

static void open_libraries(void) {
    char folder[PATH_MAX];
    if (!find_dxmt_folder(folder, sizeof folder)) {
        rt_log("[d3d11] no DXMT libraries (make dxmt); Direct3D 11 calls will fail\n");
        return;
    }
    // In this order: d3d11 needs dxgi and both need winemetal, which the loader finds by name once it is loaded.
    void *winemetal = open_library(folder, "winemetal.dylib");
    void *dxgi = open_library(folder, "dxgi.dylib");
    void *d3d11 = open_library(folder, "d3d11.dylib");
    if (!winemetal || !dxgi || !d3d11)
        return;
    host_create_device = (CreateDeviceFunction)dlsym(d3d11, "D3D11CreateDevice");
    host_create_device_and_swap_chain = (CreateDeviceAndSwapChainFunction)dlsym(d3d11, "D3D11CreateDeviceAndSwapChain");
    host_create_factory = (CreateFactoryFunction)dlsym(dxgi, "CreateDXGIFactory");
    host_create_factory1 = (CreateFactoryFunction)dlsym(dxgi, "CreateDXGIFactory1");
    host_create_factory2 = (CreateFactory2Function)dlsym(dxgi, "CreateDXGIFactory2");
    rt_unknown_call = call_known_function;
    rt_log("[d3d11] Direct3D 11 on DXMT, from %s\n", folder);
}

// ---------------- the game's window ----------------
// A swap chain presents to a window. DXMT was written for Wine, and gets a window's Metal layer from Wine's Mac
// driver, through functions it looks up by these names in the running program. Here the runtime's window system
// answers them. A "view" is whatever the first function says it is: the bridge uses the HWND itself.

struct macdrv_win_data {
    void *hwnd;
    void *cocoa_window;
    void *cocoa_view;
    void *client_cocoa_view;   // the only member DXMT reads
};

void *rt_window_metal_layer(uint64_t hwnd);   // window.c

// The Objective-C runtime, declared here: its own headers define BOOL differently from the Windows headers.
void objc_msgSend(void);
void *sel_registerName(const char *name);

struct macdrv_win_data *get_win_data(void *hwnd) {
    struct macdrv_win_data *data = calloc(1, sizeof *data);
    data->hwnd = hwnd;
    data->client_cocoa_view = hwnd;
    return data;
}

void release_win_data(struct macdrv_win_data *data) {
    free(data);
}

void *macdrv_view_get_metal_layer(void *view) {
    return rt_window_metal_layer((uint64_t)(uintptr_t)view);
}

// The layer is the window's own, which the runtime made with it. It draws with the device DXMT renders on.
// A window without a layer gets a NULL view, and DXMT stops the program with a message of its own.
void *macdrv_view_create_metal_view(void *view, void *metal_device) {
    void *layer = macdrv_view_get_metal_layer(view);
    if (!layer) {
        rt_log("[d3d11] no Metal layer for the window 0x%llx of a swap chain\n", (unsigned long long)(uintptr_t)view);
        return NULL;
    }
    ((void (*)(void *, void *, void *))objc_msgSend)(layer, sel_registerName("setDevice:"), metal_device);
    return view;
}

void macdrv_view_release_metal_view(void *view) {
    (void)view;   // the layer stays the window's
}

// DXMT's native build has no window system either. With the framework's patch (dxmt/patches) it asks the program
// that loaded it, through these functions (DXMT's src/util/wsi_host.hpp describes each): a window's size, and the
// monitors and their modes, which are the ones the game's user32 calls report (display.c).

int rt_window_client_size(uint64_t hwnd, int *width, int *height);   // window.c
uint64_t rt_monitor_handle(int index);   // display.c, and the three below
int rt_monitor_index(uint64_t monitor);
int rt_monitor_rect(uint64_t monitor, int32_t rect[4]);
int rt_monitor_mode(uint64_t monitor, int number, uint32_t *width, uint32_t *height, uint32_t *hertz);

int dxmt_host_window_size(void *window, uint32_t *width, uint32_t *height) {
    int client_width;
    int client_height;
    if (!rt_window_client_size((uint64_t)(uintptr_t)window, &client_width, &client_height))
        return 0;
    *width = (uint32_t)client_width;
    *height = (uint32_t)client_height;
    return 1;
}

// As MonitorFromWindow answers the game: every window is on the primary monitor.
void *dxmt_host_window_monitor(void *window) {
    (void)window;
    return (void *)(uintptr_t)rt_monitor_handle(0);
}

void *dxmt_host_monitor(uint32_t index) {
    return (void *)(uintptr_t)rt_monitor_handle((int)index);
}

int dxmt_host_monitor_number(void *monitor) {
    return rt_monitor_index((uint64_t)(uintptr_t)monitor) + 1;
}

int dxmt_host_monitor_rect(void *monitor, int32_t rect[4]) {
    return rt_monitor_rect((uint64_t)(uintptr_t)monitor, rect);
}

#define CURRENT_MODE 0xFFFFFFFFu   // ENUM_CURRENT_SETTINGS
#define REGISTRY_MODE 0xFFFFFFFEu   // ENUM_REGISTRY_SETTINGS: the desktop's own mode, which is the current one here

int dxmt_host_monitor_mode(void *monitor, uint32_t number, uint32_t *width, uint32_t *height, uint32_t *hertz) {
    int which = number == CURRENT_MODE || number == REGISTRY_MODE ? -1 : (int)number;
    return rt_monitor_mode((uint64_t)(uintptr_t)monitor, which, width, height, hertz);
}

#define E_FAIL_GUEST 0x80004005u

// ---------------- the DLLs' exports ----------------

// HRESULT D3D11CreateDevice(adapter, driver type, software, flags, feature levels, their count, SDK version,
//                           device out, feature level out, immediate context out)
void I_d3d11_dll_D3D11CreateDevice(CPU *c) {
    pthread_once(&libraries_once, open_libraries);
    if (!host_create_device) {
        RET(E_FAIL_GUEST);
        return;
    }
    ID3D11Device **device = ARGUMENT(ID3D11Device **, 7);
    ID3D11DeviceContext **context = ARGUMENT(ID3D11DeviceContext **, 9);
    HRESULT result = host_create_device(ARGUMENT(IDXGIAdapter *, 0), ARGUMENT(D3D_DRIVER_TYPE, 1), ARGUMENT(HMODULE, 2),
                                        ARGUMENT(UINT, 3), ARGUMENT(const D3D_FEATURE_LEVEL *, 4), ARGUMENT(UINT, 5),
                                        ARGUMENT(UINT, 6), device, ARGUMENT(D3D_FEATURE_LEVEL *, 8), context);
    if (SUCCEEDED(result)) {
        bridge_adopt((void **)device, 1, &I_ID3D11Device);
        bridge_adopt((void **)context, 1, &I_ID3D11DeviceContext);
    }
    RETURN(result);
}

// HRESULT D3D11CreateDeviceAndSwapChain(the same first seven, swap chain description, swap chain out, device out,
//                                       feature level out, immediate context out)
void I_d3d11_dll_D3D11CreateDeviceAndSwapChain(CPU *c) {
    pthread_once(&libraries_once, open_libraries);
    if (!host_create_device_and_swap_chain) {
        RET(E_FAIL_GUEST);
        return;
    }
    IDXGISwapChain **swap_chain = ARGUMENT(IDXGISwapChain **, 8);
    ID3D11Device **device = ARGUMENT(ID3D11Device **, 9);
    ID3D11DeviceContext **context = ARGUMENT(ID3D11DeviceContext **, 11);
    HRESULT result = host_create_device_and_swap_chain(
        ARGUMENT(IDXGIAdapter *, 0), ARGUMENT(D3D_DRIVER_TYPE, 1), ARGUMENT(HMODULE, 2), ARGUMENT(UINT, 3),
        ARGUMENT(const D3D_FEATURE_LEVEL *, 4), ARGUMENT(UINT, 5), ARGUMENT(UINT, 6),
        ARGUMENT(const DXGI_SWAP_CHAIN_DESC *, 7), swap_chain, device, ARGUMENT(D3D_FEATURE_LEVEL *, 10), context);
    if (SUCCEEDED(result)) {
        bridge_adopt((void **)swap_chain, 1, &I_IDXGISwapChain);
        bridge_adopt((void **)device, 1, &I_ID3D11Device);
        bridge_adopt((void **)context, 1, &I_ID3D11DeviceContext);
    }
    RETURN(result);
}

// After open_libraries.
static void create_factory(CPU *c, CreateFactoryFunction create) {
    if (!create) {
        RET(E_FAIL_GUEST);
        return;
    }
    HRESULT result = create(ARGUMENT(REFIID, 0), ARGUMENT(void **, 1));
    if (SUCCEEDED(result))
        bridge_adopt_by_iid(ARGUMENT(const GUID *, 0), ARGUMENT(void **, 1));
    RETURN(result);
}

// HRESULT CreateDXGIFactory(interface ID, factory out)
void I_dxgi_dll_CreateDXGIFactory(CPU *c) {
    pthread_once(&libraries_once, open_libraries);
    create_factory(c, host_create_factory);
}

void I_dxgi_dll_CreateDXGIFactory1(CPU *c) {
    pthread_once(&libraries_once, open_libraries);
    create_factory(c, host_create_factory1);
}

// HRESULT CreateDXGIFactory2(flags, interface ID, factory out)
void I_dxgi_dll_CreateDXGIFactory2(CPU *c) {
    pthread_once(&libraries_once, open_libraries);
    if (!host_create_factory2) {
        RET(E_FAIL_GUEST);
        return;
    }
    HRESULT result = host_create_factory2(ARGUMENT(UINT, 0), ARGUMENT(REFIID, 1), ARGUMENT(void **, 2));
    if (SUCCEEDED(result))
        bridge_adopt_by_iid(ARGUMENT(const GUID *, 1), ARGUMENT(void **, 2));
    RETURN(result);
}
