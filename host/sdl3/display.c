// host/display.h on SDL3: SDL's display list and fullscreen modes.
//
// An SDL display mode has its size in desktop points and a pixel density; the pixels are the two multiplied.
// SDL3 has no gamma ramps (SDL2's were removed), so host_display_set_gamma does nothing here: a game's brightness
// setting has no effect until the graphics side applies the ramp when it presents, as win32's Metal renderer does.
#include <SDL3/SDL.h>
#include <stdlib.h>
#include "host/display.h"
#include "host/sdl3/start.h"

static HostDisplayMode mode_of(const SDL_DisplayMode *mode) {
    HostDisplayMode result = {
        .pixel_width = (uint32_t)(mode->w * mode->pixel_density + 0.5f),
        .pixel_height = (uint32_t)(mode->h * mode->pixel_density + 0.5f),
        .point_width = (uint32_t)mode->w,
        .point_height = (uint32_t)mode->h,
        .refresh_hz = mode->refresh_rate,
    };
    return result;
}

static int all_modes(SDL_DisplayID id, HostDisplayMode **modes) {
    int count = 0;
    SDL_DisplayMode **list = SDL_GetFullscreenDisplayModes(id, &count);
    if (!list)
        count = 0;
    *modes = calloc(count ? count : 1, sizeof(HostDisplayMode));
    for (int k = 0; k < count; k++)
        (*modes)[k] = mode_of(list[k]);
    SDL_free(list);
    return count;
}

int host_displays(HostDisplay *displays, int max) {
    if (!host_sdl_start(SDL_INIT_VIDEO))
        return 0;
    int count = 0;
    SDL_DisplayID *ids = SDL_GetDisplays(&count);
    if (!ids)
        return 0;
    // the main display first
    SDL_DisplayID main_display = SDL_GetPrimaryDisplay();
    for (int k = 1; k < count; k++) {
        if (ids[k] == main_display) {
            ids[k] = ids[0];
            ids[0] = main_display;
        }
    }
    int filled = 0;
    for (int k = 0; k < count && filled < max; k++) {
        const SDL_DisplayMode *current = SDL_GetCurrentDisplayMode(ids[k]);
        SDL_Rect bounds;
        if (!current || !SDL_GetDisplayBounds(ids[k], &bounds))
            continue;
        HostDisplay *display = &displays[filled++];
        display->id = ids[k];
        display->current = mode_of(current);
        display->x = bounds.x;
        display->y = bounds.y;
        display->point_width = bounds.w;
        display->mode_count = all_modes(ids[k], &display->modes);
    }
    SDL_free(ids);
    return filled;
}

void host_main_display_points(double *width, double *height) {
    SDL_Rect bounds;
    *height = 0;
    *width = 0;
    if (host_sdl_start(SDL_INIT_VIDEO) && SDL_GetDisplayBounds(SDL_GetPrimaryDisplay(), &bounds)) {
        *width = bounds.w;
        *height = bounds.h;
    }
}

double host_main_display_pixels_per_point(void) {
    if (!host_sdl_start(SDL_INIT_VIDEO))
        return 0;
    const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(SDL_GetPrimaryDisplay());
    return mode ? mode->pixel_density : 0;
}

void host_main_display_millimetres(double *width, double *height) {
    // SDL doesn't tell a display's physical size
    *width = 0;
    *height = 0;
}

void host_display_set_gamma(uint32_t id, int entries, const float *red, const float *green, const float *blue) {
    (void)id;
    (void)entries;
    (void)red;
    (void)green;
    (void)blue;
}
