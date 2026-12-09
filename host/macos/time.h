// host/time.h on macOS: the uptime clock is mach_absolute_time's, which CLOCK_UPTIME_RAW gives in nanoseconds.
// Included by host/time.h only.
#pragma once
#include <mach/mach_time.h>
#include <time.h>

static inline uint64_t host_uptime_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static inline uint64_t host_uptime_ticks(void) {
    return mach_absolute_time();
}

static inline HostTickLength host_tick_length(void) {
    mach_timebase_info_data_t info;
    mach_timebase_info(&info);
    HostTickLength length = {info.numer, info.denom};
    return length;
}
