#include "com32.h"
// kernel32 for 32-bit guests: handles, synchronization, threads, files (with overlapped and ReadFileEx/APC I/O),
// memory, time, INI files.
#include "rt32.h"
#include <dlfcn.h>
#include <mach/mach_vm.h>
#include <sys/mman.h>
#include <ctype.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <dirent.h>
#include <fnmatch.h>
#include <wctype.h>
#include <strings.h>
#include <ctype.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include "host/time.h"
#include <pthread/qos.h>
#include <sys/sysctl.h>

#define ERROR_FILE_NOT_FOUND 2
#define ERROR_PATH_NOT_FOUND 3
#define ERROR_ACCESS_DENIED 5
#define ERROR_INVALID_HANDLE 6
#define ERROR_NO_MORE_FILES 18
#define ERROR_GEN_FAILURE 31
#define ERROR_HANDLE_EOF 38
#define ERROR_FILE_EXISTS 80
#define ERROR_NEGATIVE_SEEK 131
#define ERROR_ALREADY_EXISTS 183
#define ERROR_IO_PENDING 997
#define WAIT_TIMEOUT 0x102
#define WAIT_FAILED 0xFFFFFFFFu
#define INVALID_HANDLE 0xFFFFFFFFu
#define WAIT_IO_COMPLETION 0xC0
#define STILL_ACTIVE 259
#define STATUS_END_OF_FILE 0xC0000011u
#define CURRENT_PROCESS_HANDLE 0xFFFFFFFFu
#define PROCESS_ID 0x10
#define RESUME_FAILED 0xFFFFFFFFu
#define INVALID_SET_FILE_POINTER 0xFFFFFFFFu
#define INVALID_FILE_SIZE 0xFFFFFFFFu
#define INVALID_FILE_ATTRIBUTES 0xFFFFFFFFu
#define FILE_ATTRIBUTE_DIRECTORY 0x10
#define FILE_ATTRIBUTE_NORMAL 0x80
#define MAX_PATH 260
#define LANG_EN_US 0x0409

// ---------------- handles ----------------
enum { H_FREE, H_FILE, H_EVENT, H_SEM, H_MUTEX, H_THREAD, H_FIND };
typedef struct {
    int type;
    int fd;
    int manual, signaled;   // event
    // as on Windows (see set_event): an auto-reset event's waiters that SetEvent released and that have not returned yet, a
    // manual-reset event's count of SetEvent calls (a waiter returns once it changes), and the threads waiting on it
    int releases;
    uint32_t generation;
    int event_waiters;
    int count, max;   // semaphore
    uint32_t owner, recursion;   // mutex (owner tid)
    RtThread *thread;
    int done;
    uint32_t exit_code;
    DIR *dir;
    char pattern[256];
    char dirpath[1024];
    int overlapped;
    char name[128];
    pthread_cond_t cv;
    int cv_init, waiters;   // single-object waiters sleep here
    int duplicate;   // H_THREAD: made by DuplicateHandle for `thread`, not by CreateThread
} Handle;
#define NHANDLES 8192
static Handle handles[NHANDLES];
static pthread_mutex_t handles_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t handles_changed = PTHREAD_COND_INITIALIZER;
// threads in WaitForMultipleObjects: they sleep on handles_changed, broadcast whenever any waitable object changes
static int multi_waiters;
#define HVAL(index) (0x100u + 4u * (uint32_t)(index))
static Handle *hget(uint32_t handle) {
    if (handle < 0x100 || (handle & 3))
        return NULL;
    uint32_t i = (handle - 0x100) / 4;
    return i < NHANDLES && handles[i].type != H_FREE ? &handles[i] : NULL;
}
static uint32_t hnew(int type) {
    pthread_mutex_lock(&handles_mutex);
    for (int i = 1; i < NHANDLES; i++)
        if (handles[i].type == H_FREE) {
            memset(&handles[i], 0, sizeof handles[i]);
            handles[i].type = type;
            handles[i].fd = -1;
            pthread_mutex_unlock(&handles_mutex);
            return HVAL(i);
        }
    pthread_mutex_unlock(&handles_mutex);
    rt_fatal("out of handles");
}
static Handle *hnamed(int type, const char *name) {
    if (!name || !*name)
        return NULL;
    for (int i = 1; i < NHANDLES; i++)
        if (handles[i].type == type && !strcmp(handles[i].name, name))
            return &handles[i];
    return NULL;
}

// ---------------- waiting ----------------
static int signaled(Handle *object, uint32_t tid) {
    switch (object->type) {
    case H_EVENT:
        return object->signaled;
    case H_SEM:
        return object->count > 0;
    case H_MUTEX:
        return !object->owner || object->owner == tid;
    case H_THREAD:
        return object->done;
    default:
        return 1;
    }
}
// SetEvent released this waiter, whatever the event's state is now (`seen`: the manual-reset event's generation when
// the wait began); never with RT_F2_EVENT_SET_ONLY
static int released(Handle *object, uint32_t seen) {
    if ((rt_game.features2 & RT_F2_EVENT_SET_ONLY) || object->type != H_EVENT)
        return 0;
    if (object->manual)
        return object->generation != seen;
    return object->releases > 0;
}
static int ready(Handle *object, uint32_t tid, uint32_t seen) {
    return signaled(object, tid) || released(object, seen);
}
static void acquire(Handle *object, uint32_t tid) {
    if (object->type == H_EVENT && !object->manual && object->releases > 0)
        object->releases--;
    else if (object->type == H_EVENT && !object->manual)
        object->signaled = 0;
    else if (object->type == H_SEM)
        object->count--;
    else if (object->type == H_MUTEX) {
        object->owner = tid;
        object->recursion++;
    }
}
static void deadline(struct timespec *wake_time, uint32_t ms) {
    clock_gettime(CLOCK_REALTIME, wake_time);
    wake_time->tv_sec += ms / 1000;
    wake_time->tv_nsec += (long)(ms % 1000) * 1000000;
    if (wake_time->tv_nsec >= 1000000000) {
        wake_time->tv_sec++;
        wake_time->tv_nsec -= 1000000000;
    }
}
void rt_run_apcs(void);
static int apc_pending(void);
static uint32_t wait_many(int count, const uint32_t *handle_values, int all, uint32_t ms, int alertable) {
    uint32_t tid = rt_thread() ? rt_thread()->tid : 0;
    struct timespec wake_time;
    if (ms != 0xFFFFFFFFu)
        deadline(&wake_time, ms);
    uint32_t seen[64];   // each manual-reset event's generation when the wait began (released)
    int first_pass = 1;
    pthread_mutex_lock(&handles_mutex);
    for (;;) {
        Handle *objects[64];
        for (int i = 0; i < count; i++) {
            objects[i] = hget(handle_values[i]);
            if (!objects[i]) {
                pthread_mutex_unlock(&handles_mutex);
                LAST_ERROR = ERROR_INVALID_HANDLE;
                return WAIT_FAILED;
            }
            if (first_pass)
                seen[i] = objects[i]->generation;
        }
        first_pass = 0;
        if (all) {
            int ok = 1;
            for (int i = 0; i < count; i++)
                ok &= ready(objects[i], tid, seen[i]);
            if (ok) {
                for (int i = 0; i < count; i++)
                    acquire(objects[i], tid);
                pthread_mutex_unlock(&handles_mutex);
                return 0;
            }
        } else {
            for (int i = 0; i < count; i++)
                if (ready(objects[i], tid, seen[i])) {
                    acquire(objects[i], tid);
                    pthread_mutex_unlock(&handles_mutex);
                    return (uint32_t)i;
                }
        }
        if (alertable && apc_pending()) {
            pthread_mutex_unlock(&handles_mutex);
            rt_run_apcs();
            return WAIT_IO_COMPLETION;
        }
        if (ms == 0) {
            pthread_mutex_unlock(&handles_mutex);
            return WAIT_TIMEOUT;
        }
        pthread_cond_t *cv = &handles_changed;
        if (count == 1) {
            if (!objects[0]->cv_init) {
                pthread_cond_init(&objects[0]->cv, NULL);
                objects[0]->cv_init = 1;
            }
            cv = &objects[0]->cv;
            objects[0]->waiters++;
        } else
            multi_waiters++;
        for (int i = 0; i < count; i++)
            objects[i]->event_waiters++;
        int result = ms == 0xFFFFFFFFu ? pthread_cond_wait(cv, &handles_mutex)
                                       : pthread_cond_timedwait(cv, &handles_mutex, &wake_time);
        for (int i = 0; i < count; i++)
            objects[i]->event_waiters--;
        if (count == 1)
            objects[0]->waiters--;
        else
            multi_waiters--;
        if (result == ETIMEDOUT) {
            pthread_mutex_unlock(&handles_mutex);
            return WAIT_TIMEOUT;
        }
    }
}
// an object changed state: wake its own waiters, and the multi-object waiters if there are any (handles_mutex held)
static void kick_obj(Handle *object) {
    if (object && object->cv_init && object->waiters)
        pthread_cond_broadcast(&object->cv);
    if (multi_waiters || !object)
        pthread_cond_broadcast(&handles_changed);
}
static void kick(void) {
    kick_obj(NULL);
}

// RT_TRACE_SYNC=<lo>-<hi> (hex guest addresses): log event / semaphore / wait calls made from code in that range
static int sync_traced(uint32_t from) {
    static int on = -1;
    static uint32_t lo, hi;
    if (on < 0) {
        const char *range = getenv("RT_TRACE_SYNC");
        on = range != NULL;
        if (range) {
            lo = (uint32_t)strtoul(range, NULL, 16);
            const char *dash = strchr(range, '-');
            hi = dash ? (uint32_t)strtoul(dash + 1, NULL, 16) : 0xFFFFFFFFu;
        }
    }
    return on && from >= lo && from < hi;
}
#define SYNC_LOG(...)                                                                                                  \
    do {                                                                                                               \
        if (sync_traced(rd32(c->esp)))                                                                                 \
            rt_log(__VA_ARGS__);                                                                                       \
    } while (0)
SHIM(kernel32_WaitForSingleObject, 2) {
    uint32_t handle = ARG(0);
    uint32_t from = rd32(c->esp);
    SYNC_LOG("[sync] t%u wait 0x%x (%d ms) from 0x%x", rt_thread() ? rt_thread()->tid : 0, handle, (int)ARG(1), from);
    uint32_t result = wait_many(1, &handle, 0, ARG(1), 0);
    if (sync_traced(from))
        rt_log("[sync] t%u wait 0x%x -> %u", rt_thread() ? rt_thread()->tid : 0, handle, result);
    return result;
}
SHIM(kernel32_WaitForMultipleObjects, 4) {
    uint32_t count = ARG(0);
    uint32_t handle_values[64];
    if (count > 64)
        count = 64;
    for (uint32_t i = 0; i < count; i++)
        handle_values[i] = rd32(ARG(1) + 4 * i);
    return wait_many((int)count, handle_values, ARG(2) != 0, ARG(3), 0);
}
SHIM(kernel32_CreateEventA, 4) {
    const char *name = STR(3);
    pthread_mutex_lock(&handles_mutex);
    Handle *existing = hnamed(H_EVENT, name);
    pthread_mutex_unlock(&handles_mutex);
    if (existing) {
        LAST_ERROR = ERROR_ALREADY_EXISTS;
        return HVAL(existing - handles);
    }
    uint32_t handle = hnew(H_EVENT);
    Handle *object = hget(handle);
    object->manual = ARG(1) != 0;
    object->signaled = ARG(2) != 0;
    SYNC_LOG("[sync] CreateEvent -> 0x%x (manual %d, initial %d) from 0x%x", handle, object->manual, object->signaled,
             rd32(c->esp));
    if (name)
        snprintf(object->name, sizeof object->name, "%s", name);
    LAST_ERROR = 0;
    return handle;
}
// SetEvent's change (handles_mutex held), as on Windows: an auto-reset event releases one thread waiting on it and
// stays reset, or is set if no thread waits; a manual-reset event is set and releases every thread waiting on it, even
// if it is reset again before they run. RT_F2_EVENT_SET_ONLY: the event is only set.
static void set_event(Handle *object) {
    if (rt_game.features2 & RT_F2_EVENT_SET_ONLY) {
        object->signaled = 1;
        return;
    }
    if (object->manual) {
        object->signaled = 1;
        object->generation++;
    } else if (object->event_waiters > object->releases)
        object->releases++;
    else
        object->signaled = 1;
}
SHIM(kernel32_SetEvent, 1) {
    SYNC_LOG("[sync] t%u SetEvent 0x%x from 0x%x", rt_thread() ? rt_thread()->tid : 0, ARG(0), rd32(c->esp));
    pthread_mutex_lock(&handles_mutex);
    Handle *object = hget(ARG(0));
    if (object) {
        set_event(object);
        kick_obj(object);
    }
    pthread_mutex_unlock(&handles_mutex);
    return object != NULL;
}
SHIM(kernel32_ResetEvent, 1) {
    SYNC_LOG("[sync] t%u ResetEvent 0x%x from 0x%x", rt_thread() ? rt_thread()->tid : 0, ARG(0), rd32(c->esp));
    pthread_mutex_lock(&handles_mutex);
    Handle *object = hget(ARG(0));
    if (object)
        object->signaled = 0;
    pthread_mutex_unlock(&handles_mutex);
    return object != NULL;
}
SHIM(kernel32_CreateSemaphoreA, 4) {
    uint32_t handle = hnew(H_SEM);
    Handle *object = hget(handle);
    object->count = (int)ARG(1);
    object->max = (int)ARG(2);
    SYNC_LOG("[sync] CreateSemaphore -> 0x%x (count %d, max %d) from 0x%x", handle, object->count, object->max,
             rd32(c->esp));
    return handle;
}
SHIM(kernel32_ReleaseSemaphore, 3) {
    SYNC_LOG("[sync] t%u ReleaseSemaphore 0x%x +%d from 0x%x", rt_thread() ? rt_thread()->tid : 0, ARG(0), (int)ARG(1),
             rd32(c->esp));
    pthread_mutex_lock(&handles_mutex);
    Handle *object = hget(ARG(0));
    int ok = 0;
    if (object && object->type == H_SEM) {
        if (ARG(2))
            wr32(ARG(2), (uint32_t)object->count);
        if (object->count + (int)ARG(1) <= object->max) {
            object->count += (int)ARG(1);
            ok = 1;
            kick_obj(object);
        }
    }
    pthread_mutex_unlock(&handles_mutex);
    return ok;
}
SHIM(kernel32_CreateMutexA, 3) {
    const char *name = STR(2);
    pthread_mutex_lock(&handles_mutex);
    Handle *existing = hnamed(H_MUTEX, name);
    pthread_mutex_unlock(&handles_mutex);
    if (existing) {
        LAST_ERROR = ERROR_ALREADY_EXISTS;
        return HVAL(existing - handles);
    }
    uint32_t handle = hnew(H_MUTEX);
    Handle *object = hget(handle);
    if (ARG(1)) {
        object->owner = rt_thread()->tid;
        object->recursion = 1;
    }
    if (name)
        snprintf(object->name, sizeof object->name, "%s", name);
    LAST_ERROR = 0;
    return handle;
}
SHIM(kernel32_ReleaseMutex, 1) {
    pthread_mutex_lock(&handles_mutex);
    Handle *object = hget(ARG(0));
    int ok = 0;
    if (object && object->type == H_MUTEX && object->owner == rt_thread()->tid) {
        if (!--object->recursion)
            object->owner = 0;
        ok = 1;
        kick_obj(object);
    }
    pthread_mutex_unlock(&handles_mutex);
    return ok;
}
SHIM(kernel32_CloseHandle, 1) {
    pthread_mutex_lock(&handles_mutex);
    Handle *object = hget(ARG(0));
    if (object) {
        if (object->fd >= 0)
            close(object->fd);
        if (object->dir)
            closedir(object->dir);
        if (object->type != H_THREAD || object->done)
            object->type = H_FREE;   // a running thread keeps its slot until it exits
    }
    pthread_mutex_unlock(&handles_mutex);
    return object != NULL;
}

// ---------------- critical sections ----------------
// The guest CRITICAL_SECTION (24 bytes) holds only what Windows keeps there -- DebugInfo, LockCount, RecursionCount,
// OwningThread, LockSemaphore (0), SpinCount -- because games read or overlap those fields (RE HD's objects embed one
// whose LockSemaphore overlaps a list link that must stay 0). The host mutex is found in a table keyed by the
// guest address: lock-free lookups, inserts under a lock, entries never removed (a re-initialized section at the
// same address reuses its mutex).
#define CS_SLOTS (1u << 17)
static struct {
    uint32_t key;
    pthread_mutex_t *mutex;
} cs_table[CS_SLOTS];
static pthread_mutex_t cs_table_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t *cs_get(uint32_t cs) {
    uint32_t slot = ((cs >> 2) * 2654435761u) & (CS_SLOTS - 1);
    for (;;) {
        uint32_t key = __atomic_load_n(&cs_table[slot].key, __ATOMIC_ACQUIRE);
        if (key == cs)
            return cs_table[slot].mutex;
        if (key == 0) {
            pthread_mutex_lock(&cs_table_mutex);
            if (__atomic_load_n(&cs_table[slot].key, __ATOMIC_ACQUIRE) == 0) {
                pthread_mutex_t *mutex = malloc(sizeof *mutex);
                pthread_mutexattr_t attributes;
                pthread_mutexattr_init(&attributes);
                pthread_mutexattr_settype(&attributes, PTHREAD_MUTEX_RECURSIVE);
                pthread_mutex_init(mutex, &attributes);
                cs_table[slot].mutex = mutex;
                __atomic_store_n(&cs_table[slot].key, cs, __ATOMIC_RELEASE);
                pthread_mutex_unlock(&cs_table_mutex);
                return mutex;
            }
            pthread_mutex_unlock(&cs_table_mutex);
            continue;   // someone filled this slot: look at it again
        }
        slot = (slot + 1) & (CS_SLOTS - 1);
    }
}
// CRITICAL_SECTION (32-bit)
#define CS_DEBUG_INFO 0x00
#define CS_LOCK_COUNT 0x04
#define CS_RECURSION 0x08
#define CS_OWNER 0x0C
#define CS_LOCK_SEMAPHORE 0x10
#define CS_SPIN_COUNT 0x14
#define CS_DEBUG_SIZE 32   // RTL_CRITICAL_SECTION_DEBUG: type, the section, list links, counts, flags, spare words
#define CS_DEBUG_SECTION 4
static void cs_init_fields(uint32_t cs) {
    uint32_t debug_info = 0xFFFFFFFFu;   // -1, "no debug info" (Windows 8+)
    if (rt_game.features2 & RT_F2_CS_DEBUG_INFO) {   // never freed: DeleteCriticalSection keeps the section's mutex too
        debug_info = gcalloc(1, CS_DEBUG_SIZE);
        wr32(debug_info + CS_DEBUG_SECTION, cs);
    }
    wr32(cs + CS_DEBUG_INFO, debug_info);
    wr32(cs + CS_LOCK_COUNT, 0xFFFFFFFFu);
    wr32(cs + CS_RECURSION, 0);
    wr32(cs + CS_OWNER, 0);
    wr32(cs + CS_LOCK_SEMAPHORE, 0);
    wr32(cs + CS_SPIN_COUNT, 0);
}
SHIM(kernel32_InitializeCriticalSection, 1) {
    cs_init_fields(ARG(0));
    cs_get(ARG(0));
    return 0;
}
SHIM(kernel32_DeleteCriticalSection, 1) {
    return 0;
}
SHIM(kernel32_EnterCriticalSection, 1) {
    uint32_t cs = ARG(0);
    pthread_mutex_lock(cs_get(cs));
    wr32(cs + CS_OWNER, rt_thread()->tid);
    wr32(cs + CS_RECURSION, rd32(cs + CS_RECURSION) + 1);
    return 0;
}
SHIM(kernel32_TryEnterCriticalSection, 1) {
    uint32_t cs = ARG(0);
    if (pthread_mutex_trylock(cs_get(cs)))
        return 0;
    wr32(cs + CS_OWNER, rt_thread()->tid);
    wr32(cs + CS_RECURSION, rd32(cs + CS_RECURSION) + 1);
    return 1;
}
SHIM(kernel32_LeaveCriticalSection, 1) {
    uint32_t cs = ARG(0);
    uint32_t recursion = rd32(cs + CS_RECURSION) - 1;
    wr32(cs + CS_RECURSION, recursion);
    if (!recursion)
        wr32(cs + CS_OWNER, 0);
    pthread_mutex_unlock(cs_get(cs));
    return 0;
}
SHIM(kernel32_InitializeSListHead, 1) {
    wr64(ARG(0), 0);
    return 0;
}

