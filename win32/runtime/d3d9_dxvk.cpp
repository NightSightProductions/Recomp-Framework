// The DXVK backend of the Direct3D 9 bridge (d3d9_bridge.cpp): loads DXVK native (libdxvk_d3d9.dylib, built by
// win32/dxvk.mk with the framework's patches) on KosmicKrisp, and gives it the host window through DXVK's host WSI.
// Built only with D3D9_BACKEND=dxvk; a Metal-only build leaves it out and needs no DXVK at all.
#include <windows.h>
#include <d3d9.h>
#include <dlfcn.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>
#include <string>
#include <vector>
#include "native/wsi/native_host.h"
extern "C" {
#include "com32.h"
}

namespace {

// ---------------- backend loading and the host WSI ----------------
extern "C" {
int rt_cocoa_refresh_hz(void);
int rt_cocoa_set_fullscreen(uint32_t hwnd, int on);
void *rt_window_layer(uint32_t hwnd);
void rt_window_size(uint32_t hwnd, int *width, int *height);
void rt_cocoa_screen_size(int *width, int *height);
}
extern "C" int rt_cocoa_drawable_size(void *layer, int *width, int *height);

uint32_t window_handle(void *hwnd) {
    return (uint32_t)(uintptr_t)hwnd;
}

// the window size DXVK presents into: the layer's drawable (pixels), not the client size the game set (Windows
// pixels, shown as macOS points): otherwise the frame covers a quarter of a Retina or fullscreen window
// (RT_F_DXVK_DRAWABLE_SIZE; without it, the window's client size as before)
void wsi_size(void *hwnd, uint32_t *width, uint32_t *height) {
    int window_width = 0;
    int window_height = 0;
    bool use_drawable = rt_game.features & RT_F_DXVK_DRAWABLE_SIZE;
    if (!use_drawable || !rt_cocoa_drawable_size(rt_window_layer(window_handle(hwnd)), &window_width, &window_height))
        rt_window_size(window_handle(hwnd), &window_width, &window_height);
    *width = (uint32_t)window_width;
    *height = (uint32_t)window_height;
}

void *wsi_layer(void *hwnd) {
    return rt_window_layer(window_handle(hwnd));
}

int wsi_is_window(void *hwnd) {
    return rt_window_layer(window_handle(hwnd)) != nullptr;
}

int wsi_fullscreen(void *hwnd, int on) {
    return rt_cocoa_set_fullscreen(window_handle(hwnd), on);
}

// the display's size and refresh rate (in millihertz, as DXVK's display modes count it)
void wsi_display(uint32_t *width, uint32_t *height, uint32_t *refresh_millihertz) {
    int screen_width;
    int screen_height;
    rt_cocoa_screen_size(&screen_width, &screen_height);
    *width = (uint32_t)screen_width;
    *height = (uint32_t)screen_height;
    *refresh_millihertz = (uint32_t)rt_cocoa_refresh_hz() * 1000;
}

typedef IDirect3D9 *(WINAPI *PFN_Create9)(UINT);

bool readable(const std::string &path) {
    return access(path.c_str(), R_OK) == 0;
}

// The Vulkan driver: KosmicKrisp built by `make kosmickrisp` (<exe dir>/kosmickrisp in a dev build; in an app
// bundle the ICD json is in Contents/Resources/kosmickrisp and the driver + loader in Contents/Frameworks/kosmickrisp).
// VK_DRIVER_FILES / VK_ICD_FILENAMES set by the user win.
void setup_vulkan() {
    std::string exe_dir = rt_exe_dir;
    const char *driver_vars[] = { "VK_DRIVER_FILES", "VK_ICD_FILENAMES" };
    bool user_icd = getenv(driver_vars[0]) || getenv(driver_vars[1]);
    struct {
        std::string icd, loader;
    } layouts[] = {
        { exe_dir + "/kosmickrisp/kosmickrisp_icd.json", exe_dir + "/kosmickrisp/libvulkan.1.dylib" },
        { exe_dir + "/../Resources/kosmickrisp/kosmickrisp_icd.json",
          exe_dir + "/../Frameworks/kosmickrisp/libvulkan.1.dylib" },
    };
    for (auto &layout : layouts) {
        if (!readable(layout.icd))
            continue;
        if (!user_icd)
            setenv("VK_DRIVER_FILES", layout.icd.c_str(), 1);
        if (readable(layout.loader))
            setenv("DXVK_VULKAN_LOADER", layout.loader.c_str(), 0);
        // the user's driver when they set one, named by whichever of the two variables they set
        rt_log("[d3d9] Vulkan driver: %s",
               user_icd ? getenv(getenv(driver_vars[0]) ? driver_vars[0] : driver_vars[1]) : layout.icd.c_str());
        return;
    }
    if (!user_icd)
        rt_log("[d3d9] no bundled KosmicKrisp (make kosmickrisp); using the system's Vulkan drivers");
}

PFN_Create9 load_backend() {
    static PFN_Create9 create;
    if (create)
        return create;
    setup_vulkan();
    // DXVK's logs and caches go to the app's data folder, never the game's (the working directory)
    std::string logs = std::string(rt_data_dir) + "/dxvk";
    mkdir(logs.c_str(), 0755);
    setenv("DXVK_LOG_PATH", logs.c_str(), 0);
    setenv("DXVK_SHADER_CACHE_PATH", logs.c_str(), 0);
    setenv("DXVK_STATE_CACHE_PATH", logs.c_str(), 0);
    setenv("DXVK_FRAME_RATE", "0", 0);   // no built-in limiter: CAMetalLayer's vsync paces the frames
    const char *path = getenv("RT_D3D9_LIBRARY");
    std::vector<std::string> tries;
    if (path)
        tries.push_back(path);
    tries.push_back(std::string(rt_exe_dir) + "/../Frameworks/libdxvk_d3d9.dylib");
    tries.push_back(std::string(rt_exe_dir) + "/dxvk/libdxvk_d3d9.dylib");
    tries.push_back("libdxvk_d3d9.dylib");
    void *lib = nullptr;
    for (auto &try_path : tries) {
        lib = dlopen(try_path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (lib) {
            rt_log("[d3d9] backend: %s", try_path.c_str());
            break;
        }
    }
    if (!lib) {
        rt_log("[d3d9] no d3d9 backend found (set RT_D3D9_LIBRARY): %s", dlerror());
        return nullptr;
    }
    auto set_callbacks =
        reinterpret_cast<void (*)(const DxvkHostWsiCallbacks *)>(dlsym(lib, "dxvk_host_wsi_set_callbacks"));
    if (set_callbacks) {
        static DxvkHostWsiCallbacks callbacks = {};
        callbacks.version = 1;
        callbacks.get_window_size = wsi_size;
        callbacks.get_metal_layer = wsi_layer;
        callbacks.is_window = wsi_is_window;
        callbacks.get_display = wsi_display;
        callbacks.set_fullscreen = wsi_fullscreen;
        set_callbacks(&callbacks);
        setenv("DXVK_WSI_DRIVER", "Host", 0);
    }
    create = reinterpret_cast<PFN_Create9>(dlsym(lib, "Direct3DCreate9"));
    return create;
}

}   // namespace

extern "C" int d3d9_dxvk_linked(void) {
    return 1;
}

extern "C" IDirect3D9 *d3d9_dxvk_create(UINT sdk) {
    PFN_Create9 create = load_backend();
    return create ? create(sdk) : nullptr;
}
