// The window system for win32 guests, on the host's windows (host/window.h): the host keeps the main thread, the
// guest's WinMain runs on a game thread. Windows the guest creates become host windows whose content is a
// CAMetalLayer (presented by the D3D9 layer). Keyboard and mouse events become WM_* messages and the key state
// GetAsyncKeyState reads.
#import <Foundation/Foundation.h>
#import <QuartzCore/CAMetalLayer.h>
#import <Metal/Metal.h>
#include <CoreGraphics/CoreGraphics.h>
#include <pthread.h>
#include "rt32.h"
#include "host/display.h"
#include "host/window.h"

void rt_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);

// window messages
#define WM_ACTIVATE 0x0006
#define WM_CLOSE 0x0010
#define WM_SETCURSOR 0x0020
#define WM_KEYDOWN 0x0100
#define WM_KEYUP 0x0101
#define WM_MOUSEMOVE 0x0200
#define WM_LBUTTONDOWN 0x0201
#define WM_LBUTTONUP 0x0202
#define WM_RBUTTONDOWN 0x0204
#define WM_RBUTTONUP 0x0205
#define HTCLIENT 1
#define WA_INACTIVE 0
#define WA_ACTIVE 1
// virtual keys
#define VK_LBUTTON 0x01
#define VK_RBUTTON 0x02
#define VK_SHIFT 0x10
#define VK_CONTROL 0x11
// WM_KEYDOWN / WM_KEYUP lParam: repeat count 1, the scan code, bit 30 "was down", bit 31 "going up"
#define KEY_REPEAT_COUNT_ONE 1u
#define KEY_WAS_DOWN (1u << 30)
#define KEY_RELEASE_BITS (3u << 30)
#define WHEEL_UNITS_PER_POINT 40   // DirectInput wheel movement (rt_mouse_dz) per point of scrolling
// macOS key codes the automation names
#define MAC_KEY_RETURN 36
#define MAC_KEY_SPACE 49
#define MAC_KEY_ESCAPE 53
#define MAC_KEY_LEFT 123
#define MAC_KEY_RIGHT 124
#define MAC_KEY_DOWN 125
#define MAC_KEY_UP 126
uint8_t rt_keys[256];   // VK -> down
int rt_mouse_x;
int rt_mouse_y;
static id<MTLDevice> device;

id<MTLDevice> rt_metal_device(void) {
    if (!device)
        device = MTLCreateSystemDefaultDevice();
    return device;
}

// macOS virtual key code -> Windows VK
static uint8_t vk_of(unsigned short mac_key) {
    static const uint8_t map[128] = {
        [0x00] = 'A',  [0x0B] = 'B',  [0x08] = 'C',  [0x02] = 'D',  [0x0E] = 'E',  [0x03] = 'F',  [0x05] = 'G',
        [0x04] = 'H',  [0x22] = 'I',  [0x26] = 'J',  [0x28] = 'K',  [0x25] = 'L',  [0x2E] = 'M',  [0x2D] = 'N',
        [0x1F] = 'O',  [0x23] = 'P',  [0x0C] = 'Q',  [0x0F] = 'R',  [0x01] = 'S',  [0x11] = 'T',  [0x20] = 'U',
        [0x09] = 'V',  [0x0D] = 'W',  [0x07] = 'X',  [0x10] = 'Y',  [0x06] = 'Z',  [0x1D] = '0',  [0x12] = '1',
        [0x13] = '2',  [0x14] = '3',  [0x15] = '4',  [0x17] = '5',  [0x16] = '6',  [0x1A] = '7',  [0x1C] = '8',
        [0x19] = '9',  [0x24] = 0x0D, [0x35] = 0x1B, [0x31] = 0x20, [0x30] = 0x09, [0x33] = 0x08, [0x75] = 0x2E,
        [0x7B] = 0x25, [0x7E] = 0x26, [0x7C] = 0x27, [0x7D] = 0x28, [0x38] = 0x10, [0x3C] = 0x10, [0x3B] = 0x11,
        [0x3E] = 0x11, [0x3A] = 0x12, [0x3D] = 0x12, [0x7A] = 0x70, [0x78] = 0x71, [0x63] = 0x72, [0x76] = 0x73,
        [0x60] = 0x74, [0x61] = 0x75, [0x62] = 0x76, [0x64] = 0x77, [0x65] = 0x78, [0x6D] = 0x79, [0x67] = 0x7A,
        [0x6F] = 0x7B, [0x74] = 0x21, [0x79] = 0x22, [0x73] = 0x24, [0x77] = 0x23,
    };
    return mac_key < 128 ? map[mac_key] : 0;
}