// ---------------- threads ----------------
RtThread *rt_thread_new(uint32_t stack_size);
void rt_thread_attach(RtThread *thread);
typedef struct {
    RtThread *thread;
    uint32_t start;
    uint32_t param;
    uint32_t handle;
    int suspended;
    pthread_mutex_t mutex;
    pthread_cond_t resumed;
    qos_class_t qos;   // RT_F_THREAD_QOS: SetThreadPriority's class (0: none yet)
    int started;
    pthread_override_t qos_override;
} ThreadStart;
static __thread uint32_t current_thread_handle;   // this guest thread's own handle (CreateThread's result)
// Handles DuplicateHandle made for a thread (H_THREAD with `duplicate` set) are signaled when it ends, like its own.
// Called with handles_mutex held.
static void finish_duplicated_thread_handles(RtThread *thread, uint32_t exit_code) {
    for (int i = 1; i < NHANDLES; i++) {
        Handle *object = &handles[i];
        if (object->type != H_THREAD || !object->duplicate || object->thread != thread)
            continue;
        object->done = 1;
        object->exit_code = exit_code;
        kick_obj(object);
    }
}
// the thread is done: its handle becomes signaled with the exit code (Windows does this however the thread ends)
static void thread_finished(uint32_t handle, uint32_t exit_code) {
    void rt_user32_thread_exit(void);
    rt_user32_thread_exit();   // as on Windows, a thread's windows end with it
    pthread_mutex_lock(&handles_mutex);
    Handle *object = handle ? hget(handle) : NULL;
    if (object && object->type == H_THREAD) {
        object->done = 1;
        object->exit_code = exit_code;
    }
    kick_obj(object);
    finish_duplicated_thread_handles(rt_thread(), exit_code);
    pthread_mutex_unlock(&handles_mutex);
}
// ExitThread / _endthreadex: finish the handle, then end the host thread
void rt_thread_exit_now(uint32_t exit_code) {
    rt_log("[k32] thread 0x%x exits (%u)", current_thread_handle, exit_code);
    thread_finished(current_thread_handle, exit_code);
    pthread_exit(NULL);
}
static void *thread_main(void *argument) {
    ThreadStart *start_info = argument;
    current_thread_handle = start_info->handle;
    rt_thread_attach(start_info->thread);
    pthread_mutex_lock(&start_info->mutex);
    while (start_info->suspended)
        pthread_cond_wait(&start_info->resumed, &start_info->mutex);
    start_info->started = 1;
    qos_class_t qos = start_info->qos;
    pthread_mutex_unlock(&start_info->mutex);
    if (qos)
        pthread_set_qos_class_self_np(qos, 0);   // set while it was suspended (or before it got here)
    uint32_t exit_code = guest_call(start_info->thread->cpu, start_info->start, 1, &start_info->param);
    if (getenv("RT_TRACE_THREADS"))
        rt_log("[k32] thread 0x%x returned (%u)", start_info->handle, exit_code);
    thread_finished(start_info->handle, exit_code);
    return NULL;
}
static ThreadStart *thread_starts[NHANDLES];
// The stack Windows gives a new thread for CreateThread's size and flags: the size is only what is committed at first,
// and the stack is the exe's SizeOfStackReserve, or that size rounded up to 1 MiB if it is bigger; with
// STACK_SIZE_PARAM_IS_A_RESERVATION the size is the stack (rounded up to 64 KiB)
static uint32_t thread_stack_size(uint32_t size, uint32_t flags) {
    if (rt_game.features2 & RT_F2_STACK_AS_ASKED)
        return size ? size : 0x100000;
    uint32_t pe = gimage_base + rd32(gimage_base + 0x3C);
    uint32_t exe_reserve = rd32(pe + 24 + 72);   // the optional header's SizeOfStackReserve
    if ((flags & 0x10000) && size)
        return (size + 0xFFFF) & ~0xFFFFu;
    if (size >= exe_reserve)
        return (size + 0xFFFFF) & ~0xFFFFFu;
    return exe_reserve;
}
SHIM(kernel32_CreateThread, 6) {
    uint32_t stack = ARG(1);
    uint32_t start = ARG(2);
    uint32_t param = ARG(3);
    uint32_t flags = ARG(4);
    uint32_t thread_id_out = ARG(5);
    RtThread *thread = rt_thread_new(thread_stack_size(stack, flags));
    uint32_t handle = hnew(H_THREAD);
    Handle *object = hget(handle);
    object->thread = thread;
    thread->handle = handle;
    ThreadStart *start_info = calloc(1, sizeof *start_info);
    start_info->thread = thread;
    start_info->start = start;
    start_info->param = param;
    start_info->handle = handle;
    start_info->suspended = (flags & 4) != 0;
    pthread_mutex_init(&start_info->mutex, NULL);
    pthread_cond_init(&start_info->resumed, NULL);
    thread_starts[(handle - 0x100) / 4] = start_info;
    if (thread_id_out)
        wr32(thread_id_out, thread->tid);
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 64u << 20);   // host stack: translated frames are big
    pthread_create(&thread->pt, &attributes, thread_main, start_info);
    if (rt_verbose)
        rt_log("[k32] CreateThread start=0x%x param=0x%x tid=%u%s", start, param, thread->tid,
               start_info->suspended ? " (suspended)" : "");
    return handle;
}
SHIM(kernel32_ResumeThread, 1) {
    uint32_t handle = ARG(0);
    Handle *object = hget(handle);
    if (!object || object->type != H_THREAD)
        return RESUME_FAILED;
    ThreadStart *start_info = thread_starts[(handle - 0x100) / 4];
    uint32_t previous = 0;
    if (start_info) {
        pthread_mutex_lock(&start_info->mutex);
        previous = start_info->suspended;
        start_info->suspended = 0;
        pthread_cond_signal(&start_info->resumed);
        pthread_mutex_unlock(&start_info->mutex);
    }
    return previous;
}
SHIM(kernel32_GetExitCodeThread, 2) {
    Handle *o = hget(ARG(0));
    if (!o || o->type != H_THREAD)
        return 0;
    wr32(ARG(1), o->done ? o->exit_code : STILL_ACTIVE);
    return 1;
}
// DuplicateHandle, for what threading libraries ask of it: a real handle for the current thread's pseudo-handle
// (MinGW's winpthreads does this in pthread_self). The new handle is signaled when the thread ends. Other handles
// aren't duplicated: the handle table keeps no reference counts to share an object between two handles.
#define ERROR_NOT_SUPPORTED 50
#define CURRENT_THREAD_PSEUDO_HANDLE 0xFFFFFFFEu
SHIM(kernel32_DuplicateHandle, 7) {
    uint32_t source_process = ARG(0);
    uint32_t source_handle = ARG(1);
    uint32_t target_process = ARG(2);
    uint32_t target_handle_out = ARG(3);
    int same_process = source_process == CURRENT_PROCESS_HANDLE && target_process == CURRENT_PROCESS_HANDLE;
    if (!same_process || source_handle != CURRENT_THREAD_PSEUDO_HANDLE || !target_handle_out) {
        rt_log("[k32] DuplicateHandle(0x%x): only the current thread's pseudo-handle is duplicated", source_handle);
        LAST_ERROR = ERROR_NOT_SUPPORTED;
        return 0;
    }
    uint32_t handle = hnew(H_THREAD);
    pthread_mutex_lock(&handles_mutex);
    Handle *object = hget(handle);
    object->thread = rt_thread();
    object->duplicate = 1;
    pthread_mutex_unlock(&handles_mutex);
    wr32(target_handle_out, handle);
    return 1;
}
// RT_F_THREAD_QOS: a Windows thread priority as the macOS QoS class, which decides which cores a thread may run on.
// IDLE and the lowers are UTILITY, not BACKGROUND, which also throttles disk reads (the game streams from its loaders).
// The game's main thread (no handle of its own) keeps USER_INTERACTIVE. Another thread that is already running can only
// be raised (a QoS override); a lower class reaches it only if it was set before the thread began
static qos_class_t priority_qos(int32_t priority) {
    if (priority >= 2)
        return QOS_CLASS_USER_INTERACTIVE;
    if (priority == 1)
        return QOS_CLASS_USER_INITIATED;
    if (priority == 0)
        return QOS_CLASS_DEFAULT;
    return QOS_CLASS_UTILITY;
}
// THREAD_PRIORITY_NORMAL: the runtime keeps no priority per thread (SetThreadPriority at most picks a QoS class)
SHIM(kernel32_GetThreadPriority, 1) {
    return 0;
}
SHIM(kernel32_SetThreadPriority, 2) {
    if (!(rt_game.features & RT_F_THREAD_QOS))
        return 1;
    uint32_t handle = ARG(0);
    qos_class_t qos = priority_qos((int32_t)ARG(1));
    if (handle == 0xFFFFFFFEu || (handle && handle == current_thread_handle)) {
        if (current_thread_handle)
            pthread_set_qos_class_self_np(qos, 0);
        return 1;
    }
    Handle *object = hget(handle);
    ThreadStart *start_info =
        object && object->type == H_THREAD && handle >= 0x100 ? thread_starts[(handle - 0x100) / 4] : NULL;
    if (!start_info || object->done)
        return 1;
    pthread_mutex_lock(&start_info->mutex);
    start_info->qos = qos;
    if (start_info->started) {
        if (start_info->qos_override) {
            pthread_override_qos_class_end_np(start_info->qos_override);
            start_info->qos_override = NULL;
        }
        if (qos > QOS_CLASS_DEFAULT)
            start_info->qos_override = pthread_override_qos_class_start_np(start_info->thread->pt, qos, 0);
    }
    pthread_mutex_unlock(&start_info->mutex);
    if (rt_verbose)
        rt_log("[k32] SetThreadPriority 0x%x %d -> qos 0x%x%s", handle, (int32_t)ARG(1), qos,
               start_info->started ? " (running)" : "");
    return 1;
}
SHIM(kernel32_SetThreadIdealProcessor, 2) {
    return 0;
}
SHIM(kernel32_GetCurrentThreadId, 0) {
    return rt_thread()->tid;
}
SHIM(kernel32_GetCurrentProcessId, 0) {
    return PROCESS_ID;
}
SHIM(kernel32_GetCurrentProcess, 0) {
    return CURRENT_PROCESS_HANDLE;
}
SHIM(kernel32_Sleep, 1) {
    uint32_t ms = ARG(0);
    if (!ms)
        sched_yield();
    else {
        static int trace_sleep = -1;   // overslept Sleep() calls
        if (trace_sleep < 0)
            trace_sleep = getenv("RT_TRACE_SLEEP") != NULL;
        struct timespec before, after;
        if (trace_sleep)
            clock_gettime(CLOCK_MONOTONIC, &before);
        usleep(ms * 1000u);
        if (trace_sleep) {
            clock_gettime(CLOCK_MONOTONIC, &after);
            double slept_ms = (after.tv_sec - before.tv_sec) * 1e3 + (after.tv_nsec - before.tv_nsec) / 1e6;
            static int logged;
            if (slept_ms > ms * 2 + 2 && logged++ < 200)
                rt_log("[k32] Sleep(%u) took %.1f ms", ms, slept_ms);
        }
    }
    return 0;
}

// APCs (ReadFileEx completion routines): run on the issuing thread when it waits alertably
typedef struct Apc {
    struct Apc *next;
    uint32_t fn, a0, a1, a2;
} Apc;
static _Thread_local Apc *apc_head;
static _Thread_local Apc *apc_tail;
static int apc_pending(void) {
    return apc_head != NULL;
}
static void apc_queue(uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2) {
    Apc *apc = malloc(sizeof *apc);
    *apc = (Apc){ NULL, fn, a0, a1, a2 };
    if (apc_tail)
        apc_tail->next = apc;
    else
        apc_head = apc;
    apc_tail = apc;
}
void rt_run_apcs(void) {
    while (apc_head) {
        Apc *apc = apc_head;
        apc_head = apc->next;
        if (!apc_head)
            apc_tail = NULL;
        uint32_t args[3] = { apc->a0, apc->a1, apc->a2 };
        guest_call(rt_cpu(), apc->fn, 3, args);
        free(apc);
    }
}
SHIM(kernel32_SleepEx, 2) {
    uint32_t ms = ARG(0);
    if (ARG(1) && apc_pending()) {
        rt_run_apcs();
        return WAIT_IO_COMPLETION;
    }
    if (!ms)
        sched_yield();
    else
        usleep(ms * 1000u);
    if (ARG(1) && apc_pending()) {
        rt_run_apcs();
        return WAIT_IO_COMPLETION;
    }
    return 0;
}

