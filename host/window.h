// Windows on the host's desktop, their events, and the mouse cursor over them. Each OS's version is
// host/<os>/window.m, which a target adds to its host pieces (HOST_EXTRA in host.mk); win64's and win32's window
// systems (win64/runtime/cocoa.c, win32/runtime/cocoa32.m) are built on it.
//
// Pixels: the runtime decides how its pixels lie on the desktop, by defining host_app_pixel_space (below). A
// position on the desktop is then offset + pixels * points_per_pixel, in desktop points from the top-left of the main
// display, y down. Positions inside a window are pixels from the top-left of its content.
//
// Threads: the calls may come from any thread; their work runs on the host's UI thread (the main thread on macOS),
// which must be in host_pump or host_app_run for a call from another thread to finish. Events arrive on the UI
// thread, during host_pump or host_app_run.
#pragma once
#include <stdint.h>

// Defined by the runtime: how its pixels map onto the desktop, asked again for every conversion (any thread).
void host_app_pixel_space(double *points_per_pixel, double *offset_x, double *offset_y);

// ---------------- the app ----------------

typedef struct {
    void (*activated)(int active);   // the app became the active one (1) or stopped being it (0)
    // Quit asks every window to close the first time only: a second Quit, or one before any window exists, ends the
    // app at once. 0: every Quit asks, and the app never ends that way.
    int second_quit_ends;
    // a "Toggle Full Screen" menu item (Cmd-Ctrl-F) for the key window, before Quit (windows with fullscreen_space)
    int fullscreen_menu_item;
} HostApp;

// Sets the app up as a regular app with a menu bar, whose Quit asks every window to close. Once: later calls do
// nothing. The struct must stay valid.
void host_app_start(const HostApp *app);
// UI thread, after host_app_start: hands the UI thread to the host for good, which handles events as they come (no
// host_pump). Doesn't return; the program's work runs on other threads.
void host_app_run(void);
int host_app_is_active(void);   // the app is the one the user is working in

int host_is_ui_thread(void);
// Runs work(context) on the UI thread and waits for it.
void host_run_on_ui_thread(void (*work)(void *context), void *context);

// UI thread: handles the host's events, waiting up to wait_ms for the first. Before any window exists it only runs
// the work queued for the UI thread. Does nothing on another thread.
void host_pump(int wait_ms);

// Whether any window has been made.
int host_windows_exist(void);

// The refresh rate of the display the active window is on (a variable-rate display reports its highest).
double host_refresh_hz(void);
// The size, in desktop points, of the display the active window is on (the main display without one).
void host_active_screen_points(int *width, int *height);
// The size in pixels of the display with the most pixels (a HiDPI display counts its backing pixels).
void host_largest_screen_pixels(int *width, int *height);

// ---------------- windows ----------------

typedef struct HostWindow HostWindow;

typedef struct {
    int titled;        // a title bar with a close button; 0: borderless
    int resizable;     // with a title bar only
    int minimizable;   // with a title bar only
    // The rest only count in host_window_new:
    // it can go fullscreen in a space of its own (host_window_set_fullscreen); 0: never
    int fullscreen_space;
    // the runtime sizes the layer's drawable, which is scaled to fit the content at its own aspect, on black, and
    // positions inside the window are in the drawable's pixels. 0: the layer is the content's pixels, at the pixel
    // space's density.
    int scaled_drawable;
    // the click that brings an inactive window forward isn't reported; 0: it is
    int first_click_only_activates;
    // with scaled_drawable: the layer the runtime draws to (host_window_layer) is exactly the drawable's size, scaled
    // to fit the content by a transform, so a Vulkan swapchain (sized from the layer) keeps the runtime's size and the
    // picture its aspect in any window, fullscreen and on Retina screens. 0: the content's own layer, its contents
    // scaled to fit
    int fitted_drawable;
} HostWindowStyle;

typedef struct {
    int x, y;              // in the window's content, pixels
    uint32_t buttons;      // the mouse buttons held: bit k for button k (0 left, 1 right, 2 middle, then the others)
    int shift;             // Shift is held
    int control;           // Control is held
    int drag;              // in mouse_moved: the button dragged (0 left, 1 right, 2 the others), -1 for plain motion
    uint64_t time_ns;      // when the mouse did this, on host_uptime_ns's clock
} HostMouseState;

typedef struct {
    // the key, by its place on the keyboard: its Mac virtual key code (kVK_* in Carbon's Events.h), on every host
    uint16_t keycode;
    int down;
    int repeat;         // a repeat of a key held down
    // Shift, Control, Option (Alt) are held (either of the two keys)
    int shift;
    int control;
    int option;
    // a modifier key: it reports down and up as it changes (`down` is that key's own state); Caps Lock, which the
    // host only reports when it toggles, as down then up
    int modifier;
    // what the key types, UTF-16 (at most 16 units), and what it types without the modifier keys; none for a
    // modifier key
    const uint16_t *text;
    const uint16_t *text_unmodified;
    int text_length;
    int text_unmodified_length;
} HostKey;

