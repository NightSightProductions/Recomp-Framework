// host/wait.h on SDL3. Included by host/wait.h only; the work is in host/sdl3/wait.c.
#pragma once

void host_sdl_wait_on_address(_Atomic uint32_t *word, uint32_t expected);
void host_sdl_wake(_Atomic uint32_t *word);

static inline void host_wait_on_address(_Atomic uint32_t *word, uint32_t expected) {
    host_sdl_wait_on_address(word, expected);
}

static inline void host_wake_one(_Atomic uint32_t *word) {
    host_sdl_wake(word);
}
