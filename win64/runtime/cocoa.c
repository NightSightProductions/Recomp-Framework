// cocoa.h on the host's windows (host/window.h): the guest's HWNDs as host windows, their events as Win32 messages
// for window.c and DirectInput, and the Windows rules on top: guest pixels and the emulated display mode, the
// borderless window covering the screen that is "fullscreen", and the guest's cursor.
// (Named after the AppKit code it once was; the AppKit side is host/macos/window.m.)
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include "cocoa.h"
#include "game.h"
#include "host/dialog.h"
#include "host/display.h"
#include "host/mouse.h"
#include "host/time.h"
#include "host/window.h"
void rt_log(const char *fmt, ...);
void gamepad_start(void);   // gamepad.m
// rawinput.c: input statistics
void rt_input_event(uint64_t age_ns, uint64_t gap_ns, int magnitude);
void rt_input_pump_mark(void);

enum {
    WM_MOVE = 3,
    WM_SIZE = 5,
    WM_ACTIVATE = 6,
    WM_SETFOCUS = 7,
    WM_KILLFOCUS = 8,
    WM_CLOSE = 0x10,
    WM_ACTIVATEAPP = 0x1C,
    WM_SETCURSOR = 0x20,
    WM_MOUSEMOVE = 0x200,
    WM_LBUTTONDOWN,
    WM_LBUTTONUP,
    WM_LBUTTONDBLCLK,
    WM_RBUTTONDOWN,
    WM_RBUTTONUP,
    WM_RBUTTONDBLCLK,
    WM_MBUTTONDOWN,
    WM_MBUTTONUP,
    WM_MBUTTONDBLCLK,
    WM_MOUSEWHEEL,
    WM_XBUTTONDOWN,
    WM_XBUTTONUP,
};
enum { VK_LBUTTON = 1, VK_RBUTTON = 2, VK_MBUTTON = 4, VK_XBUTTON1 = 5, VK_XBUTTON2 = 6 };
enum { SIZE_RESTORED = 0, SIZE_MINIMIZED = 1, SIZE_MAXIMIZED = 2 };   // WM_SIZE's wParam
enum { HTCLIENT = 1 };   // WM_SETCURSOR: the mouse is over the client area

// A Win32 message parameter holding two 16-bit values: low in bits 0-15, high in bits 16-31.
static uint64_t make_param(int low, int high) {
    return (uint64_t)(uint16_t)low | (uint64_t)(uint16_t)high << 16;
}

// ---------------- the primary display's scale ----------------

static double pixels_per_point = 1;   // of the primary display; set once, before the app starts
static pthread_once_t scale_once = PTHREAD_ONCE_INIT;

static void read_scale(void) {
    pixels_per_point = host_main_display_pixels_per_point();
    if (pixels_per_point <= 0)
        pixels_per_point = 1;
}

// any thread
static void know_scale(void) {
    pthread_once(&scale_once, read_scale);
}

int cocoa_is_main_thread(void) {
    return host_is_ui_thread();
}

int cocoa_active(void) {
    return host_windows_exist();
}

// ---------------- coordinates ----------------
// Guest pixels -> screen points: point = offset + pixel * scale (top-left origin). Natively scale is
// 1 / pixels_per_point. After ChangeDisplaySettings(W x H) the primary screen is emulated at W x H: scale fits that
// mode onto the real screen keeping its aspect ratio, and the offset centres it (black bars fill the rest).

// the emulated mode of the primary display (0: native)
static int emulated_width;
static int emulated_height;

// the primary display's size in points (any thread)
static double primary_width(void) {
    double width;
    double height;
    host_main_display_points(&width, &height);
    return width > 0 ? width : 1920;
}

static double primary_height(void) {
    double width;
    double height;
    host_main_display_points(&width, &height);
    return height > 0 ? height : 1080;
}