// ---------------- files ----------------
static uint32_t file_error(void) {
    switch (errno) {
    case ENOENT:
        return ERROR_FILE_NOT_FOUND;
    case ENOTDIR:
        return ERROR_PATH_NOT_FOUND;
    case EACCES:
    case EPERM:
        return ERROR_ACCESS_DENIED;
    case EEXIST:
        return ERROR_FILE_EXISTS;
    default:
        return ERROR_GEN_FAILURE;
    }
}
static int trace_files = -1;
#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define FILE_FLAG_OVERLAPPED 0x40000000u
#define FILE_FLAG_BACKUP_SEMANTICS 0x02000000u   // what opening a folder needs
enum { CREATE_NEW = 1, CREATE_ALWAYS = 2, OPEN_EXISTING = 3, OPEN_ALWAYS = 4, TRUNCATE_EXISTING = 5 };
static int dll_known(const char *name);
// RT_F2_SYSTEM_DLL_FILES: 1 if the Windows path names a DLL in the system folder that the runtime stands in for
static int system_dll_file(const char *windows_path) {
    size_t length = strlen(windows_path);
    if (length < 4 || strcasecmp(windows_path + length - 4, ".dll")) return 0;
    if (!strcasestr(windows_path, "\\system32\\") && !strcasestr(windows_path, "\\syswow64\\")) return 0;
    const char *name = strrchr(windows_path, '\\');
    return dll_known(name + 1);
}
SHIM(kernel32_CreateFileA, 7) {
    if (trace_files < 0)
        trace_files = getenv("RT_TRACE_FILES") != NULL;
    char path[1024];
    rt_host_path(STR(0), path, sizeof path);
    uint32_t access = ARG(1);
    uint32_t disposition = ARG(4);
    uint32_t flags = ARG(5);
    int open_flags = (access & GENERIC_WRITE) ? ((access & GENERIC_READ) ? O_RDWR : O_WRONLY) : O_RDONLY;
    switch (disposition) {
    case CREATE_NEW:
        open_flags |= O_CREAT | O_EXCL;
        break;
    case CREATE_ALWAYS:
        open_flags |= O_CREAT | O_TRUNC;
        break;
    case OPEN_ALWAYS:
        open_flags |= O_CREAT;
        break;
    case TRUNCATE_EXISTING:
        open_flags |= O_TRUNC;
        break;
    default:   // OPEN_EXISTING
        break;
    }
    int fd = open(path, open_flags, 0644);
    if (fd < 0 && errno == ENOENT && (rt_game.features2 & RT_F2_SYSTEM_DLL_FILES) && open_flags == O_RDONLY &&
        system_dll_file(STR(0)))
        fd = open("/dev/null", O_RDONLY);
    if (fd < 0) {
        if (trace_files) {
            char callers[256] = "";   // code addresses on the stack: the callers, roughly
            size_t length = 0;
            for (int k = 1; k < 64 && length < 230; k++) {
                uint32_t value = rd32(c->esp + 4u * (uint32_t)k);
                if (value >= gimage_base + 0x1000 && value < gimage_base + 0xcd0000)
                    length += (size_t)snprintf(callers + length, sizeof callers - length, " %x", value);
            }
            rt_log("[file] CreateFileA \"%s\" (%s) -> %s (from 0x%x;%s)", STR(0), path, strerror(errno), rd32(c->esp),
                   callers);
        }
        LAST_ERROR = file_error();
        return INVALID_HANDLE;
    }
    struct stat opened;
    if ((rt_game.features2 & RT_F2_NO_FOLDER_OPEN) && !(flags & FILE_FLAG_BACKUP_SEMANTICS) && !fstat(fd, &opened) &&
        S_ISDIR(opened.st_mode)) {
        close(fd);
        if (trace_files)
            rt_log("[file] CreateFileA %s -> a folder: access denied", path);
        LAST_ERROR = 5;   // ERROR_ACCESS_DENIED
        return INVALID_HANDLE;
    }
    uint32_t handle = hnew(H_FILE);
    Handle *file = hget(handle);
    file->fd = fd;
    file->overlapped = (flags & FILE_FLAG_OVERLAPPED) != 0;
    if (trace_files)
        rt_log("[file] CreateFileA %s -> 0x%x%s", path, handle, file->overlapped ? " (overlapped)" : "");
    LAST_ERROR = 0;
    return handle;
}
// OVERLAPPED (20 bytes): Internal(status), InternalHigh(bytes), Offset, OffsetHigh, hEvent
#define OVL_STATUS 0
#define OVL_BYTES 4
#define OVL_OFFSET 8
#define OVL_OFFSET_HIGH 12
#define OVL_EVENT 16
static int64_t ov_offset(uint32_t overlapped) {
    return (int64_t)(((uint64_t)rd32(overlapped + OVL_OFFSET_HIGH) << 32) | rd32(overlapped + OVL_OFFSET));
}
static void ov_done(uint32_t overlapped, uint32_t status, uint32_t bytes) {
    wr32(overlapped + OVL_STATUS, status);
    wr32(overlapped + OVL_BYTES, bytes);
    uint32_t event = rd32(overlapped + OVL_EVENT);
    if (event) {
        pthread_mutex_lock(&handles_mutex);
        Handle *event_object = hget(event);
        if (event_object) {
            event_object->signaled = 1;
            kick_obj(event_object);
        }
        pthread_mutex_unlock(&handles_mutex);
    }
}
SHIM(kernel32_ReadFile, 5) {
    Handle *file = hget(ARG(0));
    uint32_t buf = ARG(1);
    uint32_t length = ARG(2);
    uint32_t bytes_out = ARG(3);
    uint32_t overlapped = ARG(4);
    if (!file || file->type != H_FILE) {
        LAST_ERROR = ERROR_INVALID_HANDLE;
        return 0;
    }
    WATCH_BULK(buf, length, "ReadFile");
    if (trace_files > 0)
        rt_log("[file] ReadFile h=0x%x n=%u ov=%s off=%lld event=0x%x (from 0x%x)", ARG(0), length,
               overlapped ? "yes" : "no", overlapped ? (long long)ov_offset(overlapped) : -1ll,
               overlapped ? rd32(overlapped + OVL_EVENT) : 0, rd32(c->esp));
    ssize_t transferred =
        overlapped ? pread(file->fd, G2H(buf), length, ov_offset(overlapped)) : read(file->fd, G2H(buf), length);
    if (transferred < 0) {
        LAST_ERROR = file_error();
        return 0;
    }
    if (bytes_out)
        wr32(bytes_out, (uint32_t)transferred);
    if (overlapped) {
        ov_done(overlapped, transferred == 0 && length ? STATUS_END_OF_FILE : 0, (uint32_t)transferred);
        if (transferred == 0 && length) {
            LAST_ERROR = ERROR_HANDLE_EOF;
            return 0;
        }
    }
    return 1;
}
SHIM(kernel32_ReadFileEx, 5) {
    Handle *file = hget(ARG(0));
    uint32_t buf = ARG(1);
    uint32_t length = ARG(2);
    uint32_t overlapped = ARG(3);
    uint32_t completion_routine = ARG(4);
    if (!file || file->type != H_FILE) {
        LAST_ERROR = ERROR_INVALID_HANDLE;
        return 0;
    }
    WATCH_BULK(buf, length, "ReadFileEx");
    if (trace_files > 0)
        rt_log("[file] ReadFileEx h=0x%x n=%u off=%lld (from 0x%x)", ARG(0), length, (long long)ov_offset(overlapped),
               rd32(c->esp));
    ssize_t transferred = pread(file->fd, G2H(buf), length, ov_offset(overlapped));
    uint32_t error = transferred < 0 ? file_error() : (transferred == 0 && length ? ERROR_HANDLE_EOF : 0);
    wr32(overlapped + OVL_STATUS, error ? STATUS_END_OF_FILE : 0);
    wr32(overlapped + OVL_BYTES, transferred > 0 ? (uint32_t)transferred : 0);
    apc_queue(completion_routine, error, transferred > 0 ? (uint32_t)transferred : 0, overlapped);
    LAST_ERROR = 0;
    return 1;
}
SHIM(kernel32_GetOverlappedResult, 4) {
    if (trace_files > 0)
        rt_log("[file] GetOverlappedResult h=0x%x wait=%u -> %u bytes", ARG(0), ARG(3), rd32(ARG(1) + OVL_BYTES));
    uint32_t overlapped = ARG(1);
    if (ARG(2))
        wr32(ARG(2), rd32(overlapped + OVL_BYTES));
    if (rd32(overlapped + OVL_STATUS) == STATUS_END_OF_FILE) {
        LAST_ERROR = ERROR_HANDLE_EOF;
        return 0;
    }
    return 1;
}
SHIM(kernel32_WriteFile, 5) {
    Handle *file = hget(ARG(0));
    uint32_t buf = ARG(1);
    uint32_t length = ARG(2);
    uint32_t bytes_out = ARG(3);
    uint32_t overlapped = ARG(4);
    int fd = file && file->type == H_FILE ? file->fd : (ARG(0) == 0xFFFFFFF5u || ARG(0) == 0xFFFFFFF4u ? 2 : -1);
    if (fd < 0) {
        LAST_ERROR = ERROR_INVALID_HANDLE;
        return 0;
    }
    ssize_t transferred =
        overlapped ? pwrite(fd, G2H(buf), length, ov_offset(overlapped)) : write(fd, G2H(buf), length);
    if (transferred < 0) {
        LAST_ERROR = file_error();
        return 0;
    }
    if (bytes_out)
        wr32(bytes_out, (uint32_t)transferred);
    if (overlapped)
        ov_done(overlapped, 0, (uint32_t)transferred);
    return 1;
}
enum { FILE_BEGIN, FILE_CURRENT, FILE_END };
SHIM(kernel32_SetFilePointer, 4) {
    Handle *file = hget(ARG(0));
    if (!file || file->type != H_FILE) {
        LAST_ERROR = ERROR_INVALID_HANDLE;
        return INVALID_SET_FILE_POINTER;
    }
    int64_t offset = (int32_t)ARG(1);
    if (ARG(2))
        offset = (int64_t)(((uint64_t)rd32(ARG(2)) << 32) | ARG(1));
    off_t position = lseek(file->fd, offset,
                           ARG(3) == FILE_BEGIN     ? SEEK_SET
                           : ARG(3) == FILE_CURRENT ? SEEK_CUR
                                                    : SEEK_END);
    if (position < 0) {
        LAST_ERROR = ERROR_NEGATIVE_SEEK;
        return INVALID_SET_FILE_POINTER;
    }
    if (ARG(2))
        wr32(ARG(2), (uint32_t)((uint64_t)position >> 32));
    LAST_ERROR = 0;
    return (uint32_t)position;
}
SHIM(kernel32_SetEndOfFile, 1) {
    Handle *file = hget(ARG(0));
    if (!file || file->type != H_FILE)
        return 0;
    return ftruncate(file->fd, lseek(file->fd, 0, SEEK_CUR)) == 0;
}
SHIM(kernel32_GetFileSize, 2) {
    Handle *file = hget(ARG(0));
    struct stat st;
    if (!file || file->type != H_FILE || fstat(file->fd, &st)) {
        LAST_ERROR = ERROR_INVALID_HANDLE;
        return INVALID_FILE_SIZE;
    }
    if (ARG(1))
        wr32(ARG(1), (uint32_t)((uint64_t)st.st_size >> 32));
    return (uint32_t)st.st_size;
}
static uint32_t attrs_of(struct stat *st) {
    return S_ISDIR(st->st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
}
SHIM(kernel32_GetFileAttributesA, 1) {
    char path[1024];
    struct stat st;
    if (trace_files < 0)
        trace_files = getenv("RT_TRACE_FILES") != NULL;
    if (stat(rt_host_path(STR(0), path, sizeof path), &st)) {
        if (trace_files)
            rt_log("[file] GetFileAttributes %s (\"%s\") -> %s", path, STR(0), strerror(errno));
        LAST_ERROR = file_error();
        return INVALID_FILE_ATTRIBUTES;
    }
    if (trace_files)
        rt_log("[file] GetFileAttributes %s -> 0x%x", path, attrs_of(&st));
    return attrs_of(&st);
}
int rt_may_modify(const char *host, const char *what);   // imports.c
SHIM(kernel32_DeleteFileA, 1) {
    char path[1024];
    rt_host_path(STR(0), path, sizeof path);
    if (!rt_may_modify(path, "delete")) {
        LAST_ERROR = ERROR_ACCESS_DENIED;
        return 0;
    }
    if (unlink(path)) {
        LAST_ERROR = file_error();
        return 0;
    }
    return 1;
}
SHIM(kernel32_CreateDirectoryA, 2) {
    char path[1024];
    if ((rt_game.features2 & RT_F2_FOLDERS_ABOVE_EXIST) && rt_is_folder_above_mapped(STR(0))) {
        LAST_ERROR = ERROR_ALREADY_EXISTS;
        return 0;
    }
    int failed = mkdir(rt_host_path(STR(0), path, sizeof path), 0755);
    if (trace_files < 0)
        trace_files = getenv("RT_TRACE_FILES") != NULL;
    if (trace_files)
        rt_log("[file] CreateDirectory %s -> %s", path, failed ? strerror(errno) : "ok");
    if (failed) {
        LAST_ERROR = errno == EEXIST ? ERROR_ALREADY_EXISTS : file_error();
        return 0;
    }
    return 1;
}
SHIM(kernel32_RemoveDirectoryA, 1) {
    char path[1024];
    rt_host_path(STR(0), path, sizeof path);
    if (!rt_may_modify(path, "remove directory")) {
        LAST_ERROR = ERROR_ACCESS_DENIED;
        return 0;
    }
    if (rmdir(path)) {
        LAST_ERROR = file_error();
        return 0;
    }
    return 1;
}
SHIM(kernel32_MoveFileA, 2) {
    char from[1024];
    char to[1024];
    rt_host_path(STR(0), from, sizeof from);
    rt_host_path(STR(1), to, sizeof to);
    if (!rt_may_modify(from, "move from") || !rt_may_modify(to, "move to")) {
        LAST_ERROR = ERROR_ACCESS_DENIED;
        return 0;
    }
    if (rename(from, to)) {
        LAST_ERROR = file_error();
        return 0;
    }
    return 1;
}
SHIM(kernel32_CopyFileA, 3) {
    char from[1024];
    char to[1024];
    rt_host_path(STR(0), from, sizeof from);
    rt_host_path(STR(1), to, sizeof to);
    if (ARG(2) && access(to, F_OK) == 0) {
        LAST_ERROR = ERROR_FILE_EXISTS;
        return 0;
    }
    int in = open(from, O_RDONLY);
    if (in < 0) {
        LAST_ERROR = file_error();
        return 0;
    }
    int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        close(in);
        LAST_ERROR = file_error();
        return 0;
    }
    char buf[65536];
    ssize_t bytes_read;
    while ((bytes_read = read(in, buf, sizeof buf)) > 0)
        write(out, buf, (size_t)bytes_read);
    close(in);
    close(out);
    return 1;
}
SHIM(kernel32_GetDiskFreeSpaceA, 5) {
    struct statfs fs;
    if (statfs(rt_data_dir[0] ? rt_data_dir : ".", &fs))
        return 0;
    uint64_t free_bytes = (uint64_t)fs.f_bavail * fs.f_bsize;
    uint64_t total_bytes = (uint64_t)fs.f_blocks * fs.f_bsize;
    uint32_t sectors_per_cluster = 8;
    uint32_t bytes_per_sector = 512;
    uint32_t cluster_bytes = sectors_per_cluster * bytes_per_sector;
    if (ARG(1))
        wr32(ARG(1), sectors_per_cluster);
    if (ARG(2))
        wr32(ARG(2), bytes_per_sector);
    if (ARG(3))
        wr32(ARG(3), (uint32_t)(free_bytes / cluster_bytes > 0xFFFFFFFFull ? 0xFFFFFFFFu : free_bytes / cluster_bytes));
    if (ARG(4))
        wr32(ARG(4),
             (uint32_t)(total_bytes / cluster_bytes > 0xFFFFFFFFull ? 0xFFFFFFFFu : total_bytes / cluster_bytes));
    return 1;
}
// WIN32_FIND_DATAA: attrs, 3 FILETIMEs, sizeHigh, sizeLow, 2 reserved, cFileName[260], cAlternateFileName[14]
#define FIND_ATTRIBUTES 0
#define FIND_CREATION_TIME 4
#define FIND_ACCESS_TIME 12
#define FIND_WRITE_TIME 20
#define FIND_SIZE_HIGH 28
#define FIND_SIZE_LOW 32
#define FIND_NAME 44
#define FIND_DATAA_SIZE 320
#define FILETIME_LOW 0
#define FILETIME_HIGH 4
static void unix_to_filetime(time_t unix_time, uint32_t filetime) {
    uint64_t ticks = ((uint64_t)unix_time + 11644473600ull) * 10000000ull;
    wr32(filetime + FILETIME_LOW, (uint32_t)ticks);
    wr32(filetime + FILETIME_HIGH, (uint32_t)(ticks >> 32));
}
static int find_next(Handle *find, uint32_t find_data) {
    struct dirent *entry;
    while ((entry = readdir(find->dir))) {
        if (fnmatch(find->pattern, entry->d_name, FNM_CASEFOLD))
            continue;
        char full[1400];
        struct stat st;
        snprintf(full, sizeof full, "%s/%s", find->dirpath, entry->d_name);
        if (stat(full, &st))
            continue;
        memset(G2H(find_data), 0, FIND_DATAA_SIZE);
        wr32(find_data + FIND_ATTRIBUTES, attrs_of(&st));
        unix_to_filetime(st.st_birthtime, find_data + FIND_CREATION_TIME);
        unix_to_filetime(st.st_atime, find_data + FIND_ACCESS_TIME);
        unix_to_filetime(st.st_mtime, find_data + FIND_WRITE_TIME);
        wr32(find_data + FIND_SIZE_HIGH, (uint32_t)((uint64_t)st.st_size >> 32));
        wr32(find_data + FIND_SIZE_LOW, (uint32_t)st.st_size);
        snprintf((char *)G2H(find_data + FIND_NAME), MAX_PATH, "%s", entry->d_name);
        return 1;
    }
    return 0;
}
SHIM(kernel32_FindFirstFileA, 2) {
    char path[1024];
    rt_host_path(STR(0), path, sizeof path);
    char *slash = strrchr(path, '/');
    uint32_t handle = hnew(H_FIND);
    Handle *find = hget(handle);
    if (slash) {
        *slash = 0;
        snprintf(find->dirpath, sizeof find->dirpath, "%s", *path ? path : "/");
        snprintf(find->pattern, sizeof find->pattern, "%s", slash + 1);
    } else {
        snprintf(find->dirpath, sizeof find->dirpath, ".");
        snprintf(find->pattern, sizeof find->pattern, "%s", path);
    }
    if (!strcmp(find->pattern, "*.*"))
        strcpy(find->pattern, "*");
    find->dir = opendir(find->dirpath);
    if (!find->dir || !find_next(find, ARG(1))) {
        find->type = H_FREE;
        if (find->dir)
            closedir(find->dir);
        find->dir = NULL;
        LAST_ERROR = ERROR_FILE_NOT_FOUND;
        return INVALID_HANDLE;
    }
    return handle;
}
SHIM(kernel32_FindNextFileA, 2) {
    Handle *find = hget(ARG(0));
    if (!find || find->type != H_FIND)
        return 0;
    if (!find_next(find, ARG(1))) {
        LAST_ERROR = ERROR_NO_MORE_FILES;
        return 0;
    }
    return 1;
}
SHIM(kernel32_FindClose, 1) {
    Handle *find = hget(ARG(0));
    if (!find || find->type != H_FIND)
        return 0;
    if (find->dir)
        closedir(find->dir);
    find->dir = NULL;
    find->type = H_FREE;
    return 1;
}
static char cwd_win[260];
SHIM(kernel32_GetCurrentDirectoryA, 2) {
    if (!cwd_win[0])
        snprintf(cwd_win, sizeof cwd_win, "%s", rt_game.win_dir);
    uint32_t length = (uint32_t)strlen(cwd_win);
    if (ARG(0) <= length)
        return length + 1;
    memcpy(G2H(ARG(1)), cwd_win, length + 1);
    return length;
}
SHIM(kernel32_SetCurrentDirectoryA, 1) {
    snprintf(cwd_win, sizeof cwd_win, "%s", STR(0));
    return 1;
}
// the game's current directory (a Windows path), for the DLL search (rt32.c)
const char *rt_current_directory(void) {
    return cwd_win[0] ? cwd_win : rt_game.win_dir;
}

// ---------------- INI files ----------------
static int ini_find(FILE *file, const char *section, const char *key, char *out, size_t size) {
    char line[1024];
    int in_section = 0;
    while (fgets(line, sizeof line, file)) {
        char *text = line;
        while (*text == ' ' || *text == '\t')
            text++;
        text[strcspn(text, "\r\n")] = 0;
        if (*text == '[') {
            char *close_bracket = strchr(text, ']');
            if (close_bracket)
                *close_bracket = 0;
            in_section = !strcasecmp(text + 1, section);
            continue;
        }
        if (!in_section)
            continue;
        char *eq = strchr(text, '=');
        if (!eq)
            continue;
        *eq = 0;
        char *line_key = text;
        char *key_end = eq;
        while (key_end > line_key && (key_end[-1] == ' ' || key_end[-1] == '\t'))
            *--key_end = 0;
        if (!strcasecmp(line_key, key)) {
            char *value = eq + 1;
            while (*value == ' ')
                value++;
            snprintf(out, size, "%s", value);
            return 1;
        }
    }
    return 0;
}
SHIM(kernel32_GetPrivateProfileStringA, 6) {
    const char *section = STR(0);
    const char *key = STR(1);
    const char *default_value = STR(2);
    uint32_t out = ARG(3);
    uint32_t size = ARG(4);
    char path[1024];
    char value[1024] = "";
    rt_host_path(STR(5), path, sizeof path);
    FILE *file = fopen(path, "r");
    if (trace_files < 0)
        trace_files = getenv("RT_TRACE_FILES") != NULL;
    if (trace_files)
        rt_log("[file] GetPrivateProfileString [%s] %s in %s (%s)", section ? section : "", key ? key : "", STR(5),
               file ? "found file" : strerror(errno));
    int found = file && section && key && ini_find(file, section, key, value, sizeof value);
    if (file)
        fclose(file);
    if (!found)
        snprintf(value, sizeof value, "%s", default_value ? default_value : "");
    // as Windows does: a value in matching quotes comes back without them (key="value" -> value)
    size_t value_length = strlen(value);
    if ((rt_game.features & RT_F_INI_UNQUOTE) && found && value_length >= 2 && (value[0] == '"' || value[0] == '\'') &&
        value[value_length - 1] == value[0]) {
        memmove(value, value + 1, value_length - 2);
        value[value_length - 2] = 0;
    }
    if (!size)
        return 0;
    size_t length = strlen(value);
    if (length > size - 1)
        length = size - 1;
    memcpy(G2H(out), value, length);
    wr8(out + (uint32_t)length, 0);
    return (uint32_t)length;
}
SHIM(kernel32_WritePrivateProfileStringA, 4) {
    const char *section = STR(0);
    const char *key = STR(1);
    const char *value = STR(2);
    char path[1024];
    rt_host_path(STR(3), path, sizeof path);
    if (trace_files < 0)
        trace_files = getenv("RT_TRACE_FILES") != NULL;
    if (trace_files)
        rt_log("[file] WritePrivateProfileString [%s] %s=%s in %s -> %s", section ? section : "", key ? key : "",
               value ? value : "", STR(3), path);
    FILE *file = fopen(path, "r");
    char *contents = NULL;
    size_t length = 0;
    if (file) {
        fseek(file, 0, SEEK_END);
        length = (size_t)ftell(file);
        fseek(file, 0, SEEK_SET);
        contents = malloc(length + 1);
        length = fread(contents, 1, length, file);
        contents[length] = 0;
        fclose(file);
    }
    FILE *out = fopen(path, "w");
    if (!out) {
        free(contents);
        return 0;
    }
    int in_section = 0;
    int done = 0;
    int section_seen = 0;
    char *save = NULL;
    for (char *line = contents ? strtok_r(contents, "\n", &save) : NULL; line; line = strtok_r(NULL, "\n", &save)) {
        char *text = line;
        text[strcspn(text, "\r")] = 0;
        if (*text == '[') {
            if (in_section && !done && key && value) {
                fprintf(out, "%s=%s\r\n", key, value);
                done = 1;
            }
            char name[256];
            snprintf(name, sizeof name, "%s", text + 1);
            char *close_bracket = strchr(name, ']');
            if (close_bracket)
                *close_bracket = 0;
            in_section = !strcasecmp(name, section);
            if (in_section)
                section_seen = 1;
            if (in_section && !key)
                continue;
        } else if (in_section && key) {
            char *eq = strchr(text, '=');
            if (eq) {
                char line_key[256];
                snprintf(line_key, sizeof line_key, "%.*s", (int)(eq - text), text);
                if (!strcasecmp(line_key, key)) {
                    if (value && !done)
                        fprintf(out, "%s=%s\r\n", key, value);
                    done = 1;
                    continue;
                }
            }
        } else if (in_section && !key)
            continue;
        fprintf(out, "%s\r\n", text);
    }
    if (!done && key && value) {
        if (!section_seen || !in_section)
            fprintf(out, "[%s]\r\n", section);
        fprintf(out, "%s=%s\r\n", key, value);
    }
    fclose(out);
    free(contents);
    return 1;
}

