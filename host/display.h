// The host's displays: their modes, where they sit on the desktop, and their gamma. win64's monitors and display
// modes (display.c) are built from these. Each OS's version is host/<os>/display.c.
#pragma once
#include <stdint.h>

typedef struct {
    uint32_t pixel_width;
    uint32_t pixel_height;
    // the size the desktop works in; on a HiDPI mode, fewer than the pixels
    uint32_t point_width;
    uint32_t point_height;
    double refresh_hz;                    // 0 when the display doesn't say
} HostDisplayMode;

typedef struct {
    uint32_t id;               // the host's name for the display, for host_display_set_gamma
    HostDisplayMode current;
    double x, y;               // the top-left corner on the desktop, in points
    double point_width;        // the width on the desktop, in points
    HostDisplayMode *modes;    // every mode it can be set to, low-resolution HiDPI ones too; free() it
    int mode_count;
} HostDisplay;

// The active displays, the main one first, at most `max`. Returns how many it filled.
int host_displays(HostDisplay *displays, int max);

// The main display's size on the desktop, in points (0 when the host can't tell). Quick, and safe on any thread.
void host_main_display_points(double *width, double *height);
// The main display's current mode: pixels per point across (2 on a HiDPI mode), or 0 when the host can't tell.
double host_main_display_pixels_per_point(void);
// The main display's physical size in millimetres (0 when the host can't tell).
void host_main_display_millimetres(double *width, double *height);

// Sets the display's gamma ramp: entries values per channel, from 0 to 1. The host restores it when the process
// exits.
void host_display_set_gamma(uint32_t id, int entries, const float *red, const float *green, const float *blue);