void host_app_pixel_space(double *points_per_pixel, double *offset_x, double *offset_y) {
    if (!emulated_width || !emulated_height) {
        *points_per_pixel = 1.0 / pixels_per_point;
        *offset_x = 0;
        *offset_y = 0;
        return;
    }
    double screen_width = primary_width();
    double screen_height = primary_height();
    double scale_across = screen_width / emulated_width;
    double scale_down = screen_height / emulated_height;
    double scale = scale_across < scale_down ? scale_across : scale_down;
    *points_per_pixel = scale;
    *offset_x = (screen_width - emulated_width * scale) / 2;
    *offset_y = (screen_height - emulated_height * scale) / 2;
}

// ---------------- app ----------------

static void app_activated(int active) {
    if (active) {
        win_from_cocoa(0, WM_ACTIVATEAPP, 1, 0);
        rt_cursor_app_active(1);
        rt_hid_mouse_app_active(1);
    } else {
        rt_cursor_app_active(0);
        rt_hid_mouse_app_active(0);
        win_from_cocoa(0, WM_ACTIVATEAPP, 0, 0);
    }
}

static const HostApp app_setup = { .activated = app_activated };

static void start_app(void *unused) {   // main thread
    (void)unused;
    static int started;
    if (started)
        return;
    started = 1;
    host_app_start(&app_setup);
    host_cursor_keep(rt_game.win32_cursors);   // other games keep AppKit's default cursor handling
    gamepad_start();   // controllers are known before the game first asks
    know_scale();
}

static void app_init(void) {
    host_run_on_ui_thread(start_app, NULL);
}

// ---------------- windows ----------------

typedef struct {
    HostWindow *host;
    uint64_t hwnd;
    int titled;
    int fullscreen;   // borderless and covering the screen: the guest rect below is reported as-is
    int fullscreen_x;
    int fullscreen_y;
    int fullscreen_width;
    int fullscreen_height;
} Window;

// The client rect the guest sees, in guest pixels.
static void guest_client(Window *win, int *x, int *y, int *width, int *height) {
    if (win->fullscreen) {
        *x = win->fullscreen_x;
        *y = win->fullscreen_y;
        *width = win->fullscreen_width;
        *height = win->fullscreen_height;
        return;
    }
    host_window_content(win->host, x, y, width, height);
}

static uint64_t client_size_param(Window *win) {
    int x;
    int y;
    int width;
    int height;
    guest_client(win, &x, &y, &width, &height);
    return make_param(width, height);
}

static uint64_t client_origin_param(Window *win) {
    int x;
    int y;
    int width;
    int height;
    guest_client(win, &x, &y, &width, &height);
    return make_param(x, y);
}

static void on_close(void *context) {
    Window *win = context;
    win_from_cocoa(win->hwnd, WM_CLOSE, 0, 0);
}

static void on_resized(void *context, int zoomed) {
    Window *win = context;
    win_from_cocoa(win->hwnd, WM_SIZE, zoomed ? SIZE_MAXIMIZED : SIZE_RESTORED, client_size_param(win));
}

static void on_moved(void *context) {
    Window *win = context;
    win_from_cocoa(win->hwnd, WM_MOVE, 0, client_origin_param(win));
}

static void on_minimized(void *context, int minimized) {
    Window *win = context;
    if (minimized)
        win_from_cocoa(win->hwnd, WM_SIZE, SIZE_MINIMIZED, 0);
    else
        win_from_cocoa(win->hwnd, WM_SIZE, SIZE_RESTORED, client_size_param(win));
}

static void on_focus(void *context, int focused) {
    Window *win = context;
    win_from_cocoa(win->hwnd, WM_ACTIVATE, (uint64_t)focused, 0);
    win_from_cocoa(win->hwnd, focused ? WM_SETFOCUS : WM_KILLFOCUS, 0, 0);
}