// ---------------- memory ----------------
int gvm_taken(uint32_t addr, uint32_t size);
SHIM(kernel32_VirtualAlloc, 4) {
    // MEM_RESERVE at a given address fails when anything is there, the exe's own image included. Fallout: New Vegas's
    // MemoryPool::PlatformReserveHeap tries 0x1000000, 0x2000000, ... until one fails to be taken; accepting
    // 0x1000000 put its pools inside the 16 MiB image's .rdata
    // off: as before, gvm_alloc treats a reserve inside an existing reservation as a commit and returns it
    if ((rt_game.features & RT_F_STRICT_RESERVE) && ARG(0) && (ARG(2) & 0x2000) && gvm_taken(ARG(0), ARG(1))) {
        LAST_ERROR = 487;   // ERROR_INVALID_ADDRESS
        return 0;
    }
    uint32_t address = gvm_alloc(ARG(0), ARG(1), (ARG(2) & 0x1000) != 0, ARG(3));
    if (!address)
        LAST_ERROR = 8;   // ERROR_NOT_ENOUGH_MEMORY
    return address;
}
SHIM(kernel32_VirtualFree, 3) {
    if (ARG(2) & 0x8000)
        return gvm_free(ARG(0));   // MEM_RELEASE
    return 1;   // MEM_DECOMMIT: keep the pages
}
SHIM(kernel32_HeapAlloc, 3) {
    uint32_t block = (ARG(1) & 8) ? gcalloc(1, ARG(2)) : gmalloc(ARG(2));   // HEAP_ZERO_MEMORY
    return block;
}
SHIM(kernel32_HeapFree, 3) {
    gfree(ARG(2));
    return 1;
}
SHIM(kernel32_GetProcessHeap, 0) {
    return rt_process_heap;
}
SHIM(kernel32_GlobalAlloc, 2) {
    return (ARG(0) & 0x40) ? gcalloc(1, ARG(1)) : gmalloc(ARG(1));
}
SHIM(kernel32_GlobalFree, 1) {
    gfree(ARG(0));
    return 0;
}
SHIM(kernel32_GlobalLock, 1) {
    return ARG(0);
}
SHIM(kernel32_GlobalUnlock, 1) {
    return 1;
}

// ---------------- time ----------------
SHIM(kernel32_QueryPerformanceFrequency, 1) {
    wr64(ARG(0), 10000000ull);
    return 1;
}
SHIM(kernel32_QueryPerformanceCounter, 1) {
    wr64(ARG(0), host_uptime_ns() / 100);
    return 1;
}
SHIM(kernel32_GetSystemTimeAsFileTime, 1) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t filetime = ((uint64_t)ts.tv_sec + 11644473600ull) * 10000000ull + (uint64_t)ts.tv_nsec / 100;
    wr64(ARG(0), filetime);
    return 0;
}
SHIM(kernel32_FileTimeToLocalFileTime, 2) {
    uint64_t filetime = rd64(ARG(0));
    time_t unix_time = (time_t)(filetime / 10000000ull - 11644473600ull);
    struct tm local;
    localtime_r(&unix_time, &local);
    wr64(ARG(1), filetime + (uint64_t)((int64_t)local.tm_gmtoff * 10000000ll));
    return 1;
}
#define SYSTEMTIME_YEAR 0
#define SYSTEMTIME_MONTH 2
#define SYSTEMTIME_DAY_OF_WEEK 4
#define SYSTEMTIME_DAY 6
#define SYSTEMTIME_HOUR 8
#define SYSTEMTIME_MINUTE 10
#define SYSTEMTIME_SECOND 12
#define SYSTEMTIME_MILLISECONDS 14
SHIM(kernel32_FileTimeToSystemTime, 2) {
    uint64_t filetime = rd64(ARG(0));
    time_t unix_time = (time_t)(filetime / 10000000ull - 11644473600ull);
    struct tm utc;
    gmtime_r(&unix_time, &utc);
    uint32_t system_time = ARG(1);
    wr16(system_time + SYSTEMTIME_YEAR, (uint16_t)(utc.tm_year + 1900));
    wr16(system_time + SYSTEMTIME_MONTH, (uint16_t)(utc.tm_mon + 1));
    wr16(system_time + SYSTEMTIME_DAY_OF_WEEK, (uint16_t)utc.tm_wday);
    wr16(system_time + SYSTEMTIME_DAY, (uint16_t)utc.tm_mday);
    wr16(system_time + SYSTEMTIME_HOUR, (uint16_t)utc.tm_hour);
    wr16(system_time + SYSTEMTIME_MINUTE, (uint16_t)utc.tm_min);
    wr16(system_time + SYSTEMTIME_SECOND, (uint16_t)utc.tm_sec);
    wr16(system_time + SYSTEMTIME_MILLISECONDS, (uint16_t)((filetime / 10000) % 1000));
    return 1;
}

// ---------------- process / system ----------------
static uint32_t command_line;
extern char rt_cmdline[1024];
SHIM(kernel32_GetCommandLineA, 0) {
    if (!command_line)
        command_line = gstrdup(rt_cmdline);
    return command_line;
}
static int dll_known(const char *name);
int rt_optional_dll(const char *name);
static uint32_t dll_load(const char *name);   // below (batch 2)
const RtModule *rt_module_find(const char *name);   // rt32.c
int rt_module_is_loaded(const RtModule *m);
const char *rt_module_windows_path(const RtModule *m);
uint32_t rt_module_load(CPU *c, const char *windows_path);
// a recompiled DLL is found once loaded; system DLLs get handles only with RT_F_SYSTEM_DLL_HANDLES (off: 0, error 126)
static int module_handle_known(const char *name) {
    const RtModule *m = rt_module_find(name);
    if (m && rt_module_is_loaded(m))
        return 1;
    if (rt_optional_dll(name))
        return 1;
    return (rt_game.features & RT_F_SYSTEM_DLL_HANDLES) && dll_known(name);
}
SHIM(kernel32_GetModuleHandleA, 1) {
    const char *name = STR(0);
    if (!name || !strcasecmp(name, rt_game.exe))
        return gimage_base;
    if (module_handle_known(name))
        return dll_load(name);   // system DLLs are always "loaded"
    LAST_ERROR = 126;   // ERROR_MOD_NOT_FOUND
    return 0;
}
SHIM(kernel32_GetModuleHandleW, 1) {
    char name[260];
    if (!ARG(0))
        return gimage_base;
    w_to_utf8(WSTR(0), name, sizeof name);
    if (!strcasecmp(name, rt_game.exe))
        return gimage_base;
    if (module_handle_known(name))
        return dll_load(name);
    LAST_ERROR = 126;   // ERROR_MOD_NOT_FOUND
    return 0;
}
// A DLL's data export that the runtime provides (a variable, not a function), for GetProcAddress: its guest address,
// or 0. None here; an optional runtime file defines this to provide some (winemetal32.c: ntdll's
// __wine_unix_call_dispatcher).
__attribute__((weak)) uint32_t rt_data_export(const char *dll, const char *name) {
    (void)dll;
    (void)name;
    return 0;
}
// (flags, name or an address in the module, out handle): the handle, as GetModuleHandle gives it
#define GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS 4
SHIM(kernel32_GetModuleHandleExW, 3) {
    const RtModule *rt_module_containing(uint32_t address);   // rt32.c
    uint32_t handle = gimage_base;
    if (ARG(0) & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) {
        const RtModule *m = rt_module_containing(ARG(1));
        if (m)
            handle = m->base;
    } else if (ARG(1)) {
        char name[260];
        w_to_utf8(WSTR(1), name, sizeof name);
        handle = 0;
        if (!strcasecmp(name, rt_game.exe))
            handle = gimage_base;
        else if (module_handle_known(name))
            handle = dll_load(name);
    }
    if (ARG(2))
        wr32(ARG(2), handle);
    if (!handle) {
        LAST_ERROR = 126;   // ERROR_MOD_NOT_FOUND
        return 0;
    }
    return 1;
}
SHIM(kernel32_K32GetModuleFileNameExA, 4) {
    char path[512];
    snprintf(path, sizeof path, "%s\\%s", rt_game.win_dir, rt_game.exe);
    uint32_t size = ARG(3);
    size_t length = strlen(path);
    if (length >= size)
        length = size - 1;
    memcpy(G2H(ARG(2)), path, length);
    wr8(ARG(2) + (uint32_t)length, 0);
    return (uint32_t)length;
}
SHIM(kernel32_GetStartupInfoW, 1) {
    memset(G2H(ARG(0)), 0, 68);
    wr32(ARG(0), 68);
    return 0;
}
// processors: 8, or with RT_F_THREAD_QOS the host's (the game sizes its worker pools by it)
static uint32_t cpu_count(void) {
    if (!(rt_game.features & RT_F_THREAD_QOS))
        return 8;
    int count = 0;
    size_t length = sizeof count;
    if (sysctlbyname("hw.activecpu", &count, &length, NULL, 0) || count < 1)
        return 8;
    return count > 32 ? 32 : (uint32_t)count;
}
static uint32_t cpu_mask(void) {
    uint32_t count = cpu_count();
    return count >= 32 ? 0xFFFFFFFFu : (1u << count) - 1;
}
// SYSTEM_INFO (32-bit)
#define SYSINFO_ARCHITECTURE 0
#define SYSINFO_PAGE_SIZE 4
#define SYSINFO_MIN_ADDRESS 8
#define SYSINFO_MAX_ADDRESS 12
#define SYSINFO_ACTIVE_MASK 16
#define SYSINFO_PROCESSORS 20
#define SYSINFO_PROCESSOR_TYPE 24
#define SYSINFO_GRANULARITY 28
#define SYSINFO_LEVEL 32
#define SYSINFO_REVISION 34
#define SYSINFO_SIZE 36
#define PROCESSOR_ARCHITECTURE_INTEL 0
#define PROCESSOR_INTEL_PENTIUM 586
SHIM(kernel32_GetSystemInfo, 1) {
    uint32_t info = ARG(0);
    memset(G2H(info), 0, SYSINFO_SIZE);
    wr16(info + SYSINFO_ARCHITECTURE, PROCESSOR_ARCHITECTURE_INTEL);
    wr32(info + SYSINFO_PAGE_SIZE, 0x1000);
    wr32(info + SYSINFO_MIN_ADDRESS, 0x10000);
    wr32(info + SYSINFO_MAX_ADDRESS, 0x7FFEFFFF);
    wr32(info + SYSINFO_ACTIVE_MASK, cpu_mask());
    wr32(info + SYSINFO_PROCESSORS, cpu_count());
    wr32(info + SYSINFO_PROCESSOR_TYPE, PROCESSOR_INTEL_PENTIUM);
    wr32(info + SYSINFO_GRANULARITY, 0x10000);
    wr16(info + SYSINFO_LEVEL, 6);
    wr16(info + SYSINFO_REVISION, 0x2A07);
    return 0;
}
SHIM(kernel32_IsProcessorFeaturePresent, 1) {
    switch (ARG(0)) {
    case 1:
    case 2:
    case 3:
    case 6:
    case 7:
    case 8:
    case 10:
    case 13:
    case 23:
        return 1;   // FP, MMX, XMMI, XMMI64, SSE3, fastfail...
    default:
        return 0;
    }
}
SHIM(kernel32_SetUnhandledExceptionFilter, 1) {
    return 0;
}
SHIM(kernel32_DebugBreak, 0) {
    rt_log("[k32] DebugBreak from guest");
    return 0;
}
SHIM(kernel32_GetLastError, 0) {
    return LAST_ERROR;
}
SHIM(kernel32_GetUserDefaultLangID, 0) {
    return LANG_EN_US;
}
// (OSVERSIONINFOEXA *, DWORD typeMask, DWORDLONG conditionMask): the 64-bit mask takes two stack slots
SHIM(kernel32_VerifyVersionInfoA, 4) {   // "at least" checks all pass: a modern Windows
    return 1;
}
RAWSHIM(kernel32_VerSetConditionMask) {   // (ULONGLONG mask, DWORD type, BYTE cond) -> ULONGLONG, stdcall 16 bytes
    uint64_t mask = ARG64(0);
    uint32_t type = ARG(2);
    uint8_t condition = (uint8_t)ARG(3);
    for (int k = 0; k < 8; k++)
        if (type & (1u << k))
            mask |= (uint64_t)(condition & 7) << (3 * k);
    c->eax = (uint32_t)mask;
    c->edx = (uint32_t)(mask >> 32);
    c->esp += 16;
}
SHIM(kernel32_ExitProcess, 1) {
    rt_log("[k32] ExitProcess(%u)", ARG(0));
    com_callsites_dump();
    fflush(NULL);
    _exit((int)ARG(0));
}
SHIM(kernel32_CreateProcessA, 10) {
    LAST_ERROR = ERROR_FILE_NOT_FOUND;
    return 0;
}
SHIM(kernel32_MultiByteToWideChar, 6) {
    uint32_t source_address = ARG(2);
    uint32_t dest_address = ARG(4);
    int32_t source_length = (int32_t)ARG(3);
    int32_t dest_length = (int32_t)ARG(5);
    const char *source = gp(source_address);
    if (!source)
        return 0;
    size_t length = source_length < 0 ? strlen(source) + 1 : (size_t)source_length;
    uint16_t *wide = malloc((length + 1) * 2 + 8);
    // CP_ACP/1252 and UTF-8: decode UTF-8 when it's valid, else Latin-1
    char *terminated = malloc(length + 1);
    memcpy(terminated, source, length);
    terminated[length] = 0;
    size_t count = 0;
    if (ARG(0) == 65001) {
        utf8_to_w(terminated, wide, length + 2);
        count = w_len(wide);
        if (source_length < 0 || (length && !source[length - 1]))
            count++;
    } else {
        for (size_t i = 0; i < length; i++)
            wide[count++] = (uint8_t)source[i];
    }
    free(terminated);
    if (!dest_length) {
        free(wide);
        return (uint32_t)count;
    }
    if ((size_t)dest_length < count) {
        free(wide);
        LAST_ERROR = 122;   // ERROR_INSUFFICIENT_BUFFER
        return 0;
    }
    memcpy(G2H(dest_address), wide, count * 2);
    free(wide);
    return (uint32_t)count;
}

// ---------------- added for MSVC 2012 (v110) games: Blacklight: Retribution ----------------
SHIM(kernel32_EncodePointer, 1) { return ARG(0); }   // no pointer obfuscation: decode is the identity too
SHIM(kernel32_DecodePointer, 1) { return ARG(0); }
SHIM(kernel32_IsDebuggerPresent, 0) { return 0; }
SHIM(kernel32_SetLastError, 1) { LAST_ERROR = ARG(0); return 0; }
SHIM(kernel32_GetTickCount, 0) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000ull + ts.tv_nsec / 1000000);
}
SHIM(kernel32_GetCurrentThread, 0) { return 0xFFFFFFFEu; }   // pseudo handle, as on Windows
SHIM(kernel32_SetErrorMode, 1) { return 0; }
SHIM(kernel32_SetCriticalSectionSpinCount, 2) { return 0; }
SHIM(kernel32_SetThreadAffinityMask, 2) { return 1; }
SHIM(kernel32_GetStdHandle, 1) { return 0xFFFFFFFFu; }   // no console: INVALID_HANDLE_VALUE
// FILE_TYPE_DISK for an open file: the MSVC CRT's _sopen (fopen) closes the handle and fails when the type is
// FILE_TYPE_UNKNOWN (Fallout: New Vegas opens its BSA archives with fopen_s). Other handles: unknown, no error
SHIM(kernel32_GetFileType, 1) {
    Handle *h = hget(ARG(0));
    if (h && h->type == H_FILE) return 1;          // FILE_TYPE_DISK
    if (!h) LAST_ERROR = ERROR_INVALID_HANDLE;
    else LAST_ERROR = 0;
    return 0;                                      // FILE_TYPE_UNKNOWN
}

