// host/window.h on SDL3: SDL windows, SDL's events handed to each window's HostWindowEvents, and SDL cursors.
//
// SDL's window coordinates are the desktop points host/window.h speaks of. SDL's main thread is the UI thread: the
// first call into this file has to come from it (host_app_start or host_pump), because SDL takes the thread that
// starts it for the main one.
//
// What SDL has no call for, and so differs from the macOS version:
// - HostApp.fullscreen_menu_item: SDL has no menus. A window still goes fullscreen with host_window_set_fullscreen.
// - HostWindowStyle.minimizable: SDL windows with a title bar can always be minimized.
// - HostWindowStyle.first_click_only_activates is one setting for every window (an SDL hint): the last window made
//   decides.
// - The layer (Apple only; elsewhere host_window_layer gives NULL until the graphics side has a surface to ask for)
//   fills the window and has the display's pixel density. A covering window's layer therefore covers the whole
//   screen, not only the centred content, and a scaled_drawable window reports positions in the window's own pixels:
//   SDL doesn't know the size of the drawable the runtime sets.
// - host_frame_insets needs a window of that style to measure, and gives zeros before there is one, and on an OS
//   where SDL can't measure a window's frame (macOS).
// - A scroll is always reported as a wheel's (precise = 0).
#include <SDL3/SDL.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host/mouse.h"
#include "host/time.h"
#include "host/window.h"
#include "host/sdl3/keys.h"
#include "host/sdl3/start.h"
#include "host/sdl3/text.h"

// the property of an SDL window that points back to its HostWindow
#define HOST_WINDOW_PROPERTY "host.window"

struct HostWindow {
    SDL_Window *window;
    SDL_MetalView metal_view;   // Apple only: the view whose layer host_window_layer returns
    HostWindowStyle style;
    const HostWindowEvents *events;
    void *context;
    int minimized;   // the last state reported through events->minimized
    // host_window_place_covering: the window is fullscreen, and its content is this rect of it (window coordinates)
    int covering;
    SDL_FRect cover_content;
    double cover_points_per_pixel;
    HostWindow *next;
};

// UI thread only, except windows_exist
static HostWindow *windows;
static _Atomic int windows_exist;
static const HostApp *app_setup;
static int app_active;   // the state last reported through HostApp.activated
static int quit_asked;   // Quit has asked the windows to close once (HostApp.second_quit_ends)
static SDL_Cursor *current_cursor;   // host_cursor_set's cursor; NULL: the system arrow
static SDL_Cursor *blank_cursor;

// ---------------- pixels ----------------

typedef struct {
    double points_per_pixel;
    double offset_x;
    double offset_y;
} PixelSpace;

static PixelSpace pixel_space(void) {
    PixelSpace space;
    host_app_pixel_space(&space.points_per_pixel, &space.offset_x, &space.offset_y);
    return space;
}

static SDL_Rect pixels_to_points(int x, int y, int width, int height) {
    PixelSpace space = pixel_space();
    SDL_Rect points = {
        .x = (int)lround(space.offset_x + x * space.points_per_pixel),
        .y = (int)lround(space.offset_y + y * space.points_per_pixel),
        .w = (int)lround(width * space.points_per_pixel),
        .h = (int)lround(height * space.points_per_pixel),
    };
    return points;
}

static void points_to_pixels(double x, double y, double width, double height, int *pixel_x, int *pixel_y,
                             int *pixel_width, int *pixel_height) {
    PixelSpace space = pixel_space();
    *pixel_x = (int)lround((x - space.offset_x) / space.points_per_pixel);
    *pixel_y = (int)lround((y - space.offset_y) / space.points_per_pixel);
    *pixel_width = (int)lround(width / space.points_per_pixel);
    *pixel_height = (int)lround(height / space.points_per_pixel);
}

// UTF-8, or else Windows-1252; malloc'd
static char *title_utf8(const char *title) {
    if (!title)
        return strdup("");
    if (host_is_utf8(title))
        return strdup(title);
    return host_windows_1252_to_utf8(title);
}

// ---------------- the UI thread ----------------

int host_is_ui_thread(void) {
    return SDL_IsMainThread();
}

void host_run_on_ui_thread(void (*work)(void *context), void *context) {
    SDL_RunOnMainThread(work, context, true);
}

// What one call asks of the UI thread, and what the UI thread answers. Each call fills in the fields it uses.
typedef struct {
    HostWindow *window;
    int x, y;
    int width;
    int height;
    int flag;
    int second_flag;
    int third_flag;
    double number;
    HostWindowStyle style;
    const char *title;
    const HostWindowEvents *events;
    void *context;
    HostCursor *cursor;
    const uint8_t *bgra;
    char *text;
    int text_size;
} Request;

