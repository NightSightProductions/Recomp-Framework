#include "com32.h"
// kernel32 for 32-bit guests: handles, synchronization, threads, files (with overlapped and ReadFileEx/APC I/O),
// memory, time, INI files.
#include "rt32.h"
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <dirent.h>
#include <fnmatch.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include "host/time.h"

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

SHIM(kernel32_WaitForSingleObject, 2) {
    uint32_t handle = ARG(0);
    return wait_many(1, &handle, 0, ARG(1), 0);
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
    if (name)
        snprintf(object->name, sizeof object->name, "%s", name);
    LAST_ERROR = 0;
    return handle;
}
SHIM(kernel32_SetEvent, 1) {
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
    return handle;
}
SHIM(kernel32_ReleaseSemaphore, 3) {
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
} ThreadStart;
static void *thread_main(void *argument) {
    ThreadStart *start_info = argument;
    rt_thread_attach(start_info->thread);
    pthread_mutex_lock(&start_info->mutex);
    while (start_info->suspended)
        pthread_cond_wait(&start_info->resumed, &start_info->mutex);
    pthread_mutex_unlock(&start_info->mutex);
    uint32_t exit_code = guest_call(start_info->thread->cpu, start_info->start, 1, &start_info->param);
    pthread_mutex_lock(&handles_mutex);
    Handle *object = hget(start_info->handle);
    if (object) {
        object->done = 1;
        object->exit_code = exit_code;
    }
    kick_obj(object);
    pthread_mutex_unlock(&handles_mutex);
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
SHIM(kernel32_SetThreadPriority, 2) {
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
    else
        usleep(ms * 1000u);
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
        if (trace_files)
            rt_log("[file] CreateFileA %s -> %s", path, strerror(errno));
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
    if (stat(rt_host_path(STR(0), path, sizeof path), &st)) {
        LAST_ERROR = file_error();
        return INVALID_FILE_ATTRIBUTES;
    }
    return attrs_of(&st);
}
SHIM(kernel32_DeleteFileA, 1) {
    char path[1024];
    if (unlink(rt_host_path(STR(0), path, sizeof path))) {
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
    if (rmdir(rt_host_path(STR(0), path, sizeof path))) {
        LAST_ERROR = file_error();
        return 0;
    }
    return 1;
}
SHIM(kernel32_MoveFileA, 2) {
    char from[1024];
    char to[1024];
    if (rename(rt_host_path(STR(0), from, sizeof from), rt_host_path(STR(1), to, sizeof to))) {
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
SHIM(kernel32_VirtualAlloc, 4) {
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
SHIM(kernel32_GetModuleHandleA, 1) {
    const char *name = STR(0);
    if (!name || !strcasecmp(name, rt_game.exe))
        return gimage_base;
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
    LAST_ERROR = 126;   // ERROR_MOD_NOT_FOUND
    return 0;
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
    wr32(info + SYSINFO_ACTIVE_MASK, 0xFF);
    wr32(info + SYSINFO_PROCESSORS, 8);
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