// MK_* flags: the buttons and modifier keys held
static uint64_t mk_flags(const HostMouseState *mouse) {
    uint32_t buttons = mouse->buttons;
    uint64_t flags = 0;
    if (buttons & 1)
        flags |= 0x1;   // MK_LBUTTON
    if (buttons & 2)
        flags |= 0x2;   // MK_RBUTTON
    if (mouse->shift)
        flags |= 0x4;   // MK_SHIFT
    if (mouse->control)
        flags |= 0x8;   // MK_CONTROL
    if (buttons & 4)
        flags |= 0x10;   // MK_MBUTTON
    if (buttons & 8)
        flags |= 0x20;   // MK_XBUTTON1
    if (buttons & 16)
        flags |= 0x40;   // MK_XBUTTON2
    return flags;
}

static void button(Window *win, const HostMouseState *mouse, uint32_t msg, int vk, int down, int xbutton) {
    win_set_key(vk, down);
    if (!rt_raw_mouse_nolegacy())
        win_from_cocoa(win->hwnd, msg, mk_flags(mouse) | (uint64_t)xbutton << 16, make_param(mouse->x, mouse->y));
}

static void on_mouse_button(void *context, int number, int down, const HostMouseState *mouse) {
    Window *win = context;
    if (number == 0)
        button(win, mouse, down ? WM_LBUTTONDOWN : WM_LBUTTONUP, VK_LBUTTON, down, 0);
    else if (number == 1)
        button(win, mouse, down ? WM_RBUTTONDOWN : WM_RBUTTONUP, VK_RBUTTON, down, 0);
    else if (number == 2)
        button(win, mouse, down ? WM_MBUTTONDOWN : WM_MBUTTONUP, VK_MBUTTON, down, 0);
    else if (number <= 4)   // the side buttons: XBUTTON1 and XBUTTON2
        button(win, mouse, down ? WM_XBUTTONDOWN : WM_XBUTTONUP, VK_XBUTTON1 + number - 3, down, number - 2);
}

// motion since cocoa_mouse_delta last read it, in pixels
static _Atomic int mouse_dx;
static _Atomic int mouse_dy;

// Windows sends WM_SETCURSOR(hwnd, HTCLIENT | WM_MOUSEMOVE << 16) before each mouse move; UE4 picks and sets its
// cursor in response. Sent at most every 50 ms so moves still coalesce in the queue.
static void send_set_cursor(Window *win) {
    static uint64_t last_sent;
    uint64_t now = host_uptime_ns();
    if (now - last_sent <= 50000000ull)
        return;
    last_sent = now;
    win_from_cocoa(win->hwnd, WM_SETCURSOR, win->hwnd, make_param(HTCLIENT, WM_MOUSEMOVE));
}

// <PREFIX>_MOUSE_SCALE (e.g. 1.5): a multiplier on the motion the game gets (raw input, DirectInput, virtual cursor)
static double mouse_scale(void) {
    static double scale = -1;
    if (scale < 0) {
        const char *value = rt_game_env("MOUSE_SCALE");
        scale = value && atof(value) > 0 ? atof(value) : 1;
    }
    return scale;
}

// Input statistics (rawinput.c): the event's age on arrival, the silence before it, its size.
static void count_motion_event(double dx_points, double dy_points, uint64_t event_ns) {
    static uint64_t last_event_ns;
    uint64_t now = host_uptime_ns();
    uint64_t age = now > event_ns ? now - event_ns : 0;
    uint64_t gap = last_event_ns && event_ns > last_event_ns ? event_ns - last_event_ns : 0;
    last_event_ns = event_ns;
    rt_input_event(age, gap, (int)(fabs(dx_points) + fabs(dy_points)));
}