// ---------------- the app ----------------

static void start_on_ui(void *context) {
    if (app_setup)
        return;
    app_setup = context;
    host_sdl_start(SDL_INIT_VIDEO);
}

void host_app_start(const HostApp *setup) {
    host_run_on_ui_thread(start_on_ui, (void *)setup);
}

static void is_active_on_ui(void *context) {
    Request *request = context;
    request->flag = SDL_GetKeyboardFocus() != NULL;
}

// SDL has no notion of the active app: the app counts as active while one of its windows has the keyboard
int host_app_is_active(void) {
    Request request = { 0 };
    host_run_on_ui_thread(is_active_on_ui, &request);
    return request.flag;
}

int host_windows_exist(void) {
    return atomic_load(&windows_exist);
}

// The display the active window is on, or the main display.
static SDL_DisplayID active_display(void) {
    SDL_Window *focused = SDL_GetKeyboardFocus();
    SDL_DisplayID display = focused ? SDL_GetDisplayForWindow(focused) : 0;
    return display ? display : SDL_GetPrimaryDisplay();
}

static void refresh_on_ui(void *context) {
    Request *request = context;
    request->number = 60;
    if (!host_sdl_start(SDL_INIT_VIDEO))
        return;
    const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(active_display());
    if (mode && mode->refresh_rate > 0)
        request->number = mode->refresh_rate;
}

double host_refresh_hz(void) {
    Request request = { 0 };
    host_run_on_ui_thread(refresh_on_ui, &request);
    return request.number;
}

static void active_screen_on_ui(void *context) {
    Request *request = context;
    SDL_Rect bounds;
    if (host_sdl_start(SDL_INIT_VIDEO) && SDL_GetDisplayBounds(active_display(), &bounds)) {
        request->width = bounds.w;
        request->height = bounds.h;
    }
}

void host_active_screen_points(int *width, int *height) {
    Request request = { 0 };
    host_run_on_ui_thread(active_screen_on_ui, &request);
    *width = request.width;
    *height = request.height;
}

static void largest_screen_on_ui(void *context) {
    Request *request = context;
    if (!host_sdl_start(SDL_INIT_VIDEO))
        return;
    int count = 0;
    SDL_DisplayID *displays = SDL_GetDisplays(&count);
    for (int k = 0; displays && k < count; k++) {
        const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(displays[k]);
        if (!mode)
            continue;
        int width = (int)(mode->w * mode->pixel_density);
        int height = (int)(mode->h * mode->pixel_density);
        if ((long)width * height > (long)request->width * request->height) {
            request->width = width;
            request->height = height;
        }
    }
    SDL_free(displays);
}

void host_largest_screen_pixels(int *width, int *height) {
    Request request = { 0 };
    host_run_on_ui_thread(largest_screen_on_ui, &request);
    *width = request.width;
    *height = request.height;
}

// ---------------- events ----------------

static HostWindow *window_of_id(SDL_WindowID id) {
    SDL_Window *sdl_window = SDL_GetWindowFromID(id);
    if (!sdl_window)
        return NULL;
    return SDL_GetPointerProperty(SDL_GetWindowProperties(sdl_window), HOST_WINDOW_PROPERTY, NULL);
}

// SDL's held-buttons mask (left, middle, right, then the others) as HostMouseState's (left, right, middle...).
static uint32_t host_buttons(SDL_MouseButtonFlags sdl_buttons) {
    uint32_t buttons = sdl_buttons & ~(uint32_t)(SDL_BUTTON_MMASK | SDL_BUTTON_RMASK);
    if (sdl_buttons & SDL_BUTTON_RMASK)
        buttons |= 1u << 1;
    if (sdl_buttons & SDL_BUTTON_MMASK)
        buttons |= 1u << 2;
    return buttons;
}

// The mouse at (x, y) of the window (window coordinates), in the content's pixels.
static HostMouseState mouse_state(HostWindow *window, float x, float y) {
    HostMouseState state;
    if (window->covering) {
        state.x = (int)lround((x - window->cover_content.x) / window->cover_points_per_pixel);
        state.y = (int)lround((y - window->cover_content.y) / window->cover_points_per_pixel);
    } else {
        double points_per_pixel = pixel_space().points_per_pixel;
        state.x = (int)lround(x / points_per_pixel);
        state.y = (int)lround(y / points_per_pixel);
    }
    state.buttons = host_buttons(SDL_GetMouseState(NULL, NULL));
    SDL_Keymod modifiers = SDL_GetModState();
    state.shift = (modifiers & SDL_KMOD_SHIFT) != 0;
    state.control = (modifiers & SDL_KMOD_CTRL) != 0;
    state.drag = -1;
    state.time_ns = host_uptime_ns();   // SDL's event times are on a clock of its own: the time the event got here
    return state;
}

