// Raw mouse counts for Windows Raw Input (rt_game.raw_mouse_hid). On Windows, WM_INPUT mouse motion is the device's
// own counts (its DPI, no pointer acceleration), and a raw-input game's sensitivity is scaled for them (id Tech 7).
// AppKit's event deltas are cursor points after macOS's acceleration curve: a smaller, reshaped signal that makes such
// a game feel slow and sluggish at any sensitivity. IOHID reports the counts themselves (relative X/Y of every mouse;
// no Input Monitoring permission is needed for pointing devices), so they feed raw input here, while the app is
// active and the game has the mouse registered. Devices that report no relative motion this way (trackpads) keep
// using the event deltas: rawinput.c drops those only while counts have arrived recently.
#import <Foundation/Foundation.h>
#include <IOKit/hid/IOHIDManager.h>
#include <stdatomic.h>
#include <time.h>
#include "rt.h"
#include "game.h"

void rt_raw_mouse_counts(int dx, int dy);   // rawinput.c
int rt_raw_mouse_registered(void);          // rawinput.c
static atomic_int app_active = 1;
void rt_hid_mouse_app_active(int a) { app_active = a; }

static void on_value(void *ctx, IOReturn r, void *sender, IOHIDValueRef v) {
    IOHIDElementRef e = IOHIDValueGetElement(v);
    if (IOHIDElementGetUsagePage(e) != kHIDPage_GenericDesktop || !IOHIDElementIsRelative(e)) return;
    uint32_t u = IOHIDElementGetUsage(e);
    if (u != kHIDUsage_GD_X && u != kHIDUsage_GD_Y) return;
    long d = IOHIDValueGetIntegerValue(v);
    if (!d || !app_active || !rt_raw_mouse_registered()) return;
    if (u == kHIDUsage_GD_X) rt_raw_mouse_counts((int)d, 0); else rt_raw_mouse_counts(0, (int)d);
}

// started once, on the main thread (its run loop delivers the values)
void rt_hid_mouse_start(void) {
    if (!rt_game.raw_mouse_hid) return;
    static int started;
    if (started++) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        IOHIDManagerRef m = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
        NSArray *match = @[ @{ @kIOHIDDeviceUsagePageKey: @(kHIDPage_GenericDesktop), @kIOHIDDeviceUsageKey: @(kHIDUsage_GD_Mouse) },
                            @{ @kIOHIDDeviceUsagePageKey: @(kHIDPage_GenericDesktop), @kIOHIDDeviceUsageKey: @(kHIDUsage_GD_Pointer) } ];
        IOHIDManagerSetDeviceMatchingMultiple(m, (__bridge CFArrayRef)match);
        IOHIDManagerRegisterInputValueCallback(m, on_value, NULL);
        IOHIDManagerScheduleWithRunLoop(m, CFRunLoopGetMain(), kCFRunLoopDefaultMode);
        IOReturn r = IOHIDManagerOpen(m, kIOHIDOptionsTypeNone);
        rt_log("[rawinput] mouse counts from IOHID: %s (0x%x)\n", r == kIOReturnSuccess ? "on" : "not available, cursor deltas instead", r);
    });
}