// interlocked operations on guest memory (guest threads are host threads, so these must be real atomics)
#define GATOM(a) ((uint32_t *)G2H(a))
SHIM(kernel32_InterlockedIncrement, 1) { return __atomic_add_fetch(GATOM(ARG(0)), 1, __ATOMIC_SEQ_CST); }
SHIM(kernel32_InterlockedDecrement, 1) { return __atomic_sub_fetch(GATOM(ARG(0)), 1, __ATOMIC_SEQ_CST); }
SHIM(kernel32_InterlockedExchange, 2) { return __atomic_exchange_n(GATOM(ARG(0)), (uint32_t)ARG(1), __ATOMIC_SEQ_CST); }
SHIM(kernel32_InterlockedExchangeAdd, 2) { return __atomic_fetch_add(GATOM(ARG(0)), (uint32_t)ARG(1), __ATOMIC_SEQ_CST); }
SHIM(kernel32_InterlockedCompareExchange, 3) {   // (dest, exchange, comparand) -> the initial value
    uint32_t expected = (uint32_t)ARG(2);
    __atomic_compare_exchange_n(GATOM(ARG(0)), &expected, (uint32_t)ARG(1), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}

// thread-local storage: every guest thread runs on its own host thread
#define TLS_SLOTS 1088
static uint8_t tls_used[TLS_SLOTS];
static pthread_mutex_t tls_mu = PTHREAD_MUTEX_INITIALIZER;
static __thread uint32_t tls_val[TLS_SLOTS];
static uint32_t tls_gen[TLS_SLOTS];   // see TlsGetValue
SHIM(kernel32_TlsAlloc, 0) {
    pthread_mutex_lock(&tls_mu);
    for (uint32_t i = 0; i < TLS_SLOTS; i++) if (!tls_used[i]) { tls_used[i] = 1; __atomic_add_fetch(&tls_gen[i], 1, __ATOMIC_RELEASE); pthread_mutex_unlock(&tls_mu); return i; }
    pthread_mutex_unlock(&tls_mu);
    return 0xFFFFFFFFu;   // TLS_OUT_OF_INDEXES
}
SHIM(kernel32_TlsFree, 1) { uint32_t i = ARG(0); if (i >= TLS_SLOTS) return 0; tls_used[i] = 0; return 1; }
// Windows clears a slot in every thread when it is freed (a reallocated index reads NULL everywhere): each slot has a
// generation, bumped by TlsAlloc; a thread's value counts only if it was stored under the slot's current generation
static __thread uint32_t tls_val_gen[TLS_SLOTS];
SHIM(kernel32_TlsGetValue, 1) {
    uint32_t i = ARG(0); if (i >= TLS_SLOTS) { LAST_ERROR = 87; return 0; }
    LAST_ERROR = 0;
    static int nogen = -1; if (nogen < 0) nogen = getenv("RT_TLS_NOGEN") != NULL;   // debugging: old behaviour
    if (nogen) return tls_val[i];
    return tls_val_gen[i] == __atomic_load_n(&tls_gen[i], __ATOMIC_ACQUIRE) ? tls_val[i] : 0;
}
SHIM(kernel32_TlsSetValue, 2) {
    uint32_t i = ARG(0); if (i >= TLS_SLOTS) { LAST_ERROR = 87; return 0; }
    tls_val[i] = ARG(1); tls_val_gen[i] = __atomic_load_n(&tls_gen[i], __ATOMIC_ACQUIRE);
    return 1;
}

SHIM(kernel32_lstrlenA, 1) { const char *s = STR(0); return s ? (uint32_t)strlen(s) : 0; }
SHIM(kernel32_lstrlenW, 1) { return (uint32_t)w_len(WSTR(0)); }
SHIM(kernel32_GetCommandLineW, 0) {
    static uint32_t w;
    if (!w) { size_t n = strlen(rt_cmdline) + 1; w = gcalloc((uint32_t)n, 2); utf8_to_w(rt_cmdline, G2H(w), n); }
    return w;
}
SHIM(kernel32_WideCharToMultiByte, 8) {   // (cp, flags, wsrc, wlen, dst, dlen, defchar, useddef): UTF-8, else Latin-1
    const uint16_t *s = WSTR(2); if (!s) return 0;
    int32_t sl = (int32_t)ARG(3), dl = (int32_t)ARG(5);
    size_t n = sl < 0 ? w_len(s) + 1 : (size_t)sl;
    char *tmp = malloc(n * 4 + 8); size_t k = 0;
    if (ARG(0) == 65001) {
        uint16_t *z = malloc((n + 1) * 2); memcpy(z, s, n * 2); z[n] = 0;
        w_to_utf8(z, tmp, n * 4 + 8); k = strlen(tmp); if (sl < 0 || (n && !s[n - 1])) k++;
        free(z);
    } else for (size_t i = 0; i < n; i++) tmp[k++] = s[i] < 256 ? (char)s[i] : '?';
    if (ARG(7)) wr32(ARG(7), 0);
    if (!dl) { free(tmp); return (uint32_t)k; }
    if ((size_t)dl < k) { free(tmp); LAST_ERROR = 122; return 0; }
    memcpy(G2H(ARG(4)), tmp, k); free(tmp);
    return (uint32_t)k;
}
SHIM(kernel32_GetVersionExW, 1) {   // OSVERSIONINFO(EX)W: report Windows 7 SP1 (6.1.7601)
    uint32_t p = ARG(0); if (!p) return 0;
    wr32(p + 4, 6); wr32(p + 8, 1); wr32(p + 12, 7601); wr32(p + 16, 2);
    memset(G2H(p + 20), 0, 256); utf8_to_w("Service Pack 1", G2H(p + 20), 128);
    if (rd32(p) >= 284) { wr16(p + 276, 1); wr16(p + 278, 0); wr16(p + 280, 0x0100); wr8(p + 282, 1); }   // SP 1.0, workstation
    return 1;
}
SHIM(kernel32_OutputDebugStringW, 1) { char b[1024]; w_to_utf8(WSTR(0), b, sizeof b); rt_log("[dbg] %s", b); return 0; }
SHIM(kernel32_GlobalMemoryStatusEx, 1) {   // MEMORYSTATUSEX, sized for a 32-bit large-address-aware process
    uint32_t p = ARG(0); if (!p) return 0;
    wr32(p + 4, 30);
    wr64(p + 8, 16ull << 30); wr64(p + 16, 12ull << 30);      // physical
    wr64(p + 24, 32ull << 30); wr64(p + 32, 24ull << 30);     // page file
    wr64(p + 40, 4ull << 30); wr64(p + 48, 3ull << 30);       // virtual address space
    wr64(p + 56, 0);
    return 1;
}
static void systemtime(uint32_t p, int local) {   // SYSTEMTIME: 8 WORDs
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    struct tm t; time_t s = ts.tv_sec; if (local) localtime_r(&s, &t); else gmtime_r(&s, &t);
    wr16(p, (uint16_t)(t.tm_year + 1900)); wr16(p + 2, (uint16_t)(t.tm_mon + 1)); wr16(p + 4, (uint16_t)t.tm_wday);
    wr16(p + 6, (uint16_t)t.tm_mday); wr16(p + 8, (uint16_t)t.tm_hour); wr16(p + 10, (uint16_t)t.tm_min);
    wr16(p + 12, (uint16_t)t.tm_sec); wr16(p + 14, (uint16_t)(ts.tv_nsec / 1000000));
}
SHIM(kernel32_GetLocalTime, 1) { if (ARG(0)) systemtime(ARG(0), 1); return 0; }
SHIM(kernel32_GetSystemTime, 1) { if (ARG(0)) systemtime(ARG(0), 0); return 0; }
SHIM(kernel32_GetTimeZoneInformation, 1) { if (ARG(0)) memset(G2H(ARG(0)), 0, 172); return 0; }   // TIME_ZONE_ID_UNKNOWN, UTC

// ---------------- batch 2 (Blacklight: Retribution): modules, wide-string files/paths, misc ----------------
// DLLs: a DLL is "loadable" when the runtime implements some of its exports (GetProcAddress resolves through the
// same shim tables); anything else (d3d11, dxgi, nvapi, atiadlxx, PhysXLoader...) fails like a missing DLL, so the
// game takes its fallback path. RT_DLL_TRACE=1 logs every request.
static char dll_names[64][64]; static int ndlls;
const RtModule *rt_module_find(const char *name); const RtModule *rt_module_at(uint32_t base);   // rt32.c
uint32_t rt_module_export(const RtModule *m, const char *name, uint32_t ord);
// A system DLL that an optional runtime file provides, for GetModuleHandle and LoadLibrary: 1 if it does. None here
// (winemetal32.c: ntdll, for DXMT's winemetal.dll).
__attribute__((weak)) int rt_optional_dll(const char *name) {
    (void)name;
    return 0;
}
static int dll_known(const char *n) {
    if (rt_module_find(n)) return 1;
    if (rt_optional_dll(n)) return 1;
    static const char *ok[] = {"kernel32", "user32", "gdi32", "advapi32", "shell32", "ole32", "oleaut32", "winmm",
        "ws2_32", "wsock32", "dinput8", "xinput1_3", "xinput1_4", "xinput9_1_0", "d3d9", "d3dx9_43", "steam_api",
        "dsound", "imm32", "iphlpapi", "psapi", "dbghelp", "msvcr110", "msvcp110", "x3daudio1_7", "xapofx1_5", "wininet", 0};
    // delay-loaded, functions that fail politely (misc.c): only with RT_F_SYSTEM_DLL_HANDLES (a game probing for
    // d3d11 or OpenGL would otherwise take a path that cannot work)
    static const char *opt[] = {"dxgi", "d3d11", "opengl32", "physxloader", 0};
    char b[64]; snprintf(b, sizeof b, "%s", n);
    char *s = strrchr(b, '\\'); if (s) memmove(b, s + 1, strlen(s + 1) + 1);
    size_t l = strlen(b); if (l > 4 && !strcasecmp(b + l - 4, ".dll")) b[l - 4] = 0;
    for (int i = 0; ok[i]; i++) if (!strcasecmp(b, ok[i])) return 1;
    if (rt_game.features & RT_F_SYSTEM_DLL_HANDLES) for (int i = 0; opt[i]; i++) if (!strcasecmp(b, opt[i])) return 1;
    return 0;
}
static uint32_t dll_load(const char *n) {
    static int trace = -1; if (trace < 0) trace = getenv("RT_DLL_TRACE") != NULL;
    if (!n) { LAST_ERROR = 87; return 0; }
    // a full path into the system folder means the system DLL even when a game DLL of that name is loaded (a proxy
    // dinput8.dll loads the real one from there)
    int system = strcasestr(n, "\\system32\\") || strcasestr(n, "\\syswow64\\");
    if (system) { const char *b = strrchr(n, '\\'); n = b ? b + 1 : n; }
    if (!system) { const RtModule *m = rt_module_find(n); if (m && rt_module_is_loaded(m)) { if (trace) rt_log("[dll] LoadLibrary %s -> module at 0x%x", n, m->base); return m->base; } }
    if (!dll_known(n)) { if (trace) rt_log("[dll] LoadLibrary %s -> not available", n); LAST_ERROR = 126; return 0; }
    for (int i = 0; i < ndlls; i++) if (!strcasecmp(dll_names[i], n)) return 0x7FF00000u + 0x10000u * (uint32_t)i;
    if (ndlls >= 64) { LAST_ERROR = 8; return 0; }
    snprintf(dll_names[ndlls], 64, "%s", n);
    if (trace) rt_log("[dll] LoadLibrary %s -> handle %d", n, ndlls);
    return 0x7FF00000u + 0x10000u * (uint32_t)ndlls++;
}
// a module not loaded yet loads now (RT_F2_MODULES_ON_LOAD), from the file named
SHIM(kernel32_LoadLibraryA, 1) { rt_module_load(c, STR(0)); return dll_load(STR(0)); }
SHIM(kernel32_LoadLibraryExA, 3) { rt_module_load(c, STR(0)); return dll_load(STR(0)); }
SHIM(kernel32_LoadLibraryW, 1) { char n[260]; if (!ARG(0)) return 0; w_to_utf8(WSTR(0), n, sizeof n); rt_module_load(c, n); return dll_load(n); }
SHIM(kernel32_LoadLibraryExW, 3) { char n[260]; if (!ARG(0)) return 0; w_to_utf8(WSTR(0), n, sizeof n); rt_module_load(c, n); return dll_load(n); }
SHIM(kernel32_FreeLibrary, 1) { return 1; }
// char *wine_get_unix_file_name(LPCWSTR dos_path) (cdecl): Wine's kernel32 export, which DXMT looks up with
// GetProcAddress to save a frame capture. The Mac path of a Windows one (relative paths from the current folder), in
// a block from the process heap the caller frees.
CSHIM(kernel32_wine_get_unix_file_name) {
    char windows_path[1024], host_path[1024];
    w_to_utf8(WSTR(0), windows_path, sizeof windows_path);
    rt_host_path(windows_path, host_path, sizeof host_path);
    uint32_t copy = gmalloc((uint32_t)strlen(host_path) + 1);
    memcpy(G2H(copy), host_path, strlen(host_path) + 1);
    return copy;
}
SHIM(kernel32_GetProcAddress, 2) {
    uint32_t h = ARG(0), name = ARG(1);
    const char *dll = NULL;
    if (h >= 0x7FF00000u && (h - 0x7FF00000u) / 0x10000u < (uint32_t)ndlls) dll = dll_names[(h - 0x7FF00000u) / 0x10000u];
    { const RtModule *m = rt_module_at(h);
      if (m) {   // a recompiled DLL: its export (by name or ordinal)
          uint32_t va = name < 0x10000u ? rt_module_export(m, NULL, name) : rt_module_export(m, (const char *)G2H(name), 0);
          if (!va) LAST_ERROR = 127;
          return va;
      } }
    if (name < 0x10000u) { LAST_ERROR = 127; return 0; }   // by ordinal: not supported
    const char *n = G2H(name);
    uint32_t data = rt_data_export(dll, n);
    if (data)
        return data;
    gfn f = rt_import_by_name(dll, n);
    if (!f && dll) {   // any shim the runtime has (I_<dll>_<name>), even if the game itself never imports it
        char sym[256], d[64]; snprintf(d, sizeof d, "%s", dll);
        char *dot = strrchr(d, '.'); if (dot && !strcasecmp(dot, ".dll")) *dot = 0;
        for (char *p = d; *p; p++) *p = (char)tolower(*p);
        int crt = !strncmp(d, "msvcr", 5) || !strncmp(d, "msvcp", 5) || !strncmp(d, "ucrtbase", 8) || !strncmp(d, "vcruntime", 9) || !strncmp(d, "api-ms-win-crt-", 15);
        snprintf(sym, sizeof sym, "I_%s_%s", crt ? "crt" : d, n);
        for (char *p = sym; *p; p++) if (!isalnum((unsigned char)*p) && *p != '_') *p = '_';
        f = (gfn)dlsym(RTLD_DEFAULT, sym);
        int rt_dsound_export_hidden(const char *name);   // dsound.c: exports a flag turns on
        if (f && !strcmp(d, "dsound") && rt_dsound_export_hidden(n))
            f = NULL;
    }
    if (!f) { static int trace = -1; if (trace < 0) trace = getenv("RT_DLL_TRACE") != NULL;
              if (trace) rt_log("[dll] GetProcAddress %s!%s -> not found", dll ? dll : "?", n);
              LAST_ERROR = 127; return 0; }
    return rt_host_fn(f, n);
}
SHIM(kernel32_GetModuleFileNameW, 3) {   // (module, buf, size): the exe (or a recompiled DLL) in the Windows install folder
    const RtModule *m = ARG(0) ? rt_module_at(ARG(0)) : NULL;
    char p[512]; snprintf(p, sizeof p, "%s\\%s", rt_game.win_dir, m ? m->name : rt_game.exe);
    if (m && rt_module_windows_path(m))   // a module the game loaded from a file of its own
        snprintf(p, sizeof p, "%s", rt_module_windows_path(m));
    uint16_t w[512]; utf8_to_w(p, w, 512);
    uint32_t n = ARG(2), len = (uint32_t)w_len(w); if (!n) return 0;
    if (len >= n) { len = n - 1; LAST_ERROR = 122; }
    memcpy(G2H(ARG(1)), w, len * 2); wr16(ARG(1) + 2 * len, 0);
    return len;
}

// run another shim with its own argument frame below ours (the caller's return address and arguments stay intact)
uint32_t rt_call_shim(CPU *c, void (*fn)(CPU *), int n, const uint32_t *args) {
    uint32_t sp = c->esp; c->esp = sp - 4u * (uint32_t)(n + 1);
    wr32(c->esp, rd32(sp));
    for (int i = 0; i < n; i++) wr32(c->esp + 4 + 4u * (uint32_t)i, args[i]);
    fn(c); c->esp = sp; return c->eax;
}
// W -> A forwarding: convert the listed string arguments into guest scratch, patch them into the stack slots and
// run the A shim (which pops the same arguments), then free the copies
static void fwd_w(CPU *c, void (*a_fn)(CPU *), int nstr, const int *idx) {
    uint32_t tmp[4] = {0};
    for (int k = 0; k < nstr; k++) {
        uint32_t slot = c->esp + 4 + 4 * (uint32_t)idx[k], w = rd32(slot);
        if (!w) continue;
        size_t n = w_len(G2H(w)); char *b = malloc(n * 4 + 1); w_to_utf8(G2H(w), b, n * 4 + 1);
        tmp[k] = gstrdup(b); free(b); wr32(slot, tmp[k]);
    }
    a_fn(c);
    for (int k = 0; k < nstr; k++) if (tmp[k]) gfree(tmp[k]);
}
void I_kernel32_CreateFileA(CPU *); void I_kernel32_GetFileAttributesA(CPU *); void I_kernel32_DeleteFileA(CPU *);
void I_kernel32_CreateDirectoryA(CPU *); void I_kernel32_RemoveDirectoryA(CPU *); void I_kernel32_MoveFileA(CPU *);
void I_kernel32_CopyFileA(CPU *); void I_kernel32_SetCurrentDirectoryA(CPU *);
#define FWD_W(name, ...) void I_kernel32_##name##W(CPU *c) { static const int ix[] = {__VA_ARGS__}; \
    fwd_w(c, I_kernel32_##name##A, (int)(sizeof ix / sizeof ix[0]), ix); }
FWD_W(CreateFile, 0) FWD_W(GetFileAttributes, 0) FWD_W(DeleteFile, 0) FWD_W(CreateDirectory, 0)
FWD_W(RemoveDirectory, 0) FWD_W(MoveFile, 0, 1) FWD_W(CopyFile, 0, 1) FWD_W(SetCurrentDirectory, 0)
SHIM(kernel32_SetFileAttributesW, 2) { return 1; }
SHIM(kernel32_FlushFileBuffers, 1) { return 1; }
SHIM(kernel32_GetFileSizeEx, 2) {   // via GetFileSize(h, &high)
    void I_kernel32_GetFileSize(CPU *);
    uint32_t h = ARG(0), out = ARG(1), hi = gcalloc(1, 4);
    uint32_t a[2] = {h, hi}; uint32_t lo = rt_call_shim(c, I_kernel32_GetFileSize, 2, a); uint32_t high = rd32(hi); gfree(hi);
    if (lo == 0xFFFFFFFFu && LAST_ERROR) return 0;
    wr32(out, lo); wr32(out + 4, high); return 1;
}
SHIM(kernel32_GetCurrentDirectoryW, 2) {
    void I_kernel32_GetCurrentDirectoryA(CPU *);
    uint32_t n = ARG(0), buf = ARG(1), tmp = gmalloc(1024);
    uint32_t a[2] = {1024, tmp}; rt_call_shim(c, I_kernel32_GetCurrentDirectoryA, 2, a);
    uint16_t w[1024]; utf8_to_w(G2H(tmp), w, 1024); gfree(tmp);
    uint32_t len = (uint32_t)w_len(w);
    if (n <= len) return len + 1;
    memcpy(G2H(buf), w, (len + 1) * 2); return len;
}
static uint32_t full_path(const char *in, char *out, size_t cap) {   // relative -> under the current directory
    void I_kernel32_GetCurrentDirectoryA(CPU *);
    if (!in) return 0;
    if ((in[0] && in[1] == ':') || in[0] == '\\' || in[0] == '/') snprintf(out, cap, "%s", in);
    else {
        CPU *c = rt_cpu(); uint32_t tmp = gmalloc(1024);
        uint32_t a[2] = {1024, tmp}, ea = c->eax; rt_call_shim(c, I_kernel32_GetCurrentDirectoryA, 2, a); c->eax = ea;
        snprintf(out, cap, "%s\\%s", (char *)G2H(tmp), in); gfree(tmp);
    }
    for (char *p = out; *p; p++) if (*p == '/') *p = '\\';
    return (uint32_t)strlen(out);
}
SHIM(kernel32_GetFullPathNameA, 4) {
    char p[1024]; uint32_t len = full_path(STR(0), p, sizeof p);
    if (ARG(1) <= len) return len + 1;
    memcpy(G2H(ARG(2)), p, len + 1);
    if (ARG(3)) { char *s = strrchr(G2H(ARG(2)), '\\'); wr32(ARG(3), s ? hg(s + 1) : ARG(2)); }
    return len;
}
SHIM(kernel32_GetFullPathNameW, 4) {
    char a[1024], p[1024]; if (!ARG(0)) return 0; w_to_utf8(WSTR(0), a, sizeof a);
    full_path(a, p, sizeof p);
    uint16_t w[1024]; utf8_to_w(p, w, 1024); uint32_t len = (uint32_t)w_len(w);
    if (ARG(1) <= len) return len + 1;
    memcpy(G2H(ARG(2)), w, (len + 1) * 2);
    if (ARG(3)) { uint32_t last = 0; for (uint32_t i = 0; i < len; i++) if (w[i] == '\\') last = i + 1; wr32(ARG(3), ARG(2) + 2 * last); }
    return len;
}
// weak: C:\Temp\ maps to a folder that doesn't exist on the Mac; a game that writes temp files gives its own
WEAK_SHIM(kernel32_GetTempPathW, 2) {
    uint16_t w[64]; utf8_to_w("C:\\Temp\\", w, 64); uint32_t len = (uint32_t)w_len(w);
    if (ARG(0) <= len) return len + 1;
    memcpy(G2H(ARG(1)), w, (len + 1) * 2); return len;
}
// (name, buffer, size in characters): only the variables crt.c's rt_guest_environment hands over. The length
// without the terminator, or the size needed (with it) when the buffer is too small.
SHIM(kernel32_GetEnvironmentVariableW, 3) {
    char name[256];
    w_to_utf8(WSTR(0), name, sizeof name);
    const char *value = rt_guest_environment(name);
    if (!value) {
        LAST_ERROR = 203;   // ERROR_ENVVAR_NOT_FOUND
        return 0;
    }
    uint16_t wide[1024];
    utf8_to_w(value, wide, 1024);
    uint32_t length = (uint32_t)w_len(wide);
    if (!ARG(1) || ARG(2) <= length)
        return length + 1;
    memcpy(G2H(ARG(1)), wide, 2 * (length + 1));
    return length;
}
SHIM(kernel32_ExpandEnvironmentStringsA, 3) {
    const char *s = STR(0); uint32_t n = (uint32_t)strlen(s) + 1;
    if (ARG(2) >= n) memcpy(G2H(ARG(1)), s, n);
    return n;
}
SHIM(kernel32_GetComputerNameW, 2) {
    uint16_t w[16]; utf8_to_w("MAC", w, 16); uint32_t len = 3;
    if (rd32(ARG(1)) <= len) { wr32(ARG(1), len + 1); LAST_ERROR = 111; return 0; }
    memcpy(G2H(ARG(0)), w, 8); wr32(ARG(1), len); return 1;
}
SHIM(kernel32_GetProcessId, 1) {
    if ((rt_game.features2 & RT_F2_OWN_PROCESS_ID) && ARG(0) == CURRENT_PROCESS_HANDLE)
        return PROCESS_ID;
    return 1000;
}
SHIM(kernel32_GetLocaleInfoW, 4) {   // English (US) for whatever is asked; enough for locale-name probes
    uint16_t w[16]; utf8_to_w("en-US", w, 16); uint32_t len = 6;
    if (!ARG(3)) return len;
    if (ARG(3) < len) { LAST_ERROR = 122; return 0; }
    memcpy(G2H(ARG(2)), w, len * 2); return len;
}
SHIM(kernel32_CompareStringA, 6) {   // (lcid, flags, s1, n1, s2, n2) -> 1 less, 2 equal, 3 greater
    const char *a = STR(2), *b = STR(4); int32_t na = (int32_t)ARG(3), nb = (int32_t)ARG(5);
    size_t la = na < 0 ? strlen(a) : (size_t)na, lb = nb < 0 ? strlen(b) : (size_t)nb;
    int r = (ARG(1) & 1) ? strncasecmp(a, b, la < lb ? la : lb) : strncmp(a, b, la < lb ? la : lb);
    if (!r) r = (la > lb) - (la < lb);
    return r < 0 ? 1 : r > 0 ? 3 : 2;
}
SHIM(kernel32_FormatMessageA, 7) { return 0; }
SHIM(kernel32_FormatMessageW, 7) { return 0; }
SHIM(kernel32_LocalFree, 1) { return 0; }
// [addr, addr+n) readable in this process (guest memory is a reservation: most of it faults)
#include <mach/mach.h>
static int host_readable(const void *addr, size_t n) {
    mach_vm_address_t a = (mach_vm_address_t)(uintptr_t)addr; mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info; mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64; mach_port_t obj;
    if (mach_vm_region(mach_task_self(), &a, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj) != KERN_SUCCESS) return 0;
    return a <= (mach_vm_address_t)(uintptr_t)addr && (mach_vm_address_t)(uintptr_t)addr + n <= a + size && (info.protection & VM_PROT_READ);
}
SHIM(kernel32_RaiseException, 4) {   // (code, flags, nargs, args)
    if (ARG(0) == 0x406D1388u) {        // MSVC SetThreadName: only a debugger catches it; name the host thread and go on
        uint32_t a = ARG(3);
        if (a && ARG(2) >= 3 && rd32(a) == 0x1000 && rd32(a + 4)) {
            char name[64]; snprintf(name, sizeof name, "%s", (const char *)G2H(rd32(a + 4)));
            uint32_t tid = rd32(a + 8);
            { void rt_hitch_thread_name(uint32_t tid, const char *name); rt_hitch_thread_name(tid == 0xFFFFFFFFu ? rt_thread()->tid : tid, name); }
            if (tid == 0xFFFFFFFFu || tid == rt_thread()->tid) pthread_setname_np(name);
            rt_log("[k32] thread 0x%x is \"%s\"", tid == 0xFFFFFFFFu ? rt_thread()->tid : tid, name);
        }
        return 0;
    }
    {   // the error text is usually somewhere on the stack (Unreal's appErrorf passes its message down): log any
        // pointer there to a readable string, UTF-16 or 8-bit
        int shown = 0;
        for (int k = 0; k < 512 && shown < 8; k++) {
            uint32_t v = rd32(c->esp + 4u * (uint32_t)k);
            if (v < 0x10000u || v >= 0xFFFF0000u) continue;
            if (!host_readable(G2H(v), 400)) continue;
            const uint16_t *w = (const uint16_t *)G2H(v); char t[200]; size_t n = 0;
            while (n < 190 && w[n] >= 32 && w[n] < 127) { t[n] = (char)w[n]; n++; }
            if (n >= 12 && w[n] == 0) { t[n] = 0; rt_log("[rt]   stack string (UTF-16) at 0x%x: %s", v, t); shown++; continue; }
            const char *a8 = (const char *)G2H(v); n = 0;
            while (n < 190 && a8[n] >= 32 && a8[n] < 127) n++;
            if (n >= 16 && a8[n] == 0) { rt_log("[rt]   stack string at 0x%x: %.190s", v, a8); shown++; }
        }
    }
    rt_fatal("RaiseException(code 0x%x, flags 0x%x) from 0x%x", ARG(0), ARG(1), rd32(c->esp));
}
SHIM(kernel32_RtlCaptureStackBackTrace, 4) { return 0; }
SHIM(kernel32_RtlCaptureContext, 1) { return 0; }
SHIM(kernel32_SuspendThread, 1) { return 0; }
SHIM(kernel32_WaitForMultipleObjectsEx, 5) {
    void I_kernel32_WaitForMultipleObjects(CPU *);
    uint32_t a[4] = {ARG(0), ARG(1), ARG(2), ARG(3)};   // the 4-argument version, without "alertable"
    return rt_call_shim(c, I_kernel32_WaitForMultipleObjects, 4, a);
}
SHIM(kernel32_PulseEvent, 1) { return 1; }
SHIM(kernel32_CreateEventW, 4) {
    void I_kernel32_CreateEventA(CPU *);
    uint32_t nm = 0; if (ARG(3)) { char b[260]; w_to_utf8(WSTR(3), b, sizeof b); nm = gstrdup(b); }
    uint32_t a[4] = {ARG(0), ARG(1), ARG(2), nm}; uint32_t h = rt_call_shim(c, I_kernel32_CreateEventA, 4, a);
    if (nm) gfree(nm); return h;
}
SHIM(kernel32_OpenEventW, 3) { LAST_ERROR = 2; return 0; }
SHIM(kernel32_OpenProcess, 3) { LAST_ERROR = 5; return 0; }
SHIM(kernel32_GetExitCodeProcess, 2) { if (ARG(1)) wr32(ARG(1), 0); return 1; }
SHIM(kernel32_CreateProcessW, 10) { LAST_ERROR = 2; return 0; }
SHIM(kernel32_PeekNamedPipe, 6) { return 0; }
SHIM(kernel32_VerifyVersionInfoW, 4) { return 1; }
SHIM(kernel32_GetFileTime, 4) { for (int i = 1; i <= 3; i++) if (ARG(i)) wr64(ARG(i), 0); return 1; }
SHIM(kernel32_SystemTimeToFileTime, 2) {
    uint32_t s = ARG(0); struct tm t = {0};
    t.tm_year = rd16(s) - 1900; t.tm_mon = rd16(s + 2) - 1; t.tm_mday = rd16(s + 6);
    t.tm_hour = rd16(s + 8); t.tm_min = rd16(s + 10); t.tm_sec = rd16(s + 12);
    int64_t secs = (int64_t)timegm(&t);
    wr64(ARG(1), (uint64_t)(secs + 11644473600ll) * 10000000ull + rd16(s + 14) * 10000ull);
    return 1;
}
// resources of the exe (module 0 or the image base): the .rsrc tree is type -> name -> language, each level an
// IMAGE_RESOURCE_DIRECTORY (16 bytes; named count at +12, id count at +14) followed by 8-byte entries
// {name or id, offset}; a high bit in the offset means "subdirectory", in the name "string at this offset"
// (u16 length + UTF-16). The HRSRC returned is the guest address of the IMAGE_RESOURCE_DATA_ENTRY {rva, size, ...}.
// FindResource, LoadResource, LockResource, SizeofResource: resources32.c, for the exe and the recompiled DLLs
// FindFirstFileW/FindNextFileW: forward to the A versions, then widen the WIN32_FIND_DATA name fields
void I_kernel32_FindFirstFileA(CPU *); void I_kernel32_FindNextFileA(CPU *);
static void find_widen(uint32_t a, uint32_t w) {   // WIN32_FIND_DATAA (320 bytes) -> W (592 bytes)
    memmove(G2H(w), G2H(a), 44);
    uint16_t n[260], alt[14]; char nm[260], al[14];
    memcpy(nm, G2H(a + 44), 260); memcpy(al, G2H(a + 304), 14); nm[259] = 0; al[13] = 0;
    utf8_to_w(nm, n, 260); utf8_to_w(al, alt, 14);
    memcpy(G2H(w + 44), n, 520); memcpy(G2H(w + 564), alt, 28);
}
SHIM(kernel32_FindFirstFileW, 2) {
    char p[1024]; w_to_utf8(WSTR(0), p, sizeof p);
    uint32_t ps = gstrdup(p), a = gcalloc(1, 320), w = ARG(1);
    uint32_t args[2] = {ps, a}; uint32_t h = rt_call_shim(c, I_kernel32_FindFirstFileA, 2, args); if (h != 0xFFFFFFFFu) find_widen(a, w);
    gfree(ps); gfree(a); return h;
}
SHIM(kernel32_FindNextFileW, 2) {
    uint32_t a = gcalloc(1, 320), w = ARG(1);
    uint32_t args[2] = {ARG(0), a}; uint32_t r = rt_call_shim(c, I_kernel32_FindNextFileA, 2, args); if (r) find_widen(a, w);
    gfree(a); return r;
}
// consoles: the game has none
SHIM(kernel32_SetConsoleCtrlHandler, 2) { return 1; }
SHIM(kernel32_WriteConsoleW, 5) { char b[2048]; uint32_t n = ARG(2) < 1000 ? ARG(2) : 1000; uint16_t w[1001];
    memcpy(w, G2H(ARG(1)), n * 2); w[n] = 0; w_to_utf8(w, b, sizeof b); fprintf(stderr, "%s", b);
    if (ARG(3)) wr32(ARG(3), ARG(2)); return 1; }
SHIM(kernel32_SetConsoleTextAttribute, 2) { return 1; }
SHIM(kernel32_SetConsoleTitleW, 1) { return 1; }
SHIM(kernel32_FreeConsole, 0) { return 1; }
SHIM(kernel32_AllocConsole, 0) { return 0; }
SHIM(kernel32_SetConsoleScreenBufferSize, 2) { return 0; }
SHIM(kernel32_GetConsoleScreenBufferInfo, 2) { return 0; }
SHIM(kernel32_GetConsoleWindow, 0) { return 0; }
SHIM(kernel32_SetStdHandle, 2) { return 1; }

// ---------------- reached through GetProcAddress (Blacklight: Retribution) ----------------
void rt_register_export(const char *dll, const char *name, gfn fn);   // imports.c
SHIM(kernel32_InitializeCriticalSectionAndSpinCount, 2) { cs_init_fields(ARG(0)); cs_get(ARG(0)); return 1; }
SHIM(kernel32_IsWow64Process, 2) { if (ARG(1)) wr32(ARG(1), 0); return 1; }   // a plain 32-bit Windows
__attribute__((constructor)) static void register_k32_extras(void) {
    rt_register_export("kernel32", "InitializeCriticalSectionAndSpinCount", I_kernel32_InitializeCriticalSectionAndSpinCount);
    rt_register_export("kernel32", "IsWow64Process", I_kernel32_IsWow64Process);
}

// ---------------- batch 7 (Blacklight: Retribution's DLLs): what the VC 2008/2010 CRTs and their DLLs call ----------------
SHIM(kernel32_DisableThreadLibraryCalls, 1) { return 1; }
SHIM(kernel32_ExitThread, 1) { rt_thread_exit_now(ARG(0)); return 0; }
SHIM(kernel32_TerminateThread, 2) { return 0; }
SHIM(kernel32_TerminateProcess, 2) { rt_log("[k32] TerminateProcess(%u) from 0x%x", ARG(1), rd32(c->esp)); fflush(NULL); _exit((int)ARG(1)); }
SHIM(kernel32_UnhandledExceptionFilter, 1) { return 0; }   // EXCEPTION_CONTINUE_SEARCH
SHIM(kernel32_RtlUnwind, 4) { return 0; }                   // no SEH frames are ever unwound here
SHIM(kernel32_GetVersion, 0) { return 0x1DB10106u; }        // 6.1 build 7601
SHIM(kernel32_GetVersionExA, 1) {   // OSVERSIONINFO(EX)A
    uint32_t p = ARG(0); if (!p) return 0;
    wr32(p + 4, 6); wr32(p + 8, 1); wr32(p + 12, 7601); wr32(p + 16, 2);
    memset(G2H(p + 20), 0, 128); memcpy(G2H(p + 20), "Service Pack 1", 15);
    if (rd32(p) >= 156) { wr16(p + 148, 1); wr16(p + 150, 0); wr16(p + 152, 0x0100); wr8(p + 154, 1); }
    return 1;
}
SHIM(kernel32_GlobalMemoryStatus, 1) {   // MEMORYSTATUS: 32-bit counts, capped as on a 32-bit process
    uint32_t p = ARG(0); wr32(p, 32); wr32(p + 4, 30);
    wr32(p + 8, 0x7FFFFFFFu); wr32(p + 12, 0x60000000u); wr32(p + 16, 0x7FFFFFFFu); wr32(p + 20, 0x60000000u);
    wr32(p + 24, 0x7FFE0000u); wr32(p + 28, 0x60000000u); return 0;
}
SHIM(kernel32_GetModuleFileNameA, 3) {
    const RtModule *m = ARG(0) ? rt_module_at(ARG(0)) : NULL;
    char p[512]; snprintf(p, sizeof p, "%s\\%s", rt_game.win_dir, m ? m->name : rt_game.exe);
    if (m && rt_module_windows_path(m))   // a module the game loaded from a file of its own
        snprintf(p, sizeof p, "%s", rt_module_windows_path(m));
    uint32_t n = ARG(2), len = (uint32_t)strlen(p); if (!n) return 0;
    if (len >= n) { len = n - 1; LAST_ERROR = 122; }
    memcpy(G2H(ARG(1)), p, len); wr8(ARG(1) + len, 0); return len;
}
SHIM(kernel32_GetStartupInfoA, 1) { memset(G2H(ARG(0)), 0, 68); wr32(ARG(0), 68); return 0; }
SHIM(kernel32_SetHandleCount, 1) { return ARG(0); }
// environment: empty
static uint32_t env_block(void) { static uint32_t b; if (!b) b = gcalloc(1, 8); return b; }
SHIM(kernel32_GetEnvironmentStrings, 0) { return env_block(); }
SHIM(kernel32_GetEnvironmentStringsW, 0) { return env_block(); }
SHIM(kernel32_FreeEnvironmentStringsA, 1) { return 1; }
SHIM(kernel32_FreeEnvironmentStringsW, 1) { return 1; }
// code pages and locale: Windows-1252, US English
SHIM(kernel32_GetACP, 0) { return 1252; }
SHIM(kernel32_GetOEMCP, 0) { return 437; }
SHIM(kernel32_IsValidCodePage, 1) { return 1; }
SHIM(kernel32_GetCPInfo, 2) { uint32_t p = ARG(1); memset(G2H(p), 0, 20); wr32(p, 1); wr8(p + 4, '?'); return 1; }
SHIM(kernel32_GetLocaleInfoA, 4) {
    const char *v = "en-US"; uint32_t len = 6;
    if (!ARG(3)) return len;
    if (ARG(3) < len) { LAST_ERROR = 122; return 0; }
    memcpy(G2H(ARG(2)), v, len); return len;
}
static uint16_t ctype1(uint32_t ch) {
    if (ch >= 128) return ch >= 0xC0 ? 0x100 | 0x2 : 0;
    uint16_t f = 0;
    if (isupper((int)ch)) f |= 0x1; if (islower((int)ch)) f |= 0x2; if (isdigit((int)ch)) f |= 0x4; if (isspace((int)ch)) f |= 0x8;
    if (ispunct((int)ch)) f |= 0x10; if (iscntrl((int)ch)) f |= 0x20; if (ch == ' ' || ch == '\t') f |= 0x40; if (isxdigit((int)ch)) f |= 0x80;
    if (isalpha((int)ch)) f |= 0x100;
    return f;
}
SHIM(kernel32_GetStringTypeW, 4) {   // (CT_CTYPE1, src, n, out WORD[])
    const uint16_t *s = WSTR(1); int32_t n = (int32_t)ARG(2); if (n < 0) n = (int32_t)w_len(s) + 1;
    for (int32_t i = 0; i < n; i++) wr16(ARG(3) + 2u * (uint32_t)i, ARG(0) == 1 ? ctype1(s[i]) : 0);
    return 1;
}
SHIM(kernel32_GetStringTypeA, 5) {   // (lcid, CT_CTYPE1, src, n, out)
    const uint8_t *s = G2H(ARG(2)); int32_t n = (int32_t)ARG(3); if (n < 0) n = (int32_t)strlen((const char *)s) + 1;
    for (int32_t i = 0; i < n; i++) wr16(ARG(4) + 2u * (uint32_t)i, ARG(1) == 1 ? ctype1(s[i]) : 0);
    return 1;
}
SHIM(kernel32_LCMapStringW, 6) {   // (lcid, flags, src, n, dst, dstn): LCMAP_LOWERCASE 0x100 / UPPERCASE 0x200, else a copy
    const uint16_t *s = WSTR(2); int32_t n = (int32_t)ARG(3); if (n < 0) n = (int32_t)w_len(s) + 1;
    if (!ARG(5)) return (uint32_t)n;
    if ((int32_t)ARG(5) < n) { LAST_ERROR = 122; return 0; }
    for (int32_t i = 0; i < n; i++) { uint16_t ch = s[i];
        if (ch < 128) { if (ARG(1) & 0x100) ch = (uint16_t)tolower(ch); if (ARG(1) & 0x200) ch = (uint16_t)toupper(ch); }
        wr16(ARG(4) + 2u * (uint32_t)i, ch); }
    return (uint32_t)n;
}
SHIM(kernel32_LCMapStringA, 6) {
    const char *s = STR(2); int32_t n = (int32_t)ARG(3); if (n < 0) n = (int32_t)strlen(s) + 1;
    if (!ARG(5)) return (uint32_t)n;
    if ((int32_t)ARG(5) < n) { LAST_ERROR = 122; return 0; }
    for (int32_t i = 0; i < n; i++) { int ch = (uint8_t)s[i];
        if (ARG(1) & 0x100) ch = tolower(ch); if (ARG(1) & 0x200) ch = toupper(ch);
        wr8(ARG(4) + (uint32_t)i, (uint8_t)ch); }
    return (uint32_t)n;
}
// heaps: one heap underneath (HeapAlloc already ignores which)
SHIM(kernel32_HeapCreate, 3) { return 0x00360000u; }
SHIM(kernel32_HeapDestroy, 1) { return 1; }
SHIM(kernel32_HeapReAlloc, 4) {   // (heap, flags, ptr, size); HEAP_ZERO_MEMORY zeroes the grown part
    uint32_t old = ARG(2) ? gmsize(ARG(2)) : 0, p = grealloc(ARG(2), ARG(3));
    if (p && (ARG(1) & 8) && ARG(3) > old) memset(G2H(p + old), 0, ARG(3) - old);
    return p;
}
SHIM(kernel32_HeapSize, 3) { return ARG(2) ? gmsize(ARG(2)) : 0xFFFFFFFFu; }
SHIM(kernel32_HeapValidate, 3) { return 1; }
SHIM(kernel32_HeapWalk, 2) { LAST_ERROR = 259; return 0; }
// file mappings: not provided (callers fall back to reading)
SHIM(kernel32_CreateFileMappingA, 6) { LAST_ERROR = 50; return 0; }
SHIM(kernel32_MapViewOfFile, 5) { LAST_ERROR = 50; return 0; }
SHIM(kernel32_UnmapViewOfFile, 1) { return 1; }
// consoles
SHIM(kernel32_GetConsoleCP, 0) { return 437; }
SHIM(kernel32_GetConsoleOutputCP, 0) { return 437; }
SHIM(kernel32_GetConsoleMode, 2) { return 0; }
SHIM(kernel32_FlushConsoleInputBuffer, 1) { return 1; }
SHIM(kernel32_WriteConsoleA, 5) { fwrite(G2H(ARG(1)), 1, ARG(2), stderr); if (ARG(3)) wr32(ARG(3), ARG(2)); return 1; }

// ---- more kernel32 for BLR Classic (v1.40) and its connection patch ----
SHIM(kernel32_GetSystemDirectoryW, 2) {
    static const char sys[] = "C:\\Windows\\system32"; uint32_t n = ARG(1), len = sizeof sys - 1;
    if (n <= len) return len + 1;
    for (uint32_t i = 0; i <= len; i++) wr16(ARG(0) + 2 * i, (uint8_t)sys[i]);
    return len;
}
SHIM(kernel32_GetSystemDirectoryA, 2) {
    static const char sys[] = "C:\\Windows\\system32"; uint32_t n = ARG(1), len = sizeof sys - 1;
    if (n <= len) return len + 1;
    memcpy(G2H(ARG(0)), sys, len + 1); return len;
}
// profiles (.ini): the W versions read the same files as GetPrivateProfileStringA
static int profile_read(const char *file, const char *sec, const char *key, char *v, size_t n) {
    char p[1024]; rt_host_path(file, p, sizeof p);
    FILE *f = fopen(p, "r"); if (!f) return 0;
    int found = sec && key && ini_find(f, sec, key, v, n);
    fclose(f); return found;
}
SHIM(kernel32_GetPrivateProfileStringW, 6) {
    char sec[256] = "", key[256] = "", def[1024] = "", file[1024] = "", v[1024] = "";
    if (ARG(0)) w_to_utf8(WSTR(0), sec, sizeof sec);
    if (ARG(1)) w_to_utf8(WSTR(1), key, sizeof key);
    if (ARG(2)) w_to_utf8(WSTR(2), def, sizeof def);
    if (ARG(5)) w_to_utf8(WSTR(5), file, sizeof file);
    if (!ARG(0) || !ARG(1) || !profile_read(file, sec, key, v, sizeof v)) snprintf(v, sizeof v, "%s", def);
    uint32_t n = ARG(4); if (!n) return 0;
    uint16_t w[1024]; utf8_to_w(v, w, 1024);
    uint32_t len = (uint32_t)w_len(w); if (len > n - 1) len = n - 1;
    memcpy(G2H(ARG(3)), w, 2 * len); wr16(ARG(3) + 2 * len, 0);
    return len;
}
SHIM(kernel32_GetPrivateProfileIntW, 4) {
    char sec[256] = "", key[256] = "", file[1024] = "", v[64] = "";
    if (ARG(0)) w_to_utf8(WSTR(0), sec, sizeof sec);
    if (ARG(1)) w_to_utf8(WSTR(1), key, sizeof key);
    if (ARG(3)) w_to_utf8(WSTR(3), file, sizeof file);
    return profile_read(file, sec, key, v, sizeof v) ? (uint32_t)strtol(v, NULL, 0) : ARG(2);
}
SHIM(kernel32_GetPrivateProfileIntA, 4) {
    char v[64] = "";
    return profile_read(STR(3), STR(0), STR(1), v, sizeof v) ? (uint32_t)strtol(v, NULL, 0) : ARG(2);
}
static int wcmp(const uint16_t *a, const uint16_t *b, int fold) {
    for (;; a++, b++) {
        uint16_t x = *a, y = *b;
        if (fold) { if (x >= 'A' && x <= 'Z') x += 32; if (y >= 'A' && y <= 'Z') y += 32; }
        if (x != y || !x) return x < y ? -1 : x > y;
    }
}
SHIM(kernel32_lstrcmpW, 2) { return (uint32_t)wcmp(WSTR(0), WSTR(1), 0); }
SHIM(kernel32_lstrcmpiW, 2) { return (uint32_t)wcmp(WSTR(0), WSTR(1), 1); }
SHIM(kernel32_MulDiv, 3) { int64_t d = (int32_t)ARG(2); if (!d) return 0xFFFFFFFFu; return (uint32_t)(int32_t)(((int64_t)(int32_t)ARG(0) * (int32_t)ARG(1)) / d); }
SHIM(kernel32_GetProcessAffinityMask, 3) { if (ARG(1)) wr32(ARG(1), cpu_mask()); if (ARG(2)) wr32(ARG(2), cpu_mask()); return 1; }
SHIM(kernel32_SetProcessAffinityMask, 2) { return 1; }
SHIM(kernel32_CreateIoCompletionPort, 4) { LAST_ERROR = 120; return 0; }   // not implemented
SHIM(kernel32_GetQueuedCompletionStatus, 5) { LAST_ERROR = 120; return 0; }
SHIM(kernel32_FlushInstructionCache, 3) { return 1; }

// ---- VirtualProtect, and code patches a DLL makes to the game ----
// Guest memory is always readable and writable. A DLL that patches the game's code at run time (a "proxy" DLL that
// rewrites instructions in DllMain) has no effect on translated code, which was made from the original bytes. With
// RT_CODE_PATCHES=<file>, every change to the image's code made between VirtualProtect calls is written there as
// "address hex-bytes" lines: the translator's --patch applies them before translating.
static struct { uint32_t addr, size; uint8_t *orig; } vp_regions[64]; static int vp_n;
static void vp_report(void) {
    const char *out = getenv("RT_CODE_PATCHES"); if (!out || !vp_n) return;
    FILE *f = fopen(out, "w"); if (!f) return;
    int lines = 0;
    for (int i = 0; i < vp_n; i++) {
        const uint8_t *now = (const uint8_t *)G2H(vp_regions[i].addr);
        for (uint32_t k = 0; k < vp_regions[i].size; ) {
            if (now[k] == vp_regions[i].orig[k]) { k++; continue; }
            uint32_t e = k; while (e < vp_regions[i].size && (now[e] != vp_regions[i].orig[e] || (e + 1 < vp_regions[i].size && now[e + 1] != vp_regions[i].orig[e + 1]))) e++;
            fprintf(f, "0x%x ", vp_regions[i].addr + k);
            for (uint32_t j = k; j < e; j++) fprintf(f, "%02x", now[j]);
            fputc('\n', f); lines++; k = e;
        }
    }
    fclose(f);
    rt_log("[rt] code patches: %d written to %s", lines, out);
}
SHIM(kernel32_VirtualProtect, 4) {   // (addr, size, new protection, old protection*)
    uint32_t a = ARG(0), n = ARG(1);
    if (ARG(3)) wr32(ARG(3), 0x40);   // PAGE_EXECUTE_READWRITE
    if (a >= gimage_base && a < gimage_base + gimage_size && n && n < 0x100000) {
        int known = 0;
        for (int i = 0; i < vp_n; i++) if (vp_regions[i].addr == a && vp_regions[i].size == n) known = 1;
        if (!known && vp_n < 64) {   // the first time: remember the bytes as they were
            vp_regions[vp_n].addr = a; vp_regions[vp_n].size = n;
            vp_regions[vp_n].orig = malloc(n); memcpy(vp_regions[vp_n].orig, G2H(a), n); vp_n++;
            rt_log("[rt] VirtualProtect 0x%x (%u bytes) in the game's image: code patched at run time?", a, n);
        }
        vp_report();
    }
    return 1;
}
SHIM(kernel32_CompareStringW, 6) {   // (lcid, flags, s1, n1, s2, n2): CSTR_LESS_THAN 1 / EQUAL 2 / GREATER 3
    int32_t n1 = (int32_t)ARG(3), n2 = (int32_t)ARG(5); const uint16_t *a = WSTR(2), *b = WSTR(4);
    if (n1 < 0) n1 = (int32_t)w_len(a); if (n2 < 0) n2 = (int32_t)w_len(b);
    int fold = (ARG(1) & 1) != 0;
    for (int32_t i = 0; i < n1 && i < n2; i++) {
        uint16_t x = a[i], y = b[i]; if (fold) { if (x >= 'A' && x <= 'Z') x += 32; if (y >= 'A' && y <= 'Z') y += 32; }
        if (x != y) return x < y ? 1 : 3;
    }
    return n1 < n2 ? 1 : n1 > n2 ? 3 : 2;
}
SHIM(kernel32_EnumSystemLocalesA, 2) { return 1; }
SHIM(kernel32_IsValidLocale, 2) { return 1; }
SHIM(kernel32_GetUserDefaultLCID, 0) { return 0x409; }
SHIM(kernel32_GetDateFormatA, 6) { return 0; }
SHIM(kernel32_GetTimeFormatA, 6) { return 0; }
SHIM(kernel32_FatalAppExitA, 2) { rt_fatal("FatalAppExit: %s", STR(1) ? STR(1) : ""); }
SHIM(kernel32_OutputDebugStringA, 1) { if (getenv("RT_DEBUG_STRINGS")) rt_log("[debug] %s", STR(0) ? STR(0) : ""); return 0; }
SHIM(kernel32_SetEnvironmentVariableA, 2) { return 1; }
SHIM(kernel32_SwitchToThread, 0) { sched_yield(); return 1; }
SHIM(kernel32_LocalAlloc, 2) { return (ARG(0) & 0x40) ? gcalloc(1, ARG(1) ? ARG(1) : 1) : gmalloc(ARG(1) ? ARG(1) : 1); }
// interlocked singly linked lists: SLIST_HEADER {next entry, depth:16 sequence:16}; one lock serves them all
static pthread_mutex_t slist_mu = PTHREAD_MUTEX_INITIALIZER;
SHIM(kernel32_InterlockedPushEntrySList, 2) {
    pthread_mutex_lock(&slist_mu);
    uint32_t h = ARG(0), e = ARG(1), old = rd32(h);
    wr32(e, old); wr32(h, e); wr16(h + 4, (uint16_t)(rd16(h + 4) + 1)); wr16(h + 6, (uint16_t)(rd16(h + 6) + 1));
    pthread_mutex_unlock(&slist_mu); return old;
}
SHIM(kernel32_InterlockedPopEntrySList, 1) {
    pthread_mutex_lock(&slist_mu);
    uint32_t h = ARG(0), e = rd32(h);
    if (e) { wr32(h, rd32(e)); wr16(h + 4, (uint16_t)(rd16(h + 4) - 1)); wr16(h + 6, (uint16_t)(rd16(h + 6) + 1)); }
    pthread_mutex_unlock(&slist_mu); return e;
}
SHIM(kernel32_InterlockedFlushSList, 1) {
    pthread_mutex_lock(&slist_mu);
    uint32_t h = ARG(0), e = rd32(h); wr32(h, 0); wr16(h + 4, 0);
    pthread_mutex_unlock(&slist_mu); return e;
}

// ---- more of kernel32 (Fallout: New Vegas) ----
SHIM(kernel32_lstrcpyA, 2) { if (ARG(0) && ARG(1)) memmove(G2H(ARG(0)), STR(1), strlen(STR(1)) + 1); return ARG(0); }
SHIM(kernel32_lstrcatA, 2) {   // FNV builds its plugin search pattern with it ("Data\\" + "*.esm")
    if (!ARG(0) || !ARG(1)) return 0;
    size_t k = strlen((char *)G2H(ARG(0)));
    memmove((char *)G2H(ARG(0)) + k, STR(1), strlen(STR(1)) + 1);
    return ARG(0);
}
SHIM(kernel32_CompareFileTime, 2) {
    uint64_t a = rd32(ARG(0)) | (uint64_t)rd32(ARG(0) + 4) << 32, b = rd32(ARG(1)) | (uint64_t)rd32(ARG(1) + 4) << 32;
    return a < b ? 0xFFFFFFFFu : a > b ? 1 : 0;
}
SHIM(kernel32_GetDriveTypeA, 1) { return 3; }   // DRIVE_FIXED
// SetFilePointerEx(h, LARGE_INTEGER distance (2 slots), PLARGE_INTEGER newpos, method)
SHIM(kernel32_SetFilePointerEx, 5) {
    Handle *f = hget(ARG(0));
    if (!f || f->type != H_FILE) { LAST_ERROR = ERROR_INVALID_HANDLE; return 0; }
    int64_t off = (int64_t)((uint64_t)ARG(2) << 32 | ARG(1));
    off_t r = lseek(f->fd, off, ARG(4) == 0 ? SEEK_SET : ARG(4) == 1 ? SEEK_CUR : SEEK_END);
    if (r < 0) { LAST_ERROR = 131; return 0; }   // ERROR_NEGATIVE_SEEK
    if (ARG(3)) { wr32(ARG(3), (uint32_t)r); wr32(ARG(3) + 4, (uint32_t)((uint64_t)r >> 32)); }
    return 1;
}
// MEMORY_BASIC_INFORMATION: BaseAddress, AllocationBase, AllocationProtect, RegionSize, State, Protect, Type
SHIM(kernel32_VirtualQuery, 3) {
    uint32_t base, size, state, prot, p = ARG(1);
    if (!p || ARG(2) < 28 || !gvm_query(ARG(0), &base, &size, &state, &prot)) return 0;
    wr32(p, base); wr32(p + 4, state == 0x10000 ? 0 : base); wr32(p + 8, state == 0x10000 ? 0 : prot); wr32(p + 12, size);
    wr32(p + 16, state); wr32(p + 20, state == 0x10000 ? 0 : prot); wr32(p + 24, state == 0x10000 ? 0 : 0x20000);   // MEM_PRIVATE
    return 28;
}
SHIM(kernel32_SystemTimeToTzSpecificLocalTime, 3) {   // the host's local time zone, whatever the one asked for
    if (!ARG(1) || !ARG(2)) return 0;
    struct tm t = {0};
    t.tm_year = rd16(ARG(1)) - 1900; t.tm_mon = rd16(ARG(1) + 2) - 1; t.tm_mday = rd16(ARG(1) + 6);
    t.tm_hour = rd16(ARG(1) + 8); t.tm_min = rd16(ARG(1) + 10); t.tm_sec = rd16(ARG(1) + 12);
    time_t s = timegm(&t); struct tm l; localtime_r(&s, &l);
    uint32_t o = ARG(2);
    wr16(o, (uint16_t)(l.tm_year + 1900)); wr16(o + 2, (uint16_t)(l.tm_mon + 1)); wr16(o + 4, (uint16_t)l.tm_wday); wr16(o + 6, (uint16_t)l.tm_mday);
    wr16(o + 8, (uint16_t)l.tm_hour); wr16(o + 10, (uint16_t)l.tm_min); wr16(o + 12, (uint16_t)l.tm_sec); wr16(o + 14, rd16(ARG(1) + 14));
    return 1;
}
SHIM(kernel32_GetWindowsDirectoryA, 2) {   // (buffer, size): length without the terminator, or the size needed
    const char *w = "C:\\Windows"; uint32_t n = (uint32_t)strlen(w);
    if (!ARG(0) || ARG(1) <= n) return n + 1;
    memcpy(G2H(ARG(0)), w, n + 1); return n;
}

// ---------------- batch 4 (BioShock Remastered, Visual C++ 2015, and Wine's msvcp140.dll) ----------------
void I_kernel32_CreateEventW(CPU *); void I_kernel32_CreateMutexA(CPU *); void I_kernel32_CreateSemaphoreA(CPU *);
void I_kernel32_CreateSemaphoreW(CPU *); void I_kernel32_WaitForSingleObject(CPU *); void I_kernel32_GetLocaleInfoW(CPU *);
void I_kernel32_CompareStringW(CPU *); void I_kernel32_MoveFileA(CPU *);
FWD_W(CreateMutex, 2) FWD_W(CreateSemaphore, 3)
SHIM(kernel32_InitializeCriticalSectionEx, 3) {
    cs_init_fields(ARG(0));
    cs_get(ARG(0));
    return 1;
}
// (handle, milliseconds, alertable): no asynchronous procedure calls are queued, so alertable changes nothing
SHIM(kernel32_WaitForSingleObjectEx, 3) {
    uint32_t args[2] = { ARG(0), ARG(1) };
    return rt_call_shim(c, I_kernel32_WaitForSingleObject, 2, args);
}
// (attributes, name, flags, access): CREATE_EVENT_MANUAL_RESET 1, CREATE_EVENT_INITIAL_SET 2
SHIM(kernel32_CreateEventExW, 4) {
    uint32_t args[4] = { ARG(0), (ARG(2) & 1) != 0, (ARG(2) & 2) != 0, ARG(1) };
    return rt_call_shim(c, I_kernel32_CreateEventW, 4, args);
}
// (attributes, initial, maximum, name, flags, access)
SHIM(kernel32_CreateSemaphoreExW, 6) {
    uint32_t args[4] = { ARG(0), ARG(1), ARG(2), ARG(3) };
    return rt_call_shim(c, I_kernel32_CreateSemaphoreW, 4, args);
}
// (name, level, WIN32_FILE_ATTRIBUTE_DATA *): attributes, creation/access/write times, size high, size low
#define FILE_ATTRIBUTE_DATA_SIZE 36
SHIM(kernel32_GetFileAttributesExA, 3) {
    char path[1024];
    struct stat st;
    if (stat(rt_host_path(STR(0), path, sizeof path), &st)) {
        LAST_ERROR = file_error();
        return 0;
    }
    uint32_t data = ARG(2);
    memset(G2H(data), 0, FILE_ATTRIBUTE_DATA_SIZE);
    wr32(data, attrs_of(&st));
    unix_to_filetime(st.st_birthtime, data + 4);
    unix_to_filetime(st.st_atime, data + 12);
    unix_to_filetime(st.st_mtime, data + 20);
    wr32(data + 28, (uint32_t)((uint64_t)st.st_size >> 32));
    wr32(data + 32, (uint32_t)st.st_size);
    return 1;
}
// (from, to, flags): rename() replaces an existing file, as MOVEFILE_REPLACE_EXISTING (1) asks; without it, an
// existing destination fails as on Windows
#define MOVEFILE_REPLACE_EXISTING 1
#define ERROR_ALREADY_EXISTS_FILE 183
SHIM(kernel32_MoveFileExA, 3) {
    char to[1024];
    struct stat st;
    if (ARG(1) && !(ARG(2) & MOVEFILE_REPLACE_EXISTING) && !stat(rt_host_path(STR(1), to, sizeof to), &st)) {
        LAST_ERROR = ERROR_ALREADY_EXISTS_FILE;
        return 0;
    }
    uint32_t args[2] = { ARG(0), ARG(1) };
    return rt_call_shim(c, I_kernel32_MoveFileA, 2, args);
}
SHIM(kernel32_SetFileAttributesA, 2) {
    return 1;
}
// (directory, free to the caller, total, free): the disk that holds the game's data folder
SHIM(kernel32_GetDiskFreeSpaceExA, 4) {
    struct statfs fs;
    if (statfs(rt_data_dir[0] ? rt_data_dir : ".", &fs))
        return 0;
    uint64_t available = (uint64_t)fs.f_bavail * fs.f_bsize;
    uint64_t total = (uint64_t)fs.f_blocks * fs.f_bsize;
    uint64_t free_bytes = (uint64_t)fs.f_bfree * fs.f_bsize;
    if (ARG(1)) wr64(ARG(1), available);
    if (ARG(2)) wr64(ARG(2), total);
    if (ARG(3)) wr64(ARG(3), free_bytes);
    return 1;
}
void I_kernel32_GetFileAttributesExA(CPU *); void I_kernel32_MoveFileExA(CPU *);
void I_kernel32_GetDiskFreeSpaceExA(CPU *);
FWD_W(GetFileAttributesEx, 0) FWD_W(MoveFileEx, 0, 1) FWD_W(GetDiskFreeSpaceEx, 0)
SHIM(kernel32_GetEnvironmentVariableA, 3) {   // as GetEnvironmentVariableW
    const char *value = rt_guest_environment(STR(0));
    if (!value) {
        LAST_ERROR = 203;   // ERROR_ENVVAR_NOT_FOUND
        return 0;
    }
    uint32_t length = (uint32_t)strlen(value);
    if (!ARG(1) || ARG(2) <= length)
        return length + 1;
    memcpy(G2H(ARG(1)), value, length + 1);
    return length;
}
// (source, destination, size in characters): nothing to expand, as ExpandEnvironmentStringsA; the length with the
// terminator
SHIM(kernel32_ExpandEnvironmentStringsW, 3) {
    uint32_t n = (uint32_t)w_len(WSTR(0)) + 1;
    if (ARG(1) && ARG(2) >= n)
        memcpy(G2H(ARG(1)), WSTR(0), n * 2);
    return n;
}
SHIM(kernel32_GetComputerNameA, 2) {   // "MAC", as GetComputerNameW
    uint32_t length = 3;
    if (rd32(ARG(1)) <= length) {
        wr32(ARG(1), length + 1);
        LAST_ERROR = 111;   // ERROR_BUFFER_OVERFLOW
        return 0;
    }
    memcpy(G2H(ARG(0)), "MAC", length + 1);
    wr32(ARG(1), length);
    return 1;
}
// (locale name, type, buffer, size): as GetLocaleInfoW for English (US)
SHIM(kernel32_GetLocaleInfoEx, 4) {
    uint32_t args[4] = { LANG_EN_US, ARG(1), ARG(2), ARG(3) };
    return rt_call_shim(c, I_kernel32_GetLocaleInfoW, 4, args);
}
SHIM(kernel32_LocaleNameToLCID, 2) {
    return LANG_EN_US;
}
SHIM(kernel32_GetSystemDefaultLangID, 0) {
    return LANG_EN_US;
}
// (locale name, flags, s1, n1, s2, n2, version, reserved, parameter): as CompareStringW
SHIM(kernel32_CompareStringEx, 9) {
    uint32_t args[6] = { LANG_EN_US, ARG(1), ARG(2), ARG(3), ARG(4), ARG(5) };
    return rt_call_shim(c, I_kernel32_CompareStringW, 6, args);
}
SHIM(kernel32_GetWindowsDirectoryW, 2) {   // (buffer, size): length without the terminator, or the size needed
    uint16_t w[16];
    utf8_to_w("C:\\Windows", w, 16);
    uint32_t n = (uint32_t)w_len(w);
    if (!ARG(0) || ARG(1) <= n)
        return n + 1;
    memcpy(G2H(ARG(0)), w, (n + 1) * 2);
    return n;
}
// global atoms: a number per call (0xC000 up, as Windows' string atoms); nothing looks them up again here
SHIM(kernel32_GlobalAddAtomW, 1) {
    static uint32_t next_atom = 0xC000;
    return __atomic_fetch_add(&next_atom, 1, __ATOMIC_RELAXED);
}
SHIM(kernel32_GlobalDeleteAtom, 1) {
    return 0;
}
// (flags): the previous state; ES_CONTINUOUS alone, as for a thread that never set one
SHIM(kernel32_SetThreadExecutionState, 1) {
    return 0x80000000u;
}
SHIM(kernel32_lstrcmpA, 2) {
    int result = strcmp(STR(0), STR(1));
    return (uint32_t)(result < 0 ? -1 : result > 0);
}
SHIM(kernel32_GetTickCount64, 0) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t ms = (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
    c->edx = (uint32_t)(ms >> 32);
    return (uint32_t)ms;
}
SHIM(kernel32_GetCurrentProcessorNumber, 0) {
    return 0;
}
SHIM(kernel32_FlushProcessWriteBuffers, 0) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return 0;
}
SHIM(kernel32_IsBadStringPtrA, 2) {
    return 0;
}
SHIM(kernel32_IsBadStringPtrW, 2) {
    return 0;
}
SHIM(kernel32_SetFileTime, 4) {
    return 1;
}
// (file, BY_HANDLE_FILE_INFORMATION *): attributes, times, volume serial, size, link count, file index
SHIM(kernel32_GetFileInformationByHandle, 2) {
    Handle *file = hget(ARG(0));
    struct stat st;
    if (!file || file->type != H_FILE || fstat(file->fd, &st)) {
        LAST_ERROR = ERROR_INVALID_HANDLE;
        return 0;
    }
    uint32_t info = ARG(1);
    memset(G2H(info), 0, 52);
    wr32(info, attrs_of(&st));
    unix_to_filetime(st.st_birthtime, info + 4);
    unix_to_filetime(st.st_atime, info + 12);
    unix_to_filetime(st.st_mtime, info + 20);
    wr32(info + 28, (uint32_t)st.st_dev);
    wr32(info + 32, (uint32_t)((uint64_t)st.st_size >> 32));
    wr32(info + 36, (uint32_t)st.st_size);
    wr32(info + 40, (uint32_t)st.st_nlink);
    wr32(info + 44, (uint32_t)((uint64_t)st.st_ino >> 32));
    wr32(info + 48, (uint32_t)st.st_ino);
    return 1;
}

// Slim reader/writer locks and condition variables. Both are one zero-initialized word in guest memory that the game
// never reads. Every operation on them holds srw_mutex, so the lock's word itself can be its state: bit 0 an
// exclusive owner, the rest twice the number of shared owners. A condition variable's word counts its wake-ups;
// a sleeper waits for it to change. All waiters share srw_wake (a wake-up for one wakes every sleeper to look again,
// which condition variables allow).
static pthread_mutex_t srw_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t srw_wake = PTHREAD_COND_INITIALIZER;
#define SRW_EXCLUSIVE 1u
#define SRW_SHARED 2u
#define CONDITION_VARIABLE_LOCKMODE_SHARED 1
#define ERROR_TIMEOUT 1460
static void srw_acquire(uint32_t lock, int shared) {   // srw_mutex held
    if (shared) {
        while (rd32(lock) & SRW_EXCLUSIVE)
            pthread_cond_wait(&srw_wake, &srw_mutex);
        wr32(lock, rd32(lock) + SRW_SHARED);
    } else {
        while (rd32(lock))
            pthread_cond_wait(&srw_wake, &srw_mutex);
        wr32(lock, SRW_EXCLUSIVE);
    }
}
static void srw_release(uint32_t lock, int shared) {   // srw_mutex held
    wr32(lock, shared ? rd32(lock) - SRW_SHARED : 0);
    pthread_cond_broadcast(&srw_wake);
}
static uint32_t srw_try(uint32_t lock, int shared) {
    pthread_mutex_lock(&srw_mutex);
    uint32_t state = rd32(lock);
    int taken = shared ? !(state & SRW_EXCLUSIVE) : state == 0;
    if (taken)
        wr32(lock, shared ? state + SRW_SHARED : SRW_EXCLUSIVE);
    pthread_mutex_unlock(&srw_mutex);
    return (uint32_t)taken;
}
#define SRW_SHIMS(mode, shared)                                                                                       \
    SHIM(kernel32_AcquireSRWLock##mode, 1) {                                                                          \
        pthread_mutex_lock(&srw_mutex);                                                                               \
        srw_acquire(ARG(0), shared);                                                                                  \
        pthread_mutex_unlock(&srw_mutex);                                                                             \
        return 0;                                                                                                     \
    }                                                                                                                 \
    SHIM(kernel32_ReleaseSRWLock##mode, 1) {                                                                          \
        pthread_mutex_lock(&srw_mutex);                                                                               \
        srw_release(ARG(0), shared);                                                                                  \
        pthread_mutex_unlock(&srw_mutex);                                                                             \
        return 0;                                                                                                     \
    }                                                                                                                 \
    SHIM(kernel32_TryAcquireSRWLock##mode, 1) {                                                                       \
        return srw_try(ARG(0), shared);                                                                               \
    }
SRW_SHIMS(Exclusive, 0)
SRW_SHIMS(Shared, 1)
SHIM(kernel32_InitializeSRWLock, 1) {
    wr32(ARG(0), 0);
    return 0;
}
SHIM(kernel32_InitializeConditionVariable, 1) {
    wr32(ARG(0), 0);
    return 0;
}
// (condition variable, lock, milliseconds, flags): releases the lock, sleeps until woken or timed out, takes it back
SHIM(kernel32_SleepConditionVariableSRW, 4) {
    uint32_t variable = ARG(0), lock = ARG(1), ms = ARG(2);
    int shared = (ARG(3) & CONDITION_VARIABLE_LOCKMODE_SHARED) != 0;
    struct timespec deadline;
    if (ms != 0xFFFFFFFFu) {
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += ms / 1000;
        deadline.tv_nsec += (long)(ms % 1000) * 1000000;
        if (deadline.tv_nsec >= 1000000000) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000;
        }
    }
    pthread_mutex_lock(&srw_mutex);
    uint32_t wakeups = rd32(variable);
    srw_release(lock, shared);
    int timed_out = 0;
    while (rd32(variable) == wakeups && !timed_out) {
        if (ms == 0xFFFFFFFFu)
            pthread_cond_wait(&srw_wake, &srw_mutex);
        else
            timed_out = pthread_cond_timedwait(&srw_wake, &srw_mutex, &deadline) == ETIMEDOUT;
    }
    srw_acquire(lock, shared);
    pthread_mutex_unlock(&srw_mutex);
    if (timed_out) {
        LAST_ERROR = ERROR_TIMEOUT;
        return 0;
    }
    return 1;
}
static void condition_wake(uint32_t variable) {
    pthread_mutex_lock(&srw_mutex);
    wr32(variable, rd32(variable) + 1);
    pthread_cond_broadcast(&srw_wake);
    pthread_mutex_unlock(&srw_mutex);
}
SHIM(kernel32_WakeConditionVariable, 1) {
    condition_wake(ARG(0));
    return 0;
}
SHIM(kernel32_WakeAllConditionVariable, 1) {
    condition_wake(ARG(0));
    return 0;
}
// (INIT_ONCE *, function, parameter, context *): runs function(once, parameter, context) the first time; later
// callers wait for it. The word: 0 not run, 1 running, 2 done (the context it returned isn't kept).
SHIM(kernel32_InitOnceExecuteOnce, 4) {
    uint32_t once = ARG(0);
    pthread_mutex_lock(&srw_mutex);
    while (rd32(once) == 1)
        pthread_cond_wait(&srw_wake, &srw_mutex);
    if (rd32(once) == 2) {
        pthread_mutex_unlock(&srw_mutex);
        return 1;
    }
    wr32(once, 1);
    pthread_mutex_unlock(&srw_mutex);
    uint32_t args[3] = { once, ARG(2), ARG(3) };
    uint32_t ok = guest_call(c, ARG(1), 3, args);
    pthread_mutex_lock(&srw_mutex);
    wr32(once, ok ? 2 : 0);
    pthread_cond_broadcast(&srw_wake);
    pthread_mutex_unlock(&srw_mutex);
    return ok ? 1 : 0;
}
// ntdll (version *, family *, form *): a desktop running Windows 10 (10.0.19041), the only Windows that has this
// function (GetVersionEx says Windows 7: a game that asks this knows it is on 10 or later)
SHIM(ntdll_RtlGetDeviceFamilyInfoEnum, 3) {
    if (ARG(0))
        wr64(ARG(0), (10ull << 48) | (19041ull << 16));
    if (ARG(1))
        wr32(ARG(1), 3);   // DEVICEFAMILYINFOENUM_DESKTOP
    if (ARG(2))
        wr32(ARG(2), 0);
    return 0;
}
// (thread, CONTEXT *): no thread's registers are read or written from outside it
SHIM(kernel32_GetThreadContext, 2) {
    LAST_ERROR = 50;   // ERROR_NOT_SUPPORTED
    return 0;
}
SHIM(kernel32_SetThreadContext, 2) {
    LAST_ERROR = 50;
    return 0;
}
SHIM(kernel32_ProcessIdToSessionId, 2) {   // (process id, session *): the console session
    if (ARG(1))
        wr32(ARG(1), 1);
    return 1;
}
// what FMOD Ex and Bink 2 import
SHIM(kernel32_GetDriveTypeW, 1) { return 3; }   // DRIVE_FIXED
SHIM(kernel32_DeviceIoControl, 8) {             // no devices to talk to (FMOD's CD audio)
    LAST_ERROR = ERROR_NOT_SUPPORTED;
    return 0;
}
SHIM(kernel32_CreateWaitableTimerA, 3) {
    LAST_ERROR = ERROR_NOT_SUPPORTED;
    return 0;
}
SHIM(kernel32_SetWaitableTimer, 6) {
    LAST_ERROR = ERROR_INVALID_HANDLE;
    return 0;
}
SHIM(kernel32_OpenEventA, 3) {   // as OpenEventW: no named event made elsewhere to open
    LAST_ERROR = ERROR_FILE_NOT_FOUND;
    return 0;
}
SHIM(kernel32_OpenThread, 3) {   // (access, inherit, thread id): handles to other threads by id aren't kept
    LAST_ERROR = ERROR_NOT_SUPPORTED;
    return 0;
}
// (name, OFSTRUCT *, style): only OF_EXIST, the use that remains in new code; HFILE_ERROR otherwise
SHIM(kernel32_OpenFile, 3) {
    void I_kernel32_GetFileAttributesA(CPU *);
    if (ARG(2) & 0x4000) {   // OF_EXIST
        uint32_t args[1] = { ARG(0) };
        if (rt_call_shim(c, I_kernel32_GetFileAttributesA, 1, args) != 0xFFFFFFFFu)
            return 1;
        return 0xFFFFFFFFu;
    }
    LAST_ERROR = ERROR_NOT_SUPPORTED;
    return 0xFFFFFFFFu;
}
// (name, info level, data, search op, filter, flags): FindExInfoStandard/Basic fill the same WIN32_FIND_DATAA
SHIM(kernel32_FindFirstFileExA, 6) {
    void I_kernel32_FindFirstFileA(CPU *);
    uint32_t args[2] = { ARG(0), ARG(2) };
    return rt_call_shim(c, I_kernel32_FindFirstFileA, 2, args);
}
// (thread, wide name): logged as SetThreadName's exception is
SHIM(kernel32_SetThreadDescription, 2) {
    char name[128];
    w_to_utf8(WSTR(1), name, sizeof name);
    rt_log("[k32] thread handle 0x%x is \"%s\"", ARG(0), name);
    return 0;   // S_OK
}