// ClipCursor: the cursor goes back inside the rectangle (screen coordinates), as Windows keeps it there.
static void keep_cursor_in_clip_rect(void) {
    int32_t rect[4];
    if (!rt_clip_cursor(rect) || rect[2] <= rect[0] || rect[3] <= rect[1])
        return;
    int x;
    int y;
    cocoa_cursor_pos(&x, &y);
    int clamped_x = x < rect[0] ? rect[0] : x >= rect[2] ? rect[2] - 1 : x;
    int clamped_y = y < rect[1] ? rect[1] : y >= rect[3] ? rect[3] - 1 : y;
    if (clamped_x != x || clamped_y != y)
        cocoa_set_cursor_pos(clamped_x, clamped_y);
}

static void on_mouse_moved(void *context, double dx_points, double dy_points, const HostMouseState *mouse) {
    Window *win = context;
    // whole pixels for the game, the fractions carried to the next move (slow motion would round to nothing)
    static double carried_x;
    static double carried_y;
    count_motion_event(dx_points, dy_points, mouse->time_ns);
    carried_x += dx_points * pixels_per_point * mouse_scale();
    carried_y += dy_points * pixels_per_point * mouse_scale();
    int dx = (int)carried_x;
    int dy = (int)carried_y;
    carried_x -= dx;
    carried_y -= dy;
    atomic_fetch_add(&mouse_dx, dx);
    atomic_fetch_add(&mouse_dy, dy);
    di_mouse_move(dx, dy);
    if (rt_game.win32_cursors)
        send_set_cursor(win);
    if (!rt_cursor_moved(dx, dy))   // the virtual cursor (window.c) didn't take the motion
        keep_cursor_in_clip_rect();
    if (!rt_raw_mouse_nolegacy())
        win_from_cocoa(win->hwnd, WM_MOUSEMOVE, mk_flags(mouse), make_param(mouse->x, mouse->y));
}

static void on_scroll(void *context, double dy, int precise, const HostMouseState *mouse) {
    Window *win = context;
    double delta = precise ? dy * 4 : dy * 120;   // WHEEL_DELTA (120) per notch; a trackpad's points, scaled
    if (fabs(delta) < 1)
        return;
    di_mouse_wheel((int)lround(delta));
    // WM_MOUSEWHEEL has the cursor's position on the screen
    int x;
    int y;
    cocoa_cursor_pos(&x, &y);
    uint64_t wparam = mk_flags(mouse) | (uint64_t)(uint16_t)(int16_t)lround(delta) << 16;
    if (!rt_raw_mouse_nolegacy())
        win_from_cocoa(win->hwnd, WM_MOUSEWHEEL, wparam, make_param(x, y));
}

static void on_key(void *context, const HostKey *key) {
    Window *win = context;
    // with Option held, Windows reports the unmodified character (WM_SYSCHAR)
    const uint16_t *text = key->option ? key->text_unmodified : key->text;
    int length = key->option ? key->text_unmodified_length : key->text_length;
    win_key_from_cocoa(win->hwnd, key->keycode, key->down, key->repeat, text, key->down ? length : 0);
}

static const HostWindowEvents window_events = {
    .close = on_close,
    .resized = on_resized,
    .moved = on_moved,
    .minimized = on_minimized,
    .focus = on_focus,
    .mouse_button = on_mouse_button,
    .mouse_moved = on_mouse_moved,
    .scroll = on_scroll,
    .key = on_key,
};