// macOS virtual key code -> DirectInput scan code (DIK_*)
static uint8_t dik_of(unsigned short mac_key) {
    static const uint8_t map[128] = {
        [0x35] = 0x01, [0x12] = 0x02, [0x13] = 0x03, [0x14] = 0x04, [0x15] = 0x05, [0x17] = 0x06, [0x16] = 0x07,
        [0x1A] = 0x08, [0x1C] = 0x09, [0x19] = 0x0A, [0x1D] = 0x0B, [0x1B] = 0x0C, [0x18] = 0x0D, [0x33] = 0x0E,
        [0x30] = 0x0F, [0x0C] = 0x10, [0x0D] = 0x11, [0x0E] = 0x12, [0x0F] = 0x13, [0x11] = 0x14, [0x10] = 0x15,
        [0x20] = 0x16, [0x22] = 0x17, [0x1F] = 0x18, [0x23] = 0x19, [0x21] = 0x1A, [0x1E] = 0x1B, [0x24] = 0x1C,
        [0x3B] = 0x1D, [0x00] = 0x1E, [0x01] = 0x1F, [0x02] = 0x20, [0x03] = 0x21, [0x05] = 0x22, [0x04] = 0x23,
        [0x26] = 0x24, [0x28] = 0x25, [0x25] = 0x26, [0x29] = 0x27, [0x27] = 0x28, [0x32] = 0x29, [0x38] = 0x2A,
        [0x2A] = 0x2B, [0x06] = 0x2C, [0x07] = 0x2D, [0x08] = 0x2E, [0x09] = 0x2F, [0x0B] = 0x30, [0x2D] = 0x31,
        [0x2E] = 0x32, [0x2B] = 0x33, [0x2F] = 0x34, [0x2C] = 0x35, [0x3C] = 0x36, [0x43] = 0x37, [0x3A] = 0x38,
        [0x31] = 0x39, [0x39] = 0x3A, [0x7A] = 0x3B, [0x78] = 0x3C, [0x63] = 0x3D, [0x76] = 0x3E, [0x60] = 0x3F,
        [0x61] = 0x40, [0x62] = 0x41, [0x64] = 0x42, [0x65] = 0x43, [0x6D] = 0x44, [0x67] = 0x57, [0x6F] = 0x58,
        [0x3E] = 0x9D, [0x3D] = 0xB8, [0x73] = 0xC7, [0x7E] = 0xC8, [0x74] = 0xC9, [0x7B] = 0xCB, [0x7C] = 0xCD,
        [0x77] = 0xCF, [0x7D] = 0xD0, [0x79] = 0xD1, [0x72] = 0xD2, [0x75] = 0xD3, [0x52] = 0x52, [0x53] = 0x4F,
        [0x54] = 0x50, [0x55] = 0x51, [0x56] = 0x4B, [0x57] = 0x4C, [0x58] = 0x4D, [0x59] = 0x47, [0x5B] = 0x48,
        [0x5C] = 0x49, [0x4C] = 0x9C, [0x45] = 0x4E, [0x4E] = 0x4A,
    };
    return mac_key < 128 ? map[mac_key] : 0;
}
void rt_dinput_key(uint8_t dik, int down);   // dinput8.c
int rt_mouse_dx;
int rt_mouse_dy;
int rt_mouse_dz;

