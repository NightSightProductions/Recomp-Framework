// The window system for win32 guests, on the host's windows (host/window.h): the host keeps the main thread, the
// guest's WinMain runs on a game thread. Windows the guest creates become host windows whose content is a
// CAMetalLayer (presented by the D3D9 layer). Keyboard and mouse events become WM_* messages and the key state
// GetAsyncKeyState reads.
//
// The opt-in window behaviours of rt_game.features (RT_F_CENTER_WINDOW, RT_F_PANEL_MODE, borderless fullscreen,
// the mouse grab, the Metal HUD) place windows on screens, switch display modes and look at the event being handled:
// host/screen.h. The layer is Metal's, as the renderer's (mtl_render.m) is.
#import <Foundation/Foundation.h>
#import <QuartzCore/CAMetalLayer.h>
#import <Metal/Metal.h>
#include <ctype.h>
#include <pthread.h>
#include <stdatomic.h>
#include <strings.h>
#include <unistd.h>
#include "rt32.h"
#include "host/display.h"
#include "host/mouse.h"
#include "host/process.h"
#include "host/screen.h"
#include "host/time.h"
#include "host/window.h"

void rt_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);

// RT_BACKGROUND=1: the game's window is shown, but neither focused nor brought forward (scripted runs)
static int rt_background(void) {
    static int background = -1;
    if (background < 0)
        background = getenv("RT_BACKGROUND") != NULL;
    return background;
}

// window messages
#define WM_ACTIVATE 0x0006
#define WM_CLOSE 0x0010
#define WM_SETCURSOR 0x0020
#define WM_KEYDOWN 0x0100
#define WM_KEYUP 0x0101
#define WM_CHAR 0x0102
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
#define VK_MENU 0x12
#define VK_LSHIFT 0xA0
#define VK_RSHIFT 0xA1
#define VK_LCONTROL 0xA2
#define VK_RCONTROL 0xA3
#define VK_LMENU 0xA4
#define VK_RMENU 0xA5
// DirectInput scan codes of the right-hand modifier keys
#define DIK_RSHIFT 0x36
#define DIK_RCONTROL 0x9D
#define DIK_RMENU 0xB8
// WM_KEYDOWN / WM_KEYUP lParam: repeat count 1, the scan code, bit 24 "extended", bit 30 "was down", bit 31 "going up"
#define KEY_REPEAT_COUNT_ONE 1u
#define KEY_EXTENDED (1u << 24)
#define KEY_WAS_DOWN (1u << 30)
#define KEY_RELEASE_BITS (3u << 30)
#define WHEEL_UNITS_PER_POINT 40   // DirectInput wheel movement (rt_mouse_dz) per point of scrolling
#define WHEEL_DELTA 120            // one notch of the wheel, as Windows reports it
#define WHEEL_POINTS_PER_NOTCH 10.0   // RT_F_WHEEL_NOTCHES: a trackpad's finger travel per notch
// macOS key codes the automation and the HUD keys name
#define MAC_KEY_H 4
#define MAC_KEY_U 32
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
void rt_dinput_mouse_move(int dx, int dy);
void rt_dinput_mouse_wheel(int dz);
void rt_dinput_mouse_button(int button, int down);
int rt_wnd_client_size(uint32_t hwnd, int *client_width, int *client_height);   // user32.c
void rt_user32_capture_lost(void);
int rt_mouse_dx;
int rt_mouse_dy;
int rt_mouse_dz;

static void hud_apply(CAMetalLayer *layer);
// Metal's performance HUD exists only in a process started with MTL_HUD_ENABLED=1 (Metal reads it when it loads, before
// any code of ours runs): without it, the program starts itself again with it set, once, before anything else happens.
// The HUD then stays hidden until Cmd+Shift+H (hud_apply). RT_NO_METAL_HUD=1 skips this.
// Built in only with METAL_HUD=1 (win32.mk: -DRT_METAL_HUD=1).
#if RT_METAL_HUD
__attribute__((constructor)) static void hud_env(int argc, char **argv) {
    (void)argc;
    if (getenv("MTL_HUD_ENABLED") || getenv("RT_NO_METAL_HUD"))
        return;
    // macOS 27: a HUD started this way stays on screen whatever developerHUDProperties says (Cmd+Shift+H cannot hide
    // it), so there it is started only when asked for (RT_METAL_HUD=1)
    if (@available(macOS 27.0, *)) {
        if (!getenv("RT_METAL_HUD"))
            return;
    }
    char path[4096];
    if (!host_executable_path(path, sizeof path))
        return;
    setenv("MTL_HUD_ENABLED", "1", 1);
    execv(path, argv);   // returns only on failure: carry on without the HUD
    unsetenv("MTL_HUD_ENABLED");
}
#endif
static int feat(uint32_t feature) {   // rt_game.features (rt32.h RT_F_*)
    return (rt_game.features & feature) != 0;
}
// mouse positions in GetClientRect coordinates rather than the drawable's pixels: set by d3d9_metal.cpp when it is the
// backend (and implied by RT_F_METALFX_PRESENT, which makes the drawable larger than the game's frame)
int rt_cocoa_client_coords;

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
    // borderless fullscreen (RT_BORDERLESS_FULLSCREEN): the window covers its screen (host_window_cover)
    int covers;
    int user_placed;   // the player has dragged the window (RT_F_CENTER_WINDOW stops centering)
    int refit;   // the display's mode is being put back: the kept frame again once it has been
} Window;

// the guest's windows, main thread only; they last until the game destroys them
static Window **windows;
static int window_count;

static Window *find_window(uint32_t hwnd) {
    for (int i = 0; i < window_count; i++)
        if (windows[i]->hwnd == hwnd)
            return windows[i];
    return NULL;
}
// the game's window that is this host window; NULL for any other (main thread)
static Window *find_window_of_host(HostWindow *host) {
    for (int i = 0; i < window_count; i++)
        if (windows[i]->host == host)
            return windows[i];
    return NULL;
}
// the game's main window: the first one made (the lowest handle)
static Window *first_window(void) {
    Window *first = NULL;
    for (int i = 0; i < window_count; i++)
        if (!first || windows[i]->hwnd < first->hwnd)
            first = windows[i];
    return first;
}

// ---- the cursor's state (the cursor itself is below) ----

static int cursor_count;   // ShowCursor's display counter
static int cursor_hidden;   // hidden on the host now
static int cursor_null;   // the game called SetCursor(NULL)
static int cursor_fullscreen;   // D3D exclusive fullscreen
static int cursor_exclusive;   // a DirectInput mouse acquired exclusively
static int cursor_grabbed;   // the pointer is parked and detached (cursor_grab)
static void cursor_apply(void);
// the game has hidden its cursor (play): user32 keeps its mouse capture then (see ReleaseCapture)
int rt_cocoa_mouse_grabbed(void) {
    return cursor_count < 0 || cursor_null || cursor_fullscreen || cursor_exclusive;
}

// ---- input ----

// RT_TRACE_KEYS=1: every key event as it arrives (Mac key code, modifiers, what the game gets) and what made the
// window leave or enter fullscreen.
static int trace_keys(void) {
    static int trace = -1;
    if (trace < 0)
        trace = getenv("RT_TRACE_KEYS") != NULL;
    return trace;
}
static char last_key[96];
static void note_key(const HostKey *host_key, const char *what) {
    uint32_t modifiers = host_key_modifiers();
    snprintf(last_key, sizeof last_key, "%s code %u%s%s%s%s%s", what, host_key->keycode,
             modifiers & HOST_MODIFIER_COMMAND ? " cmd" : "", modifiers & HOST_MODIFIER_CONTROL ? " ctrl" : "",
             modifiers & HOST_MODIFIER_OPTION ? " opt" : "", modifiers & HOST_MODIFIER_SHIFT ? " shift" : "",
             modifiers & HOST_MODIFIER_FUNCTION ? " fn" : "");
    if (trace_keys())
        rt_log("[keys] %s", last_key);
}

