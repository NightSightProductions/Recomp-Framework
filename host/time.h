// The host's clocks. The runtimes' Windows and Mac API emulation reads the host's uptime only through these, so a
// port to another OS only has to provide them (host/<os>/time.h). They are inline: mac32 reads the clock around
// every GL call.
#pragma once
#include <stdint.h>

// The length of one uptime tick: numer / denom nanoseconds.
typedef struct {
    uint32_t numer;
    uint32_t denom;
} HostTickLength;

// Nanoseconds since an arbitrary start, from a clock that never goes back and stops while the machine sleeps:
// QueryPerformanceCounter, GetTickCount, timeouts and timing statistics.
static inline uint64_t host_uptime_ns(void);

// The same clock in its own ticks, and the length of a tick. mac32 hands both to the game (as mach_absolute_time and
// mach_timebase_info) and counts its timing statistics in ticks.
static inline uint64_t host_uptime_ticks(void);
static inline HostTickLength host_tick_length(void);

#if defined(HOST_SDL3)
#include "host/sdl3/time.h"
#elif defined(__APPLE__)
#include "host/macos/time.h"
#else
#error "host/time.h: no clocks for this OS yet"
#endif