static void mouse_button_event(HostWindow *window, const SDL_MouseButtonEvent *event) {
    if (!window->events->mouse_button)
        return;
    int button;
    if (event->button == SDL_BUTTON_LEFT)
        button = 0;
    else if (event->button == SDL_BUTTON_RIGHT)
        button = 1;
    else if (event->button == SDL_BUTTON_MIDDLE)
        button = 2;
    else
        button = event->button - 1;   // SDL's fourth button is the host's button 3
    HostMouseState state = mouse_state(window, event->x, event->y);
    window->events->mouse_button(window->context, button, event->down, &state);
}

static void mouse_motion_event(HostWindow *window, const SDL_MouseMotionEvent *event) {
    if (!window->events->mouse_moved)
        return;
    HostMouseState state = mouse_state(window, event->x, event->y);
    if (event->state & SDL_BUTTON_LMASK)
        state.drag = 0;
    else if (event->state & SDL_BUTTON_RMASK)
        state.drag = 1;
    else if (event->state)
        state.drag = 2;
    window->events->mouse_moved(window->context, event->xrel, event->yrel, &state);
}

static void mouse_wheel_event(HostWindow *window, const SDL_MouseWheelEvent *event) {
    if (!window->events->scroll)
        return;
    HostMouseState state = mouse_state(window, event->mouse_x, event->mouse_y);
    window->events->scroll(window->context, event->y, 0, &state);
}

// What a keypad key types; 0 for a key that is not on the keypad.
static uint32_t keypad_character(SDL_Scancode scancode) {
    if (scancode >= SDL_SCANCODE_KP_1 && scancode <= SDL_SCANCODE_KP_9)
        return (uint32_t)('1' + (scancode - SDL_SCANCODE_KP_1));
    switch (scancode) {
    case SDL_SCANCODE_KP_0:
        return '0';
    case SDL_SCANCODE_KP_PERIOD:
        return '.';
    case SDL_SCANCODE_KP_PLUS:
        return '+';
    case SDL_SCANCODE_KP_MINUS:
        return '-';
    case SDL_SCANCODE_KP_MULTIPLY:
        return '*';
    case SDL_SCANCODE_KP_DIVIDE:
        return '/';
    case SDL_SCANCODE_KP_EQUALS:
        return '=';
    case SDL_SCANCODE_KP_ENTER:
        return '\r';
    default:
        return 0;
    }
}

// What the key types with these modifier keys held, as UTF-16 in `text` (room for 2 units). Returns the number of
// units: none for a key that types nothing (arrows, function keys, Delete).
static int typed_text(SDL_Scancode scancode, SDL_Keymod modifiers, uint16_t *text) {
    uint32_t character = keypad_character(scancode);
    if (!character) {
        // SDL works out Shift, Caps Lock and Alt; Control is applied below
        SDL_Keymod typing_modifiers = modifiers & (SDL_KMOD_SHIFT | SDL_KMOD_CAPS | SDL_KMOD_ALT | SDL_KMOD_MODE);
        SDL_Keycode key = SDL_GetKeyFromScancode(scancode, typing_modifiers, false);
        if (key == SDLK_DELETE || (key & (SDLK_SCANCODE_MASK | SDLK_EXTENDED_MASK)))
            return 0;
        character = key;
    }
    if (character == SDLK_BACKSPACE)
        character = 0x7F;   // as a Mac reports Backspace, which is what the runtimes expect
    if (modifiers & SDL_KMOD_CTRL) {
        uint32_t letter = character | 0x20;
        if (letter >= 'a' && letter <= 'z')
            character = letter & 0x1F;   // Control-C types U+0003
    }
    if (!character)
        return 0;
    if (character < 0x10000) {
        text[0] = (uint16_t)character;
        return 1;
    }
    character -= 0x10000;
    text[0] = (uint16_t)(0xD800 | (character >> 10));
    text[1] = (uint16_t)(0xDC00 | (character & 0x3FF));
    return 2;
}

static int is_modifier_key(SDL_Scancode scancode) {
    return scancode == SDL_SCANCODE_CAPSLOCK || (scancode >= SDL_SCANCODE_LCTRL && scancode <= SDL_SCANCODE_RGUI);
}

