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
int rt_raw_mouse_registered(void);   // rawinput.c
static atomic_int app_active = 1;

void rt_hid_mouse_app_active(int active) {
    app_active = active;
}

// IOHID's callback for every input value of a matched device: relative X or Y motion goes to raw input.
static void on_value(void *context, IOReturn result, void *sender, IOHIDValueRef value) {
    IOHIDElementRef element = IOHIDValueGetElement(value);
    if (IOHIDElementGetUsagePage(element) != kHIDPage_GenericDesktop || !IOHIDElementIsRelative(element))
        return;
    uint32_t usage = IOHIDElementGetUsage(element);
    if (usage != kHIDUsage_GD_X && usage != kHIDUsage_GD_Y)
        return;
    long counts = IOHIDValueGetIntegerValue(value);
    if (!counts || !app_active || !rt_raw_mouse_registered())
        return;
    if (usage == kHIDUsage_GD_X)
        rt_raw_mouse_counts((int)counts, 0);
    else
        rt_raw_mouse_counts(0, (int)counts);
}

// started once, on the main thread (its run loop delivers the values)
void rt_hid_mouse_start(void) {
    if (!rt_game.raw_mouse_hid)
        return;
    static int started;
    if (started++)
        return;
    dispatch_async(dispatch_get_main_queue(), ^{
        IOHIDManagerRef manager = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
        NSArray *mice_and_pointers = @[
            @{@kIOHIDDeviceUsagePageKey : @(kHIDPage_GenericDesktop),
              @kIOHIDDeviceUsageKey : @(kHIDUsage_GD_Mouse)},
            @{@kIOHIDDeviceUsagePageKey : @(kHIDPage_GenericDesktop),
              @kIOHIDDeviceUsageKey : @(kHIDUsage_GD_Pointer)}
        ];
        IOHIDManagerSetDeviceMatchingMultiple(manager, (__bridge CFArrayRef)mice_and_pointers);
        IOHIDManagerRegisterInputValueCallback(manager, on_value, NULL);
        IOHIDManagerScheduleWithRunLoop(manager, CFRunLoopGetMain(), kCFRunLoopDefaultMode);
        IOReturn opened = IOHIDManagerOpen(manager, kIOHIDOptionsTypeNone);
        rt_log("[rawinput] mouse counts from IOHID: %s (0x%x)\n",
               opened == kIOReturnSuccess ? "on" : "not available, cursor deltas instead", opened);
    });
}
