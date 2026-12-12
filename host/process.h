// What the host OS knows about this process and the machine: the executable's path, a thread's CPU time,
// how busy each core has been, and the process's memory map. Each OS's version is host/<os>/process.c.
#pragma once
#include <pthread.h>
#include <stdint.h>

// The path of the running executable, as the host started it (not resolved: it may hold symlinks or "..").
// Returns 0 when it doesn't fit in `size` bytes.
int host_executable_path(char *path, uint32_t size);

// The CPU time the calling thread has spent in user and in kernel mode, in nanoseconds. Returns 0 (and leaves both
// alone) when the host can't tell.
int host_thread_cpu_time(uint64_t *user_ns, uint64_t *kernel_ns);
// The same for another thread, which must still be running.
int host_thread_cpu_time_of(pthread_t thread, uint64_t *user_ns, uint64_t *kernel_ns);

// Each core's tick counts since boot: busy[k] the ticks core k spent running something, total[k] all its ticks.
// Fills at most `max` cores and returns how many it filled (0 when the host can't tell). The counts may wrap.
int host_core_ticks(uint64_t *busy, uint64_t *total, int max);

// The first mapping of the process's memory that ends after *address: sets *address and *size to its range and
// *protection to its PROT_* bits. Returns 0 when there is none.
int host_next_mapping(uint64_t *address, uint64_t *size, int *protection);

// Runs a command line with the system's shell (/bin/sh -c on macOS) and waits for it to end. Returns its exit status,
// or -1 when it couldn't be started or didn't exit normally (or the host can't start programs, as on iOS).
int host_run_shell(const char *command);
