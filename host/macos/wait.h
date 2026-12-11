// host/wait.h on macOS: os_sync_wait_on_address (macOS 14.4+). Included by host/wait.h only.
#pragma once
#include <os/os_sync_wait_on_address.h>

static inline void host_wait_on_address(_Atomic uint32_t *word, uint32_t expected) {
    os_sync_wait_on_address((void *)word, expected, sizeof(uint32_t), OS_SYNC_WAIT_ON_ADDRESS_NONE);
}

static inline void host_wake_one(_Atomic uint32_t *word) {
    os_sync_wake_by_address_any((void *)word, sizeof(uint32_t), OS_SYNC_WAKE_BY_ADDRESS_NONE);
}