// Place a window at a guest client rect. A borderless window at the screen origin that is at least as wide or as
// tall as the (possibly emulated) screen is a fullscreen window: it covers the real screen and the game view is
// letterboxed inside at the window's own aspect ratio, rendering at the window's own size.
static void layout(Window *win, int x, int y, int width, int height) {   // main thread
    int screen_width = emulated_width ? emulated_width : (int)lround(primary_width() * pixels_per_point);
    int screen_height = emulated_height ? emulated_height : (int)lround(primary_height() * pixels_per_point);
    int at_origin = x <= 0 && y <= 0;
    int covers = x + width >= screen_width || y + height >= screen_height;
    int fullscreen = !win->titled && at_origin && covers && width > 0 && height > 0;
    // ...and so is a borderless window as large as the screen wherever it was left (a mode emulated after the window
    // was placed: macOS had moved it below the menu bar)
    int asked_x = x;
    int asked_y = y;
    int as_large_as_screen = width >= screen_width && height >= screen_height && screen_width > 0;
    if (!fullscreen && !win->titled && as_large_as_screen) {
        fullscreen = 1;
        x = 0;
        y = 0;
    }
    if (fullscreen) {   // the guest rect, as reported while it covers the screen
        win->fullscreen_x = x;
        win->fullscreen_y = y;
        win->fullscreen_width = width;
        win->fullscreen_height = height;
    }
    win->fullscreen = fullscreen;
    if (fullscreen && !host_window_place_covering(win->host, width, height)) {   // no screen
        fullscreen = 0;
        win->fullscreen = 0;
        x = asked_x;
        y = asked_y;
    }
    if (!fullscreen)
        host_window_place(win->host, x, y, width, height);
    char state[256];
    host_window_describe(win->host, state, sizeof state);
    rt_log("[cocoa] layout hwnd %llx guest %d,%d %dx%d (screen %dx%d%s) -> %s, %s\n", (unsigned long long)win->hwnd, x,
           y, width, height, screen_width, screen_height, emulated_width ? " emulated" : "",
           fullscreen ? "FULLSCREEN" : "windowed", state);
}

typedef struct {
    Window *window;
    int x;
    int y;
    int width;
    int height;
    HostWindowStyle style;
    const char *title;
} NewWindow;

static void new_window_work(void *context) {   // main thread
    NewWindow *request = context;
    start_app(NULL);
    request->window->host = host_window_new(request->x, request->y, request->width, request->height, request->style,
                                            request->title, &window_events, request->window);
    layout(request->window, request->x, request->y, request->width, request->height);
}

void *cocoa_window_new(uint64_t hwnd, int x, int y, int width, int height, int titled, int resizable, int minimizable,
                       const char *title) {
    Window *win = calloc(1, sizeof *win);
    win->hwnd = hwnd;
    win->titled = titled;
    NewWindow request = {
        .window = win,
        .x = x,
        .y = y,
        .width = width,
        .height = height,
        .style = { .titled = titled, .resizable = resizable, .minimizable = minimizable },
        .title = title,
    };
    host_run_on_ui_thread(new_window_work, &request);
    return win;
}

void cocoa_window_free(void *window) {
    Window *win = window;
    host_window_free(win->host);
    free(win);
}

void cocoa_window_show(void *window, int show, int activate) {
    host_window_show(((Window *)window)->host, show, activate);
}

void cocoa_window_minimize(void *window, int minimize) {
    host_window_minimize(((Window *)window)->host, minimize);
}

void cocoa_window_zoom(void *window, int zoom) {
    host_window_zoom(((Window *)window)->host, zoom);
}

void cocoa_window_state(void *window, int *minimized, int *zoomed, int *visible) {
    host_window_state(((Window *)window)->host, minimized, zoomed, visible);
}

void cocoa_window_set_style(void *window, int titled, int resizable, int minimizable) {
    Window *win = window;
    win->titled = titled;
    HostWindowStyle style = { .titled = titled, .resizable = resizable, .minimizable = minimizable };
    host_window_set_style(win->host, style);
}

typedef struct {
    Window *window;
    int x;
    int y;
    int width;
    int height;
} ClientRect;

static void set_client_work(void *context) {   // main thread
    ClientRect *rect = context;
    layout(rect->window, rect->x, rect->y, rect->width, rect->height);
}

static void get_client_work(void *context) {   // main thread
    ClientRect *rect = context;
    guest_client(rect->window, &rect->x, &rect->y, &rect->width, &rect->height);
}

void cocoa_window_set_client(void *window, int x, int y, int width, int height) {
    ClientRect rect = { .window = window, .x = x, .y = y, .width = width, .height = height };
    host_run_on_ui_thread(set_client_work, &rect);
}