// Apple's Metal performance HUD (frame rate, frame time, GPU time, memory) on the game window, switched with
// Cmd+Shift+H (the game never sees that key); RT_METAL_HUD=1 starts with it on.
static int hud_on = -1;
static void hud_apply(CAMetalLayer *layer) {
    if (hud_on < 0)
        hud_on = getenv("RT_METAL_HUD") != NULL;
    // the HUD exists only when the app enables it (MetalHudEnabled in the Info.plist, win32.mk); this shows or hides it
    if (@available(macOS 13.0, *))
        layer.developerHUDProperties = hud_on ? @{ @"mode" : @"default" } : @{};
}
// Cmd+Shift+H (the HUD) and Cmd+Shift+U (MetalFX upscaling): 1 when the key was one of them
static int hud_key(Window *window, const HostKey *host_key) {
    if (host_key_modifiers() != (HOST_MODIFIER_COMMAND | HOST_MODIFIER_SHIFT))
        return 0;
    if (host_key->keycode == MAC_KEY_U) {
        extern int mtlr_fx_on;
        if (!host_key->repeat) {
            mtlr_fx_on = mtlr_fx_on == 0;
            rt_log("[cocoa] MetalFX upscaling %s", mtlr_fx_on ? "on" : "off");
        }
        return 1;
    }
    if (host_key->keycode != MAC_KEY_H)
        return 0;
    if (!host_key->repeat) {
        if (hud_on < 0)
            hud_on = getenv("RT_METAL_HUD") != NULL;
        hud_on = !hud_on;
        hud_apply((__bridge CAMetalLayer *)window->layer);
        rt_log("[cocoa] Metal HUD %s", hud_on ? "on" : "off");
    }
    return 1;
}

