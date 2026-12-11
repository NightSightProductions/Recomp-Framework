// host/time.h on SDL3: the uptime clock is SDL's performance counter (mach_absolute_time on macOS, CLOCK_MONOTONIC on
// Linux, QueryPerformanceCounter on Windows). Included by host/time.h only.
#pragma once
#include <SDL3/SDL_timer.h>

#define HOST_NS_PER_SECOND 1000000000ull

static inline uint64_t host_uptime_ticks(void) {
    return SDL_GetPerformanceCounter();
}

// The counter in nanoseconds, so both clocks start at the same moment. Whole seconds and the rest are converted
// apart: ticks * 1e9 in one step would overflow 64 bits after a few minutes of uptime.
static inline uint64_t host_uptime_ns(void) {
    uint64_t ticks = SDL_GetPerformanceCounter();
    uint64_t ticks_per_second = SDL_GetPerformanceFrequency();
    uint64_t seconds = ticks / ticks_per_second;
    uint64_t rest = ticks % ticks_per_second;
    return seconds * HOST_NS_PER_SECOND + rest * HOST_NS_PER_SECOND / ticks_per_second;
}

// One tick is 1e9 / (ticks per second) nanoseconds, as the smallest fraction that says so.
static inline HostTickLength host_tick_length(void) {
    uint64_t numer = HOST_NS_PER_SECOND;
    uint64_t denom = SDL_GetPerformanceFrequency();
    uint64_t a = numer;
    uint64_t b = denom;
    while (b) {   // Euclid: a ends as the greatest common divisor
        uint64_t remainder = a % b;
        a = b;
        b = remainder;
    }
    HostTickLength length = { (uint32_t)(numer / a), (uint32_t)(denom / a) };
    return length;
}
