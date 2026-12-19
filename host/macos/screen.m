// host/screen.h on macOS: NSScreen, NSWindow frames and AppKit's current event, and CoreGraphics' display modes.
#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>
#include <errno.h>
#include <math.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include "host/screen.h"
#include "host/macos/ui_thread.h"
#include "host/macos/window_internal.h"

// ---------------- screens ----------------

static uint32_t display_of(NSScreen *screen) {
    return [screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
}

// the screen of the display; 0 (or one not connected): the screen with the key window
static NSScreen *screen_of(uint32_t display) {
    if (display)
        for (NSScreen *screen in NSScreen.screens)
            if (display_of(screen) == display)
                return screen;
    return NSScreen.mainScreen;
}

// the window's screen, else the one with the key window
static NSScreen *window_screen(NSWindow *ns_window) {
    return ns_window.screen ?: NSScreen.mainScreen;
}

// AppKit's y (up, from the bottom of the main display) to the desktop's (down, from its top), and back: the same sum
static double flip_y(double y) {
    return NSScreen.screens.firstObject.frame.size.height - y;
}

int host_screens(HostScreen *screens, int max) {
    __block int count = 0;
    host_on_main(^{
        for (NSScreen *screen in NSScreen.screens) {
            if (count >= max)
                break;
            HostScreen *entry = &screens[count++];
            memset(entry, 0, sizeof *entry);
            entry->id = display_of(screen);
            snprintf(entry->name, sizeof entry->name, "%s", screen.localizedName.UTF8String ?: "");
            entry->backing_scale = screen.backingScaleFactor;
            entry->backing_width = (int)(screen.frame.size.width * screen.backingScaleFactor);
            entry->backing_height = (int)(screen.frame.size.height * screen.backingScaleFactor);
        }
    });
    return count;
}

uint32_t host_window_display(HostWindow *window) {
    NSScreen *screen = window_screen(host_ns_window(window));
    return screen ? display_of(screen) : 0;
}

// ---------------- the panel's own pixels ----------------

#define DISPLAY_MODE_NATIVE_FLAG 0x02000000   // kDisplayModeNativeFlag (IOGraphicsTypes.h)

static CFArrayRef all_modes(CGDirectDisplayID display) {
    NSDictionary *options = @{(__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes : @YES};
    return CGDisplayCopyAllDisplayModes(display, (__bridge CFDictionaryRef)options);
}

int host_display_panel_pixels(uint32_t display, int *panel_width, int *panel_height) {
    int best_width = 0;
    int best_height = 0;
    CFArrayRef modes = all_modes(display);
    for (CFIndex i = 0; modes && i < CFArrayGetCount(modes); i++) {
        CGDisplayModeRef mode = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        if (!(CGDisplayModeGetIOFlags(mode) & DISPLAY_MODE_NATIVE_FLAG))
            continue;
        int width = (int)CGDisplayModeGetPixelWidth(mode);
        int height = (int)CGDisplayModeGetPixelHeight(mode);
        if ((long)width * height > (long)best_width * best_height) {
            best_width = width;
            best_height = height;
        }
    }
    if (modes)
        CFRelease(modes);
    *panel_width = best_width;
    *panel_height = best_height;
    return best_width > 0;
}

// how well a mode with the panel's pixels suits the desktop: usable for the desktop first, then the current HiDPI
// scale, then the current refresh rate, then the faster
static double panel_mode_score(CGDisplayModeRef mode, int panel_width, double scale, double hz) {
    double mode_hz = CGDisplayModeGetRefreshRate(mode);
    return (CGDisplayModeIsUsableForDesktopGUI(mode) ? 1000 : 0) +
           (fabs(CGDisplayModeGetWidth(mode) * scale - panel_width) < 1 ? 100 : 0) +
           (fabs(mode_hz - hz) < 0.5 ? 10 : 0) + mode_hz / 1000;
}

// the best mode with exactly the panel's pixels (retained), or NULL; never a slower refresh (a TV with 4K only at
// 30 Hz)
static CGDisplayModeRef best_panel_mode(CGDirectDisplayID display, int panel_width, int panel_height, double scale,
                                        double hz) {
    CGDisplayModeRef best = NULL;
    double best_score = -1;
    CFArrayRef modes = all_modes(display);
    for (CFIndex i = 0; modes && i < CFArrayGetCount(modes); i++) {
        CGDisplayModeRef mode = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        if ((int)CGDisplayModeGetPixelWidth(mode) != panel_width ||
            (int)CGDisplayModeGetPixelHeight(mode) != panel_height)
            continue;
        double mode_hz = CGDisplayModeGetRefreshRate(mode);
        if (hz > 0 && mode_hz > 0 && mode_hz < hz - 0.5)
            continue;
        double score = panel_mode_score(mode, panel_width, scale, hz);
        if (score > best_score) {
            best_score = score;
            best = mode;
        }
    }
    if (best)
        CGDisplayModeRetain(best);
    if (modes)
        CFRelease(modes);
    return best;
}

// the mode to switch the display to (retained), or NULL when its current mode already has the panel's pixels
static CGDisplayModeRef panel_pick(CGDirectDisplayID display, HostPanelSwitch *report) {
    if (!host_display_panel_pixels(display, &report->panel_width, &report->panel_height))
        return NULL;
    CGDisplayModeRef current = CGDisplayCopyDisplayMode(display);
    if (!current)
        return NULL;
    size_t current_pixel_width = CGDisplayModeGetPixelWidth(current);
    size_t current_pixel_height = CGDisplayModeGetPixelHeight(current);
    size_t current_width = CGDisplayModeGetWidth(current);
    double hz = CGDisplayModeGetRefreshRate(current);
    double scale = current_width ? (double)current_pixel_width / current_width : 1;
    CGDisplayModeRelease(current);
    if ((int)current_pixel_width == report->panel_width && (int)current_pixel_height == report->panel_height)
        return NULL;
    CGDisplayModeRef best = best_panel_mode(display, report->panel_width, report->panel_height, scale, hz);
    if (!best)
        return NULL;
    report->width = (int)current_width;
    report->height = current_width ? (int)(current_pixel_height * current_width / current_pixel_width) : 0;
    report->pixel_width = (int)current_pixel_width;
    report->pixel_height = (int)current_pixel_height;
    report->refresh_hz = hz;
    report->new_width = (int)CGDisplayModeGetWidth(best);
    report->new_height = (int)CGDisplayModeGetHeight(best);
    report->new_refresh_hz = CGDisplayModeGetRefreshRate(best);
    return best;
}

int host_display_use_panel_pixels(uint32_t display, HostPanelSwitch *report) {
    memset(report, 0, sizeof *report);
    CGDisplayModeRef mode = panel_pick(display, report);
    if (!mode)
        return 0;
    CGDisplayConfigRef config;
    CGError error = CGBeginDisplayConfiguration(&config);
    if (error == kCGErrorSuccess) {
        CGConfigureDisplayWithDisplayMode(config, display, mode, NULL);
        error = CGCompleteDisplayConfiguration(config, kCGConfigureForAppOnly);
    }
    CGDisplayModeRelease(mode);
    if (error == kCGErrorSuccess)
        return 1;
    report->error = error;
    return -1;
}

void host_displays_restore_modes(void) {
    CGRestorePermanentDisplayConfiguration();
}

// ---------------- a window on the desktop ----------------

void host_window_top_left(HostWindow *window, double *x, double *y) {
    NSRect frame = host_ns_window(window).frame;
    *x = frame.origin.x;
    *y = flip_y(NSMaxY(frame));
}

void host_window_set_top_left(HostWindow *window, double x, double y) {
    [host_ns_window(window) setFrameTopLeftPoint:NSMakePoint(x, flip_y(y))];
}

void host_window_center_on(HostWindow *window, uint32_t display) {
    NSWindow *ns_window = host_ns_window(window);
    NSRect area = display ? screen_of(display).visibleFrame : window_screen(ns_window).visibleFrame;
    NSRect frame = ns_window.frame;
    frame.origin.x = round(NSMidX(area) - frame.size.width / 2);
    frame.origin.y = round(NSMidY(area) - frame.size.height / 2);
    if (NSMaxY(frame) > NSMaxY(area))   // taller than the area: the title bar stays reachable
        frame.origin.y = NSMaxY(area) - frame.size.height;
    if (frame.origin.x < NSMinX(area))
        frame.origin.x = NSMinX(area);
    [ns_window setFrameOrigin:frame.origin];
}

// how much of a window's title bar has to stay in the usable area, in points: its height, and its width at the side
#define REACHABLE_HEIGHT 40
#define REACHABLE_WIDTH 80

void host_window_keep_title_bar_reachable(HostWindow *window) {
    NSWindow *ns_window = host_ns_window(window);
    NSRect area = window_screen(ns_window).visibleFrame;
    NSRect frame = ns_window.frame;
    NSPoint top_left = NSMakePoint(frame.origin.x, NSMaxY(frame));
    if (top_left.y > NSMaxY(area))
        top_left.y = NSMaxY(area);
    if (top_left.y - REACHABLE_HEIGHT < NSMinY(area))
        top_left.y = NSMinY(area) + REACHABLE_HEIGHT;
    if (top_left.x + frame.size.width < NSMinX(area) + REACHABLE_WIDTH)
        top_left.x = NSMinX(area) + REACHABLE_WIDTH - frame.size.width;
    if (top_left.x > NSMaxX(area) - REACHABLE_WIDTH)
        top_left.x = NSMaxX(area) - REACHABLE_WIDTH;
    [ns_window setFrameTopLeftPoint:top_left];
}

void host_window_move_to_display(HostWindow *window, uint32_t display) {
    NSWindow *ns_window = host_ns_window(window);
    NSScreen *screen = display ? screen_of(display) : window_screen(ns_window);
    if (!screen || ns_window.screen == screen)
        return;
    NSRect visible = screen.visibleFrame;
    NSRect frame = ns_window.frame;
    frame.size.width = MIN(frame.size.width, visible.size.width);
    frame.size.height = MIN(frame.size.height, visible.size.height);
    frame.origin.x = NSMidX(visible) - frame.size.width / 2;
    frame.origin.y = NSMidY(visible) - frame.size.height / 2;
    [ns_window setFrame:frame display:YES];
}

void host_window_fit_size(HostWindow *window, uint32_t display, double *width, double *height) {
    NSWindow *ns_window = host_ns_window(window);
    NSRect area = screen_of(display).visibleFrame;
    double chrome_width = ns_window.frame.size.width - ns_window.contentLayoutRect.size.width;
    double chrome_height = ns_window.frame.size.height - ns_window.contentLayoutRect.size.height;
    double fit = fmin((area.size.width - chrome_width) / *width, (area.size.height - chrome_height) / *height);
    if (fit < 1 && fit > 0) {
        *width = floor(*width * fit);
        *height = floor(*height * fit);
    }
}

void host_window_content_points(HostWindow *window, double *width, double *height) {
    NSSize size = host_ns_window(window).contentView.bounds.size;
    *width = size.width;
    *height = size.height;
}

double host_window_backing_scale(HostWindow *window) {
    return host_ns_window(window).backingScaleFactor;
}

void host_window_content_middle(HostWindow *window, double *x, double *y) {
    NSWindow *ns_window = host_ns_window(window);
    NSRect frame = [ns_window convertRectToScreen:ns_window.contentView.frame];
    *x = NSMidX(frame);
    *y = flip_y(NSMidY(frame));
}

// ---------------- covering a display ----------------

// what host_window_cover keeps, for each window it covers (by NSWindow, which outlives none of them)
@interface KeptFrame : NSObject
@property NSRect frame;
@property NSWindowStyleMask style;
@end
@implementation KeptFrame
@end
static NSMapTable<NSWindow *, KeptFrame *> *kept_frames;

static KeptFrame *kept_frame_of(NSWindow *ns_window) {
    if (!kept_frames)
        kept_frames = [NSMapTable weakToStrongObjectsMapTable];
    KeptFrame *kept = [kept_frames objectForKey:ns_window];
    if (!kept) {
        kept = [KeptFrame new];
        [kept_frames setObject:kept forKey:ns_window];
    }
    return kept;
}

static void make_key(NSWindow *ns_window) {
    [ns_window makeKeyAndOrderFront:nil];
    [ns_window makeFirstResponder:ns_window.contentView];
}

void host_window_cover(HostWindow *window, uint32_t display) {
    NSWindow *ns_window = host_ns_window(window);
    KeptFrame *kept = kept_frame_of(ns_window);
    kept.frame = ns_window.frame;
    kept.style = ns_window.styleMask;
    ns_window.styleMask = NSWindowStyleMaskBorderless;
    NSApp.presentationOptions = NSApplicationPresentationHideDock | NSApplicationPresentationHideMenuBar;
    [ns_window setFrame:screen_of(display).frame display:YES];
    make_key(ns_window);
}

void host_window_end_cover(HostWindow *window) {
    NSWindow *ns_window = host_ns_window(window);
    KeptFrame *kept = kept_frame_of(ns_window);
    NSApp.presentationOptions = NSApplicationPresentationDefault;
    ns_window.styleMask = kept.style;
    [ns_window setFrame:kept.frame display:YES];
    make_key(ns_window);
}

void host_window_cover_again(HostWindow *window) {
    NSWindow *ns_window = host_ns_window(window);
    [ns_window setFrame:window_screen(ns_window).frame display:YES];
}

void host_window_restore_kept_frame(HostWindow *window) {
    NSWindow *ns_window = host_ns_window(window);
    [ns_window setFrame:kept_frame_of(ns_window).frame display:YES];
}

// ---------------- the window's standing ----------------

int host_window_in_front(HostWindow *window) {
    return NSApp.isActive && host_ns_window(window).isKeyWindow;
}

int host_window_is_key(HostWindow *window) {
    return host_ns_window(window).isKeyWindow;
}

int host_window_on_screen(HostWindow *window) {
    NSWindow *ns_window = host_ns_window(window);
    return ns_window.isVisible && (ns_window.occlusionState & NSWindowOcclusionStateVisible);
}

void host_window_bring_forward(HostWindow *window) {
    NSWindow *ns_window = host_ns_window(window);
    [ns_window orderFrontRegardless];
    [ns_window makeKeyWindow];
    [NSApp activateIgnoringOtherApps:YES];
    [NSRunningApplication.currentApplication activateWithOptions:NSApplicationActivateAllWindows];
}

void host_window_show_inactive(HostWindow *window) {
    NSWindow *ns_window = host_ns_window(window);
    [ns_window orderFrontRegardless];
    [ns_window makeFirstResponder:ns_window.contentView];
}

void host_window_make_key(HostWindow *window) {
    make_key(host_ns_window(window));
}

int host_window_number(HostWindow *window) {
    NSWindow *ns_window = host_ns_window(window);
    return ns_window ? (int)ns_window.windowNumber : 0;
}

int host_visible_window_numbers(int *numbers, int max) {
    __block int count = 0;
    host_on_main(^{
        for (NSWindow *ns_window in NSApp.windows)
            if (count < max && ns_window.isVisible && ns_window.windowNumber > 0)
                numbers[count++] = (int)ns_window.windowNumber;
    });
    return count;
}

extern char **environ;

int host_window_capture(int number, const char *path) {
    char number_text[16];
    snprintf(number_text, sizeof number_text, "%d", number);
    char *arguments[] = { "screencapture", "-x", "-o", "-l", number_text, (char *)path, NULL };
    pid_t pid;
    if (posix_spawn(&pid, "/usr/sbin/screencapture", NULL, NULL, arguments, environ) != 0)
        return -1;
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

void host_layer_tag_srgb(void *layer) {
    CGColorSpaceRef color_space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    ((__bridge CAMetalLayer *)layer).colorspace = color_space;
    CGColorSpaceRelease(color_space);
}

// ---------------- the event being handled ----------------

uint32_t host_key_modifiers(void) {
    NSEvent *event = NSApp.currentEvent;
    NSEventModifierFlags flags = NSEvent.modifierFlags;
    if (event && (event.type == NSEventTypeKeyDown || event.type == NSEventTypeKeyUp ||
                  event.type == NSEventTypeFlagsChanged))
        flags = event.modifierFlags;
    uint32_t modifiers = 0;
    if (flags & NSEventModifierFlagShift)
        modifiers |= HOST_MODIFIER_SHIFT;
    if (flags & NSEventModifierFlagControl)
        modifiers |= HOST_MODIFIER_CONTROL;
    if (flags & NSEventModifierFlagOption)
        modifiers |= HOST_MODIFIER_OPTION;
    if (flags & NSEventModifierFlagCommand)
        modifiers |= HOST_MODIFIER_COMMAND;
    if (flags & NSEventModifierFlagFunction)
        modifiers |= HOST_MODIFIER_FUNCTION;
    if (flags & NSEventModifierFlagCapsLock)
        modifiers |= HOST_MODIFIER_CAPS_LOCK;
    if (flags & NSEventModifierFlagNumericPad)
        modifiers |= HOST_MODIFIER_NUMERIC_PAD;
    if (flags & NSEventModifierFlagHelp)
        modifiers |= HOST_MODIFIER_HELP;
    return modifiers;
}

static const NSEventMask MOUSE_EVENTS = NSEventMaskLeftMouseDown | NSEventMaskLeftMouseUp | NSEventMaskRightMouseDown |
                                       NSEventMaskRightMouseUp | NSEventMaskOtherMouseDown | NSEventMaskOtherMouseUp |
                                       NSEventMaskMouseMoved | NSEventMaskLeftMouseDragged |
                                       NSEventMaskRightMouseDragged | NSEventMaskOtherMouseDragged;

int host_event_position(HostWindow *window, double *x_fraction, double *y_fraction) {
    NSWindow *ns_window = host_ns_window(window);
    NSEvent *event = NSApp.currentEvent;
    if (!ns_window || !event || event.window != ns_window || !(NSEventMaskFromType(event.type) & MOUSE_EVENTS))
        return 0;
    NSView *view = ns_window.contentView;
    NSPoint point = [view convertPoint:event.locationInWindow fromView:nil];
    NSSize size = view.bounds.size;
    *x_fraction = point.x / size.width;
    *y_fraction = (size.height - point.y) / size.height;
    return 1;
}

int host_event_is_title_bar_press(HostWindow *window) {
    NSWindow *ns_window = host_ns_window(window);
    NSEvent *event = NSApp.currentEvent;
    if (!ns_window || !event || event.window != ns_window || event.type != NSEventTypeLeftMouseDown)
        return 0;
    NSView *content = ns_window.contentView;
    return !NSPointInRect(event.locationInWindow, [content convertRect:content.bounds toView:nil]);
}

int host_event_is_left_drag(void) {
    NSEventType type = NSApp.currentEvent.type;
    return type == NSEventTypeLeftMouseDown || type == NSEventTypeLeftMouseDragged;
}

int host_event_scroll_phase(void) {
    NSEvent *event = NSApp.currentEvent;
    if (!event || event.type != NSEventTypeScrollWheel)
        return HOST_SCROLL_NONE;
    if (event.momentumPhase != NSEventPhaseNone)
        return HOST_SCROLL_MOMENTUM;
    if (event.phase == NSEventPhaseBegan)
        return HOST_SCROLL_BEGAN;
    return HOST_SCROLL_OTHER;
}

// ---------------- notices ----------------

// The host window is its own delegate, so these are observed. Delivered at once (no queue), as a delegate's would be,
// so NSApp.currentEvent is the event that caused them.
static void observe(NSNotificationName name, void (*notice)(HostWindow *window)) {
    if (!notice)
        return;
    [[NSNotificationCenter defaultCenter] addObserverForName:name
                                                      object:nil
                                                       queue:nil
                                                  usingBlock:^(NSNotification *notification) {
                                                      HostWindow *window = host_window_of(notification.object);
                                                      if (window)
                                                          notice(window);
                                                  }];
}

void host_windows_notify(const HostWindowNotices *notices) {
    observe(NSWindowWillEnterFullScreenNotification, notices->entering_fullscreen);
    observe(NSWindowDidEnterFullScreenNotification, notices->entered_fullscreen);
    observe(NSWindowWillExitFullScreenNotification, notices->leaving_fullscreen);
    observe(NSWindowDidExitFullScreenNotification, notices->left_fullscreen);
    observe(NSWindowDidChangeScreenNotification, notices->changed_display);
    observe(NSWindowWillMoveNotification, notices->will_move);
    if (!notices->displays_changed)
        return;
    void (*displays_changed)(void) = notices->displays_changed;
    [[NSNotificationCenter defaultCenter] addObserverForName:NSApplicationDidChangeScreenParametersNotification
                                                      object:nil
                                                       queue:NSOperationQueue.mainQueue
                                                  usingBlock:^(NSNotification *notification) {
                                                      (void)notification;
                                                      displays_changed();
                                                  }];
}

// ---------------- the app ----------------

static id awake_activity;   // held for as long as the app runs: the activity ends when it is released

void host_app_keep_awake(void) {
    awake_activity = [[NSProcessInfo processInfo]
        beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep | NSActivityLatencyCritical
                          reason:@"game"];
}

void host_frontmost_app_name(char *name, int size) {
    __block NSString *frontmost = nil;
    host_on_main(^{
        frontmost = NSWorkspace.sharedWorkspace.frontmostApplication.localizedName;
    });
    snprintf(name, (size_t)size, "%s", frontmost.UTF8String ?: "?");
}
