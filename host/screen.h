// More of the desktop than host/window.h and host/display.h offer, for a window system that places its windows
// itself: the screens by name and their usable areas, switching a display to its panel's own pixels, a window's frame
// and covering a screen without a fullscreen space, the event being handled, the notices a window gets, and the app's
// standing with the system. win32's window system (win32/runtime/cocoa32.m) is built on it.
//
// macOS only so far (host/macos/screen.m, which a target adds to HOST_EXTRA after window.m); the SDL and iOS hosts
// don't have it yet.
//
// Positions are desktop points with the origin at the top-left of the main display, y down (as host/mouse.h's).
// Displays are named by HostDisplay.id (host/display.h). Unless a call says otherwise, it is made on the UI thread.
#pragma once
#include <stdint.h>
#include "host/window.h"

// ---------------- screens ----------------

typedef struct {
    uint32_t id;           // as HostDisplay.id
    char name[128];        // UTF-8, as the system's display settings show it
    double backing_scale;  // pixels per point (2 on a HiDPI mode)
    int backing_width;     // the screen's size in pixels: its points times its backing scale
    int backing_height;
} HostScreen;

// The screens, in the system's order (the main display first), at most `max`. Returns how many it filled. Any thread.
int host_screens(HostScreen *screens, int max);
// The display the window is on, else the one with the active window (0 when there is no screen).
uint32_t host_window_display(HostWindow *window);

// The display's panel: the largest of the modes the display marks as its native ones. 0 when it lists none.
int host_display_panel_pixels(uint32_t display, int *width, int *height);

// What host_display_use_panel_pixels did, for the runtime's log.
typedef struct {
    int width, height;              // the mode before, in points
    int pixel_width, pixel_height;  // and in pixels
    double refresh_hz;
    int panel_width, panel_height;
    int new_width, new_height;      // the mode switched to, in points (its pixels are the panel's)
    double new_refresh_hz;
    int error;                      // the host's error code when the switch failed
} HostPanelSwitch;

// Switches a display in a scaled mode (more or fewer pixels than its panel has) to the mode with its panel's own
// pixels, usable for the desktop, preferably at the same HiDPI scale and refresh rate and never at a slower one. The
// switch is for this process only: the system puts the player's mode back when it exits, however it exits. Returns 1
// when it switched, 0 when the display was already at its panel's pixels (or lists no mode that has them), -1 when the
// switch failed (report->error).
int host_display_use_panel_pixels(uint32_t display, HostPanelSwitch *report);
// Every display this process switched back to its own mode.
void host_displays_restore_modes(void);

// ---------------- a window on the desktop ----------------

// The window's top-left corner (of its frame, title bar included).
void host_window_top_left(HostWindow *window, double *x, double *y);
void host_window_set_top_left(HostWindow *window, double x, double y);
// The window in the middle of the display's usable area (below the menu bar, beside the Dock), its title bar kept in
// the area. display 0: the window's own display.
void host_window_center_on(HostWindow *window, uint32_t display);
// The title bar where the player can grab it: moved just enough to be on the window's display, the top left kept
// otherwise.
void host_window_keep_title_bar_reachable(HostWindow *window);
// The window centred on the display, no larger than its usable area; nothing when it is there already.
void host_window_move_to_display(HostWindow *window, uint32_t display);
// A content size scaled down, its aspect kept, until the window with its frame fits the display's usable area.
// display 0: the display with the active window.
void host_window_fit_size(HostWindow *window, uint32_t display, double *width, double *height);
// The content's size in points, and the screen's pixels per point where the window is.
void host_window_content_points(HostWindow *window, double *width, double *height);
double host_window_backing_scale(HostWindow *window);
// The middle of the content, on the desktop.
void host_window_content_middle(HostWindow *window, double *x, double *y);

// Covering a display without a fullscreen space: the window loses its frame and covers the whole display, with the
// menu bar and the Dock hidden, and becomes the key window. Its frame and style are kept, and put back exactly by
// host_window_end_cover. (host_window_place_covering, by contrast, covers the main display and letterboxes the
// content.)
void host_window_cover(HostWindow *window, uint32_t display);
void host_window_end_cover(HostWindow *window);
// After a display's mode changed: a covering window covers its display again.
void host_window_cover_again(HostWindow *window);
// The frame host_window_cover kept, set again (after the mode host_window_end_cover's display had is back).
void host_window_restore_kept_frame(HostWindow *window);

