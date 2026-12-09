// host/mouse.h on SDL3: SDL's relative mouse mode, and its global warp.
//
// Relative mode belongs to an SDL window, so these calls only work for a program whose windows are SDL's
// (host/sdl3/window.c). Unlike the macOS version, SDL also hides the cursor while it is held.
//
// Both calls may come from any thread and do their work on SDL's main thread without waiting for it: a game thread
// that holds the mouse must not have to wait for a UI thread that is itself waiting for the game.
#include <SDL3/SDL.h>
#include <stdint.h>
#include <stdlib.h>
#include "host/mouse.h"

// The window the mouse works in: the one with the keyboard, or else any.
static SDL_Window *mouse_window(void) {
    SDL_Window *window = SDL_GetKeyboardFocus();
    if (window)
        return window;
    SDL_Window **all = SDL_GetWindows(NULL);
    window = all ? all[0] : NULL;
    SDL_free(all);
    return window;
}

static void follow_on_main(void *context) {
    int follows = (int)(intptr_t)context;
    SDL_Window *window = mouse_window();
    if (window)
        SDL_SetWindowRelativeMouseMode(window, !follows);
}

int host_mouse_follow(int follows) {
    if (!SDL_WasInit(SDL_INIT_VIDEO))
        return -1;
    return SDL_RunOnMainThread(follow_on_main, (void *)(intptr_t)follows, false) ? 0 : -1;
}

typedef struct {
    float x, y;
} Warp;

// SDL reports a warp as mouse motion where the OS does. The motion SDL queued during the warp itself is dropped
// here; an OS that delivers it later (Windows, X11) still reports it.
static void warp_on_main(void *context) {
    Warp *warp = context;
    SDL_WarpMouseGlobal(warp->x, warp->y);
    SDL_FlushEvent(SDL_EVENT_MOUSE_MOTION);
    free(warp);
}

int host_mouse_warp(double x, double y) {
    if (!SDL_WasInit(SDL_INIT_VIDEO))
        return -1;
    Warp *warp = malloc(sizeof *warp);
    if (!warp)
        return -1;
    warp->x = (float)x;
    warp->y = (float)y;
    if (SDL_RunOnMainThread(warp_on_main, warp, false))
        return 0;
    free(warp);
    return -1;
}
