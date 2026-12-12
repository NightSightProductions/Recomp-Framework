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
static void acquire(Handle *object, uint32_t tid) {
    if (object->type == H_EVENT && !object->manual)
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
        }
        if (all) {
            int ok = 1;
            for (int i = 0; i < count; i++)
                ok &= signaled(objects[i], tid);
            if (ok) {
                for (int i = 0; i < count; i++)
                    acquire(objects[i], tid);
                pthread_mutex_unlock(&handles_mutex);
                return 0;
            }
        } else {
            for (int i = 0; i < count; i++)
                if (signaled(objects[i], tid)) {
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
        int result = ms == 0xFFFFFFFFu ? pthread_cond_wait(cv, &handles_mutex)
                                       : pthread_cond_timedwait(cv, &handles_mutex, &wake_time);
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
SHIM(kernel32_SetEvent, 1) {
    SYNC_LOG("[sync] t%u SetEvent 0x%x from 0x%x", rt_thread() ? rt_thread()->tid : 0, ARG(0), rd32(c->esp));
    pthread_mutex_lock(&handles_mutex);
    Handle *object = hget(ARG(0));
    if (object) {
        object->signaled = 1;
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
static void cs_init_fields(uint32_t cs) {
    wr32(cs + CS_DEBUG_INFO, 0xFFFFFFFFu);   // -1, "no debug info" (Windows 8+)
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
SHIM(kernel32_CreateThread, 6) {
    uint32_t stack = ARG(1);
    uint32_t start = ARG(2);
    uint32_t param = ARG(3);
    uint32_t flags = ARG(4);
    uint32_t thread_id_out = ARG(5);
    RtThread *thread = rt_thread_new(stack ? stack : 0x100000);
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
enum { CREATE_NEW = 1, CREATE_ALWAYS = 2, OPEN_EXISTING = 3, OPEN_ALWAYS = 4, TRUNCATE_EXISTING = 5 };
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
    if (fd < 0) {
        if (trace_files) {
            char callers[256] = "";   // code addresses on the stack: the callers, roughly
            size_t length = 0;
            for (int k = 1; k < 64 && length < 230; k++) {
                uint32_t value = rd32(c->esp + 4u * (uint32_t)k);
                if (value >= gimage_base + 0x1000 && value < gimage_base + gimage_size)
                    length += (size_t)snprintf(callers + length, sizeof callers - length, " %x", value);
            }
            rt_log("[file] CreateFileA \"%s\" (%s) -> %s (from 0x%x;%s)", STR(0), path, strerror(errno), rd32(c->esp),
                   callers);
        }
        LAST_ERROR = file_error();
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
    if (mkdir(rt_host_path(STR(0), path, sizeof path), 0755)) {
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
static uint32_t dll_load(const char *name);   // below (DLLs and GetProcAddress)
const RtModule *rt_module_find(const char *name);   // rt32.c
int rt_module_is_loaded(const RtModule *m);
const char *rt_module_windows_path(const RtModule *m);
uint32_t rt_module_load(CPU *c, const char *windows_path);
// a recompiled DLL is found once loaded; system DLLs get handles only with RT_F_SYSTEM_DLL_HANDLES (off: 0, error 126)
static int module_handle_known(const char *name) {
    const RtModule *module = rt_module_find(name);
    if (module && rt_module_is_loaded(module))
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
// (flags, name or an address in the module, out handle): the handle, as GetModuleHandle gives it
#define GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS 4
SHIM(kernel32_GetModuleHandleExW, 3) {
    const RtModule *rt_module_containing(uint32_t address);   // rt32.c
    uint32_t handle = gimage_base;
    if (ARG(0) & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) {
        const RtModule *module = rt_module_containing(ARG(1));
        if (module)
            handle = module->base;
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

// ---------------- what the Visual C++ 2012 runtime calls: interlocked, TLS, strings, version, time ----------------
SHIM(kernel32_EncodePointer, 1) {
    return ARG(0);   // no pointer obfuscation: decode is the identity too
}
SHIM(kernel32_DecodePointer, 1) {
    return ARG(0);
}
SHIM(kernel32_IsDebuggerPresent, 0) {
    return 0;
}
SHIM(kernel32_SetLastError, 1) {
    LAST_ERROR = ARG(0);
    return 0;
}
SHIM(kernel32_GetTickCount, 0) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000ull + ts.tv_nsec / 1000000);
}
SHIM(kernel32_GetCurrentThread, 0) {
    return 0xFFFFFFFEu;   // pseudo handle, as on Windows
}
SHIM(kernel32_SetErrorMode, 1) {
    return 0;
}
SHIM(kernel32_SetCriticalSectionSpinCount, 2) {
    return 0;
}
SHIM(kernel32_SetThreadAffinityMask, 2) {
    return 1;
}
SHIM(kernel32_GetStdHandle, 1) {
    return 0xFFFFFFFFu;   // no console: INVALID_HANDLE_VALUE
}
// FILE_TYPE_DISK for an open file: the MSVC CRT's _sopen (fopen) closes the handle and fails when the type is
// FILE_TYPE_UNKNOWN (Fallout: New Vegas opens its BSA archives with fopen_s). Other handles: unknown, no error
SHIM(kernel32_GetFileType, 1) {
    Handle *object = hget(ARG(0));
    if (object && object->type == H_FILE)
        return 1;   // FILE_TYPE_DISK
    if (!object)
        LAST_ERROR = ERROR_INVALID_HANDLE;
    else
        LAST_ERROR = 0;
    return 0;   // FILE_TYPE_UNKNOWN
}

// interlocked operations on guest memory (guest threads are host threads, so these must be real atomics)
#define GATOM(a) ((uint32_t *)G2H(a))
SHIM(kernel32_InterlockedIncrement, 1) {
    return __atomic_add_fetch(GATOM(ARG(0)), 1, __ATOMIC_SEQ_CST);
}
SHIM(kernel32_InterlockedDecrement, 1) {
    return __atomic_sub_fetch(GATOM(ARG(0)), 1, __ATOMIC_SEQ_CST);
}
SHIM(kernel32_InterlockedExchange, 2) {
    return __atomic_exchange_n(GATOM(ARG(0)), (uint32_t)ARG(1), __ATOMIC_SEQ_CST);
}
SHIM(kernel32_InterlockedExchangeAdd, 2) {
    return __atomic_fetch_add(GATOM(ARG(0)), (uint32_t)ARG(1), __ATOMIC_SEQ_CST);
}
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
    for (uint32_t slot = 0; slot < TLS_SLOTS; slot++)
        if (!tls_used[slot]) {
            tls_used[slot] = 1;
            __atomic_add_fetch(&tls_gen[slot], 1, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&tls_mu);
            return slot;
        }
    pthread_mutex_unlock(&tls_mu);
    return 0xFFFFFFFFu;   // TLS_OUT_OF_INDEXES
}
SHIM(kernel32_TlsFree, 1) {
    uint32_t slot = ARG(0);
    if (slot >= TLS_SLOTS)
        return 0;
    pthread_mutex_lock(&tls_mu);
    tls_used[slot] = 0;
    pthread_mutex_unlock(&tls_mu);
    return 1;
}
// Windows clears a slot in every thread when it is freed (a reallocated index reads NULL everywhere): each slot has a
// generation, bumped by TlsAlloc; a thread's value counts only if it was stored under the slot's current generation
static __thread uint32_t tls_val_gen[TLS_SLOTS];
SHIM(kernel32_TlsGetValue, 1) {
    uint32_t slot = ARG(0);
    if (slot >= TLS_SLOTS) {
        LAST_ERROR = 87;
        return 0;
    }
    LAST_ERROR = 0;
    return tls_val_gen[slot] == __atomic_load_n(&tls_gen[slot], __ATOMIC_ACQUIRE) ? tls_val[slot] : 0;
}
SHIM(kernel32_TlsSetValue, 2) {
    uint32_t slot = ARG(0);
    if (slot >= TLS_SLOTS) {
        LAST_ERROR = 87;
        return 0;
    }
    tls_val[slot] = ARG(1);
    tls_val_gen[slot] = __atomic_load_n(&tls_gen[slot], __ATOMIC_ACQUIRE);
    return 1;
}

SHIM(kernel32_lstrlenA, 1) {
    const char *text = STR(0);
    return text ? (uint32_t)strlen(text) : 0;
}
SHIM(kernel32_lstrlenW, 1) {
    return (uint32_t)w_len(WSTR(0));
}
SHIM(kernel32_GetCommandLineW, 0) {
    static uint32_t wide_line;
    if (!wide_line) {
        size_t length = strlen(rt_cmdline) + 1;
        wide_line = gcalloc((uint32_t)length, 2);
        utf8_to_w(rt_cmdline, G2H(wide_line), length);
    }
    return wide_line;
}
SHIM(kernel32_WideCharToMultiByte, 8) {   // (cp, flags, wsrc, wlen, dst, dlen, defchar, useddef): UTF-8, else Latin-1
    const uint16_t *source = WSTR(2);
    if (!source)
        return 0;
    int32_t source_length = (int32_t)ARG(3), destination_size = (int32_t)ARG(5);
    size_t count = source_length < 0 ? w_len(source) + 1 : (size_t)source_length;
    char *converted = malloc(count * 4 + 8);
    size_t length = 0;
    if (ARG(0) == 65001) {
        uint16_t *terminated = malloc((count + 1) * 2);
        memcpy(terminated, source, count * 2);
        terminated[count] = 0;
        w_to_utf8(terminated, converted, count * 4 + 8);
        length = strlen(converted);
        if (source_length < 0 || (count && !source[count - 1]))
            length++;
        free(terminated);
    } else
        for (size_t i = 0; i < count; i++)
            converted[length++] = source[i] < 256 ? (char)source[i] : '?';
    if (ARG(7))
        wr32(ARG(7), 0);
    if (!destination_size) {
        free(converted);
        return (uint32_t)length;
    }
    if ((size_t)destination_size < length) {
        free(converted);
        LAST_ERROR = 122;
        return 0;
    }
    memcpy(G2H(ARG(4)), converted, length);
    free(converted);
    return (uint32_t)length;
}
SHIM(kernel32_GetVersionExW, 1) {   // OSVERSIONINFO(EX)W: report Windows 7 SP1 (6.1.7601)
    uint32_t info = ARG(0);
    if (!info)
        return 0;
    wr32(info + 4, 6);
    wr32(info + 8, 1);
    wr32(info + 12, 7601);
    wr32(info + 16, 2);
    memset(G2H(info + 20), 0, 256);
    utf8_to_w("Service Pack 1", G2H(info + 20), 128);
    if (rd32(info) >= 284) {
        // OSVERSIONINFOEXW: service pack 1.0, a workstation
        wr16(info + 276, 1);
        wr16(info + 278, 0);
        wr16(info + 280, 0x0100);
        wr8(info + 282, 1);
    }
    return 1;
}
SHIM(kernel32_OutputDebugStringW, 1) {
    char text[1024];
    w_to_utf8(WSTR(0), text, sizeof text);
    rt_log("[dbg] %s", text);
    return 0;
}
SHIM(kernel32_GlobalMemoryStatusEx, 1) {   // MEMORYSTATUSEX, sized for a 32-bit large-address-aware process
    uint32_t status = ARG(0);
    if (!status)
        return 0;
    wr32(status + 4, 30);
    wr64(status + 8, 16ull << 30);   // physical memory: total
    wr64(status + 16, 12ull << 30);   // and available
    wr64(status + 24, 32ull << 30);   // page file: total
    wr64(status + 32, 24ull << 30);   // and available
    wr64(status + 40, 4ull << 30);   // virtual address space: total
    wr64(status + 48, 3ull << 30);   // and available
    wr64(status + 56, 0);
    return 1;
}
static void systemtime(uint32_t out, int local) {   // SYSTEMTIME: 8 WORDs
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    struct tm fields;
    time_t seconds = now.tv_sec;
    if (local)
        localtime_r(&seconds, &fields);
    else
        gmtime_r(&seconds, &fields);
    wr16(out, (uint16_t)(fields.tm_year + 1900));
    wr16(out + 2, (uint16_t)(fields.tm_mon + 1));
    wr16(out + 4, (uint16_t)fields.tm_wday);
    wr16(out + 6, (uint16_t)fields.tm_mday);
    wr16(out + 8, (uint16_t)fields.tm_hour);
    wr16(out + 10, (uint16_t)fields.tm_min);
    wr16(out + 12, (uint16_t)fields.tm_sec);
    wr16(out + 14, (uint16_t)(now.tv_nsec / 1000000));
}
SHIM(kernel32_GetLocalTime, 1) {
    if (ARG(0))
        systemtime(ARG(0), 1);
    return 0;
}
SHIM(kernel32_GetSystemTime, 1) {
    if (ARG(0))
        systemtime(ARG(0), 0);
    return 0;
}
SHIM(kernel32_GetTimeZoneInformation, 1) {
    if (ARG(0))
        memset(G2H(ARG(0)), 0, 172);
    return 0;   // TIME_ZONE_ID_UNKNOWN, UTC
}

// ---------------- DLLs and GetProcAddress, wide-string files and paths, processes, consoles ----------------
// DLLs: a DLL is "loadable" when the runtime implements some of its exports (GetProcAddress resolves through the
// same shim tables); anything else (d3d11, dxgi, nvapi, atiadlxx, PhysXLoader...) fails like a missing DLL, so the
// game takes its fallback path. RT_DLL_TRACE=1 logs every request.
// LoadLibrary's handle for the system DLL at dll_names[i]: DLL_HANDLE_BASE + i * DLL_HANDLE_STEP
#define DLL_HANDLE_BASE 0x7FF00000u
#define DLL_HANDLE_STEP 0x10000u
static char dll_names[64][64];
static int ndlls;
const RtModule *rt_module_find(const char *name);
const RtModule *rt_module_at(uint32_t base);   // rt32.c
uint32_t rt_module_export(const RtModule *m, const char *name, uint32_t ord);
static int dll_known(const char *name) {
    if (rt_module_find(name))
        return 1;
    static const char *system_dlls[] = { "kernel32",    "user32",      "gdi32",   "advapi32", "shell32",   "ole32",
                                         "oleaut32",    "winmm",       "ws2_32",  "wsock32",  "dinput8",   "xinput1_3",
                                         "xinput1_4",   "xinput9_1_0", "d3d9",    "d3dx9_43", "steam_api", "dsound",
                                         "imm32",       "iphlpapi",    "psapi",   "dbghelp",  "msvcr110",  "msvcp110",
                                         "x3daudio1_7", "xapofx1_5",   "wininet", 0 };
    // delay-loaded, functions that fail politely (misc.c): only with RT_F_SYSTEM_DLL_HANDLES (a game probing for
    // d3d11 or OpenGL would otherwise take a path that cannot work)
    static const char *optional_dlls[] = { "dxgi", "d3d11", "opengl32", "physxloader", 0 };
    char base_name[64];
    snprintf(base_name, sizeof base_name, "%s", name);
    char *slash = strrchr(base_name, '\\');
    if (slash)
        memmove(base_name, slash + 1, strlen(slash + 1) + 1);
    size_t length = strlen(base_name);
    if (length > 4 && !strcasecmp(base_name + length - 4, ".dll"))
        base_name[length - 4] = 0;
    for (int i = 0; system_dlls[i]; i++)
        if (!strcasecmp(base_name, system_dlls[i]))
            return 1;
    if (rt_game.features & RT_F_SYSTEM_DLL_HANDLES)
        for (int i = 0; optional_dlls[i]; i++)
            if (!strcasecmp(base_name, optional_dlls[i]))
                return 1;
    return 0;
}
static uint32_t dll_load(const char *name) {
    static int trace = -1;
    if (trace < 0)
        trace = getenv("RT_DLL_TRACE") != NULL;
    if (!name) {
        LAST_ERROR = 87;
        return 0;
    }
    // a full path into the system folder means the system DLL even when a game DLL of that name is loaded (a proxy
    // dinput8.dll loads the real one from there)
    int system = strcasestr(name, "\\system32\\") || strcasestr(name, "\\syswow64\\");
    if (system) {
        const char *slash = strrchr(name, '\\');
        name = slash ? slash + 1 : name;
    }
    if (!system) {
        const RtModule *module = rt_module_find(name);
        if (module && rt_module_is_loaded(module)) {
            if (trace)
                rt_log("[dll] LoadLibrary %s -> module at 0x%x", name, module->base);
            return module->base;
        }
    }
    if (!dll_known(name)) {
        if (trace)
            rt_log("[dll] LoadLibrary %s -> not available", name);
        LAST_ERROR = 126;
        return 0;
    }
    for (int i = 0; i < ndlls; i++)
        if (!strcasecmp(dll_names[i], name))
            return DLL_HANDLE_BASE + DLL_HANDLE_STEP * (uint32_t)i;
    if (ndlls >= 64) {
        LAST_ERROR = 8;
        return 0;
    }
    snprintf(dll_names[ndlls], 64, "%s", name);
    if (trace)
        rt_log("[dll] LoadLibrary %s -> handle %d", name, ndlls);
    return DLL_HANDLE_BASE + DLL_HANDLE_STEP * (uint32_t)ndlls++;
}
// a module not loaded yet loads now (RT_F2_MODULES_ON_LOAD), from the file named
SHIM(kernel32_LoadLibraryA, 1) {
    rt_module_load(c, STR(0));
    return dll_load(STR(0));
}
SHIM(kernel32_LoadLibraryExA, 3) {
    rt_module_load(c, STR(0));
    return dll_load(STR(0));
}
SHIM(kernel32_LoadLibraryW, 1) {
    char name[260];
    if (!ARG(0))
        return 0;
    w_to_utf8(WSTR(0), name, sizeof name);
    rt_module_load(c, name);
    return dll_load(name);
}
SHIM(kernel32_LoadLibraryExW, 3) {
    char name[260];
    if (!ARG(0))
        return 0;
    w_to_utf8(WSTR(0), name, sizeof name);
    rt_module_load(c, name);
    return dll_load(name);
}
SHIM(kernel32_FreeLibrary, 1) {
    return 1;
}
// Any shim the runtime has (I_<dll>_<name>), even if the game itself never imports it; the CRT's DLLs share I_crt_*
static gfn shim_by_symbol(const char *dll, const char *function_name) {
    char symbol[256], dll_base[64];
    snprintf(dll_base, sizeof dll_base, "%s", dll);
    char *dot = strrchr(dll_base, '.');
    if (dot && !strcasecmp(dot, ".dll"))
        *dot = 0;
    for (char *cursor = dll_base; *cursor; cursor++)
        *cursor = (char)tolower(*cursor);
    int crt = !strncmp(dll_base, "msvcr", 5) || !strncmp(dll_base, "msvcp", 5) || !strncmp(dll_base, "ucrtbase", 8) ||
              !strncmp(dll_base, "vcruntime", 9) || !strncmp(dll_base, "api-ms-win-crt-", 15);
    snprintf(symbol, sizeof symbol, "I_%s_%s", crt ? "crt" : dll_base, function_name);
    for (char *cursor = symbol; *cursor; cursor++)
        if (!isalnum((unsigned char)*cursor) && *cursor != '_')
            *cursor = '_';
    return (gfn)dlsym(RTLD_DEFAULT, symbol);
}
// (module, name or ordinal): a recompiled DLL's export, or a shim of the runtime's
SHIM(kernel32_GetProcAddress, 2) {
    uint32_t handle = ARG(0), name = ARG(1);
    const char *dll = NULL;
    if (handle >= DLL_HANDLE_BASE && (handle - DLL_HANDLE_BASE) / DLL_HANDLE_STEP < (uint32_t)ndlls)
        dll = dll_names[(handle - DLL_HANDLE_BASE) / DLL_HANDLE_STEP];
    {   // a recompiled DLL: its export (by name or ordinal)
        const RtModule *module = rt_module_at(handle);
        if (module) {
            uint32_t address = name < 0x10000u ? rt_module_export(module, NULL, name)
                                               : rt_module_export(module, (const char *)G2H(name), 0);
            if (!address)
                LAST_ERROR = 127;
            return address;
        }
    }
    if (name < 0x10000u) {
        LAST_ERROR = 127;
        return 0;   // by ordinal: not supported
    }
    const char *function_name = G2H(name);
    gfn function = rt_import_by_name(dll, function_name);
    if (!function && dll)
        function = shim_by_symbol(dll, function_name);
    if (!function) {
        static int trace = -1;
        if (trace < 0)
            trace = getenv("RT_DLL_TRACE") != NULL;
        if (trace)
            rt_log("[dll] GetProcAddress %s!%s -> not found", dll ? dll : "?", function_name);
        LAST_ERROR = 127;
        return 0;
    }
    return rt_host_fn(function, function_name);
}
SHIM(kernel32_GetModuleFileNameW,
     3) {   // (module, buf, size): the exe (or a recompiled DLL) in the Windows install folder
    const RtModule *module = ARG(0) ? rt_module_at(ARG(0)) : NULL;
    char path[512];
    snprintf(path, sizeof path, "%s\\%s", rt_game.win_dir, module ? module->name : rt_game.exe);
    if (module && rt_module_windows_path(module))   // a module the game loaded from a file of its own
        snprintf(path, sizeof path, "%s", rt_module_windows_path(module));
    uint16_t wide_path[512];
    utf8_to_w(path, wide_path, 512);
    uint32_t size = ARG(2), length = (uint32_t)w_len(wide_path);
    if (!size)
        return 0;
    if (length >= size) {
        length = size - 1;
        LAST_ERROR = 122;
    }
    memcpy(G2H(ARG(1)), wide_path, length * 2);
    wr16(ARG(1) + 2 * length, 0);
    return length;
}

// run another shim with its own argument frame below ours (the caller's return address and arguments stay intact)
static uint32_t call_a(CPU *c, void (*shim)(CPU *), int count, const uint32_t *args) {
    uint32_t saved_esp = c->esp;
    c->esp = saved_esp - 4u * (uint32_t)(count + 1);
    wr32(c->esp, rd32(saved_esp));
    for (int i = 0; i < count; i++)
        wr32(c->esp + 4 + 4u * (uint32_t)i, args[i]);
    shim(c);
    c->esp = saved_esp;
    return c->eax;
}
// W -> A forwarding: convert the listed string arguments into guest scratch, patch them into the stack slots and
// run the A shim (which pops the same arguments), then free the copies
static void fwd_w(CPU *c, void (*ansi_shim)(CPU *), int count, const int *string_arguments) {
    uint32_t copies[4] = { 0 };
    for (int i = 0; i < count; i++) {
        uint32_t slot = c->esp + 4 + 4 * (uint32_t)string_arguments[i], wide = rd32(slot);
        if (!wide)
            continue;
        size_t length = w_len(G2H(wide));
        char *utf8 = malloc(length * 4 + 1);
        w_to_utf8(G2H(wide), utf8, length * 4 + 1);
        copies[i] = gstrdup(utf8);
        free(utf8);
        wr32(slot, copies[i]);
    }
    ansi_shim(c);
    for (int i = 0; i < count; i++)
        if (copies[i])
            gfree(copies[i]);
}
void I_kernel32_CreateFileA(CPU *);
void I_kernel32_GetFileAttributesA(CPU *);
void I_kernel32_DeleteFileA(CPU *);
void I_kernel32_CreateDirectoryA(CPU *);
void I_kernel32_RemoveDirectoryA(CPU *);
void I_kernel32_MoveFileA(CPU *);
void I_kernel32_CopyFileA(CPU *);
void I_kernel32_SetCurrentDirectoryA(CPU *);
// I_kernel32_<name>W: <name>A with the string arguments at these positions converted
#define FORWARD_W_TO_A(name, ...)                                                                                      \
    void I_kernel32_##name##W(CPU *c) {                                                                                \
        static const int string_arguments[] = { __VA_ARGS__ };                                                         \
        fwd_w(c, I_kernel32_##name##A, (int)(sizeof string_arguments / sizeof string_arguments[0]), string_arguments); \
    }
FORWARD_W_TO_A(CreateFile, 0)
FORWARD_W_TO_A(GetFileAttributes, 0)
FORWARD_W_TO_A(DeleteFile, 0)
FORWARD_W_TO_A(CreateDirectory, 0)
FORWARD_W_TO_A(RemoveDirectory, 0)
FORWARD_W_TO_A(MoveFile, 0, 1)
FORWARD_W_TO_A(CopyFile, 0, 1)
FORWARD_W_TO_A(SetCurrentDirectory, 0)
SHIM(kernel32_SetFileAttributesW, 2) {
    return 1;
}
SHIM(kernel32_FlushFileBuffers, 1) {
    return 1;
}
SHIM(kernel32_GetFileSizeEx, 2) {   // via GetFileSize(h, &high)
    void I_kernel32_GetFileSize(CPU *);
    uint32_t file = ARG(0), size_out = ARG(1), high_out = gcalloc(1, 4);
    uint32_t arguments[2] = { file, high_out };
    uint32_t low = call_a(c, I_kernel32_GetFileSize, 2, arguments);
    uint32_t high = rd32(high_out);
    gfree(high_out);
    if (low == 0xFFFFFFFFu && LAST_ERROR)
        return 0;
    wr32(size_out, low);
    wr32(size_out + 4, high);
    return 1;
}
SHIM(kernel32_GetCurrentDirectoryW, 2) {
    void I_kernel32_GetCurrentDirectoryA(CPU *);
    uint32_t size = ARG(0), buffer = ARG(1), ansi_buffer = gmalloc(1024);
    uint32_t arguments[2] = { 1024, ansi_buffer };
    call_a(c, I_kernel32_GetCurrentDirectoryA, 2, arguments);
    uint16_t wide[1024];
    utf8_to_w(G2H(ansi_buffer), wide, 1024);
    gfree(ansi_buffer);
    uint32_t length = (uint32_t)w_len(wide);
    if (size <= length)
        return length + 1;
    memcpy(G2H(buffer), wide, (length + 1) * 2);
    return length;
}
static uint32_t full_path(const char *in, char *out, size_t cap) {   // relative -> under the current directory
    void I_kernel32_GetCurrentDirectoryA(CPU *);
    if (!in)
        return 0;
    if ((in[0] && in[1] == ':') || in[0] == '\\' || in[0] == '/')
        snprintf(out, cap, "%s", in);
    else {
        CPU *c = rt_cpu();
        uint32_t directory = gmalloc(1024);
        uint32_t arguments[2] = { 1024, directory }, saved_eax = c->eax;
        call_a(c, I_kernel32_GetCurrentDirectoryA, 2, arguments);
        c->eax = saved_eax;
        snprintf(out, cap, "%s\\%s", (char *)G2H(directory), in);
        gfree(directory);
    }
    for (char *cursor = out; *cursor; cursor++)
        if (*cursor == '/')
            *cursor = '\\';
    return (uint32_t)strlen(out);
}
SHIM(kernel32_GetFullPathNameA, 4) {
    char path[1024];
    uint32_t length = full_path(STR(0), path, sizeof path);
    if (ARG(1) <= length)
        return length + 1;
    memcpy(G2H(ARG(2)), path, length + 1);
    if (ARG(3)) {
        char *slash = strrchr(G2H(ARG(2)), '\\');
        wr32(ARG(3), slash ? hg(slash + 1) : ARG(2));
    }
    return length;
}
SHIM(kernel32_GetFullPathNameW, 4) {
    char name[1024], path[1024];
    if (!ARG(0))
        return 0;
    w_to_utf8(WSTR(0), name, sizeof name);
    full_path(name, path, sizeof path);
    uint16_t wide_path[1024];
    utf8_to_w(path, wide_path, 1024);
    uint32_t length = (uint32_t)w_len(wide_path);
    if (ARG(1) <= length)
        return length + 1;
    memcpy(G2H(ARG(2)), wide_path, (length + 1) * 2);
    if (ARG(3)) {
        uint32_t file_part = 0;
        for (uint32_t i = 0; i < length; i++)
            if (wide_path[i] == '\\')
                file_part = i + 1;
        wr32(ARG(3), ARG(2) + 2 * file_part);
    }
    return length;
}
// weak: C:\Temp\ maps to a folder that doesn't exist on the Mac; a game that writes temp files gives its own
WEAK_SHIM(kernel32_GetTempPathW, 2) {
    uint16_t wide_path[64];
    utf8_to_w("C:\\Temp\\", wide_path, 64);
    uint32_t length = (uint32_t)w_len(wide_path);
    if (ARG(0) <= length)
        return length + 1;
    memcpy(G2H(ARG(1)), wide_path, (length + 1) * 2);
    return length;
}
SHIM(kernel32_GetEnvironmentVariableW, 3) {
    LAST_ERROR = 203;
    return 0;   // ERROR_ENVVAR_NOT_FOUND
}
SHIM(kernel32_ExpandEnvironmentStringsA, 3) {
    const char *text = STR(0);
    uint32_t size = (uint32_t)strlen(text) + 1;
    if (ARG(2) >= size)
        memcpy(G2H(ARG(1)), text, size);
    return size;
}
SHIM(kernel32_GetComputerNameW, 2) {
    uint16_t wide_name[16];
    utf8_to_w("MAC", wide_name, 16);
    uint32_t length = 3;
    if (rd32(ARG(1)) <= length) {
        wr32(ARG(1), length + 1);
        LAST_ERROR = 111;
        return 0;
    }
    memcpy(G2H(ARG(0)), wide_name, 8);
    wr32(ARG(1), length);
    return 1;
}
SHIM(kernel32_GetProcessId, 1) {
    return 1000;
}
SHIM(kernel32_GetLocaleInfoW, 4) {   // English (US) for whatever is asked; enough for locale-name probes
    uint16_t wide_name[16];
    utf8_to_w("en-US", wide_name, 16);
    uint32_t length = 6;
    if (!ARG(3))
        return length;
    if (ARG(3) < length) {
        LAST_ERROR = 122;
        return 0;
    }
    memcpy(G2H(ARG(2)), wide_name, length * 2);
    return length;
}
SHIM(kernel32_CompareStringA, 6) {   // (lcid, flags, s1, n1, s2, n2) -> 1 less, 2 equal, 3 greater
    const char *first = STR(2), *second = STR(4);
    int32_t first_count = (int32_t)ARG(3), second_count = (int32_t)ARG(5);
    size_t first_length = first_count < 0 ? strlen(first) : (size_t)first_count;
    size_t second_length = second_count < 0 ? strlen(second) : (size_t)second_count;
    int order = (ARG(1) & 1) ? strncasecmp(first, second, first_length < second_length ? first_length : second_length)
                             : strncmp(first, second, first_length < second_length ? first_length : second_length);
    if (!order)
        order = (first_length > second_length) - (first_length < second_length);
    return order < 0 ? 1 : order > 0 ? 3 : 2;
}
SHIM(kernel32_FormatMessageA, 7) {
    return 0;
}
SHIM(kernel32_FormatMessageW, 7) {
    return 0;
}
SHIM(kernel32_LocalFree, 1) {
    return 0;
}
// [addr, addr+n) readable in this process (guest memory is a reservation: most of it faults)
#include <mach/mach.h>
static int host_readable(const void *addr, size_t size) {
    mach_vm_address_t region = (mach_vm_address_t)(uintptr_t)addr;
    mach_vm_size_t region_size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t info_count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object_name;
    if (mach_vm_region(mach_task_self(), &region, &region_size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info,
                       &info_count, &object_name) != KERN_SUCCESS)
        return 0;
    return region <= (mach_vm_address_t)(uintptr_t)addr &&
           (mach_vm_address_t)(uintptr_t)addr + size <= region + region_size && (info.protection & VM_PROT_READ);
}
#define MS_VC_SET_THREAD_NAME 0x406D1388u   // the exception MSVC's SetThreadName raises for a debugger to catch
// SetThreadName's THREADNAME_INFO {0x1000, name, thread ID or -1 for the caller, flags}: names the host thread
static void set_thread_name(uint32_t info, uint32_t argument_count) {
    if (!info || argument_count < 3 || rd32(info) != 0x1000 || !rd32(info + 4))
        return;
    char name[64];
    snprintf(name, sizeof name, "%s", (const char *)G2H(rd32(info + 4)));
    uint32_t tid = rd32(info + 8);
    if (tid == 0xFFFFFFFFu || tid == rt_thread()->tid)
        pthread_setname_np(name);
    rt_log("[k32] thread 0x%x is \"%s\"", tid == 0xFFFFFFFFu ? rt_thread()->tid : tid, name);
}
// The error text of an exception that ends the game is usually somewhere on the stack (Unreal's appErrorf passes its
// message down): logs any pointer there to a readable string, UTF-16 or 8-bit
static void log_stack_strings(CPU *c) {
    int shown = 0;
    for (int k = 0; k < 512 && shown < 8; k++) {
        uint32_t value = rd32(c->esp + 4u * (uint32_t)k);
        if (value < 0x10000u || value >= 0xFFFF0000u)
            continue;
        if (!host_readable(G2H(value), 400))
            continue;
        const uint16_t *wide = (const uint16_t *)G2H(value);
        char text[200];
        size_t length = 0;
        while (length < 190 && wide[length] >= 32 && wide[length] < 127) {
            text[length] = (char)wide[length];
            length++;
        }
        if (length >= 12 && wide[length] == 0) {
            text[length] = 0;
            rt_log("[rt]   stack string (UTF-16) at 0x%x: %s", value, text);
            shown++;
            continue;
        }
        const char *narrow = (const char *)G2H(value);
        length = 0;
        while (length < 190 && narrow[length] >= 32 && narrow[length] < 127)
            length++;
        if (length >= 16 && narrow[length] == 0) {
            rt_log("[rt]   stack string at 0x%x: %.190s", value, narrow);
            shown++;
        }
    }
}
// (code, flags, nargs, args): only SetThreadName's exception is caught (as a debugger would); any other ends the game
SHIM(kernel32_RaiseException, 4) {
    if (ARG(0) == MS_VC_SET_THREAD_NAME) {
        set_thread_name(ARG(3), ARG(2));
        return 0;
    }
    log_stack_strings(c);
    rt_fatal("RaiseException(code 0x%x, flags 0x%x) from 0x%x", ARG(0), ARG(1), rd32(c->esp));
}
SHIM(kernel32_RtlCaptureStackBackTrace, 4) {
    return 0;
}
SHIM(kernel32_RtlCaptureContext, 1) {
    return 0;
}
SHIM(kernel32_SuspendThread, 1) {
    return 0;
}
SHIM(kernel32_WaitForMultipleObjectsEx, 5) {
    void I_kernel32_WaitForMultipleObjects(CPU *);
    uint32_t arguments[4] = { ARG(0), ARG(1), ARG(2), ARG(3) };   // the 4-argument version, without "alertable"
    return call_a(c, I_kernel32_WaitForMultipleObjects, 4, arguments);
}
SHIM(kernel32_PulseEvent, 1) {
    return 1;
}
SHIM(kernel32_CreateEventW, 4) {
    void I_kernel32_CreateEventA(CPU *);
    uint32_t name = 0;
    if (ARG(3)) {
        char utf8[260];
        w_to_utf8(WSTR(3), utf8, sizeof utf8);
        name = gstrdup(utf8);
    }
    uint32_t arguments[4] = { ARG(0), ARG(1), ARG(2), name };
    uint32_t handle = call_a(c, I_kernel32_CreateEventA, 4, arguments);
    if (name)
        gfree(name);
    return handle;
}
SHIM(kernel32_OpenEventW, 3) {
    LAST_ERROR = 2;
    return 0;
}
SHIM(kernel32_OpenProcess, 3) {
    LAST_ERROR = 5;
    return 0;
}
SHIM(kernel32_GetExitCodeProcess, 2) {
    if (ARG(1))
        wr32(ARG(1), 0);
    return 1;
}
SHIM(kernel32_CreateProcessW, 10) {
    LAST_ERROR = 2;
    return 0;
}
SHIM(kernel32_PeekNamedPipe, 6) {
    return 0;
}
SHIM(kernel32_VerifyVersionInfoW, 4) {
    return 1;
}
SHIM(kernel32_GetFileTime, 4) {
    for (int i = 1; i <= 3; i++)
        if (ARG(i))
            wr64(ARG(i), 0);
    return 1;
}
SHIM(kernel32_SystemTimeToFileTime, 2) {
    uint32_t system_time = ARG(0);
    struct tm fields = { 0 };
    fields.tm_year = rd16(system_time) - 1900;
    fields.tm_mon = rd16(system_time + 2) - 1;
    fields.tm_mday = rd16(system_time + 6);
    fields.tm_hour = rd16(system_time + 8);
    fields.tm_min = rd16(system_time + 10);
    fields.tm_sec = rd16(system_time + 12);
    int64_t seconds = (int64_t)timegm(&fields);
    wr64(ARG(1), (uint64_t)(seconds + 11644473600ll) * 10000000ull + rd16(system_time + 14) * 10000ull);
    return 1;
}
// FindResource, LoadResource, LockResource, SizeofResource: resources32.c, for the exe and the recompiled DLLs
// FindFirstFileW/FindNextFileW: forward to the A versions, then widen the WIN32_FIND_DATA name fields
void I_kernel32_FindFirstFileA(CPU *);
void I_kernel32_FindNextFileA(CPU *);
static void find_widen(uint32_t ansi, uint32_t wide) {   // WIN32_FIND_DATAA (320 bytes) -> W (592 bytes)
    memmove(G2H(wide), G2H(ansi), 44);
    uint16_t wide_name[260], wide_alternate[14];
    char name[260], alternate[14];
    memcpy(name, G2H(ansi + 44), 260);
    memcpy(alternate, G2H(ansi + 304), 14);
    name[259] = 0;
    alternate[13] = 0;
    utf8_to_w(name, wide_name, 260);
    utf8_to_w(alternate, wide_alternate, 14);
    memcpy(G2H(wide + 44), wide_name, 520);
    memcpy(G2H(wide + 564), wide_alternate, 28);
}
SHIM(kernel32_FindFirstFileW, 2) {
    char pattern[1024];
    w_to_utf8(WSTR(0), pattern, sizeof pattern);
    uint32_t guest_pattern = gstrdup(pattern), ansi_data = gcalloc(1, 320), wide_data = ARG(1);
    uint32_t args[2] = { guest_pattern, ansi_data };
    uint32_t handle = call_a(c, I_kernel32_FindFirstFileA, 2, args);
    if (handle != 0xFFFFFFFFu)
        find_widen(ansi_data, wide_data);
    gfree(guest_pattern);
    gfree(ansi_data);
    return handle;
}
SHIM(kernel32_FindNextFileW, 2) {
    uint32_t ansi_data = gcalloc(1, 320), wide_data = ARG(1);
    uint32_t args[2] = { ARG(0), ansi_data };
    uint32_t found = call_a(c, I_kernel32_FindNextFileA, 2, args);
    if (found)
        find_widen(ansi_data, wide_data);
    gfree(ansi_data);
    return found;
}
// consoles: the game has none
SHIM(kernel32_SetConsoleCtrlHandler, 2) {
    return 1;
}
SHIM(kernel32_WriteConsoleW, 5) {
    char utf8[2048];
    uint32_t count = ARG(2) < 1000 ? ARG(2) : 1000;
    uint16_t wide[1001];
    memcpy(wide, G2H(ARG(1)), count * 2);
    wide[count] = 0;
    w_to_utf8(wide, utf8, sizeof utf8);
    fprintf(stderr, "%s", utf8);
    if (ARG(3))
        wr32(ARG(3), ARG(2));
    return 1;
}
SHIM(kernel32_SetConsoleTextAttribute, 2) {
    return 1;
}
SHIM(kernel32_SetConsoleTitleW, 1) {
    return 1;
}
SHIM(kernel32_FreeConsole, 0) {
    return 1;
}
SHIM(kernel32_AllocConsole, 0) {
    return 0;
}
SHIM(kernel32_SetConsoleScreenBufferSize, 2) {
    return 0;
}
SHIM(kernel32_GetConsoleScreenBufferInfo, 2) {
    return 0;
}
SHIM(kernel32_GetConsoleWindow, 0) {
    return 0;
}
SHIM(kernel32_SetStdHandle, 2) {
    return 1;
}

// ---------------- functions a game only reaches through GetProcAddress ----------------
void rt_register_export(const char *dll, const char *name, gfn fn);   // imports.c
SHIM(kernel32_InitializeCriticalSectionAndSpinCount, 2) {
    cs_init_fields(ARG(0));
    cs_get(ARG(0));
    return 1;
}
SHIM(kernel32_IsWow64Process, 2) {
    if (ARG(1))
        wr32(ARG(1), 0);
    return 1;   // a plain 32-bit Windows
}
__attribute__((constructor)) static void register_k32_extras(void) {
    rt_register_export("kernel32", "InitializeCriticalSectionAndSpinCount",
                       I_kernel32_InitializeCriticalSectionAndSpinCount);
    rt_register_export("kernel32", "IsWow64Process", I_kernel32_IsWow64Process);
}

// ---------------- what the Visual C++ 2008/2010 runtimes call: threads, code pages, heaps, consoles ----------------
SHIM(kernel32_DisableThreadLibraryCalls, 1) {
    return 1;
}
SHIM(kernel32_ExitThread, 1) {
    rt_thread_exit_now(ARG(0));
    return 0;
}
SHIM(kernel32_TerminateThread, 2) {
    return 0;
}
SHIM(kernel32_TerminateProcess, 2) {
    rt_log("[k32] TerminateProcess(%u) from 0x%x", ARG(1), rd32(c->esp));
    fflush(NULL);
    _exit((int)ARG(1));
}
SHIM(kernel32_UnhandledExceptionFilter, 1) {
    return 0;   // EXCEPTION_CONTINUE_SEARCH
}
SHIM(kernel32_RtlUnwind, 4) {
    return 0;   // no SEH frames are ever unwound here
}
SHIM(kernel32_GetVersion, 0) {
    return 0x1DB10106u;   // 6.1 build 7601
}
SHIM(kernel32_GetVersionExA, 1) {   // OSVERSIONINFO(EX)A
    uint32_t info = ARG(0);
    if (!info)
        return 0;
    wr32(info + 4, 6);
    wr32(info + 8, 1);
    wr32(info + 12, 7601);
    wr32(info + 16, 2);
    memset(G2H(info + 20), 0, 128);
    memcpy(G2H(info + 20), "Service Pack 1", 15);
    if (rd32(info) >= 156) {
        wr16(info + 148, 1);
        wr16(info + 150, 0);
        wr16(info + 152, 0x0100);
        wr8(info + 154, 1);
    }
    return 1;
}
SHIM(kernel32_GlobalMemoryStatus, 1) {   // MEMORYSTATUS: 32-bit counts, capped as on a 32-bit process
    uint32_t status = ARG(0);
    wr32(status, 32);
    wr32(status + 4, 30);
    wr32(status + 8, 0x7FFFFFFFu);
    wr32(status + 12, 0x60000000u);
    wr32(status + 16, 0x7FFFFFFFu);
    wr32(status + 20, 0x60000000u);
    wr32(status + 24, 0x7FFE0000u);
    wr32(status + 28, 0x60000000u);
    return 0;
}
SHIM(kernel32_GetModuleFileNameA, 3) {
    const RtModule *module = ARG(0) ? rt_module_at(ARG(0)) : NULL;
    char path[512];
    snprintf(path, sizeof path, "%s\\%s", rt_game.win_dir, module ? module->name : rt_game.exe);
    if (module && rt_module_windows_path(module))   // a module the game loaded from a file of its own
        snprintf(path, sizeof path, "%s", rt_module_windows_path(module));
    uint32_t size = ARG(2), length = (uint32_t)strlen(path);
    if (!size)
        return 0;
    if (length >= size) {
        length = size - 1;
        LAST_ERROR = 122;
    }
    memcpy(G2H(ARG(1)), path, length);
    wr8(ARG(1) + length, 0);
    return length;
}
SHIM(kernel32_GetStartupInfoA, 1) {
    memset(G2H(ARG(0)), 0, 68);
    wr32(ARG(0), 68);
    return 0;
}
SHIM(kernel32_SetHandleCount, 1) {
    return ARG(0);
}
// environment: empty
static uint32_t env_block(void) {
    static uint32_t block;
    if (!block)
        block = gcalloc(1, 8);
    return block;
}
SHIM(kernel32_GetEnvironmentStrings, 0) {
    return env_block();
}
SHIM(kernel32_GetEnvironmentStringsW, 0) {
    return env_block();
}
SHIM(kernel32_FreeEnvironmentStringsA, 1) {
    return 1;
}
SHIM(kernel32_FreeEnvironmentStringsW, 1) {
    return 1;
}
// code pages and locale: Windows-1252, US English
SHIM(kernel32_GetACP, 0) {
    return 1252;
}
SHIM(kernel32_GetOEMCP, 0) {
    return 437;
}
SHIM(kernel32_IsValidCodePage, 1) {
    return 1;
}
SHIM(kernel32_GetCPInfo, 2) {
    uint32_t info = ARG(1);
    memset(G2H(info), 0, 20);
    wr32(info, 1);
    wr8(info + 4, '?');
    return 1;
}
SHIM(kernel32_GetLocaleInfoA, 4) {
    const char *name = "en-US";
    uint32_t length = 6;
    if (!ARG(3))
        return length;
    if (ARG(3) < length) {
        LAST_ERROR = 122;
        return 0;
    }
    memcpy(G2H(ARG(2)), name, length);
    return length;
}
// GetStringType's CT_CTYPE1 classes
#define C1_UPPER 0x1
#define C1_LOWER 0x2
#define C1_DIGIT 0x4
#define C1_SPACE 0x8
#define C1_PUNCT 0x10
#define C1_CNTRL 0x20
#define C1_BLANK 0x40
#define C1_XDIGIT 0x80
#define C1_ALPHA 0x100
// a character's CT_CTYPE1 classes: ASCII as the C library classes it, Latin-1 letters (0xC0 and up) as lower-case
// letters, the rest of 0x80-0xBF as nothing
static uint16_t ctype1(uint32_t ch) {
    if (ch >= 128)
        return ch >= 0xC0 ? C1_ALPHA | C1_LOWER : 0;
    uint16_t flags = 0;
    if (isupper((int)ch))
        flags |= C1_UPPER;
    if (islower((int)ch))
        flags |= C1_LOWER;
    if (isdigit((int)ch))
        flags |= C1_DIGIT;
    if (isspace((int)ch))
        flags |= C1_SPACE;
    if (ispunct((int)ch))
        flags |= C1_PUNCT;
    if (iscntrl((int)ch))
        flags |= C1_CNTRL;
    if (ch == ' ' || ch == '\t')
        flags |= C1_BLANK;
    if (isxdigit((int)ch))
        flags |= C1_XDIGIT;
    if (isalpha((int)ch))
        flags |= C1_ALPHA;
    return flags;
}
SHIM(kernel32_GetStringTypeW, 4) {   // (CT_CTYPE1, src, n, out WORD[])
    const uint16_t *text = WSTR(1);
    int32_t count = (int32_t)ARG(2);
    if (count < 0)
        count = (int32_t)w_len(text) + 1;
    for (int32_t i = 0; i < count; i++)
        wr16(ARG(3) + 2u * (uint32_t)i, ARG(0) == 1 ? ctype1(text[i]) : 0);
    return 1;
}
SHIM(kernel32_GetStringTypeA, 5) {   // (lcid, CT_CTYPE1, src, n, out)
    const uint8_t *text = G2H(ARG(2));
    int32_t count = (int32_t)ARG(3);
    if (count < 0)
        count = (int32_t)strlen((const char *)text) + 1;
    for (int32_t i = 0; i < count; i++)
        wr16(ARG(4) + 2u * (uint32_t)i, ARG(1) == 1 ? ctype1(text[i]) : 0);
    return 1;
}
SHIM(kernel32_LCMapStringW,
     6) {   // (lcid, flags, src, n, dst, dstn): LCMAP_LOWERCASE 0x100 / UPPERCASE 0x200, else a copy
    const uint16_t *text = WSTR(2);
    int32_t count = (int32_t)ARG(3);
    if (count < 0)
        count = (int32_t)w_len(text) + 1;
    if (!ARG(5))
        return (uint32_t)count;
    if ((int32_t)ARG(5) < count) {
        LAST_ERROR = 122;
        return 0;
    }
    for (int32_t i = 0; i < count; i++) {
        uint16_t ch = text[i];
        if (ch < 128) {
            if (ARG(1) & 0x100)
                ch = (uint16_t)tolower(ch);
            if (ARG(1) & 0x200)
                ch = (uint16_t)toupper(ch);
        }
        wr16(ARG(4) + 2u * (uint32_t)i, ch);
    }
    return (uint32_t)count;
}
SHIM(kernel32_LCMapStringA, 6) {
    const char *text = STR(2);
    int32_t count = (int32_t)ARG(3);
    if (count < 0)
        count = (int32_t)strlen(text) + 1;
    if (!ARG(5))
        return (uint32_t)count;
    if ((int32_t)ARG(5) < count) {
        LAST_ERROR = 122;
        return 0;
    }
    for (int32_t i = 0; i < count; i++) {
        int ch = (uint8_t)text[i];
        if (ARG(1) & 0x100)
            ch = tolower(ch);
        if (ARG(1) & 0x200)
            ch = toupper(ch);
        wr8(ARG(4) + (uint32_t)i, (uint8_t)ch);
    }
    return (uint32_t)count;
}
// heaps: one heap underneath (HeapAlloc already ignores which)
SHIM(kernel32_HeapCreate, 3) {
    return 0x00360000u;
}
SHIM(kernel32_HeapDestroy, 1) {
    return 1;
}
SHIM(kernel32_HeapReAlloc, 4) {   // (heap, flags, ptr, size); HEAP_ZERO_MEMORY zeroes the grown part
    uint32_t old_size = ARG(2) ? gmsize(ARG(2)) : 0, block = grealloc(ARG(2), ARG(3));
    if (block && (ARG(1) & 8) && ARG(3) > old_size)
        memset(G2H(block + old_size), 0, ARG(3) - old_size);
    return block;
}
SHIM(kernel32_HeapSize, 3) {
    return ARG(2) ? gmsize(ARG(2)) : 0xFFFFFFFFu;
}
SHIM(kernel32_HeapValidate, 3) {
    return 1;
}
SHIM(kernel32_HeapWalk, 2) {
    LAST_ERROR = 259;
    return 0;
}
// file mappings: not provided (callers fall back to reading)
SHIM(kernel32_CreateFileMappingA, 6) {
    LAST_ERROR = 50;
    return 0;
}
SHIM(kernel32_MapViewOfFile, 5) {
    LAST_ERROR = 50;
    return 0;
}
SHIM(kernel32_UnmapViewOfFile, 1) {
    return 1;
}
// consoles
SHIM(kernel32_GetConsoleCP, 0) {
    return 437;
}
SHIM(kernel32_GetConsoleOutputCP, 0) {
    return 437;
}
SHIM(kernel32_GetConsoleMode, 2) {
    return 0;
}
SHIM(kernel32_FlushConsoleInputBuffer, 1) {
    return 1;
}
SHIM(kernel32_WriteConsoleA, 5) {
    fwrite(G2H(ARG(1)), 1, ARG(2), stderr);
    if (ARG(3))
        wr32(ARG(3), ARG(2));
    return 1;
}

// ---- system folders, wide-string profiles, string comparison, affinity ----
SHIM(kernel32_GetSystemDirectoryW, 2) {
    static const char system_folder[] = "C:\\Windows\\system32";
    uint32_t size = ARG(1), length = sizeof system_folder - 1;
    if (size <= length)
        return length + 1;
    for (uint32_t i = 0; i <= length; i++)
        wr16(ARG(0) + 2 * i, (uint8_t)system_folder[i]);
    return length;
}
SHIM(kernel32_GetSystemDirectoryA, 2) {
    static const char system_folder[] = "C:\\Windows\\system32";
    uint32_t size = ARG(1), length = sizeof system_folder - 1;
    if (size <= length)
        return length + 1;
    memcpy(G2H(ARG(0)), system_folder, length + 1);
    return length;
}
// profiles (.ini): the W versions read the same files as GetPrivateProfileStringA
static int profile_read(const char *file, const char *section, const char *key, char *value, size_t size) {
    char path[1024];
    rt_host_path(file, path, sizeof path);
    FILE *ini = fopen(path, "r");
    if (!ini)
        return 0;
    int found = section && key && ini_find(ini, section, key, value, size);
    fclose(ini);
    return found;
}
SHIM(kernel32_GetPrivateProfileStringW, 6) {
    char section[256] = "", key[256] = "", default_value[1024] = "", file[1024] = "", value[1024] = "";
    if (ARG(0))
        w_to_utf8(WSTR(0), section, sizeof section);
    if (ARG(1))
        w_to_utf8(WSTR(1), key, sizeof key);
    if (ARG(2))
        w_to_utf8(WSTR(2), default_value, sizeof default_value);
    if (ARG(5))
        w_to_utf8(WSTR(5), file, sizeof file);
    if (!ARG(0) || !ARG(1) || !profile_read(file, section, key, value, sizeof value))
        snprintf(value, sizeof value, "%s", default_value);
    uint32_t size = ARG(4);
    if (!size)
        return 0;
    uint16_t wide_value[1024];
    utf8_to_w(value, wide_value, 1024);
    uint32_t length = (uint32_t)w_len(wide_value);
    if (length > size - 1)
        length = size - 1;
    memcpy(G2H(ARG(3)), wide_value, 2 * length);
    wr16(ARG(3) + 2 * length, 0);
    return length;
}
SHIM(kernel32_GetPrivateProfileIntW, 4) {
    char section[256] = "", key[256] = "", file[1024] = "", value[64] = "";
    if (ARG(0))
        w_to_utf8(WSTR(0), section, sizeof section);
    if (ARG(1))
        w_to_utf8(WSTR(1), key, sizeof key);
    if (ARG(3))
        w_to_utf8(WSTR(3), file, sizeof file);
    return profile_read(file, section, key, value, sizeof value) ? (uint32_t)strtol(value, NULL, 0) : ARG(2);
}
SHIM(kernel32_GetPrivateProfileIntA, 4) {
    char value[64] = "";
    return profile_read(STR(3), STR(0), STR(1), value, sizeof value) ? (uint32_t)strtol(value, NULL, 0) : ARG(2);
}
static int wcmp(const uint16_t *a, const uint16_t *b, int fold) {
    for (;; a++, b++) {
        uint16_t first_char = *a, second_char = *b;
        if (fold) {
            if (first_char >= 'A' && first_char <= 'Z')
                first_char += 32;
            if (second_char >= 'A' && second_char <= 'Z')
                second_char += 32;
        }
        if (first_char != second_char || !first_char)
            return first_char < second_char ? -1 : first_char > second_char;
    }
}
SHIM(kernel32_lstrcmpW, 2) {
    return (uint32_t)wcmp(WSTR(0), WSTR(1), 0);
}
SHIM(kernel32_lstrcmpiW, 2) {
    return (uint32_t)wcmp(WSTR(0), WSTR(1), 1);
}
SHIM(kernel32_MulDiv, 3) {
    int64_t divisor = (int32_t)ARG(2);
    if (!divisor)
        return 0xFFFFFFFFu;
    return (uint32_t)(int32_t)(((int64_t)(int32_t)ARG(0) * (int32_t)ARG(1)) / divisor);
}
SHIM(kernel32_GetProcessAffinityMask, 3) {
    if (ARG(1))
        wr32(ARG(1), cpu_mask());
    if (ARG(2))
        wr32(ARG(2), cpu_mask());
    return 1;
}
SHIM(kernel32_SetProcessAffinityMask, 2) {
    return 1;
}
SHIM(kernel32_CreateIoCompletionPort, 4) {
    LAST_ERROR = 120;
    return 0;   // not implemented
}
SHIM(kernel32_GetQueuedCompletionStatus, 5) {
    LAST_ERROR = 120;
    return 0;
}
SHIM(kernel32_FlushInstructionCache, 3) {
    return 1;
}

// ---- VirtualProtect, and code patches a DLL makes to the game ----
// Guest memory is always readable and writable. A DLL that patches the game's code at run time (a "proxy" DLL that
// rewrites instructions in DllMain) has no effect on translated code, which was made from the original bytes. With
// RT_CODE_PATCHES=<file>, every change to the image's code made between VirtualProtect calls is written there as
// "address hex-bytes" lines: the translator's --patch applies them before translating.
static struct {
    uint32_t addr, size;
    uint8_t *orig;
} vp_regions[64];
static int vp_n;
static void vp_report(void) {
    const char *path = getenv("RT_CODE_PATCHES");
    if (!path || !vp_n)
        return;
    FILE *file = fopen(path, "w");
    if (!file)
        return;
    int lines = 0;
    for (int i = 0; i < vp_n; i++) {
        const uint8_t *current = (const uint8_t *)G2H(vp_regions[i].addr);
        for (uint32_t start = 0; start < vp_regions[i].size;) {
            if (current[start] == vp_regions[i].orig[start]) {
                start++;
                continue;
            }
            uint32_t end = start;
            while (end < vp_regions[i].size &&
                   (current[end] != vp_regions[i].orig[end] ||
                    (end + 1 < vp_regions[i].size && current[end + 1] != vp_regions[i].orig[end + 1])))
                end++;
            fprintf(file, "0x%x ", vp_regions[i].addr + start);
            for (uint32_t j = start; j < end; j++)
                fprintf(file, "%02x", current[j]);
            fputc('\n', file);
            lines++;
            start = end;
        }
    }
    fclose(file);
    rt_log("[rt] code patches: %d written to %s", lines, path);
}
SHIM(kernel32_VirtualProtect, 4) {   // (addr, size, new protection, old protection*)
    uint32_t address = ARG(0), size = ARG(1);
    if (ARG(3))
        wr32(ARG(3), 0x40);   // PAGE_EXECUTE_READWRITE
    if (address >= gimage_base && address < gimage_base + gimage_size && size && size < 0x100000) {
        int known = 0;
        for (int i = 0; i < vp_n; i++)
            if (vp_regions[i].addr == address && vp_regions[i].size == size)
                known = 1;
        if (!known && vp_n < 64) {   // the first time: remember the bytes as they were
            vp_regions[vp_n].addr = address;
            vp_regions[vp_n].size = size;
            vp_regions[vp_n].orig = malloc(size);
            memcpy(vp_regions[vp_n].orig, G2H(address), size);
            vp_n++;
            rt_log("[rt] VirtualProtect 0x%x (%u bytes) in the game's image: code patched at run time?", address, size);
        }
        vp_report();
    }
    return 1;
}
SHIM(kernel32_CompareStringW, 6) {   // (lcid, flags, s1, n1, s2, n2): CSTR_LESS_THAN 1 / EQUAL 2 / GREATER 3
    int32_t first_count = (int32_t)ARG(3), second_count = (int32_t)ARG(5);
    const uint16_t *first = WSTR(2), *second = WSTR(4);
    if (first_count < 0)
        first_count = (int32_t)w_len(first);
    if (second_count < 0)
        second_count = (int32_t)w_len(second);
    int fold = (ARG(1) & 1) != 0;
    for (int32_t i = 0; i < first_count && i < second_count; i++) {
        uint16_t first_char = first[i], second_char = second[i];
        if (fold) {
            if (first_char >= 'A' && first_char <= 'Z')
                first_char += 32;
            if (second_char >= 'A' && second_char <= 'Z')
                second_char += 32;
        }
        if (first_char != second_char)
            return first_char < second_char ? 1 : 3;
    }
    return first_count < second_count ? 1 : first_count > second_count ? 3 : 2;
}
SHIM(kernel32_EnumSystemLocalesA, 2) {
    return 1;
}
SHIM(kernel32_IsValidLocale, 2) {
    return 1;
}
SHIM(kernel32_GetUserDefaultLCID, 0) {
    return 0x409;
}
SHIM(kernel32_GetDateFormatA, 6) {
    return 0;
}
SHIM(kernel32_GetTimeFormatA, 6) {
    return 0;
}
SHIM(kernel32_FatalAppExitA, 2) {
    rt_fatal("FatalAppExit: %s", STR(1) ? STR(1) : "");
}
SHIM(kernel32_OutputDebugStringA, 1) {
    if (getenv("RT_DEBUG_STRINGS"))
        rt_log("[debug] %s", STR(0) ? STR(0) : "");
    return 0;
}
SHIM(kernel32_SetEnvironmentVariableA, 2) {
    return 1;
}
SHIM(kernel32_SwitchToThread, 0) {
    sched_yield();
    return 1;
}
SHIM(kernel32_LocalAlloc, 2) {
    return (ARG(0) & 0x40) ? gcalloc(1, ARG(1) ? ARG(1) : 1) : gmalloc(ARG(1) ? ARG(1) : 1);
}
// interlocked singly linked lists: SLIST_HEADER {next entry, depth:16 sequence:16}; one lock serves them all
static pthread_mutex_t slist_mu = PTHREAD_MUTEX_INITIALIZER;
SHIM(kernel32_InterlockedPushEntrySList, 2) {
    pthread_mutex_lock(&slist_mu);
    uint32_t header = ARG(0), entry = ARG(1), first = rd32(header);
    wr32(entry, first);
    wr32(header, entry);
    wr16(header + 4, (uint16_t)(rd16(header + 4) + 1));
    wr16(header + 6, (uint16_t)(rd16(header + 6) + 1));
    pthread_mutex_unlock(&slist_mu);
    return first;
}
SHIM(kernel32_InterlockedPopEntrySList, 1) {
    pthread_mutex_lock(&slist_mu);
    uint32_t header = ARG(0), entry = rd32(header);
    if (entry) {
        wr32(header, rd32(entry));
        wr16(header + 4, (uint16_t)(rd16(header + 4) - 1));
        wr16(header + 6, (uint16_t)(rd16(header + 6) + 1));
    }
    pthread_mutex_unlock(&slist_mu);
    return entry;
}
SHIM(kernel32_InterlockedFlushSList, 1) {
    pthread_mutex_lock(&slist_mu);
    uint32_t header = ARG(0), entry = rd32(header);
    wr32(header, 0);
    wr16(header + 4, 0);
    pthread_mutex_unlock(&slist_mu);
    return entry;
}

// ---- string copies, file times and pointers, memory queries, local time ----
SHIM(kernel32_lstrcpyA, 2) {
    if (ARG(0) && ARG(1))
        memmove(G2H(ARG(0)), STR(1), strlen(STR(1)) + 1);
    return ARG(0);
}
SHIM(kernel32_lstrcatA, 2) {   // FNV builds its plugin search pattern with it ("Data\\" + "*.esm")
    if (!ARG(0) || !ARG(1))
        return 0;
    size_t length = strlen((char *)G2H(ARG(0)));
    memmove((char *)G2H(ARG(0)) + length, STR(1), strlen(STR(1)) + 1);
    return ARG(0);
}
SHIM(kernel32_CompareFileTime, 2) {
    uint64_t first = rd32(ARG(0)) | (uint64_t)rd32(ARG(0) + 4) << 32, second = rd32(ARG(1)) | (uint64_t)rd32(ARG(1) + 4)
                                                                                                  << 32;
    return first < second ? 0xFFFFFFFFu : first > second ? 1 : 0;
}
SHIM(kernel32_GetDriveTypeA, 1) {
    return 3;   // DRIVE_FIXED
}
// SetFilePointerEx(h, LARGE_INTEGER distance (2 slots), PLARGE_INTEGER newpos, method)
SHIM(kernel32_SetFilePointerEx, 5) {
    Handle *file = hget(ARG(0));
    if (!file || file->type != H_FILE) {
        LAST_ERROR = ERROR_INVALID_HANDLE;
        return 0;
    }
    int64_t distance = (int64_t)((uint64_t)ARG(2) << 32 | ARG(1));
    off_t position = lseek(file->fd, distance, ARG(4) == 0 ? SEEK_SET : ARG(4) == 1 ? SEEK_CUR : SEEK_END);
    if (position < 0) {
        LAST_ERROR = 131;
        return 0;   // ERROR_NEGATIVE_SEEK
    }
    if (ARG(3)) {
        wr32(ARG(3), (uint32_t)position);
        wr32(ARG(3) + 4, (uint32_t)((uint64_t)position >> 32));
    }
    return 1;
}
// MEMORY_BASIC_INFORMATION: BaseAddress, AllocationBase, AllocationProtect, RegionSize, State, Protect, Type
SHIM(kernel32_VirtualQuery, 3) {
    uint32_t base, size, state, protection, info = ARG(1);
    if (!info || ARG(2) < 28 || !gvm_query(ARG(0), &base, &size, &state, &protection))
        return 0;
    wr32(info, base);
    wr32(info + 4, state == 0x10000 ? 0 : base);
    wr32(info + 8, state == 0x10000 ? 0 : protection);
    wr32(info + 12, size);
    wr32(info + 16, state);
    wr32(info + 20, state == 0x10000 ? 0 : protection);
    wr32(info + 24, state == 0x10000 ? 0 : 0x20000);   // MEM_PRIVATE
    return 28;
}
SHIM(kernel32_SystemTimeToTzSpecificLocalTime, 3) {   // the host's local time zone, whatever the one asked for
    if (!ARG(1) || !ARG(2))
        return 0;
    struct tm utc = { 0 };
    utc.tm_year = rd16(ARG(1)) - 1900;
    utc.tm_mon = rd16(ARG(1) + 2) - 1;
    utc.tm_mday = rd16(ARG(1) + 6);
    utc.tm_hour = rd16(ARG(1) + 8);
    utc.tm_min = rd16(ARG(1) + 10);
    utc.tm_sec = rd16(ARG(1) + 12);
    time_t seconds = timegm(&utc);
    struct tm local;
    localtime_r(&seconds, &local);
    uint32_t out = ARG(2);
    wr16(out, (uint16_t)(local.tm_year + 1900));
    wr16(out + 2, (uint16_t)(local.tm_mon + 1));
    wr16(out + 4, (uint16_t)local.tm_wday);
    wr16(out + 6, (uint16_t)local.tm_mday);
    wr16(out + 8, (uint16_t)local.tm_hour);
    wr16(out + 10, (uint16_t)local.tm_min);
    wr16(out + 12, (uint16_t)local.tm_sec);
    wr16(out + 14, rd16(ARG(1) + 14));
    return 1;
}
SHIM(kernel32_GetWindowsDirectoryA, 2) {   // (buffer, size): length without the terminator, or the size needed
    const char *folder = "C:\\Windows";
    uint32_t length = (uint32_t)strlen(folder);
    if (!ARG(0) || ARG(1) <= length)
        return length + 1;
    memcpy(G2H(ARG(0)), folder, length + 1);
    return length;
}