// ---------------- the window's standing ----------------

// The app is active and the window is the key window.
int host_window_in_front(HostWindow *window);
int host_window_is_key(HostWindow *window);
// Shown and at least partly visible on a screen.
int host_window_on_screen(HostWindow *window);
// Brings the window in front of every app's windows and asks for the app to be the active one. The system can turn
// that down (another app is in front): the window is in front regardless.
void host_window_bring_forward(HostWindow *window);
// The window in front without making the app active, taking the keyboard when the app has it.
void host_window_show_inactive(HostWindow *window);
// The window in front, with the keyboard.
void host_window_make_key(HostWindow *window);
// The layer a window system made for a window (a CAMetalLayer on macOS) tagged as holding sRGB colours, so the system
// converts them for the display.
void host_layer_tag_srgb(void *layer);
// The system's number for the window (screencapture -l takes it); 0 when it has none.
int host_window_number(HostWindow *window);
// The numbers of the app's windows that are shown, at most `max`; returns how many. Any thread.
int host_visible_window_numbers(int *numbers, int max);
// A PNG of the window with that system number, written to `path` (the system's screenshot tool, run without a shell, so
// the path is taken as it is). Waits for it; returns its exit status, -1 when it couldn't be started. Any thread.
int host_window_capture(int number, const char *path);

// ---------------- the event being handled ----------------

enum {
    HOST_MODIFIER_SHIFT = 1 << 0,
    HOST_MODIFIER_CONTROL = 1 << 1,
    HOST_MODIFIER_OPTION = 1 << 2,
    HOST_MODIFIER_COMMAND = 1 << 3,
    HOST_MODIFIER_FUNCTION = 1 << 4,
    HOST_MODIFIER_CAPS_LOCK = 1 << 5,
    HOST_MODIFIER_NUMERIC_PAD = 1 << 6,   // the key is on the numeric keypad (or is an arrow key)
    HOST_MODIFIER_HELP = 1 << 7,
};
// The modifier keys held (HOST_MODIFIER_*): the event being handled's when it is a key event, else the keyboard's now.
// HostKey has no Command or Fn.
uint32_t host_key_modifiers(void);
// Where the event being handled happened in the window's content, as fractions of its size from the top left; 0 when
// the event isn't a mouse event of this window (an event from the studio, RT_EMBED, has none).
int host_event_position(HostWindow *window, double *x_fraction, double *y_fraction);
// The event being handled is a press of the left button on the window's frame (its title bar) rather than its content.
int host_event_is_title_bar_press(HostWindow *window);
// The event being handled is the left button going down or dragging.
int host_event_is_left_drag(void);
enum {
    HOST_SCROLL_NONE,       // the event being handled isn't a scroll
    HOST_SCROLL_BEGAN,      // the fingers touched the trackpad
    HOST_SCROLL_MOMENTUM,   // the inertia after the fingers lifted
    HOST_SCROLL_OTHER,      // any other scroll (a wheel, or the fingers moving)
};
int host_event_scroll_phase(void);

// ---------------- notices ----------------

// What happens to the windows, on the UI thread, as it happens (the event that caused it is still being handled).
// Any of them may be NULL; the struct must stay valid.
typedef struct {
    void (*entered_fullscreen)(HostWindow *window);
    void (*leaving_fullscreen)(HostWindow *window);
    void (*left_fullscreen)(HostWindow *window);
    void (*changed_display)(HostWindow *window);
    void (*will_move)(HostWindow *window);
    // a display was added, removed or changed mode; queued after the event that caused it
    void (*displays_changed)(void);
    void (*entering_fullscreen)(HostWindow *window);
} HostWindowNotices;
// From now on, for every window host_window_new made. Once.
void host_windows_notify(const HostWindowNotices *notices);

// ---------------- the app ----------------

// The app is a game: the system doesn't slow it down when it is in the background or covered (no App Nap).
void host_app_keep_awake(void);
// The name of the app in front, UTF-8 ("?" when there is none). Any thread.
void host_frontmost_app_name(char *name, int size);