static void key_event(HostWindow *window, const SDL_KeyboardEvent *event) {
    if (!window->events->key)
        return;
    uint16_t mac_key = host_mac_key_of(event->scancode);
    if (mac_key == HOST_NO_KEY)
        return;
    uint16_t text[2];
    uint16_t unmodified[2];
    HostKey key = { 0 };
    key.keycode = mac_key;
    key.down = event->down;
    key.repeat = event->down && event->repeat;
    key.shift = (event->mod & SDL_KMOD_SHIFT) != 0;
    key.control = (event->mod & SDL_KMOD_CTRL) != 0;
    key.option = (event->mod & SDL_KMOD_ALT) != 0;
    if (is_modifier_key(event->scancode)) {
        key.modifier = 1;
    } else {
        key.text = text;
        key.text_length = typed_text(event->scancode, event->mod, text);
        key.text_unmodified = unmodified;
        key.text_unmodified_length = typed_text(event->scancode, SDL_KMOD_NONE, unmodified);
    }
    window->events->key(window->context, &key);
}

static void restored_event(HostWindow *window) {
    if (!window->minimized)
        return;
    window->minimized = 0;
    if (window->events->minimized)
        window->events->minimized(window->context, 0);
}

static void window_event(HostWindow *window, const SDL_Event *event) {
    const HostWindowEvents *events = window->events;
    switch (event->type) {
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        if (events->close)
            events->close(window->context);
        break;
    case SDL_EVENT_WINDOW_RESIZED:
        if (events->resized)
            events->resized(window->context, (SDL_GetWindowFlags(window->window) & SDL_WINDOW_MAXIMIZED) != 0);
        break;
    case SDL_EVENT_WINDOW_MOVED:
        if (events->moved)
            events->moved(window->context);
        break;
    case SDL_EVENT_WINDOW_MINIMIZED:
        window->minimized = 1;
        if (events->minimized)
            events->minimized(window->context, 1);
        break;
    case SDL_EVENT_WINDOW_RESTORED:
        restored_event(window);
        break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
        if (events->focus)
            events->focus(window->context, 1);
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        if (events->focus)
            events->focus(window->context, 0);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        mouse_button_event(window, &event->button);
        break;
    case SDL_EVENT_MOUSE_MOTION:
        mouse_motion_event(window, &event->motion);
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        mouse_wheel_event(window, &event->wheel);
        break;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        key_event(window, &event->key);
        break;
    default:
        break;
    }
}

// Quit: every window's close event, whether or not it has a close button. With HostApp.second_quit_ends, a second
// Quit (or one before any window exists) ends the app instead.
static void quit_event(void) {
    if (app_setup && app_setup->second_quit_ends && (quit_asked || !windows))
        exit(0);
    quit_asked = 1;
    HostWindow *window = windows;
    while (window) {
        HostWindow *next = window->next;   // the close event may free the window
        if (window->events->close)
            window->events->close(window->context);
        window = next;
    }
}

static void handle_event(const SDL_Event *event) {
    if (event->type == SDL_EVENT_QUIT) {
        quit_event();
        return;
    }
    // every window, mouse and keyboard event starts with the same fields, the window's id among them
    HostWindow *window = window_of_id(event->window.windowID);
    if (window)
        window_event(window, event);
}

// HostApp.activated, when the app gained or lost the keyboard since the last report. Checked after a batch of events
// and not on each focus event, so that the keyboard going from one of the app's windows to another reports nothing.
static void report_activation(void) {
    if (!SDL_WasInit(SDL_INIT_VIDEO))
        return;
    int active = SDL_GetKeyboardFocus() != NULL;
    if (active == app_active)
        return;
    app_active = active;
    if (app_setup && app_setup->activated)
        app_setup->activated(active);
}

// Handles the events there are, after waiting up to wait_ms for the first (-1: as long as it takes). Work queued for
// the UI thread runs while SDL looks for events.
static void handle_events(int wait_ms) {
    SDL_Event event;
    bool have_event = wait_ms ? SDL_WaitEventTimeout(&event, wait_ms) : SDL_PollEvent(&event);
    while (have_event) {
        handle_event(&event);
        have_event = SDL_PollEvent(&event);
    }
    report_activation();
}

void host_pump(int wait_ms) {
    if (!SDL_IsMainThread() || !host_sdl_start(SDL_INIT_EVENTS))
        return;
    handle_events(wait_ms > 0 ? wait_ms : 0);
}

void host_app_run(void) {
    for (;;)
        handle_events(-1);
}

