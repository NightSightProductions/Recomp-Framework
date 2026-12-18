#pragma once
#include <stdint.h>
#include <pthread.h>

enum { HT_EVENT = 1, HT_MUTEX, HT_SEMAPHORE, HT_THREAD, HT_FILE, HT_TIMER, HT_FIND, HT_OTHER };

typedef struct HObj {
    int type;
    int refs;
    int manual;
    int state;
    int suspended;
    int64_t count;   // semaphore
    int64_t max;   // semaphore
    uint32_t owner;   // mutex
    uint32_t recursion;   // mutex
    uint32_t tid;   // thread
    uint32_t exit_code;   // thread
    pthread_t pt;
    int fd;   // file
    uint32_t fflags;   // file: CreateFile flags (FILE_FLAG_OVERLAPPED, DELETE_ON_CLOSE, ...)
    uint64_t iocp;   // file: the completion port it is associated with (iocp.c)
    uint64_t iocp_key;   // file: the key it was associated with
    char *name;   // file: host path (utf-8)
    void *data;   // type-specific
    void (*close)(struct HObj *);
    struct WNode *waiters;   // threads blocked on this object (h_wait)
    uint64_t handle;   // its handle value (set by h_new)
    int priority;   // thread: SetThreadPriority's value
    int efficiency_only;   // thread: its affinity mask holds efficiency cores only
    int qos_set;   // thread: priority or affinity was set, and not applied by the thread yet (RT_THREAD_QOS)
} HObj;

uint64_t h_new(HObj *object);
HObj *h_get(uint64_t handle);
HObj *h_alloc(int type);
void h_lock(void);
void h_unlock(void);
// SetThreadAffinityMask / SetThreadGroupAffinity: the mask a thread asked for (RT_THREAD_QOS)
void h_thread_affinity(uint64_t handle, uint64_t mask);
void h_signal_all(void);   // only for suspended-thread starts (ResumeThread)
void h_wake(HObj *object);   // handles_mutex held: wake the threads waiting on the object after its state changed
uint32_t h_wait(int count, const uint64_t *handles, int all, uint32_t ms);
uint64_t thread_self_handle(void);
void rt_iocp_complete(HObj *file, uint64_t ovl, uint32_t status, uint64_t bytes);   // iocp.c
