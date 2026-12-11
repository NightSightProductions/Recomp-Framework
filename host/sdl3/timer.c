// host/timer.h on SDL3: an SDL timer, whose callback runs on SDL's timer thread (one thread for every timer, at
// normal priority: a slow fire function delays the other timers).
//
// SDL may be about to call a timer's callback at the moment the timer is removed, so stopping can't free the
// timer's memory at once. The timer and its callback agree on who frees it through `state`.
#include <SDL3/SDL.h>
#include <stdatomic.h>
#include <stdlib.h>
#include "host/timer.h"

enum {
    TIMER_ARMED,   // SDL will call the callback again
    TIMER_STOPPED,   // host_timer_stop was called: the callback frees the timer the next time SDL calls it
    TIMER_DONE,   // a one-shot timer has fired, and SDL won't call again: host_timer_stop frees it
};

struct HostTimer {
    _Atomic int state;
    uint64_t period_ns;
    uint64_t next_due_ns;   // on SDL's nanosecond clock
    void (*fire)(void *context);
    void *context;
};

// Returns the time to the next call, or 0 for no more calls.
static Uint64 SDLCALL timer_due(void *userdata, SDL_TimerID id, Uint64 interval) {
    (void)id;
    (void)interval;
    HostTimer *timer = userdata;
    if (atomic_load(&timer->state) == TIMER_STOPPED) {
        free(timer);
        return 0;
    }
    timer->fire(timer->context);
    if (timer->period_ns) {
        if (atomic_load(&timer->state) == TIMER_STOPPED) {   // stopped while it fired
            free(timer);
            return 0;
        }
        // SDL counts the next interval from when this callback returns: aim at the time the next call is due, or the
        // time each call takes to start and run would add up as drift
        timer->next_due_ns += timer->period_ns;
        uint64_t now_ns = SDL_GetTicksNS();
        return timer->next_due_ns > now_ns ? timer->next_due_ns - now_ns : 1;
    }
    int armed = TIMER_ARMED;
    if (!atomic_compare_exchange_strong(&timer->state, &armed, TIMER_DONE))
        free(timer);   // stopped while it fired
    return 0;
}

HostTimer *host_timer_start(uint64_t delay_ns, uint64_t period_ns, void (*fire)(void *context), void *context) {
    HostTimer *timer = calloc(1, sizeof *timer);
    if (!timer)
        return NULL;
    timer->period_ns = period_ns;
    timer->next_due_ns = SDL_GetTicksNS() + delay_ns;
    timer->fire = fire;
    timer->context = context;
    // SDL reads an interval of 0 as "no timer"
    if (!SDL_AddTimerNS(delay_ns ? delay_ns : 1, timer_due, timer)) {
        free(timer);
        return NULL;
    }
    return timer;
}

void host_timer_stop(HostTimer *timer) {
    int armed = TIMER_ARMED;
    if (!atomic_compare_exchange_strong(&timer->state, &armed, TIMER_STOPPED))
        free(timer);   // it was TIMER_DONE: the callback is finished with it
}
