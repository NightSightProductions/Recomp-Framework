// Stress test of the kernel32 wait objects (runtime/handles.c): many threads release a semaphore / set an
// auto-reset event while others wait on it (blocking, timed and zero-timeout polls). Every semaphore release must
// be consumed exactly once; an auto-reset event never wakes more waiters than it was set; nothing may hang.
// Build against a game's built runtime (in the game project, after `make boot`): compile this file with
// -I$(FW)/runtime and link it like build/boot, but without build/fw/boot.o and with a stub
// `int rt_relaunch(int n, char **a) { return 0; }`. Exit status 0 = OK.
#include "cpu.h"
#include "rt.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

void I_kernel32_dll_CreateSemaphoreW(CPU *c);
void I_kernel32_dll_ReleaseSemaphore(CPU *c);
void I_kernel32_dll_CreateEventW(CPU *c);
void I_kernel32_dll_SetEvent(CPU *c);
void I_kernel32_dll_WaitForSingleObject(CPU *c);
void I_kernel32_dll_WaitForMultipleObjects(CPU *c);

enum { PRODUCERS = 4, CONSUMERS = 8, PER_PRODUCER = 200000 };
static uint64_t semaphore, event;
static _Atomic long released, taken, sets, event_wakes;
static _Atomic int producers_done;

static uint32_t wait_for(uint64_t handle, uint32_t milliseconds) {
    CPU c = {0};
    c.rcx = handle;
    c.rdx = milliseconds;
    I_kernel32_dll_WaitForSingleObject(&c);
    return (uint32_t)c.rax;
}

static void *producer(void *unused) {
    for (int i = 0; i < PER_PRODUCER; i++) {
        CPU c = {0};
        c.rcx = semaphore;
        c.rdx = 1;
        c.r8 = 0;
        I_kernel32_dll_ReleaseSemaphore(&c);
        released++;
        if ((i & 7) == 0) {
            CPU set_event = {0};
            set_event.rcx = event;
            I_kernel32_dll_SetEvent(&set_event);
            sets++;
        }
    }
    producers_done++;
    return NULL;
}
static void *consumer(void *argument) {
    long k = (long)argument;
    for (;;) {
        // polls, short timed waits and long blocking waits (not infinite: once the
        // producers are done, a waiter that started blocking would correctly wait forever)
        uint32_t milliseconds = (k % 3 == 0) ? 0 : (k % 3 == 1) ? 2 : 50;
        uint32_t result = wait_for(semaphore, milliseconds);
        if (result == 0)
            taken++;
        else if (producers_done == PRODUCERS && taken == released)
            break;
        if ((k & 1) && wait_for(event, 0) == 0)
            event_wakes++;
    }
    return NULL;
}

int main(void) {
    CPU c = {0};
    c.rdx = 0;
    c.r8 = 0x7FFFFFFF;
    I_kernel32_dll_CreateSemaphoreW(&c);
    semaphore = c.rax;
    c = (CPU){0};
    c.rdx = 0;
    c.r8 = 0;
    I_kernel32_dll_CreateEventW(&c);   // auto-reset, not signaled
    event = c.rax;
    pthread_t producer_threads[PRODUCERS];
    pthread_t consumer_threads[CONSUMERS];
    for (long i = 0; i < CONSUMERS; i++)
        pthread_create(&consumer_threads[i], NULL, consumer, (void *)i);
    for (long i = 0; i < PRODUCERS; i++)
        pthread_create(&producer_threads[i], NULL, producer, NULL);
    for (int i = 0; i < PRODUCERS; i++)
        pthread_join(producer_threads[i], NULL);
    for (int i = 0; i < CONSUMERS; i++)
        pthread_join(consumer_threads[i], NULL);
    long left = 0;
    while (wait_for(semaphore, 0) == 0)
        left++;
    printf("semaphore: released %ld, taken %ld, left %ld -> %s\n", (long)released, (long)taken, left,
           released == taken + left && left == 0 ? "OK" : "WRONG");
    printf("event: set %ld times, %ld wakes -> %s\n", (long)sets, (long)event_wakes,
           event_wakes <= sets ? "OK" : "WRONG");
    return !(released == taken && event_wakes <= sets);
}