// RT_F2_WIN32_KEY_LPARAM: the left/right virtual keys too (GetKeyState(VK_LSHIFT) and friends)
static void set_sided_modifier(uint8_t vk, uint8_t dik, int down) {
    if (vk == VK_SHIFT)
        rt_keys[dik == DIK_RSHIFT ? VK_RSHIFT : VK_LSHIFT] = (uint8_t)down;
    else if (vk == VK_CONTROL)
        rt_keys[dik == DIK_RCONTROL ? VK_RCONTROL : VK_LCONTROL] = (uint8_t)down;
    else if (vk == VK_MENU)
        rt_keys[dik == DIK_RMENU ? VK_RMENU : VK_LMENU] = (uint8_t)down;
}
// WM_KEYDOWN / WM_KEYUP's lParam bits 16-24: the Mac key code, or with RT_F2_WIN32_KEY_LPARAM the Windows scan code
// (the DIK code is the set-1 scan code; codes >= 0x80 are "extended", bit 24). Games tell left from right
// Shift/Ctrl/Alt by it (Unreal: MapVirtualKey(scan, MAPVK_VSC_TO_VK_EX)); the Mac key code is wrong there (left Shift
// is 0x38, which is Alt's scan code)
static uint32_t key_scan_bits(uint16_t keycode, uint8_t dik) {
    if (!(rt_game.features2 & RT_F2_WIN32_KEY_LPARAM))
        return (uint32_t)keycode << 16;
    return ((uint32_t)(dik & 0x7F) << 16) | (dik & 0x80 ? KEY_EXTENDED : 0);
}
static void key(Window *window, uint16_t keycode, int down) {
    uint8_t dik = dik_of(keycode);
    if (dik)
        rt_dinput_key(dik, down);
    uint8_t vk = vk_of(keycode);
    if (!vk)
        return;
    int repeat = down && rt_keys[vk];
    rt_keys[vk] = (uint8_t)down;
    if (rt_game.features2 & RT_F2_WIN32_KEY_LPARAM)
        set_sided_modifier(vk, dik, down);
    uint32_t lparam = KEY_REPEAT_COUNT_ONE | key_scan_bits(keycode, dik) | (repeat ? KEY_WAS_DOWN : 0) |
                      (down ? 0 : KEY_RELEASE_BITS);
    rt_post_message(window->hwnd, down ? WM_KEYDOWN : WM_KEYUP, vk, lparam);
}
// typed text: Windows turns key presses into WM_CHAR (TranslateMessage); games read chat and text boxes from those
static void post_typed_text(Window *window, const HostKey *host_key) {
    for (int i = 0; i < host_key->text_length; i++) {
        uint16_t character = host_key->text[i];
        if (character == 0x7F)   // delete key -> backspace
            character = 8;
        else if (character == 3 || character == '\n')   // enter
            character = '\r';
        if (character >= 0xF700 && character <= 0xF8FF)   // arrows, function keys: no character
            continue;
        uint32_t lparam = KEY_REPEAT_COUNT_ONE | ((uint32_t)(dik_of(host_key->keycode) & 0x7F) << 16) |
                          (host_key->repeat ? KEY_WAS_DOWN : 0);
        rt_post_message(window->hwnd, WM_CHAR, character, lparam);
    }
}
static void key_pressed(Window *window, const HostKey *host_key) {
    note_key(host_key, host_key->repeat ? "down (repeat)" : "down");
    if (feat(RT_F_METAL_HUD) && hud_key(window, host_key))
        return;
    key(window, host_key->keycode, 1);
    if (!feat(RT_F_WM_CHAR) || (host_key_modifiers() & HOST_MODIFIER_COMMAND))
        return;
    post_typed_text(window, host_key);
}
static void on_key(void *context, const HostKey *host_key) {
    Window *window = context;
    if (!host_key->modifier) {
        if (host_key->down)
            key_pressed(window, host_key);
        else {
            note_key(host_key, "up");
            key(window, host_key->keycode, 0);
        }
        return;
    }
    note_key(host_key, "modifiers");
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

// The size mouse positions are given in: the window as the game knows it (GetClientRect) when the drawable isn't the
// game's frame (rt_cocoa_client_coords, RT_F_METALFX_PRESENT), else the drawable's. BLR's window stays 960x540 while it
// renders 1920x1080, and it clips the cursor to 0,0-960,540 every frame. Positions outside that (the parked pointer in
// the middle of 1920x1080 sat on its corner) made it drop mouse capture, throwing away clicks (silent shots) and
// freezing the menu pointer.
static CGSize client_size(Window *window) {
    CGSize size = ((__bridge CAMetalLayer *)window->layer).drawableSize;
    if (rt_cocoa_client_coords || feat(RT_F_METALFX_PRESENT)) {
        int client_width;
        int client_height;
        if (rt_wnd_client_size(window->hwnd, &client_width, &client_height))
            size = CGSizeMake(client_width, client_height);
    }
    return size;
}
// the mouse's position in client coordinates of that size
static void client_position(Window *window, const HostMouseState *state, CGSize client, int *x, int *y) {
    CGSize drawable = ((__bridge CAMetalLayer *)window->layer).drawableSize;
    // RT_F2_FIT_DRAWABLE: the host's position is in the fitted drawable's pixels (black bars outside it)
    if ((rt_game.features2 & RT_F2_FIT_DRAWABLE) && drawable.width > 0 && drawable.height > 0) {
        *x = (int)floor(state->x * client.width / drawable.width);
        *y = (int)floor(state->y * client.height / drawable.height);
        return;
    }
    if (CGSizeEqualToSize(client, drawable)) {   // the host's position is in the drawable's pixels
        *x = state->x;
        *y = state->y;
        return;
    }
    double x_fraction;
    double y_fraction;
    if (host_event_position(window->host, &x_fraction, &y_fraction)) {
        *x = (int)(x_fraction * client.width);
        *y = (int)(y_fraction * client.height);
        return;
    }
    // no event of the window's (the studio's input, RT_EMBED): the host's position, scaled
    *x = drawable.width > 0 ? (int)(state->x * client.width / drawable.width) : state->x;
    *y = drawable.height > 0 ? (int)(state->y * client.height / drawable.height) : state->y;
}
// The Mac pointer is parked in the middle of the window while grabbed: the game's pointer (menus) follows the mouse's
// movement instead, kept inside the window. Before, it stayed in the middle: a dead menu.
static void follow_movement(Window *window, CGSize client, double dx_points, double dy_points) {
    double width;
    double height;
    host_window_content_points(window->host, &width, &height);
    double scale_x = client.width / (width > 0 ? width : 1);
    double scale_y = client.height / (height > 0 ? height : 1);
    rt_mouse_x = (int)fmin(fmax(rt_mouse_x + dx_points * scale_x, 0), client.width - 1);
    rt_mouse_y = (int)fmin(fmax(rt_mouse_y + dy_points * scale_y, 0), client.height - 1);
}
static void mouse(Window *window, const HostMouseState *state, uint32_t message, double dx_points, double dy_points) {
    CGSize client = client_size(window);
    if (cursor_grabbed) {
        if (message == WM_MOUSEMOVE)
            follow_movement(window, client, dx_points, dy_points);
    } else
        client_position(window, state, client, &rt_mouse_x, &rt_mouse_y);
    // Windows sends WM_SETCURSOR (HTCLIENT, the mouse message) first: games hide the cursor there with SetCursor(NULL)
    rt_post_message(window->hwnd, WM_SETCURSOR, window->hwnd, HTCLIENT | (message << 16));
    rt_post_message(window->hwnd, message, 0, (uint32_t)(rt_mouse_x & 0xFFFF) | ((uint32_t)rt_mouse_y << 16));
}
// plain motion and left-button drags count as motion, with RT_F2_DRAG_MOTION every button's drags
static void on_mouse_moved(void *context, double dx_points, double dy_points, const HostMouseState *state) {
    if (!(rt_game.features2 & RT_F2_DRAG_MOTION) && state->drag > 0)
        return;   // only plain motion and left-button drags count
    Window *window = context;
    // RT_F_MOUSE_PIXEL_DELTAS: deltas in the game's pixels (AppKit's are in points: x2 on a Retina screen), rounded at
    // any scale (on a 1x screen too: truncating drops slow, fractional moves)
    int pixel_deltas = feat(RT_F_MOUSE_PIXEL_DELTAS);
    double backing_scale = host_window_backing_scale(window->host);
    double scale = pixel_deltas && backing_scale > 0 ? backing_scale : 1;
    int dx = pixel_deltas ? (int)lround(dx_points * scale) : (int)dx_points;
    int dy = pixel_deltas ? (int)lround(dy_points * scale) : (int)dy_points;
    __atomic_add_fetch(&rt_mouse_dx, dx, __ATOMIC_RELAXED);
    __atomic_add_fetch(&rt_mouse_dy, dy, __ATOMIC_RELAXED);
    rt_dinput_mouse_move(dx, dy);
    mouse(window, state, WM_MOUSEMOVE, dx_points, dy_points);
}
// RT_F_WHEEL_NOTCHES: the notches a scroll event makes. A wheel mouse: one notch per click (macOS accelerates its
// deltas: scaled, a quick spin was hundreds of notches). A trackpad or Magic Mouse: a notch per 10 points of finger
// travel, and no inertia (its momentum events kept zooming Fallout: New Vegas's map after the fingers lifted, and
// bounced back at the end). The direction is the system's (natural scrolling included).
static int wheel_notches(double dy_points, int precise) {
    static double accumulated;
    int phase = host_event_scroll_phase();
    if (phase == HOST_SCROLL_MOMENTUM)
        return 0;
    if (phase == HOST_SCROLL_BEGAN)
        accumulated = 0;
    if (!precise)
        return dy_points > 0 ? 1 : dy_points < 0 ? -1 : 0;
    if ((dy_points > 0 && accumulated < 0) || (dy_points < 0 && accumulated > 0))
        accumulated = 0;   // reversed: start over
    accumulated += dy_points;
    int notches = (int)(accumulated / WHEEL_POINTS_PER_NOTCH);
    accumulated -= notches * WHEEL_POINTS_PER_NOTCH;
    return notches;
}
static void on_scroll(void *context, double dy_points, int precise, const HostMouseState *state) {
    if (!feat(RT_F_WHEEL_NOTCHES)) {   // the old continuous scaling
        int dz = (int)(dy_points * WHEEL_UNITS_PER_POINT);
        __atomic_add_fetch(&rt_mouse_dz, dz, __ATOMIC_RELAXED);
        if (dz)
            rt_dinput_mouse_wheel(dz);
        return;
    }
    int notches = wheel_notches(dy_points, precise);
    if (!notches)
        return;
    int dz = notches * WHEEL_DELTA;
    __atomic_add_fetch(&rt_mouse_dz, dz, __ATOMIC_RELAXED);
    rt_dinput_mouse_wheel(dz);
}
static void on_mouse_button(void *context, int button, int down, const HostMouseState *state) {
    if (button == 0) {
        if (down && feat(RT_F_MOUSE_GRAB) && !cursor_grabbed)
            cursor_apply();
        rt_keys[VK_LBUTTON] = (uint8_t)down;
        rt_dinput_mouse_button(0, down);
        mouse(context, state, down ? WM_LBUTTONDOWN : WM_LBUTTONUP, 0, 0);
    } else if (button == 1) {
        rt_keys[VK_RBUTTON] = (uint8_t)down;
        rt_dinput_mouse_button(1, down);
        mouse(context, state, down ? WM_RBUTTONDOWN : WM_RBUTTONUP, 0, 0);
    }
}

// ---- the cursor ----

// While the game hides the cursor it steers by mouse movement alone (its own pointer in menus, the camera in play):
// the Mac pointer is parked in the middle of the game window and detached from the mouse, so it cannot wander out
// of the window and click another app. Movement deltas still arrive. RT_NO_MOUSE_GRAB=1 turns this off.
// a visible game window of the active app, for a grab before one is key
static Window *visible_game_window(void) {
    if (!host_app_is_active())
        return NULL;
    for (int i = 0; i < window_count; i++)
        if (host_window_on_screen(windows[i]->host))
            return windows[i];
    return NULL;
}
// the game's window that is the key window; NULL when another is (or none)
static Window *key_game_window(void) {
    for (int i = 0; i < window_count; i++)
        if (host_window_is_key(windows[i]->host))
            return windows[i];
    return NULL;
}
static void cursor_grab(int on) {
    static int off = -1;
    if (off < 0)
        off = getenv("RT_NO_MOUSE_GRAB") != NULL || !feat(RT_F_MOUSE_GRAB);
    if (off)
        return;
    Window *window = key_game_window();
    if (on && !window) {   // not key (yet)
        window = visible_game_window();
        if (!window)
            on = 0;
    }
    int key_window_ours = window != NULL;   // the visible window it falls back to counts as ours too
    if (on == cursor_grabbed)
        return;
    cursor_grabbed = on;
    if (getenv("RT_TRACE_KEYS"))
        rt_log("[cocoa] mouse %s (cursor shown by the game: %d, key window ours: %d, app active: %d)",
               on ? "grabbed" : "released", cursor_count >= 0 && !cursor_null, key_window_ours,
               host_app_is_active());
    if (!on) {
        host_mouse_follow(1);
        rt_user32_capture_lost();
        return;
    }
    double middle_x;
    double middle_y;
    host_window_content_middle(window->host, &middle_x, &middle_y);
    host_mouse_warp(middle_x, middle_y);
    host_mouse_follow(0);
}
static void cursor_apply(void) {   // main thread: hidden while the game hides it (ShowCursor < 0 or SetCursor(NULL))
    int hide = (cursor_count < 0 || cursor_null || cursor_fullscreen || cursor_exclusive) && host_app_is_active();
    if (hide && !cursor_hidden) {
        host_cursor_show(0);
        cursor_hidden = 1;
    } else if (!hide && cursor_hidden) {
        host_cursor_show(1);
        cursor_hidden = 0;
    }
    cursor_grab(cursor_hidden);
}

// ---- windows ----

static void panel_mode_enter(uint32_t display);
static int panel_mode_leave(void);
static void screen_info(Window *window);
static void layer_report(Window *window, const char *when);

static void on_close(void *context) {
    Window *window = context;
    rt_post_message(window->hwnd, WM_CLOSE, 0, 0);
}
// RT_F_CENTER_WINDOW: made key by a click on the title bar (the player is about to drag the window). Grabbing then
// parked the pointer in the middle of the window and detached it while AppKit was dragging, so the window jumped and
// slid off the screen. The first click in the game's view grabs it (on_mouse_button).
static int title_bar_click(Window *window) {
    return feat(RT_F_CENTER_WINDOW) && host_event_is_title_bar_press(window->host);
}
static void focus_lost(Window *window) {
    if (getenv("RT_TRACE_KEYS")) {
        char frontmost[128];
        host_frontmost_app_name(frontmost, sizeof frontmost);
        rt_log("[cocoa] game window lost focus (now in front: %s)", frontmost);
    }
    if (cursor_hidden) {   // the cursor comes back over other apps
        host_cursor_show(1);
        cursor_hidden = 0;
    }
    cursor_grab(0);
    if (feat(RT_F_MOUSE_GRAB))
        rt_user32_capture_lost();
    // keys are released, but the game is not told it was deactivated unless RT_SEND_DEACTIVATE is set
    // (RT_F_NO_DEACTIVATE): a fullscreen Direct3D 9 game (Unreal Engine 3) answers WM_ACTIVATE(inactive) by minimizing
    // and suspending its render thread until the device comes back, which never happens here (the Mac window keeps
    // rendering in the background)
    memset(rt_keys, 0, sizeof rt_keys);
    static int send = -1;
    if (send < 0)
        send = getenv("RT_SEND_DEACTIVATE") != NULL || !feat(RT_F_NO_DEACTIVATE);
    if (send)
        rt_post_message(window->hwnd, WM_ACTIVATE, WA_INACTIVE, 0);
}
static void on_focus(void *context, int focused) {
    Window *window = context;
    if (!focused) {
        focus_lost(window);
        return;
    }
    if (!title_bar_click(window))
        cursor_apply();
    rt_post_message(window->hwnd, WM_ACTIVATE, WA_ACTIVE, 0);
}
static const HostWindowEvents window_events = {
    .close = on_close,
    .focus = on_focus,
    .mouse_button = on_mouse_button,
    .mouse_moved = on_mouse_moved,
    .scroll = on_scroll,
    .key = on_key,
};

static void layer_report(Window *window, const char *when) {
    char window_text[512];
    char layer_text[512];
    host_window_describe(window->host, window_text, sizeof window_text);
    host_layer_describe(window->layer, layer_text, sizeof layer_text);
    rt_log("[cocoa] %s: %s; %s; fullscreen %d", when, window_text, layer_text,
           host_window_is_fullscreen(window->host));
}

// The game's window comes to the front of every app's windows, and the app becomes the active one
// (RT_F_BRING_FORWARD). A request to activate can be turned down when another app is in front (an app started from
// the Finder whose first window, the settings window, has closed since): the window is ordered front regardless, and
// the request is made again for a few seconds while the app is still not active.
#define BRING_FORWARD_RETRIES 4
#define BRING_FORWARD_RETRY_SECONDS 0.6
static void bring_forward(Window *window) {
    HostWindow *host = window->host;
    host_window_bring_forward(host);
    for (int retry = 1; retry <= BRING_FORWARD_RETRIES; retry++) {
        int64_t delay = (int64_t)(retry * BRING_FORWARD_RETRY_SECONDS * NSEC_PER_SEC);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay), dispatch_get_main_queue(), ^{
            if (!find_window_of_host(host) || host_window_in_front(host))
                return;
            rt_log("[cocoa] the game's window is not in front yet (app active %d, key %d): asking again",
                   host_app_is_active(), host_window_is_key(host));
            host_window_bring_forward(host);
        });
    }
}
// Fullscreen is macOS's own (a fullscreen space) unless RT_BORDERLESS_FULLSCREEN is set: then the window loses its
// frame and covers the screen instead, with the Dock and the menu bar hidden. macOS turns Game Mode on for a game app
// in a fullscreen space, and then holds it to the display's refresh rate even with display sync off; a window covering
// the screen is not a fullscreen space.
static int borderless_fullscreen(void) {
    static int borderless = -1;
    if (borderless < 0)
        borderless = getenv("RT_BORDERLESS_FULLSCREEN") != NULL;
    return borderless;
}
static int window_is_fullscreen(Window *window) {
    return window && (host_window_is_fullscreen(window->host) || window->covers);
}