// win32's windows sit on the desktop one pixel per point, from its top-left corner
void host_app_pixel_space(double *points_per_pixel, double *offset_x, double *offset_y) {
    *points_per_pixel = 1;
    *offset_x = 0;
    *offset_y = 0;
}

typedef struct {
    uint32_t hwnd;
    HostWindow *host;
    void *layer;   // the CAMetalLayer, owned by the host window
} Window;

// the guest's windows, main thread only; they last as long as the process
static Window **windows;
static int window_count;

static Window *find_window(uint32_t hwnd) {
    for (int i = 0; i < window_count; i++)
        if (windows[i]->hwnd == hwnd)
            return windows[i];
    return NULL;
}

// ---- input ----

static void key(Window *window, uint16_t keycode, int down) {
    uint8_t dik = dik_of(keycode);
    if (dik)
        rt_dinput_key(dik, down);
    uint8_t vk = vk_of(keycode);
    if (!vk)
        return;
    int repeat = down && rt_keys[vk];
    rt_keys[vk] = (uint8_t)down;
    uint32_t lparam =
        KEY_REPEAT_COUNT_ONE | ((uint32_t)keycode << 16) | (repeat ? KEY_WAS_DOWN : 0) | (down ? 0 : KEY_RELEASE_BITS);
    rt_post_message(window->hwnd, down ? WM_KEYDOWN : WM_KEYUP, vk, lparam);
}
static void on_key(void *context, const HostKey *host_key) {
    Window *window = context;
    if (!host_key->modifier) {
        key(window, host_key->keycode, host_key->down);
        return;
    }
    // Shift, Control and Option count as held while either of their two keys is; other modifier keys are ignored
    uint8_t vk = vk_of(host_key->keycode);
    if (!vk)
        return;
    int down;
    if (vk == VK_SHIFT)
        down = host_key->shift;
    else if (vk == VK_CONTROL)
        down = host_key->control;
    else
        down = host_key->option;
    key(window, host_key->keycode, down);
}

static void mouse(Window *window, const HostMouseState *state, uint32_t message) {
    rt_mouse_x = state->x;   // client coordinates in the game's back-buffer pixels
    rt_mouse_y = state->y;
    // Windows sends WM_SETCURSOR (HTCLIENT, the mouse message) first: games hide the cursor there with SetCursor(NULL)
    rt_post_message(window->hwnd, WM_SETCURSOR, window->hwnd, HTCLIENT | (message << 16));
    rt_post_message(window->hwnd, message, 0, (uint32_t)(rt_mouse_x & 0xFFFF) | ((uint32_t)rt_mouse_y << 16));
}
static void on_mouse_moved(void *context, double dx_points, double dy_points, const HostMouseState *state) {
    if (state->drag > 0)
        return;   // only plain motion and left-button drags count
    __atomic_add_fetch(&rt_mouse_dx, (int)dx_points, __ATOMIC_RELAXED);
    __atomic_add_fetch(&rt_mouse_dy, (int)dy_points, __ATOMIC_RELAXED);
    mouse(context, state, WM_MOUSEMOVE);
}
static void on_scroll(void *context, double dy_points, int precise, const HostMouseState *state) {
    __atomic_add_fetch(&rt_mouse_dz, (int)(dy_points * WHEEL_UNITS_PER_POINT), __ATOMIC_RELAXED);
}
static void on_mouse_button(void *context, int button, int down, const HostMouseState *state) {
    if (button == 0) {
        rt_keys[VK_LBUTTON] = (uint8_t)down;
        mouse(context, state, down ? WM_LBUTTONDOWN : WM_LBUTTONUP);
    } else if (button == 1) {
        rt_keys[VK_RBUTTON] = (uint8_t)down;
        mouse(context, state, down ? WM_RBUTTONDOWN : WM_RBUTTONUP);
    }
}

// ---- the cursor ----

