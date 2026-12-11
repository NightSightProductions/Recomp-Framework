// Host timers: a function called on a host thread after a delay, then periodically. win64's waitable timers
// (handles.c) run on them. Each OS's version is host/<os>/timer.c.
#pragma once
#include <stdint.h>

typedef struct HostTimer HostTimer;

// Calls fire(context) once delay_ns from now, then every period_ns (0: only once), on a high-priority host thread.
// The calls don't overlap.
HostTimer *host_timer_start(uint64_t delay_ns, uint64_t period_ns, void (*fire)(void *context), void *context);

// Stops the timer and frees it. A call to fire that has already begun may still be running.
void host_timer_stop(HostTimer *timer);