// ---- the panel's own pixels (RT_F_PANEL_MODE).
// A scaled display mode draws the desktop at more (or fewer) pixels than the panel has and resizes the result for it: a
// 3840x2160 panel at "looks like 2560x1440" is drawn at 5120x2880 and shrunk to 3840x2160. Every frame of a game there
// is resized once by the compositor, and the window server can't hand it to the display directly (Metal's HUD reads
// "Composited"; no variable refresh). Windows' exclusive fullscreen changes the display's mode to the game's; here,
// fullscreen switches a display in a scaled mode to the mode with its panel's own pixels, at the same refresh rate and
// HiDPI scale, until fullscreen ends (host_display_use_panel_pixels). The change is made for this process only: macOS
// puts the player's mode back when the game quits, crashes included.
static int panel_mode_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *env = getenv("RT_PANEL_MODE");
        on = env && *env ? *env != '0' : feat(RT_F_PANEL_MODE);
    }
    return on;
}
static uint32_t panel_switched;   // the display switched, 0 when none
static void panel_mode_enter(uint32_t display) {
    if (!panel_mode_on() || panel_switched || !display)
        return;
    HostPanelSwitch report;
    int result = host_display_use_panel_pixels(display, &report);
    if (result == 0)
        return;
    if (result < 0) {
        rt_log("[cocoa] display %u: the mode switch failed (%d)", display, report.error);
        return;
    }
    rt_log("[cocoa] display %u: mode %dx%d (%dx%d pixels, %.0f Hz); the panel is %dx%d: switched to %dx%d (%dx%d "
           "pixels, %.0f Hz)",
           display, report.width, report.height, report.pixel_width, report.pixel_height, report.refresh_hz,
           report.panel_width, report.panel_height, report.new_width, report.new_height, report.panel_width,
           report.panel_height, report.new_refresh_hz);
    panel_switched = display;
}
#define MAX_SCREENS 16
// the display named name (HostScreen.name); 0 when none of that name is connected
static uint32_t display_named(const char *name) {
    HostScreen screens[MAX_SCREENS];
    int count = host_screens(screens, MAX_SCREENS);
    for (int i = 0; i < count; i++)
        if (!strcmp(screens[i].name, name))
            return screens[i].id;
    return 0;
}
// RT_DISPLAY=<name> (as macOS's Displays settings show it): the display the game's window opens on and goes fullscreen
// on. Unset, or no display of that name connected: 0, the one the player is using. (A settings window can offer the
// connected displays by name.)
static uint32_t chosen_display(void) {
    const char *env = getenv("RT_DISPLAY");
    if (!env || !*env)
        return 0;
    uint32_t display = display_named(env);
    static int warned;
    if (!display && !warned++)
        rt_log("[cocoa] RT_DISPLAY: no display named \"%s\" is connected", env);
    return display;
}
static uint32_t fullscreen_display(Window *window) {
    uint32_t chosen = chosen_display();
    return chosen ? chosen : host_window_display(window->host);
}
// back to the player's own mode; 1 when it had been switched
static int panel_mode_leave(void) {
    if (!panel_switched)
        return 0;
    rt_log("[cocoa] display %u: back to its own mode", panel_switched);
    panel_switched = 0;
    host_displays_restore_modes();
    return 1;
}
// the game window's screen, for mtl_render's present size: its backing scale, and its panel's pixels per backing pixel
// (below 1 on a scaled mode drawn larger than the panel)
float rt_cocoa_win_scale;
float rt_cocoa_panel_ratio = 1;
// the screen of the display, 0 when it isn't connected
static int find_screen(uint32_t display, HostScreen *found) {
    HostScreen screens[MAX_SCREENS];
    int count = host_screens(screens, MAX_SCREENS);
    for (int i = 0; i < count; i++)
        if (screens[i].id == display) {
            *found = screens[i];
            return 1;
        }
    return 0;
}
static void screen_info(Window *window) {
    uint32_t display = host_window_display(window->host);
    HostScreen screen;
    if (!display || !find_screen(display, &screen))
        return;
    int panel_width;
    int panel_height;
    double backing_width = screen.backing_width;
    float ratio = 1;
    if (host_display_panel_pixels(display, &panel_width, &panel_height) && backing_width > 0)
        ratio = (float)(panel_width / backing_width);
    rt_cocoa_win_scale = (float)screen.backing_scale;
    rt_cocoa_panel_ratio = ratio < 1 ? ratio : 1;
}