static int cursor_count;   // ShowCursor's display counter
static int cursor_hidden;   // hidden on the host now
static int cursor_null;   // the game called SetCursor(NULL)
static int cursor_fullscreen;   // D3D exclusive fullscreen
static void cursor_apply(void) {   // main thread: hidden while the game hides it (ShowCursor < 0 or SetCursor(NULL))
    int hide = (cursor_count < 0 || cursor_null || cursor_fullscreen) && host_app_is_active();
    if (hide && !cursor_hidden) {
        host_cursor_show(0);
        cursor_hidden = 1;
    } else if (!hide && cursor_hidden) {
        host_cursor_show(1);
        cursor_hidden = 0;
    }
}

// ---- windows ----

static void on_close(void *context) {
    Window *window = context;
    rt_post_message(window->hwnd, WM_CLOSE, 0, 0);
}
static void on_focus(void *context, int focused) {
    Window *window = context;
    if (focused) {
        cursor_apply();
        rt_post_message(window->hwnd, WM_ACTIVATE, WA_ACTIVE, 0);
        return;
    }
    if (cursor_hidden) {   // the cursor comes back over other apps
        host_cursor_show(1);
        cursor_hidden = 0;
    }
    memset(rt_keys, 0, sizeof rt_keys);
    rt_post_message(window->hwnd, WM_ACTIVATE, WA_INACTIVE, 0);
}
static const HostWindowEvents window_events = {
    .close = on_close,
    .focus = on_focus,
    .mouse_button = on_mouse_button,
    .mouse_moved = on_mouse_moved,
    .scroll = on_scroll,
    .key = on_key,
};

// a titled window that can go fullscreen in a space of its own; the game's frame is scaled to it at its aspect, with
// black bars, as Windows scaling does
static const HostWindowStyle window_style = {
    .titled = 1,
    .resizable = 1,
    .minimizable = 1,
    .fullscreen_space = 1,
    .scaled_drawable = 1,
    .first_click_only_activates = 1,
};

// called from the game thread; returns the window's CAMetalLayer (retained)
void *rt_cocoa_create_window(uint32_t hwnd, const char *title, int width, int height) {
    __block CAMetalLayer *layer = nil;
    char *title_copy = strdup(title ? title : "");
    dispatch_sync(dispatch_get_main_queue(), ^{
        Window *window = calloc(1, sizeof *window);
        window->hwnd = hwnd;
        window->host = host_window_new(0, 0, width, height, window_style, title_copy, &window_events, window);
        layer = (__bridge CAMetalLayer *)host_window_layer(window->host);
        layer.device = rt_metal_device();
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = NO;
        layer.maximumDrawableCount = 3;
        window->layer = (__bridge void *)layer;
        host_window_center(window->host);
        host_window_show(window->host, 1, 1);
        windows = realloc(windows, (size_t)(window_count + 1) * sizeof *windows);
        windows[window_count++] = window;
        layer.drawableSize = CGSizeMake(width, height);
    });
    free(title_copy);
    return (__bridge_retained void *)layer;
}

void rt_cocoa_set_size(uint32_t hwnd, int width, int height) {
    dispatch_async(dispatch_get_main_queue(), ^{
        Window *window = find_window(hwnd);
        if (!window)
            return;
        host_window_resize(window->host, width, height);
        ((__bridge CAMetalLayer *)window->layer).drawableSize = CGSizeMake(width, height);
    });
}

// fullscreen on/off (a fullscreen space; the layer scales the game's back buffer to the screen)
int rt_cocoa_set_fullscreen(uint32_t hwnd, int on) {
    dispatch_async(dispatch_get_main_queue(), ^{
        Window *window = find_window(hwnd);
        if (window)
            host_window_set_fullscreen(window->host, on);
    });
    return 1;
}
int rt_cocoa_is_fullscreen(uint32_t hwnd) {
    __block int fullscreen = 0;
    dispatch_sync(dispatch_get_main_queue(), ^{
        Window *window = find_window(hwnd);
        fullscreen = window && host_window_is_fullscreen(window->host);
    });
    return fullscreen;
}

void rt_cocoa_set_title(uint32_t hwnd, const char *title) {
    char *title_copy = strdup(title);
    dispatch_async(dispatch_get_main_queue(), ^{
        Window *window = find_window(hwnd);
        if (window)
            host_window_set_title(window->host, title_copy);
        free(title_copy);
    });
}