// ---------------- windows ----------------

static SDL_WindowFlags style_flags(HostWindowStyle style) {
    if (!style.titled)
        return SDL_WINDOW_BORDERLESS;
    return style.resizable ? SDL_WINDOW_RESIZABLE : 0;
}

static void new_on_ui(void *context) {
    Request *request = context;
    if (!host_sdl_start(SDL_INIT_VIDEO))
        return;
    SDL_Rect content = pixels_to_points(request->x, request->y, request->width, request->height);
    SDL_WindowFlags flags = SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY | style_flags(request->style);
#ifdef __APPLE__
    flags |= SDL_WINDOW_METAL;
#endif
    char *title = title_utf8(request->title);
    SDL_Window *sdl_window = SDL_CreateWindow(title ? title : "", content.w, content.h, flags);
    free(title);
    if (!sdl_window) {
        fprintf(stderr, "[host] SDL can't make a window: %s\n", SDL_GetError());
        return;
    }
    SDL_SetWindowPosition(sdl_window, content.x, content.y);
    // one hint for every window: whether the click that brings a window forward is also reported
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, request->style.first_click_only_activates ? "0" : "1");

    HostWindow *window = calloc(1, sizeof *window);
    window->window = sdl_window;
    window->style = request->style;
    window->events = request->events;
    window->context = request->context;
#ifdef __APPLE__
    window->metal_view = SDL_Metal_CreateView(sdl_window);
#endif
    SDL_SetPointerProperty(SDL_GetWindowProperties(sdl_window), HOST_WINDOW_PROPERTY, window);
    window->next = windows;
    windows = window;
    atomic_store(&windows_exist, 1);
    request->window = window;
}

HostWindow *host_window_new(int x, int y, int width, int height, HostWindowStyle style, const char *title,
                            const HostWindowEvents *events, void *context) {
    Request request = {
        .x = x,
        .y = y,
        .width = width,
        .height = height,
        .style = style,
        .title = title,
        .events = events,
        .context = context,
    };
    host_run_on_ui_thread(new_on_ui, &request);
    return request.window;
}

static void free_on_ui(void *context) {
    HostWindow *window = context;
    HostWindow **link = &windows;
    while (*link && *link != window)
        link = &(*link)->next;
    if (*link)
        *link = window->next;
    if (window->metal_view)
        SDL_Metal_DestroyView(window->metal_view);
    SDL_DestroyWindow(window->window);
    free(window);
}

void host_window_free(HostWindow *window) {
    if (window)
        host_run_on_ui_thread(free_on_ui, window);
}

static void show_on_ui(void *context) {
    Request *request = context;
    SDL_Window *sdl_window = request->window->window;
    int show = request->flag;
    int activate = request->second_flag;
    if (!show) {
        SDL_HideWindow(sdl_window);
        return;
    }
    SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, activate ? "1" : "0");
    SDL_ShowWindow(sdl_window);
    SDL_ResetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN);
    if (activate)
        SDL_RaiseWindow(sdl_window);
}

void host_window_show(HostWindow *window, int show, int activate) {
    Request request = { .window = window, .flag = show, .second_flag = activate };
    host_run_on_ui_thread(show_on_ui, &request);
}

static void activate_on_ui(void *context) {
    HostWindow *window = context;
    SDL_RaiseWindow(window->window);
}

void host_window_activate(HostWindow *window) {
    host_run_on_ui_thread(activate_on_ui, window);
}

// The key press goes into SDL's event queue for the window that has the keyboard, with the modifier keys that are
// held now. Any thread.
int host_post_key(unsigned short key_code, int down) {
    SDL_Scancode scancode = host_scancode_of(key_code);
    SDL_Window *focused = SDL_WasInit(SDL_INIT_VIDEO) ? SDL_GetKeyboardFocus() : NULL;
    if (scancode == SDL_SCANCODE_UNKNOWN || !focused)
        return 0;
    SDL_Event event = { 0 };
    event.key.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    event.key.windowID = SDL_GetWindowID(focused);
    event.key.scancode = scancode;
    event.key.mod = SDL_GetModState();
    event.key.key = SDL_GetKeyFromScancode(scancode, event.key.mod, true);
    event.key.down = down != 0;
    return SDL_PushEvent(&event);
}