// a drag of the title bar (not a move the runtime made): the player has placed the window, and it stays there
static void window_will_move(Window *window) {
    if (!feat(RT_F_CENTER_WINDOW) || window_is_fullscreen(window))
        return;
    if (!host_event_is_left_drag())
        return;
    window->user_placed = 1;
    if (cursor_grabbed)
        cursor_grab(0);   // the pointer moves with the drag (a click in the view grabs it again)
}

// Track macOS fullscreen space transitions so the Metal renderer avoids mutating CAMetalLayer or presenting drawables
// mid-animation (which can detach the swapchain from VSync on macOS 15 and leave a black screen).
#define FULLSCREEN_TRANSITION_TIMEOUT_NS (3000000000ULL)
static atomic_int fullscreen_transitioning;
static atomic_int fullscreen_generation;
static atomic_uint_least64_t fullscreen_transition_start_ns;

static void fullscreen_transition_begin(void) {
    atomic_store(&fullscreen_transition_start_ns, host_uptime_ns());
    atomic_store(&fullscreen_transitioning, 1);
}
static void fullscreen_transition_end(int bump_generation) {
    atomic_store(&fullscreen_transitioning, 0);
    if (bump_generation)
        atomic_fetch_add(&fullscreen_generation, 1);
}
int rt_cocoa_fullscreen_transitioning(void) {
    if (!atomic_load(&fullscreen_transitioning))
        return 0;
    if (host_uptime_ns() - atomic_load(&fullscreen_transition_start_ns) > FULLSCREEN_TRANSITION_TIMEOUT_NS) {
        atomic_store(&fullscreen_transitioning, 0);
        return 0;
    }
    return 1;
}
int rt_cocoa_fullscreen_generation(void) {
    return atomic_load(&fullscreen_generation);
}

// What happens to the game's windows (host_windows_notify), as it happens
static void on_entering_fullscreen(HostWindow *host) {
    if (!find_window_of_host(host))
        return;
    fullscreen_transition_begin();
}
static void on_entered_fullscreen(HostWindow *host) {
    Window *window = find_window_of_host(host);
    if (!window)
        return;
    layer_report(window, "entered fullscreen");
    panel_mode_enter(host_window_display(host));
    fullscreen_transition_end(1);
    if (!rt_background() && feat(RT_F_BRING_FORWARD))
        bring_forward(window);
}
static void on_leaving_fullscreen(HostWindow *host) {
    if (!find_window_of_host(host))
        return;
    fullscreen_transition_begin();
    rt_log("[cocoa] leaving fullscreen; last key event: %s", last_key);
    panel_mode_leave();
}
static void on_left_fullscreen(HostWindow *host) {
    Window *window = find_window_of_host(host);
    if (!window)
        return;
    layer_report(window, "left fullscreen");
    rt_log("[cocoa] left fullscreen; last key event: %s", last_key);
    fullscreen_transition_end(1);
}
static void on_changed_display(HostWindow *host) {
    Window *window = find_window_of_host(host);
    if (window)
        screen_info(window);
}
static void on_will_move(HostWindow *host) {
    Window *window = find_window_of_host(host);
    if (window)
        window_will_move(window);
}
static void screens_changed(void);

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

static void setup_layer(CAMetalLayer *layer) {
    if (feat(RT_F_METAL_HUD))
        hud_apply(layer);
    layer.device = rt_metal_device();
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    // the game's colors are sRGB (D3D9-era content): tagged so, macOS converts them for the display. Untagged, they
    // were taken as the display's own color space: on a wide-gamut (P3, HDR) display, oversaturated
    if (feat(RT_F_SRGB_LAYER))
        host_layer_tag_srgb((__bridge void *)layer);
    // Direct-to-Display fullscreen scanout expects an opaque Metal layer.
    layer.opaque = YES;
    layer.framebufferOnly = NO;
    layer.maximumDrawableCount = 3;
}
// placed (RT_DISPLAY's screen, RT_F_CENTER_WINDOW, or the host's place) and shown
static void show_new_window(Window *window) {
    uint32_t chosen = chosen_display();   // RT_DISPLAY
    if (chosen)
        host_window_center_on(window->host, chosen);
    else if (feat(RT_F_CENTER_WINDOW))
        host_window_center_on(window->host, 0);
    else
        host_window_center(window->host);
    if (rt_background()) {   // RT_BACKGROUND=1: shown, but neither focused nor brought forward (scripted runs)
        host_window_show_inactive(window->host);
        rt_post_message(window->hwnd, WM_ACTIVATE, WA_ACTIVE, 0);   // the game runs as if it had the focus
        return;
    }
    host_window_show(window->host, 1, 1);
    if (feat(RT_F_BRING_FORWARD))
        bring_forward(window);
}

