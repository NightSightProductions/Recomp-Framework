// host/display.h on macOS: CoreGraphics' display list and display modes.
#include <CoreGraphics/CoreGraphics.h>
#include <stdlib.h>
#include "host/display.h"

static HostDisplayMode mode_of(CGDisplayModeRef mode) {
    HostDisplayMode result = {
        .pixel_width = (uint32_t)CGDisplayModeGetPixelWidth(mode),
        .pixel_height = (uint32_t)CGDisplayModeGetPixelHeight(mode),
        .point_width = (uint32_t)CGDisplayModeGetWidth(mode),
        .point_height = (uint32_t)CGDisplayModeGetHeight(mode),
        .refresh_hz = CGDisplayModeGetRefreshRate(mode),
    };
    return result;
}

// every mode of the display, with the low-resolution duplicates of HiDPI modes (the 1x versions)
static int all_modes(CGDirectDisplayID id, HostDisplayMode **modes) {
    const void *keys[] = {kCGDisplayShowDuplicateLowResolutionModes};
    const void *values[] = {kCFBooleanTrue};
    CFDictionaryRef options = CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
                                                 &kCFTypeDictionaryValueCallBacks);
    CFArrayRef list = CGDisplayCopyAllDisplayModes(id, options);
    CFRelease(options);
    int count = list ? (int)CFArrayGetCount(list) : 0;
    *modes = calloc(count ? count : 1, sizeof(HostDisplayMode));
    for (int k = 0; k < count; k++)
        (*modes)[k] = mode_of((CGDisplayModeRef)CFArrayGetValueAtIndex(list, k));
    if (list)
        CFRelease(list);
    return count;
}

int host_displays(HostDisplay *displays, int max) {
    CGDirectDisplayID ids[16];
    uint32_t count = 0;
    if (max > 16)
        max = 16;
    if (CGGetActiveDisplayList((uint32_t)max, ids, &count) != kCGErrorSuccess)
        count = 0;
    // the main display first
    CGDirectDisplayID main = CGMainDisplayID();
    for (uint32_t k = 1; k < count; k++) {
        if (ids[k] == main) {
            ids[k] = ids[0];
            ids[0] = main;
        }
    }
    if (!count) {
        ids[0] = main;
        count = 1;
    }
    int filled = 0;
    for (uint32_t k = 0; k < count; k++) {
        CGDisplayModeRef current = CGDisplayCopyDisplayMode(ids[k]);
        if (!current)
            continue;
        HostDisplay *display = &displays[filled++];
        display->id = ids[k];
        display->current = mode_of(current);
        CGDisplayModeRelease(current);
        CGRect bounds = CGDisplayBounds(ids[k]);
        display->x = bounds.origin.x;
        display->y = bounds.origin.y;
        display->point_width = bounds.size.width;
        display->mode_count = all_modes(ids[k], &display->modes);
    }
    return filled;
}

void host_main_display_points(double *width, double *height) {
    CGRect bounds = CGDisplayBounds(CGMainDisplayID());
    *width = bounds.size.width;
    *height = bounds.size.height;
}

double host_main_display_pixels_per_point(void) {
    CGDirectDisplayID main = CGMainDisplayID();
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(main);
    double points = CGDisplayBounds(main).size.width;
    double ratio = 0;
    if (mode && points > 0)
        ratio = CGDisplayModeGetPixelWidth(mode) / points;
    if (mode)
        CGDisplayModeRelease(mode);
    return ratio;
}

void host_main_display_millimetres(double *width, double *height) {
    CGSize size = CGDisplayScreenSize(CGMainDisplayID());
    *width = size.width;
    *height = size.height;
}

void host_display_set_gamma(uint32_t id, int entries, const float *red, const float *green, const float *blue) {
    CGSetDisplayTransferByTable(id, (uint32_t)entries, red, green, blue);
}