static void center_on_ui(void *context) {
    HostWindow *window = context;
    SDL_SetWindowPosition(window->window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
}

void host_window_center(HostWindow *window) {
    host_run_on_ui_thread(center_on_ui, window);
}

static void resize_on_ui(void *context) {
    Request *request = context;
    SDL_Rect content = pixels_to_points(0, 0, request->width, request->height);
    SDL_SetWindowSize(request->window->window, content.w, content.h);
}

void host_window_resize(HostWindow *window, int width, int height) {
    Request request = { .window = window, .width = width, .height = height };
    host_run_on_ui_thread(resize_on_ui, &request);
}

// A window in a fullscreen space of its own; a covering window is fullscreen for SDL too, but not for the runtime.
static int in_fullscreen_space(HostWindow *window) {
    return !window->covering && (SDL_GetWindowFlags(window->window) & SDL_WINDOW_FULLSCREEN) != 0;
}

static void set_fullscreen_on_ui(void *context) {
    Request *request = context;
    HostWindow *window = request->window;
    int fullscreen = request->flag != 0;
    if (!window->style.fullscreen_space || window->covering || in_fullscreen_space(window) == fullscreen)
        return;
    SDL_SetWindowFullscreen(window->window, fullscreen);
}

void host_window_set_fullscreen(HostWindow *window, int fullscreen) {
    Request request = { .window = window, .flag = fullscreen };
    host_run_on_ui_thread(set_fullscreen_on_ui, &request);
}

static void is_fullscreen_on_ui(void *context) {
    Request *request = context;
    request->flag = in_fullscreen_space(request->window);
}

int host_window_is_fullscreen(HostWindow *window) {
    Request request = { .window = window };
    host_run_on_ui_thread(is_fullscreen_on_ui, &request);
    return request.flag;
}

static void minimize_on_ui(void *context) {
    Request *request = context;
    if (request->flag)
        SDL_MinimizeWindow(request->window->window);
    else
        SDL_RestoreWindow(request->window->window);
}

void host_window_minimize(HostWindow *window, int minimize) {
    Request request = { .window = window, .flag = minimize };
    host_run_on_ui_thread(minimize_on_ui, &request);
}

static void zoom_on_ui(void *context) {
    Request *request = context;
    SDL_Window *sdl_window = request->window->window;
    int zoomed = (SDL_GetWindowFlags(sdl_window) & SDL_WINDOW_MAXIMIZED) != 0;
    if (zoomed == (request->flag != 0))
        return;
    if (request->flag)
        SDL_MaximizeWindow(sdl_window);
    else
        SDL_RestoreWindow(sdl_window);
}

void host_window_zoom(HostWindow *window, int zoom) {
    Request request = { .window = window, .flag = zoom };
    host_run_on_ui_thread(zoom_on_ui, &request);
}

static void state_on_ui(void *context) {
    Request *request = context;
    SDL_WindowFlags flags = SDL_GetWindowFlags(request->window->window);
    request->flag = (flags & SDL_WINDOW_MINIMIZED) != 0;
    request->second_flag = (flags & SDL_WINDOW_MAXIMIZED) != 0;
    request->third_flag = (flags & SDL_WINDOW_HIDDEN) == 0;
}

void host_window_state(HostWindow *window, int *minimized, int *zoomed, int *visible) {
    Request request = { .window = window };
    host_run_on_ui_thread(state_on_ui, &request);
    *minimized = request.flag;
    *zoomed = request.second_flag;
    *visible = request.third_flag;
}

static void set_style_on_ui(void *context) {
    Request *request = context;
    HostWindow *window = request->window;
    window->style.titled = request->style.titled;
    window->style.resizable = request->style.resizable;
    window->style.minimizable = request->style.minimizable;
    SDL_SetWindowBordered(window->window, request->style.titled != 0);
    SDL_SetWindowResizable(window->window, request->style.titled && request->style.resizable);
}

void host_window_set_style(HostWindow *window, HostWindowStyle style) {
    Request request = { .window = window, .style = style };
    host_run_on_ui_thread(set_style_on_ui, &request);
}

static void set_title_on_ui(void *context) {
    Request *request = context;
    char *title = title_utf8(request->title);
    SDL_SetWindowTitle(request->window->window, title ? title : "");
    free(title);
}

void host_window_set_title(HostWindow *window, const char *title) {
    Request request = { .window = window, .title = title };
    host_run_on_ui_thread(set_title_on_ui, &request);
}

void *host_window_layer(HostWindow *window) {
    return window->metal_view ? SDL_Metal_GetLayer(window->metal_view) : NULL;
}

static void place_on_ui(void *context) {
    Request *request = context;
    HostWindow *window = request->window;
    if (window->covering) {
        window->covering = 0;
        SDL_SetWindowFullscreen(window->window, false);
    }
    SDL_Rect content = pixels_to_points(request->x, request->y, request->width, request->height);
    SDL_SetWindowPosition(window->window, content.x, content.y);
    SDL_SetWindowSize(window->window, content.w, content.h);
}

void host_window_place(HostWindow *window, int x, int y, int width, int height) {
    Request request = { .window = window, .x = x, .y = y, .width = width, .height = height };
    host_run_on_ui_thread(place_on_ui, &request);
}

// SDL's fullscreen on the main display is what covers the screen and hides the menu bar, the Dock or the taskbar.
// The content is the largest rect of that display with the aspect ratio asked for, centred.
static void place_covering_on_ui(void *context) {
    Request *request = context;
    HostWindow *window = request->window;
    SDL_Rect screen;
    if (!SDL_GetDisplayBounds(SDL_GetPrimaryDisplay(), &screen))
        return;
    double points_per_pixel = fmin((double)screen.w / request->width, (double)screen.h / request->height);
    window->cover_points_per_pixel = points_per_pixel;
    window->cover_content.w = (float)(request->width * points_per_pixel);
    window->cover_content.h = (float)(request->height * points_per_pixel);
    window->cover_content.x = (screen.w - window->cover_content.w) / 2;
    window->cover_content.y = (screen.h - window->cover_content.h) / 2;
    window->covering = 1;
    SDL_SetWindowPosition(window->window, screen.x, screen.y);
    SDL_SetWindowFullscreen(window->window, true);
    request->flag = 1;
}

int host_window_place_covering(HostWindow *window, int width, int height) {
    Request request = { .window = window, .width = width, .height = height };
    host_run_on_ui_thread(place_covering_on_ui, &request);
    return request.flag;
}

static void content_on_ui(void *context) {
    Request *request = context;
    HostWindow *window = request->window;
    int x, y;
    int width;
    int height;
    SDL_GetWindowPosition(window->window, &x, &y);
    SDL_GetWindowSize(window->window, &width, &height);
    if (window->covering) {
        SDL_FRect content = window->cover_content;
        points_to_pixels(x + content.x, y + content.y, content.w, content.h, &request->x, &request->y, &request->width,
                         &request->height);
        return;
    }
    points_to_pixels(x, y, width, height, &request->x, &request->y, &request->width, &request->height);
}

void host_window_content(HostWindow *window, int *x, int *y, int *width, int *height) {
    Request request = { .window = window };
    host_run_on_ui_thread(content_on_ui, &request);
    *x = request.x;
    *y = request.y;
    *width = request.width;
    *height = request.height;
}

// SDL keeps each window's layer at its display's density: there is nothing to put back.
void host_windows_reset_layer_density(void) {
}

static void describe_on_ui(void *context) {
    Request *request = context;
    SDL_Window *sdl_window = request->window->window;
    int x, y;
    int width;
    int height;
    int pixel_width;
    int pixel_height;
    SDL_GetWindowPosition(sdl_window, &x, &y);
    SDL_GetWindowSize(sdl_window, &width, &height);
    SDL_GetWindowSizeInPixels(sdl_window, &pixel_width, &pixel_height);
    snprintf(request->text, (size_t)request->text_size,
             "window %d,%d %dx%d pt, %dx%d pixels, SDL flags %llx, covering %d, active %d", x, y, width, height,
             pixel_width, pixel_height, (unsigned long long)SDL_GetWindowFlags(sdl_window), request->window->covering,
             SDL_GetKeyboardFocus() != NULL);
}

void host_window_describe(HostWindow *window, char *text, int size) {
    Request request = { .window = window, .text = text, .text_size = size };
    host_run_on_ui_thread(describe_on_ui, &request);
}

// SDL can't look into the layer; only say which one it is.
void host_layer_describe(void *layer, char *text, int size) {
    snprintf(text, (size_t)size, "layer %p (SDL's)", layer);
}

static void frame_insets_on_ui(void *context) {
    Request *request = context;
    for (HostWindow *window = windows; window; window = window->next) {
        if (!window->style.titled != !request->style.titled || window->covering)
            continue;
        int top;
        int left;
        int bottom;
        int right;
        if (!SDL_GetWindowBordersSize(window->window, &top, &left, &bottom, &right))
            continue;
        double pixels_per_point = 1.0 / pixel_space().points_per_pixel;
        request->x = (int)lround(left * pixels_per_point);
        request->y = (int)lround(top * pixels_per_point);
        request->width = (int)lround(right * pixels_per_point);
        request->height = (int)lround(bottom * pixels_per_point);
        return;
    }
}

void host_frame_insets(HostWindowStyle style, int *left, int *top, int *right, int *bottom) {
    Request request = { .style = style };
    host_run_on_ui_thread(frame_insets_on_ui, &request);
    *left = request.x;
    *top = request.y;
    *right = request.width;
    *bottom = request.height;
}

// ---------------- the cursor ----------------

struct HostCursor {
    SDL_Cursor *cursor;
};

void host_cursor_position(int *x, int *y) {
    float point_x = 0;
    float point_y = 0;
    SDL_GetGlobalMouseState(&point_x, &point_y);
    int width;
    int height;
    points_to_pixels(point_x, point_y, 0, 0, x, y, &width, &height);
}

void host_cursor_move(int x, int y) {
    PixelSpace space = pixel_space();
    host_mouse_warp(space.offset_x + x * space.points_per_pixel, space.offset_y + y * space.points_per_pixel);
}

static void cursor_show_on_ui(void *context) {
    Request *request = context;
    if (request->flag)
        SDL_ShowCursor();
    else
        SDL_HideCursor();
}

void host_cursor_show(int visible) {
    Request request = { .flag = visible };
    host_run_on_ui_thread(cursor_show_on_ui, &request);
}

// SDL sizes a cursor in points. On a denser desktop the image is the cursor's high-density version, and SDL gets a
// scaled-down one to stand for its size in points.
static void cursor_new_on_ui(void *context) {
    Request *request = context;
    int width = request->width;
    int height = request->height;
    SDL_Surface *image = SDL_CreateSurfaceFrom(width, height, SDL_PIXELFORMAT_BGRA32, (void *)request->bgra, width * 4);
    if (!image)
        return;
    double points_per_pixel = pixel_space().points_per_pixel;
    SDL_Surface *base = image;
    if (points_per_pixel < 1) {
        int point_width = (int)fmax(1, lround(width * points_per_pixel));
        int point_height = (int)fmax(1, lround(height * points_per_pixel));
        base = SDL_ScaleSurface(image, point_width, point_height, SDL_SCALEMODE_LINEAR);
        if (base)
            SDL_AddSurfaceAlternateImage(base, image);
        else
            base = image;
    }
    int hot_x = base == image ? request->x : (int)lround(request->x * points_per_pixel);
    int hot_y = base == image ? request->y : (int)lround(request->y * points_per_pixel);
    SDL_Cursor *sdl_cursor = SDL_CreateColorCursor(base, hot_x, hot_y);
    if (base != image)
        SDL_DestroySurface(base);
    SDL_DestroySurface(image);
    if (!sdl_cursor)
        return;
    request->cursor = calloc(1, sizeof *request->cursor);
    request->cursor->cursor = sdl_cursor;
}

HostCursor *host_cursor_new(const uint8_t *bgra, int width, int height, int hot_x, int hot_y) {
    Request request = { .bgra = bgra, .width = width, .height = height, .x = hot_x, .y = hot_y };
    host_run_on_ui_thread(cursor_new_on_ui, &request);
    return request.cursor;
}

static void cursor_free_on_ui(void *context) {
    HostCursor *cursor = context;
    if (current_cursor == cursor->cursor) {
        current_cursor = NULL;
        SDL_SetCursor(SDL_GetDefaultCursor());
    }
    SDL_DestroyCursor(cursor->cursor);
    free(cursor);
}

void host_cursor_free(HostCursor *cursor) {
    if (cursor)
        host_run_on_ui_thread(cursor_free_on_ui, cursor);
}

static SDL_Cursor *the_blank_cursor(void) {
    if (!blank_cursor) {
        SDL_Surface *nothing = SDL_CreateSurface(1, 1, SDL_PIXELFORMAT_BGRA32);   // new surfaces are transparent
        if (nothing) {
            blank_cursor = SDL_CreateColorCursor(nothing, 0, 0);
            SDL_DestroySurface(nothing);
        }
    }
    return blank_cursor;
}

static void cursor_set_on_ui(void *context) {
    Request *request = context;
    if (request->flag)
        current_cursor = the_blank_cursor();
    else
        current_cursor = request->cursor ? request->cursor->cursor : NULL;
    SDL_SetCursor(current_cursor ? current_cursor : SDL_GetDefaultCursor());
}

void host_cursor_set(HostCursor *cursor, int blank) {
    Request request = { .cursor = cursor, .flag = blank };
    host_run_on_ui_thread(cursor_set_on_ui, &request);
}

// SDL keeps the cursor that was set over its windows either way.
void host_cursor_keep(int keep) {
    (void)keep;
}