// called from the game thread; returns the window's CAMetalLayer (retained)
void *rt_cocoa_create_window(uint32_t hwnd, const char *title, int width, int height) {
    __block CAMetalLayer *layer = nil;
    char *title_copy = strdup(title ? title : "");
    dispatch_sync(dispatch_get_main_queue(), ^{
        Window *window = calloc(1, sizeof *window);
        window->hwnd = hwnd;
        HostWindowStyle style = window_style;
        style.fitted_drawable = (rt_game.features2 & RT_F2_FIT_DRAWABLE) != 0;
        window->host = host_window_new(0, 0, width, height, style, title_copy, &window_events, window);
        layer = (__bridge CAMetalLayer *)host_window_layer(window->host);
        setup_layer(layer);
        window->layer = (__bridge void *)layer;
        show_new_window(window);
        windows = realloc(windows, (size_t)(window_count + 1) * sizeof *windows);
        windows[window_count++] = window;
        screen_info(window);
        layer.drawableSize = CGSizeMake(width, height);
    });
    free(title_copy);
    return (__bridge_retained void *)layer;
}

// the game's main window: key again when another window goes away
static void focus_main(void) {
    Window *window = first_window();
    if (!window || rt_background())
        return;
    int minimized;
    int zoomed;
    int visible;
    host_window_state(window->host, &minimized, &zoomed, &visible);
    if (visible)
        host_window_make_key(window->host);
}
void rt_cocoa_set_visible(uint32_t hwnd, int visible) {
    dispatch_async(dispatch_get_main_queue(), ^{
        Window *window = find_window(hwnd);
        if (!window)
            return;
        host_window_show(window->host, visible, 0);
        if (!visible)
            focus_main();
    });
}
void rt_cocoa_close_window(uint32_t hwnd) {
    dispatch_async(dispatch_get_main_queue(), ^{
        Window *window = find_window(hwnd);
        if (!window)
            return;
        for (int i = 0; i < window_count; i++)
            if (windows[i] == window) {   // the others keep their order (auto_window falls back to the first)
                memmove(&windows[i], &windows[i + 1], (size_t)(window_count - i - 1) * sizeof *windows);
                window_count--;
                break;
            }
        host_window_free(window->host);
        free(window);
        focus_main();
    });
}

// the pixel size of what a window's layer shows (its drawable): the size the presenter must fill. On a Retina screen
// this is twice the window's point size, and in macOS fullscreen it is not the size the game gave its window.
int rt_cocoa_drawable_size(void *layer, int *width, int *height) {
    if (!layer)
        return 0;
    CGSize drawable = ((__bridge CAMetalLayer *)layer).drawableSize;
    if (drawable.width < 1 || drawable.height < 1)
        return 0;
    *width = (int)drawable.width;
    *height = (int)drawable.height;
    return 1;
}

// Larger than the screen (FNV at iSize 3840x2160 on a 2560x1440 screen): AppKit cut the window's height to the screen
// and kept its width, and the game's picture, scaled to fit that wide strip, sat in its middle, its left a black band
// and its right off the screen. The window is scaled down to fit instead, the game's shape kept (the back buffer keeps
// its size; the layer scales it).
void rt_cocoa_set_size(uint32_t hwnd, int width, int height) {
    dispatch_async(dispatch_get_main_queue(), ^{
        Window *window = find_window(hwnd);
        if (!window)
            return;
        // RT_F_CENTER_WINDOW: the game sizes its window after making it (FNV: to iSize W/H). A larger window grew past
        // the edge of its screen (and AppKit could count it on another screen), its title bar out of reach: centered
        // again instead, or (once the player has moved it) its top left kept.
        int place = feat(RT_F_CENTER_WINDOW) && !window_is_fullscreen(window);
        double left;
        double top;
        host_window_top_left(window->host, &left, &top);
        uint32_t display = host_window_display(window->host);   // before the resize (it can move it to another's count)
        double fitted_width = width;
        double fitted_height = height;
        if (place)
            host_window_fit_size(window->host, display, &fitted_width, &fitted_height);
        host_window_resize(window->host, (int)fitted_width, (int)fitted_height);
        if (place && !window->user_placed)
            host_window_center_on(window->host, display);
        else if (place) {
            host_window_set_top_left(window->host, left, top);
            host_window_keep_title_bar_reachable(window->host);
        }
        ((__bridge CAMetalLayer *)window->layer).drawableSize = CGSizeMake(width, height);
    });
}

// Borderless fullscreen (RT_BORDERLESS_FULLSCREEN): the window loses its frame and covers its screen
// (host_window_cover: host_window_place_covering covers the main screen only and letterboxes the view rather than the
// layer). (A window without a title bar takes the keyboard: the host's window says it can.)
static void cover_screen(Window *window) {
    rt_log("[cocoa] the game asks for fullscreen on: the window covers the screen (borderless)");
    window->covers = 1;
    uint32_t display = fullscreen_display(window);
    panel_mode_enter(display);   // the window is fitted to the screen again once its mode has changed
    host_window_cover(window->host, display);
    if (!rt_background())
        bring_forward(window);
}
static void uncover_screen(Window *window) {
    rt_log("[cocoa] the game asks for fullscreen off: the window gets its frame back");
    window->covers = 0;
    window->refit = panel_mode_leave();   // and the kept frame set again once the mode is back
    host_window_end_cover(window->host);
}
// a display's mode changed (RT_F_PANEL_MODE switching it, or the player): a borderless fullscreen window covers its
// screen again, one leaving it gets its frame back, and the present size follows (screen_info)
static void screens_changed(void) {
    for (int i = 0; i < window_count; i++) {
        Window *window = windows[i];
        if (window->covers)
            host_window_cover_again(window->host);
        else if (window->refit) {
            window->refit = 0;
            host_window_restore_kept_frame(window->host);
        }
        screen_info(window);
    }
}