// the display's refresh rate (Hz): ProMotion Macs run at 120
int rt_cocoa_refresh_hz(void) {
    double hz = host_refresh_hz();
    return hz > 0 ? (int)hz : 60;
}
// ShowCursor's display counter: the cursor is hidden while it is below zero (Windows semantics)
int rt_cocoa_show_cursor(int show) {
    int count = __atomic_add_fetch(&cursor_count, show ? 1 : -1, __ATOMIC_SEQ_CST);
    dispatch_async(dispatch_get_main_queue(), ^{
        cursor_apply();
    });
    return count;
}
// exclusive fullscreen (D3D9 Windowed = FALSE): Windows draws no system cursor over the game there
void rt_cocoa_set_cursor_fullscreen(int on) {
    __atomic_store_n(&cursor_fullscreen, on, __ATOMIC_SEQ_CST);
    dispatch_async(dispatch_get_main_queue(), ^{
        cursor_apply();
    });
}
// SetCursor: NULL hides the cursor over the game (the usual way games hide it); any cursor shows it
void rt_cocoa_set_cursor_null(int null) {
    if (__atomic_exchange_n(&cursor_null, null, __ATOMIC_SEQ_CST) == null)
        return;
    dispatch_async(dispatch_get_main_queue(), ^{
        cursor_apply();
    });
}

void rt_cocoa_screen_size(int *width, int *height) {
    host_active_screen_points(width, height);
}
// the largest screen in pixels (Retina backing size): the desktop mode D3D-era games cap their mode lists at
void rt_cocoa_screen_pixels(int *width, int *height) {
    int largest_width, largest_height;
    host_largest_screen_pixels(&largest_width, &largest_height);
    if (!largest_width)
        rt_cocoa_screen_size(&largest_width, &largest_height);
    *width = largest_width;
    *height = largest_height;
}

