// SDL's subsystems, started when a piece of the host layer first needs one. Included by host/sdl3/*.c only.
#pragma once
#include <SDL3/SDL.h>
#include <stdio.h>

// Starts the subsystems in `flags` (SDL_INIT_VIDEO, SDL_INIT_AUDIO) unless they are running already. Returns 0, with
// SDL's reason in the log, when one can't start. The first call for the video subsystem has to come from the main
// thread: macOS only lets that thread set up an application.
static inline int host_sdl_start(SDL_InitFlags flags) {
    if ((SDL_WasInit(flags) & flags) == flags)
        return 1;
    if (SDL_InitSubSystem(flags))
        return 1;
    fprintf(stderr, "[host] SDL can't start: %s\n", SDL_GetError());
    return 0;
}
