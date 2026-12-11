// host/display.h on iOS: the one screen the app is on, with its one mode. (An external display mirrors it.)
#include <stdlib.h>
#include "host/display.h"
#include "host/ios/app.h"

static HostDisplayMode screen_mode(void) {
    double width;
    double height;
    double pixels_per_point;
    double refresh_hz;
    host_ios_screen(&width, &height, &pixels_per_point, &refresh_hz);
    HostDisplayMode mode = {
        .pixel_width = (uint32_t)(width * pixels_per_point + 0.5),
        .pixel_height = (uint32_t)(height * pixels_per_point + 0.5),
        .point_width = (uint32_t)width,
        .point_height = (uint32_t)height,
        .refresh_hz = refresh_hz,
    };
    return mode;
}

int host_displays(HostDisplay *displays, int max) {
    if (max < 1)
        return 0;
    HostDisplay *display = &displays[0];
    display->id = 0;
    display->current = screen_mode();
    display->x = 0;
    display->y = 0;
    display->point_width = display->current.point_width;
    display->modes = calloc(1, sizeof(HostDisplayMode));
    display->modes[0] = display->current;
    display->mode_count = 1;
    return 1;
}

void host_main_display_points(double *width, double *height) {
    double pixels_per_point;
    double refresh_hz;
    host_ios_screen(width, height, &pixels_per_point, &refresh_hz);
}

double host_main_display_pixels_per_point(void) {
    double width;
    double height;
    double pixels_per_point;
    double refresh_hz;
    host_ios_screen(&width, &height, &pixels_per_point, &refresh_hz);
    return pixels_per_point;
}

void host_main_display_millimetres(double *width, double *height) {
    // iOS doesn't tell an app its screen's physical size
    *width = 0;
    *height = 0;
}

void host_display_set_gamma(uint32_t id, int entries, const float *red, const float *green, const float *blue) {
    // an iOS app can't change the screen's gamma
    (void)id;
    (void)entries;
    (void)red;
    (void)green;
    (void)blue;
}
