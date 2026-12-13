// The Metal layer of DXMT's 32-bit Windows build, for a game that translates DXMT's d3d11.dll and dxgi.dll with
// itself (D3D11_BACKEND = dxmt in its Makefile; see docs/win32.md).
//
// DXMT's 32-bit Windows DLLs reach Metal through winemetal.dll, which packs each call's arguments into a parameter
// block and passes it to Wine's unix-call dispatcher. Here the runtime plays Wine's part: winemetal.dll finds
// ntdll's __wine_unix_call_dispatcher (a data export: a cell holding the dispatcher's address), asks
// NtQueryVirtualMemory for its unix-call handle, and every call then reaches the dispatcher below, which runs the
// native function from DXMT's own macOS build of the same layer (winemetal.dylib): its table for 32-bit callers,
// __wine_unix_call_wow64_funcs, the one Wine uses for a 32-bit program.
//
// Most parameter blocks are laid out the same for 32-bit and 64-bit callers: objects are 64-bit handles, and memory
// addresses are 8-byte WMTMemoryPointers. DXMT's 32-bit build, patched (dxmt/patches), writes the guest window's
// upper half (GUEST_BASE >> 32) into those, so each one already is the host address of the guest memory it names.
// The shader compiler's calls carry 32-bit addresses instead; that table's entries for them widen each one by
// __wine_unix_call_wow64_base, which is set to GUEST_BASE here.
#include "rt32.h"
#include <dlfcn.h>
#include <strings.h>
#include <CoreFoundation/CoreFoundation.h>

#define STATUS_SUCCESS 0x00000000u
#define STATUS_NOT_IMPLEMENTED 0xC0000002u
#define STATUS_INVALID_PARAMETER 0xC000000Du
#define STATUS_DLL_NOT_FOUND 0xC0000135u
#define MEMORY_WINE_UNIX_FUNCS 1000   // Wine's information class for a module's unix-call handle
#define WINEMETAL_HANDLE 1   // the one unix library there is: any nonzero value

_Static_assert((GUEST_BASE & 0xFFFFFFFFull) == 0, "guest pointers get their host address from the upper half alone");

typedef uint32_t (*UnixCall)(void *parameters);
static const UnixCall *unix_calls;   // winemetal.dylib's __wine_unix_call_wow64_funcs

// winemetal.dylib, from the app's Frameworks, else next to the binary
static int load_native_metal_layer(void) {
    if (unix_calls)
        return 1;
    const char *folders[2] = { "../Frameworks", "." };
    for (int k = 0; k < 2 && !unix_calls; k++) {
        char path[1200];
        snprintf(path, sizeof path, "%s/%s/winemetal.dylib", rt_exe_dir, folders[k]);
        void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        uint64_t *guest_base = library ? dlsym(library, "__wine_unix_call_wow64_base") : NULL;
        const UnixCall *calls = library ? dlsym(library, "__wine_unix_call_wow64_funcs") : NULL;
        if (guest_base && calls) {
            *guest_base = GUEST_BASE;
            unix_calls = calls;
        }
    }
    if (!unix_calls)
        rt_log("[winemetal] no winemetal.dylib for 32-bit callers (__wine_unix_call_wow64_funcs and _base): %s",
               dlerror());
    return unix_calls != NULL;
}

// (unixlib_handle_t handle: 8 bytes, unsigned int code, void *parameters): stdcall, 4 stack slots
SHIM(ntdll___wine_unix_call_dispatcher, 4) {
    uint32_t code = ARG(2);
    uint32_t parameters = ARG(3);
    if (!unix_calls)
        return STATUS_DLL_NOT_FOUND;
    return unix_calls[code](parameters ? G2H(parameters) : NULL);
}

// (process, base address, information class, information, length, returned length): only the unix-call handle
SHIM(ntdll_NtQueryVirtualMemory, 6) {
    uint32_t information_class = ARG(2);
    uint32_t information = ARG(3);
    uint32_t length = ARG(4);
    if (information_class != MEMORY_WINE_UNIX_FUNCS) {
        rt_log("[winemetal] NtQueryVirtualMemory(class %u): not implemented", information_class);
        return STATUS_NOT_IMPLEMENTED;
    }
    if (!information || length < 8)
        return STATUS_INVALID_PARAMETER;
    if (!load_native_metal_layer())
        return STATUS_DLL_NOT_FOUND;
    uint64_t handle = WINEMETAL_HANDLE;
    memcpy(G2H(information), &handle, sizeof handle);
    return STATUS_SUCCESS;
}

// GetProcAddress's data exports (kernel32.c): ntdll's __wine_unix_call_dispatcher is a cell in guest memory that
// holds the dispatcher's guest-callable address
uint32_t rt_data_export(const char *dll, const char *name) {
    static uint32_t dispatcher_cell;
    int from_ntdll = dll && (!strcasecmp(dll, "ntdll") || !strcasecmp(dll, "ntdll.dll"));
    if (!from_ntdll || strcmp(name, "__wine_unix_call_dispatcher") != 0)
        return 0;
    if (!dispatcher_cell) {
        dispatcher_cell = gmalloc(4);
        wr32(dispatcher_cell, rt_host_fn(I_ntdll___wine_unix_call_dispatcher, "__wine_unix_call_dispatcher"));
    }
    return dispatcher_cell;
}

// GetModuleHandle and LoadLibrary (kernel32.c) give winemetal.dll a handle for ntdll.dll, where it looks for the
// dispatcher. The name may come with its folder (a full path into the system folder).
int rt_optional_dll(const char *name) {
    const char *base = strrchr(name, '\\');
    base = base ? base + 1 : name;
    return !strcasecmp(base, "ntdll") || !strcasecmp(base, "ntdll.dll");
}

// ---- swap chains: the window's Metal layer ----
// DXMT's swap chain asks for a Metal layer for its HWND (CreateMetalViewFromHWND), which DXMT's Mac side gets from
// Wine's Mac driver by looking these names up in the process. Here a guest window's "view" is the CAMetalLayer the
// runtime made for it (user32.c); DXMT then sets the layer's device, size and pixel format itself.
void *rt_window_layer(uint32_t hwnd);   // user32.c
struct macdrv_win_data {   // the start of Wine's, as DXMT declares it
    void *hwnd;
    void *cocoa_window;
    void *cocoa_view;
    void *client_cocoa_view;
};
// (HWND hwnd): the window's data; its client view is NULL for a window without a layer, which DXMT reports and stops
struct macdrv_win_data *get_win_data(void *hwnd) {
    struct macdrv_win_data *data = calloc(1, sizeof *data);
    data->hwnd = hwnd;
    data->client_cocoa_view = rt_window_layer((uint32_t)(uintptr_t)hwnd);
    if (!data->client_cocoa_view)
        rt_log("[winemetal] window 0x%x has no Metal layer", (uint32_t)(uintptr_t)hwnd);
    return data;
}
void release_win_data(struct macdrv_win_data *data) {
    free(data);
}
// (view, device): the "metal view" is the layer itself, kept alive until macdrv_view_release_metal_view
void *macdrv_view_create_metal_view(void *view, void *device) {
    (void)device;
    return view ? (void *)CFRetain(view) : NULL;
}
void *macdrv_view_get_metal_layer(void *metal_view) {
    return metal_view;
}
void macdrv_view_release_metal_view(void *metal_view) {
    if (metal_view)
        CFRelease(metal_view);
}