// ---- automation, for scripted runs (benchmarks): RT_AUTOKEYS="<seconds>:<key>[,...]" presses keys at those times
// after launch, with the game window brought to the front. Keys: ret esc space up down left right, or a macOS key
// code number; key/ms holds it that long (default 150). Controller buttons (slot 0): a b x y start back pup pdown
// pleft pright. Some game dialogs only take keys that come from outside the process (System Events); a script can
// wait for the "[auto] saved data read" log line and send those itself.
static void autokey_internal(unsigned short code, int down);
// the window the game renders to (the one it reads messages for), else the first; NULL before any (main thread)
static Window *auto_window(void) {
    extern uint64_t rt_last_surface_hwnd;
    Window *window = rt_last_surface_hwnd ? find_window((uint32_t)rt_last_surface_hwnd) : NULL;
    if (window)
        return window;
    return window_count ? windows[0] : NULL;
}
// real key events, posted to this process (they take the normal keyboard path: AppKit -> the view -> DirectInput state
// and window messages); RT_AUTOKEYS_INTERNAL=1 injects into that path directly instead
static void autokey(unsigned short code, int down) {
    static int internal = -1;
    if (internal < 0)
        internal = getenv("RT_AUTOKEYS_INTERNAL") != NULL;
    if (down && auto_window())
        host_window_activate(auto_window()->host);   // games ignore keys while inactive
    if (internal) {
        autokey_internal(code, down);
        return;
    }
    if (!host_post_key(code, down))
        autokey_internal(code, down);
}
static void autokey_internal(unsigned short code, int down) {
    uint8_t dik = dik_of(code);
    uint8_t vk = vk_of(code);
    Window *window = auto_window();
    if (down && window)
        host_window_activate(window->host);   // games ignore keys while inactive: scripted runs take the focus
    if (dik)
        rt_dinput_key(dik, down);
    if (!vk || !window)
        return;
    rt_keys[vk] = (uint8_t)down;
    rt_post_message(window->hwnd, down ? WM_KEYDOWN : WM_KEYUP, vk,
                    KEY_REPEAT_COUNT_ONE | ((uint32_t)code << 16) | (down ? 0 : KEY_RELEASE_BITS));
}
static void autokeys_schedule(const char *keys);
// RT_AUTO_UNTIL_LOAD=<key>[/<seconds>]: press it every few seconds (default 2) until the game first reads its saved
// data (rt_auto_event("load"), steam32.c), then RT_AUTOKEYS_AFTER_LOAD runs with times relative to that moment:
// menus timed from an event in the game, not from launch.
static volatile int auto_loaded;
void rt_auto_event(const char *what) {
    if (strcmp(what, "load") || auto_loaded)
        return;
    auto_loaded = 1;
    const char *after_load = getenv("RT_AUTOKEYS_AFTER_LOAD");
    if (after_load || getenv("RT_AUTO_UNTIL_LOAD"))
        rt_log("[auto] saved data read");   // scripts can wait for this line
    if (after_load)
        dispatch_async(dispatch_get_main_queue(), ^{
            autokeys_schedule(after_load);
        });
}
static void auto_until_load(unsigned short code, double every) {
    if (auto_loaded)
        return;
    autokey(code, 1);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.15 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        autokey(code, 0);
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(every * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        auto_until_load(code, every);
    });
}
static void autokeys_start(void) {
    const char *until_load = getenv("RT_AUTO_UNTIL_LOAD");
    if (until_load) {
        double every = 2;
        const char *slash = strchr(until_load, '/');
        if (slash)
            every = atof(slash + 1);
        unsigned short code;
        if (!strncmp(until_load, "ret", 3))
            code = MAC_KEY_RETURN;
        else if (!strncmp(until_load, "space", 5))
            code = MAC_KEY_SPACE;
        else
            code = (unsigned short)atoi(until_load);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(5 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            auto_until_load(code, every);
        });
    }
    const char *keys = getenv("RT_AUTOKEYS");
    if (keys)
        autokeys_schedule(keys);
}
static void autokeys_schedule(const char *keys) {
    char *list = strdup(keys);
    char *save = NULL;
    for (char *entry = strtok_r(list, ",", &save); entry; entry = strtok_r(NULL, ",", &save)) {
        double at = atof(entry);
        char *name = strchr(entry, ':');
        if (!name)
            continue;
        name++;
        double hold = 0.15;
        char *slash = strchr(name, '/');
        if (slash) {   // key/ms: hold time
            *slash = 0;
            hold = atof(slash + 1) / 1000.0;
        }
        static const struct {
            const char *name;
            uint16_t button;   // XINPUT_GAMEPAD button bit
        } pad_buttons[] = { { "a", 0x1000 },  { "b", 0x2000 }, { "x", 0x4000 },  { "y", 0x8000 },  { "start", 0x10 },
                            { "back", 0x20 }, { "pup", 0x1 },  { "pdown", 0x2 }, { "pleft", 0x4 }, { "pright", 0x8 } };
        uint16_t pad_button = 0;
        for (unsigned i = 0; i < sizeof pad_buttons / sizeof *pad_buttons; i++)
            if (!strcmp(name, pad_buttons[i].name))
                pad_button = pad_buttons[i].button;
        if (pad_button) {   // controller buttons (misc.c: a virtual controller in slot 0)
            extern volatile uint16_t rt_auto_pad;
            extern int rt_auto_pad_on;
            rt_auto_pad_on = 1;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(at * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
                rt_auto_pad |= pad_button;
            });
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((at + hold) * NSEC_PER_SEC)),
                           dispatch_get_main_queue(), ^{
                               rt_auto_pad &= (uint16_t)~pad_button;
                           });
            continue;
        }
        unsigned short code = !strcmp(name, "ret")     ? MAC_KEY_RETURN
                              : !strcmp(name, "esc")   ? MAC_KEY_ESCAPE
                              : !strcmp(name, "space") ? MAC_KEY_SPACE
                              : !strcmp(name, "up")    ? MAC_KEY_UP
                              : !strcmp(name, "down")  ? MAC_KEY_DOWN
                              : !strcmp(name, "left")  ? MAC_KEY_LEFT
                              : !strcmp(name, "right") ? MAC_KEY_RIGHT
                                                       : (unsigned short)atoi(name);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(at * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            autokey(code, 1);
        });
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((at + hold) * NSEC_PER_SEC)),
                       dispatch_get_main_queue(), ^{
                           autokey(code, 0);
                       });
    }
    free(list);
}