void cocoa_window_get_client(void *window, int *x, int *y, int *width, int *height) {
    ClientRect rect = { .window = window };
    host_run_on_ui_thread(get_client_work, &rect);
    *x = rect.x;
    *y = rect.y;
    *width = rect.width;
    *height = rect.height;
}

void cocoa_window_set_title(void *window, const char *title) {
    host_window_set_title(((Window *)window)->host, title);
}

void cocoa_window_activate(void *window) {
    host_window_activate(((Window *)window)->host);
}

void *cocoa_window_layer(void *window) {
    return host_window_layer(((Window *)window)->host);
}

void cocoa_frame_insets(int titled, int resizable, int *left, int *top, int *right, int *bottom) {
    know_scale();
    HostWindowStyle style = { .titled = titled, .resizable = resizable, .minimizable = 1 };
    host_frame_insets(style, left, top, right, bottom);
}

// ---------------- events ----------------

void cocoa_pump(int wait_ms) {
    if (host_is_ui_thread())
        rt_input_pump_mark();
    host_pump(wait_ms);
}

// ---------------- cursor ----------------

void cocoa_cursor_pos(int *x, int *y) {
    know_scale();
    host_cursor_position(x, y);
}

void cocoa_set_cursor_pos(int x, int y) {
    know_scale();
    host_cursor_move(x, y);
}

void cocoa_mouse_associate(int on) {
    host_mouse_follow(on);
}

void cocoa_cursor_visible(int visible) {
    host_cursor_show(visible);
}

// Custom cursors (CreateIconIndirect): a cursor from a 32-bit BGRA image (straight alpha, top row first), sized so one
// cursor pixel covers one guest pixel. SetCursor shows it; SetCursor(NULL) shows no image.
void *cocoa_cursor_new(const uint8_t *bgra, int width, int height, int hot_x, int hot_y) {
    return host_cursor_new(bgra, width, height, hot_x, hot_y);
}

void cocoa_cursor_free(void *cursor) {
    host_cursor_free(cursor);
}

void cocoa_cursor_set(void *cursor, int blank) {
    host_cursor_set(cursor, blank);
}

void cocoa_mouse_delta(int *dx, int *dy) {
    *dx = atomic_exchange(&mouse_dx, 0);
    *dy = atomic_exchange(&mouse_dy, 0);
}

// ---------------- the emulated display mode ----------------
// ChangeDisplaySettings for the primary screen; 0 x 0 restores the native mode. Windows keep their guest rects;
// window.c re-applies them afterwards.

typedef struct {
    int width;
    int height;
} Mode;

static void virtual_screen_work(void *context) {   // main thread
    Mode *mode = context;
    start_app(NULL);
    emulated_width = mode->width;
    emulated_height = mode->height;
    host_windows_reset_layer_density();
}

void cocoa_set_virtual_screen(int width, int height) {
    Mode mode = { .width = width, .height = height };
    host_run_on_ui_thread(virtual_screen_work, &mode);
}

// ---------------- app launch helpers (the app bundle) ----------------

// Ask the user for the game folder (the one containing the game's executable). Returns a malloc'd path or NULL.
char *cocoa_choose_folder(const char *message) {
    app_init();
    return host_choose_folder(message, "Choose", 1);
}

void cocoa_alert(const char *title, const char *text) {
    app_init();
    HostAlert alert = { .style = HOST_ALERT_CRITICAL, .title = title, .text = text, .bring_to_front = 1 };
    host_alert(&alert);
}

// the display's refresh rate (ProMotion screens report their maximum, e.g. 120)
double cocoa_refresh_hz(void) {
    return host_refresh_hz();
}

// debugging: the CAMetalLayer's real state (drivers may change it when creating a swapchain)
void cocoa_log_layer(void *layer) {
    char state[512];
    host_layer_describe(layer, state, sizeof state);
    rt_log("[cocoa] layer %s\n", state);
}