// A window's events, on the UI thread. Any of them may be NULL.
typedef struct {
    void (*close)(void *context);   // its close button, or Quit; the window stays until host_window_free
    void (*resized)(void *context, int zoomed);
    void (*moved)(void *context);
    void (*minimized)(void *context, int minimized);   // minimized (1) or back from it (0)
    void (*focus)(void *context, int focused);          // became the window keys go to (1), or stopped being it (0)
    // button: 0 left, 1 right, 2 middle, then the others
    void (*mouse_button)(void *context, int button, int down, const HostMouseState *state);
    void (*mouse_moved)(void *context, double dx_points, double dy_points, const HostMouseState *state);
    void (*scroll)(void *context, double dy, int precise, const HostMouseState *state);   // precise: a trackpad's
    void (*key)(void *context, const HostKey *key);
} HostWindowEvents;

// A hidden window with its content at the pixel rect, and a Metal layer filling a black content area (for
// scaled_drawable, a black window whose content is the layer). The title is UTF-8; a title that isn't valid UTF-8 is
// read as Windows-1252 (ANSI text from Windows programs). The events struct must stay valid while the window exists.
HostWindow *host_window_new(int x, int y, int width, int height, HostWindowStyle style, const char *title,
                            const HostWindowEvents *events, void *context);
void host_window_free(HostWindow *window);
void host_window_show(HostWindow *window, int show, int activate);
void host_window_activate(HostWindow *window);   // brings the app and the window to the front
// Posts a press (down) or release of the key with this code (as HostKey.keycode) to this process, as if it were
// typed: it takes the normal keyboard path to the focused window. Returns 0 when it couldn't.
int host_post_key(unsigned short key_code, int down);
void host_window_center(HostWindow *window);     // where the host puts a new window: centred, a little high
void host_window_minimize(HostWindow *window, int minimize);
void host_window_zoom(HostWindow *window, int zoom);
void host_window_state(HostWindow *window, int *minimized, int *zoomed, int *visible);
void host_window_set_style(HostWindow *window, HostWindowStyle style);   // keeps the content where it is
void host_window_set_title(HostWindow *window, const char *title);
void *host_window_layer(HostWindow *window);   // the CAMetalLayer behind the content (Apple hosts; NULL elsewhere)

// Puts the content at the pixel rect, the layer filling it at the pixel space's density.
void host_window_place(HostWindow *window, int x, int y, int width, int height);
// Changes the content's size, where the host keeps a resized window (on macOS, its bottom-left corner stays).
void host_window_resize(HostWindow *window, int width, int height);
// fullscreen_space windows: into (1) or out of (0) a fullscreen space of their own; the move is animated and
// finishes later.
void host_window_set_fullscreen(HostWindow *window, int fullscreen);
int host_window_is_fullscreen(HostWindow *window);
// Makes the window cover the main screen, borderless style kept; while it is shown the menu bar and the Dock are
// hidden. The layer is width x height pixels, as large as fits the screen at that aspect ratio, centred on black.
// Returns 0 (and does nothing) when there is no screen.
int host_window_place_covering(HostWindow *window, int width, int height);
// The content's rect in pixels (where it actually is, also for a covering window).
void host_window_content(HostWindow *window, int *x, int *y, int *width, int *height);
// Every window's layer back to the pixel space's density (after the pixel space changed).
void host_windows_reset_layer_density(void);
// Writes the window's frame, its layer's place and density, and the app's state to `text`, for logs.
void host_window_describe(HostWindow *window, char *text, int size);
// Writes the layer's real state (a driver may change it) to `text`, for logs.
void host_layer_describe(void *layer, char *text, int size);

// How far a window frame of this style reaches beyond the content on each side, in pixels.
void host_frame_insets(HostWindowStyle style, int *left, int *top, int *right, int *bottom);

// ---------------- the cursor ----------------

typedef struct HostCursor HostCursor;

void host_cursor_position(int *x, int *y);   // pixels on the desktop
void host_cursor_move(int x, int y);          // without the move counting as mouse motion
void host_cursor_show(int visible);
// A cursor from a 32-bit BGRA image (straight alpha, top row first) with its hot spot, one image pixel per pixel.
HostCursor *host_cursor_new(const uint8_t *bgra, int width, int height, int hot_x, int hot_y);
void host_cursor_free(HostCursor *cursor);   // the system arrow comes back if it was the current one
// Shows the cursor: NULL for the system arrow; blank = 1 for no image at all.
void host_cursor_set(HostCursor *cursor, int blank);
// keep = 1: the cursor set with host_cursor_set stays over the app's windows, where the host would otherwise put
// its arrow back. Off by default.
void host_cursor_keep(int keep);