// ---- app ----
// Quit (Cmd-Q) asks the game to close, as its window's close button does (WM_CLOSE), so it shuts down and saves the
// way it does on Windows; a second Quit while it hasn't exited ends the process.
static const HostApp app_setup = { .second_quit_ends = 1, .fullscreen_menu_item = 1 };
static void (*game_main)(void);
#define GAME_THREAD_STACK_SIZE (256u << 20)   // translated frames are large; the guest recurses deeply at load
static void *game_thread(void *unused) {
    (void)unused;
    game_main();
    return NULL;
}

void rt_cocoa_run(void (*main_function)(void)) {
    host_app_start(&app_setup);
    {   // controllers are known before the game first asks
        extern void gamepad_start(void);
        gamepad_start();
    }
    autokeys_start();
    game_main = main_function;
    pthread_t thread;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, GAME_THREAD_STACK_SIZE);
    pthread_create(&thread, &attributes, game_thread, NULL);
    host_app_run();
}

// display modes for a game's resolution list: every connected display's modes, in points and in pixels (Retina),
// as unique width x height pairs, smallest first; returns the count (at most max_count)
int rt_cocoa_display_modes(int *widths, int *heights, int max_count) {
    __block int count = 0;
    void (^add_mode)(int, int) = ^(int width, int height) {
        if (width < 640 || height < 480 || count >= max_count)
            return;
        for (int i = 0; i < count; i++)
            if (widths[i] == width && heights[i] == height)
                return;
        widths[count] = width;
        heights[count] = height;
        count++;
    };
    HostDisplay displays[16];
    int display_count = host_displays(displays, 16);
    int largest_width = 0;
    int largest_height = 0;
    for (int display = 0; display < display_count; display++) {
        for (int i = 0; i < displays[display].mode_count; i++) {
            HostDisplayMode mode = displays[display].modes[i];
            int pixel_width = (int)mode.pixel_width;
            int pixel_height = (int)mode.pixel_height;
            add_mode((int)mode.point_width, (int)mode.point_height);
            add_mode(pixel_width, pixel_height);
            if (pixel_width * pixel_height > largest_width * largest_height) {
                largest_width = pixel_width;
                largest_height = pixel_height;
            }
        }
        free(displays[display].modes);
    }
    // and the common 16:9 and 16:10 sizes that fit the largest display
    static const int common_sizes[][2] = {
        { 1280, 720 },  { 1366, 768 }, { 1600, 900 }, { 1920, 1080 }, { 2560, 1440 }, { 3200, 1800 },
        { 3840, 2160 }, { 1280, 800 }, { 1440, 900 }, { 1680, 1050 }, { 1920, 1200 }, { 2560, 1600 }
    };
    for (unsigned i = 0; i < sizeof common_sizes / sizeof *common_sizes; i++)
        if (common_sizes[i][0] <= largest_width && common_sizes[i][1] <= largest_height)
            add_mode(common_sizes[i][0], common_sizes[i][1]);
    for (int i = 1; i < count; i++)   // by area, then width
        for (int j = i; j > 0 && ((long)widths[j] * heights[j] < (long)widths[j - 1] * heights[j - 1] ||
                                  ((long)widths[j] * heights[j] == (long)widths[j - 1] * heights[j - 1] &&
                                   widths[j] < widths[j - 1]));
             j--) {
            int swap = widths[j];
            widths[j] = widths[j - 1];
            widths[j - 1] = swap;
            swap = heights[j];
            heights[j] = heights[j - 1];
            heights[j - 1] = swap;
        }
    return count;
}
