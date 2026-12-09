// Waiting on a 32-bit word in memory (a futex): the runtimes' locks park a thread in the kernel with these when the
// lock is taken. Each OS's definitions are in host/<os>/wait.h; they are inline, as the lock code around them is.
#pragma once
#include <stdatomic.h>
#include <stdint.h>

// Sleeps while *word holds `expected`. It may also return without a wake (a signal, a spurious wake-up), so the
// caller checks the word again.
static inline void host_wait_on_address(_Atomic uint32_t *word, uint32_t expected);

// Wakes one thread sleeping on `word`, if any.
static inline void host_wake_one(_Atomic uint32_t *word);

#if defined(HOST_SDL3)
#include "host/sdl3/wait.h"
#elif defined(__APPLE__)
#include "host/macos/wait.h"
#else
#error "host/wait.h: no wait-on-address for this OS yet"
#endif