// fullscreen on/off (a fullscreen space; the layer scales the game's back buffer to the screen)
int rt_cocoa_set_fullscreen(uint32_t hwnd, int on) {
    dispatch_async(dispatch_get_main_queue(), ^{
        Window *window = find_window(hwnd);
        if (!window)
            return;
        if (borderless_fullscreen() && !host_window_is_fullscreen(window->host)) {
            if (on && !window->covers)
                cover_screen(window);
            else if (!on && window->covers)
                uncover_screen(window);
            return;
        }
        if (host_window_is_fullscreen(window->host) == (on != 0))
            return;
        if (rt_verbose)
            rt_log("[cocoa] the game asks for fullscreen %s (last key event: %s)", on ? "on" : "off", last_key);
        // centred on that display, no larger than it, before macOS fullscreen takes it there
        if (on && (rt_game.features2 & RT_F2_FULLSCREEN_ON_DISPLAY))
            host_window_move_to_display(window->host, fullscreen_display(window));
        fullscreen_transition_begin();
        host_window_set_fullscreen(window->host, on);
    });
    return 1;
}
int rt_cocoa_is_fullscreen(uint32_t hwnd) {
    __block int fullscreen = 0;
    dispatch_sync(dispatch_get_main_queue(), ^{
        fullscreen = window_is_fullscreen(find_window(hwnd));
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
int rt_cocoa_cursor_count(void) {
    return __atomic_load_n(&cursor_count, __ATOMIC_SEQ_CST);
}
int rt_cocoa_show_cursor(int show) {
    int count = __atomic_add_fetch(&cursor_count, show ? 1 : -1, __ATOMIC_SEQ_CST);
    if (getenv("RT_TRACE_KEYS"))
        rt_log("[user32] ShowCursor(%d): count %d", show, count);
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
// a DirectInput mouse acquired in exclusive mode: Windows hides the system cursor (the game draws its own, e.g.
// Fallout: New Vegas's menus)
void rt_cocoa_set_cursor_exclusive(int on) {
    if (__atomic_exchange_n(&cursor_exclusive, on, __ATOMIC_SEQ_CST) == on)
        return;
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
// The display named name, or the largest, in pixels, with RT_F_PANEL_MODE at its panel's own pixels (fullscreen runs
// there, whatever the desktop's scaled mode). Any thread.
static void named_screen_pixels(const char *name, int *width, int *height) {
    HostScreen screens[MAX_SCREENS];
    int count = host_screens(screens, MAX_SCREENS);
    int first = 0;   // the screens looked at: all of them, or only the one named name
    for (int i = 0; i < count; i++)
        if (name && *name && !strcmp(screens[i].name, name)) {
            first = i;
            count = i + 1;
        }
    int best_width = 0;
    int best_height = 0;
    for (int i = first; i < count; i++) {
        int screen_width = screens[i].backing_width;
        int screen_height = screens[i].backing_height;
        int panel_width;
        int panel_height;
        if (panel_mode_on() && host_display_panel_pixels(screens[i].id, &panel_width, &panel_height)) {
            screen_width = panel_width;
            screen_height = panel_height;
        }
        if ((long)screen_width * screen_height > (long)best_width * best_height) {
            best_width = screen_width;
            best_height = screen_height;
        }
    }
    *width = best_width;
    *height = best_height;
}
// a screen's size in pixels (Retina backing size; with RT_F_PANEL_MODE the panel's own): the desktop mode D3D-era games
// cap their mode lists at. The display named name (HostScreen.name); NULL or not connected: the largest
void rt_cocoa_screen_pixels_of(const char *name, int *width, int *height) {
    int found_width;
    int found_height;
    if ((name && *name) || panel_mode_on())
        named_screen_pixels(name, &found_width, &found_height);
    else
        host_largest_screen_pixels(&found_width, &found_height);
    if (!found_width)
        rt_cocoa_screen_size(&found_width, &found_height);
    *width = found_width;
    *height = found_height;
}
// the one RT_DISPLAY names, else the largest
void rt_cocoa_screen_pixels(int *width, int *height) {
    rt_cocoa_screen_pixels_of(getenv("RT_DISPLAY"), width, height);
}

// ---- automation, for scripted runs (benchmarks): RT_AUTOKEYS="<seconds>:<key>[,...]" presses keys at those times
// after launch, with the game window brought to the front. Keys: ret esc space up down left right, or a macOS key
// code number; key/ms holds it that long (default 150). Controller buttons (slot 0): a b x y start back pup pdown
// pleft pright. Some game dialogs only take keys that come from outside the process (System Events); a script can
// wait for the "[auto] saved data read" log line and send those itself. RT_BACKGROUND=1: the window isn't brought
// to the front.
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
    if (down && !rt_background() && auto_window())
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
    if (down && !rt_background() && window)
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
static void automouse_schedule(const char *moves);
static void *command_thread(void *unused);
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
    const char *moves = getenv("RT_AUTOMOUSE");
    if (moves)
        automouse_schedule(moves);
    if (getenv("RT_CMD_FILE")) {
        pthread_t thread;
        pthread_create(&thread, NULL, command_thread, NULL);
    }
}
// The mouse to x,y (the game's back-buffer pixels) in the game's main window, optionally clicked there (1 left, 2
// right) after press_after seconds and released after release_after: the window messages and DirectInput state the
// view would give (main thread).
static void inject_mouse(int x, int y, int click, double press_after, double release_after) {
    Window *window = first_window();
    if (!window)
        return;
    uint32_t hwnd = window->hwnd;
    uint32_t lparam = (uint32_t)(x & 0xFFFF) | ((uint32_t)y << 16);
    __atomic_add_fetch(&rt_mouse_dx, x - rt_mouse_x, __ATOMIC_RELAXED);
    __atomic_add_fetch(&rt_mouse_dy, y - rt_mouse_y, __ATOMIC_RELAXED);
    rt_dinput_mouse_move(x - rt_mouse_x, y - rt_mouse_y);
    rt_mouse_x = x;
    rt_mouse_y = y;
    rt_post_message(hwnd, WM_SETCURSOR, hwnd, HTCLIENT | ((uint32_t)WM_MOUSEMOVE << 16));
    rt_post_message(hwnd, WM_MOUSEMOVE, 0, lparam);
    if (!click)
        return;
    uint32_t down_message = click == 2 ? WM_RBUTTONDOWN : WM_LBUTTONDOWN;
    uint32_t vk = click == 2 ? VK_RBUTTON : VK_LBUTTON;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(press_after * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        rt_keys[vk] = 1;
        rt_dinput_mouse_button((int)vk - 1, 1);
        rt_post_message(hwnd, down_message, vk, lparam);
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(release_after * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{
                       rt_keys[vk] = 0;
                       rt_dinput_mouse_button((int)vk - 1, 0);
                       rt_post_message(hwnd, down_message + 1, 0, lparam);
                   });
}
// RT_AUTOMOUSE="<seconds>:<x>/<y>[/click|/rclick],...": moves the mouse to x,y (the game's back-buffer pixels) in the
// game window at those times after launch, optionally clicking there: the window messages the view would send
static void automouse_schedule(const char *moves) {
    char *list = strdup(moves);
    char *save = NULL;
    for (char *entry = strtok_r(list, ",", &save); entry; entry = strtok_r(NULL, ",", &save)) {
        double at = atof(entry);
        char *position = strchr(entry, ':');
        if (!position)
            continue;
        position++;
        int x = atoi(position);
        char *slash = strchr(position, '/');
        if (!slash)
            continue;
        int y = atoi(slash + 1);
        char *action = strchr(slash + 1, '/');
        int click = 0;
        if (action)
            click = !strcmp(action + 1, "rclick") ? 2 : 1;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(at * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            if (!window_count)
                return;
            rt_log("[auto] mouse to %d,%d%s", x, y, click ? " and click" : "");
            inject_mouse(x, y, click, 0.2, 0.35);
        });
    }
    free(list);
}
// ---- RT_CMD_FILE=<path>: remote control for scripted runs. Whenever the file exists the game reads it, deletes it and
// runs its lines in order: "click X Y", "rclick X Y", "move X Y" (the game's back-buffer pixels), "key NAME" (ret esc
// space tab up down left right bksp, a letter or digit, f1..f12, or a macOS key code), "type TEXT", "sleep MS",
// "shot NAME" (logs/NAME.png: RT_SHOT_DIR/NAME.png). Input is injected into the game (messages, DirectInput), so it
// works while the window is in the background. Each command is logged ("[cmd] ...").
#define COMMAND_LINES_MAX 64
static uint32_t command_hwnd(void) {   // main thread
    Window *window = first_window();
    return window ? window->hwnd : 0;
}
static int command_keycode(const char *name) {
    static const struct {
        const char *name;
        int code;
    } named[] = { { "ret", 36 },  { "esc", 53 },  { "space", 49 }, { "tab", 48 },  { "up", 126 },   { "down", 125 },
                  { "left", 123 }, { "right", 124 }, { "bksp", 51 }, { "shift", 56 }, { "ctrl", 59 }, { "alt", 58 },
                  { "f1", 122 },  { "f2", 120 },  { "f3", 99 },   { "f4", 118 },  { "f5", 96 },   { "f6", 97 },
                  { "f7", 98 },   { "f8", 100 },  { "f9", 101 },  { "f10", 109 }, { "f11", 103 }, { "f12", 111 } };
    for (unsigned i = 0; i < sizeof named / sizeof *named; i++)
        if (!strcasecmp(name, named[i].name))
            return named[i].code;
    if (name[0] && !name[1]) {   // a letter or digit: the Mac key that gives its VK
        int character = toupper((unsigned char)name[0]);
        for (int code = 0; code < 128; code++)
            if (vk_of((unsigned short)code) == character)
                return code;
    }
    return atoi(name);
}
// "shot NAME": a PNG of the game's main window
static void command_shot(const char *name) {
    const char *dir = getenv("RT_SHOT_DIR");
    __block int number = 0;
    dispatch_sync(dispatch_get_main_queue(), ^{
        Window *window = first_window();
        number = window ? host_window_number(window->host) : 0;
    });
    char path[1200];
    snprintf(path, sizeof path, "%s/%s.png", dir && *dir ? dir : ".", name);
    int result = number ? host_window_capture(number, path) : -1;
    rt_log("[cmd] shot %s -> %d", name, result);
}
static void run_command(char *line) {
    char op[16] = "";
    int x = 0;
    int y = 0;
    sscanf(line, "%15s", op);
    const char *argument = line + strlen(op);
    while (*argument == ' ')
        argument++;
    rt_log("[cmd] %s", line);
    if (!strcmp(op, "click") || !strcmp(op, "rclick") || !strcmp(op, "move")) {
        if (sscanf(argument, "%d %d", &x, &y) != 2)
            return;
        int click = op[0] == 'c' ? 1 : op[0] == 'r' ? 2 : 0;
        dispatch_sync(dispatch_get_main_queue(), ^{
            if (command_hwnd())
                inject_mouse(x, y, click, 0.12, 0.24);
        });
        usleep(400000);
    } else if (!strcmp(op, "key")) {
        int code = command_keycode(argument);
        dispatch_sync(dispatch_get_main_queue(), ^{
            autokey_internal((unsigned short)code, 1);
        });
        usleep(120000);
        dispatch_sync(dispatch_get_main_queue(), ^{
            autokey_internal((unsigned short)code, 0);
        });
        usleep(150000);
    } else if (!strcmp(op, "type")) {
        __block uint32_t hwnd = 0;
        dispatch_sync(dispatch_get_main_queue(), ^{
            hwnd = command_hwnd();
        });
        for (const char *text = argument; *text; text++) {
            rt_post_message(hwnd, WM_CHAR, (uint8_t)*text, 1);
            usleep(30000);
        }
    } else if (!strcmp(op, "sleep"))
        usleep((useconds_t)atoi(argument) * 1000u);
    else if (!strcmp(op, "shot"))
        command_shot(argument);
}
static void *command_thread(void *unused) {
    (void)unused;
    const char *path = getenv("RT_CMD_FILE");
    for (;;) {
        usleep(200000);
        FILE *file = fopen(path, "r");
        if (!file)
            continue;
        char lines[COMMAND_LINES_MAX][512];
        int count = 0;
        while (count < COMMAND_LINES_MAX && fgets(lines[count], sizeof lines[count], file)) {
            lines[count][strcspn(lines[count], "\r\n")] = 0;
            if (lines[count][0])
                count++;
        }
        fclose(file);
        unlink(path);
        for (int i = 0; i < count; i++)
            run_command(lines[i]);
    }
    return NULL;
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

// RT_SHOT_AT=5,20,60 (seconds after start), RT_SHOT_DIR=<folder>: saves a PNG of each of the game's own windows (and
// only those: host_window_capture) at those times, for debugging what the game shows.
static void shoot_windows(unsigned at, const char *dir) {
    int numbers[64];
    int count = host_visible_window_numbers(numbers, 64);
    for (int index = 0; index < count; index++) {
        char path[1024];
        snprintf(path, sizeof path, "%s/shot_%02us_w%d.png", dir && *dir ? dir : ".", at, index);
        int result = host_window_capture(numbers[index], path);
        rt_log("[shot] %us: window %d -> shot_%02us_w%d.png (%d)", at, numbers[index], at, index, result);
    }
    if (!count)
        rt_log("[shot] %us: no visible window", at);
}
static void *shot_thread(void *unused) {
    (void)unused;
    const char *times = getenv("RT_SHOT_AT");
    const char *dir = getenv("RT_SHOT_DIR");
    if (!times || !*times)
        return NULL;
    char list[256];
    snprintf(list, sizeof list, "%s", times);
    unsigned elapsed = 0;
    for (char *entry = strtok(list, ","); entry; entry = strtok(NULL, ",")) {
        unsigned at = (unsigned)atoi(entry);
        if (at > elapsed) {
            sleep(at - elapsed);
            elapsed = at;
        }
        shoot_windows(at, dir);
    }
    return NULL;
}

// ---- app ----
// Coming back to the game: the window can become key before the app is active, when cursor_apply still declines to
// hide and grab, and nothing applied it again (after Discord took focus the mouse stayed free, the game let go of it
// on every button-up and lost the next press). With RT_F2_CURSOR_ON_ACTIVATE it is applied when the app becomes active
// too.
static void on_app_activated(int active) {
    if (active && (rt_game.features2 & RT_F2_CURSOR_ON_ACTIVATE))
        cursor_apply();
}
static const HostWindowNotices window_notices = {
    .entered_fullscreen = on_entered_fullscreen,
    .leaving_fullscreen = on_leaving_fullscreen,
    .left_fullscreen = on_left_fullscreen,
    .changed_display = on_changed_display,
    .will_move = on_will_move,
    .displays_changed = screens_changed,
    .entering_fullscreen = on_entering_fullscreen,
};
// Quit (Cmd-Q) asks the game to close, as its window's close button does (WM_CLOSE), so it shuts down and saves the
// way it does on Windows; a second Quit while it hasn't exited ends the process.
static const HostApp app_setup = { .activated = on_app_activated, .second_quit_ends = 1, .fullscreen_menu_item = 1 };
static void (*game_main)(void);
#define GAME_THREAD_STACK_SIZE (256u << 20)   // translated frames are large; the guest recurses deeply at load
static void *game_thread(void *unused) {
    (void)unused;
    game_main();
    return NULL;
}


void rt_cocoa_run(void (*main_function)(void)) {
    if (getenv("RT_SHOT_AT")) {
        pthread_t shot;
        pthread_create(&shot, NULL, shot_thread, NULL);
    }
    host_app_start(&app_setup);
    // RT_F_NO_APP_NAP: a game: no App Nap (macOS stretches the timers and sleeps of an app in the background or
    // covered by other windows, and a frame limiter built on Sleep() then drops to a fraction of its rate)
    if (feat(RT_F_NO_APP_NAP))
        host_app_keep_awake();
    host_windows_notify(&window_notices);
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
    // RT_F_THREAD_QOS: a plain pthread is QOS_CLASS_DEFAULT whatever made it, below the Metal pipeline compiles
    // (USER_INTERACTIVE) and free to be moved off the top cores. The game's main thread sets the frame rate
    if (feat(RT_F_THREAD_QOS))
        pthread_attr_set_qos_class_np(&attributes, QOS_CLASS_USER_INTERACTIVE, 0);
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
