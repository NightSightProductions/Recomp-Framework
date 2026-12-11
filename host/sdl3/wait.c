// host/wait.h on SDL3: SDL has no wait-on-address, so this builds one from its mutexes and condition variables. It
// works on every OS SDL does; an OS's own call (Linux's futex, Windows' WaitOnAddress) would be faster under
// contention and can take its place there.
//
// Every word falls into one of a fixed number of buckets by its address. A bucket has a mutex and a condition
// variable: a waiter checks the word and goes to sleep under the mutex, and a wake takes the mutex before it
// signals, so a wake that comes after the word changed can't slip in between the waiter's check and its sleep.
// Words that share a bucket share its condition variable, so a wake wakes every sleeper of the bucket, each of
// which checks its own word again (host/wait.h allows a wait to return without a wake).
#include <SDL3/SDL.h>
#include <stdatomic.h>
#include <stdint.h>
#include "host/wait.h"

#define BUCKET_COUNT 256

typedef struct {
    SDL_Mutex *mutex;
    SDL_Condition *sleepers;
    int sleeping;   // threads asleep in this bucket, under the mutex
} Bucket;

static Bucket buckets[BUCKET_COUNT];
static _Atomic int buckets_ready;
static SDL_SpinLock buckets_lock;

static void make_buckets(void) {
    SDL_LockSpinlock(&buckets_lock);
    if (!atomic_load(&buckets_ready)) {
        for (int k = 0; k < BUCKET_COUNT; k++) {
            buckets[k].mutex = SDL_CreateMutex();
            buckets[k].sleepers = SDL_CreateCondition();
        }
        atomic_store(&buckets_ready, 1);
    }
    SDL_UnlockSpinlock(&buckets_lock);
}

static Bucket *bucket_of(const void *word) {
    if (!atomic_load(&buckets_ready))
        make_buckets();
    // words are 4 bytes apart at least; the multiplication spreads neighbouring words over the buckets
    uint64_t mixed = ((uintptr_t)word >> 2) * 0x9E3779B97F4A7C15ull;
    return &buckets[mixed >> 56];
}

void host_sdl_wait_on_address(_Atomic uint32_t *word, uint32_t expected) {
    Bucket *bucket = bucket_of(word);
    SDL_LockMutex(bucket->mutex);
    if (atomic_load(word) == expected) {
        bucket->sleeping++;
        SDL_WaitCondition(bucket->sleepers, bucket->mutex);
        bucket->sleeping--;
    }
    SDL_UnlockMutex(bucket->mutex);
}

void host_sdl_wake(_Atomic uint32_t *word) {
    Bucket *bucket = bucket_of(word);
    SDL_LockMutex(bucket->mutex);
    if (bucket->sleeping)
        SDL_BroadcastCondition(bucket->sleepers);
    SDL_UnlockMutex(bucket->mutex);
}
