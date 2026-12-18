// Kernel objects behind Windows HANDLEs: events, mutexes, semaphores, threads (files use the same table).
// One mutex (handles_mutex) guards object state. A waiting thread sleeps on its own condition variable and is
// registered on each object it waits for; a state change wakes only that object's waiters (a semaphore
// release wakes as many as it adds). A shared condition broadcast to every waiter made the job system's
// constant semaphore releases wake all ~20 workers each time, piling them up on handles_mutex.
#include "rt.h"
#include "handles.h"
#include <stdlib.h>
#include <sys/sysctl.h>
#include <pthread/qos.h>
#include "game.h"
#include <pthread.h>
#include <time.h>
#include <errno.h>
#include "host/time.h"

#define ERROR_INVALID_HANDLE 6
#define ERROR_INVALID_PARAMETER 87
#define ERROR_TIMEOUT 1460
#define WAIT_OBJECT_0 0
#define WAIT_TIMEOUT 0x102
#define WAIT_FAILED 0xFFFFFFFFu
#define INFINITE 0xFFFFFFFFu
#define MAXIMUM_WAIT_OBJECTS 64
#define CURRENT_THREAD_HANDLE ~1ull   // GetCurrentThread()'s pseudo-handle, -2
#define STILL_ACTIVE 259

static pthread_mutex_t handles_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t handles_cond = PTHREAD_COND_INITIALIZER;
#define HANDLE_SLOTS 65536   // handles are multiples of 4 below HANDLE_SLOTS * 4
static HObj *handle_table[HANDLE_SLOTS];

uint64_t h_new(HObj *object) {
    pthread_mutex_lock(&handles_mutex);
    object->refs = 1;
    for (int i = 1; i < HANDLE_SLOTS; i++)
        if (!handle_table[i]) {
            handle_table[i] = object;
            object->handle = (uint64_t)i * 4;
            pthread_mutex_unlock(&handles_mutex);
            return (uint64_t)i * 4;
        }
    pthread_mutex_unlock(&handles_mutex);
    rt_log("[win32] handle table full\n");
    abort();
}
HObj *h_get(uint64_t handle) {
    uint64_t i = handle / 4;
    if (handle & 3 || i == 0 || i >= HANDLE_SLOTS)
        return NULL;
    return handle_table[i];
}
HObj *h_alloc(int type) {
    HObj *object = calloc(1, sizeof(HObj));
    object->type = type;
    return object;
}
static void h_release(uint64_t handle) {
    pthread_mutex_lock(&handles_mutex);
    HObj *object = h_get(handle);
    if (object && --object->refs == 0) {
        handle_table[handle / 4] = NULL;
        pthread_mutex_unlock(&handles_mutex);
        if (object->close)
            object->close(object);
        free(object->name);
        free(object);
        return;
    }
    pthread_mutex_unlock(&handles_mutex);
}
void h_lock(void) {
    pthread_mutex_lock(&handles_mutex);
}
void h_unlock(void) {
    pthread_mutex_unlock(&handles_mutex);
}
void h_signal_all(void) {
    pthread_cond_broadcast(&handles_cond);
}

typedef struct WNode {
    pthread_cond_t *cv;
    struct WNode *next;
} WNode;
void h_wake(HObj *object) {
    for (WNode *node = object->waiters; node; node = node->next)
        pthread_cond_signal(node->cv);
}
// Signaling under handles_mutex wakes a thread that then blocks on the mutex at once and has to be woken again. So the
// calls the guest makes most (SetEvent, ReleaseSemaphore) note whom to wake, unlock, and signal afterwards. A
// condition variable belongs to its thread and is never freed (self_cv), so it can be signaled after the waiter has gone.
typedef struct {
    pthread_cond_t *cvs[16];
    int count;
} WakeList;
// handles_mutex held: notes up to count waiters of the object
static void wake_later(WakeList *list, HObj *object, int64_t count) {
    for (WNode *node = object->waiters; node && count > 0; node = node->next, count--) {
        if (list->count < 16)
            list->cvs[list->count++] = node->cv;
        else
            pthread_cond_signal(node->cv);
    }
}
static void wake_noted(const WakeList *list) {
    for (int i = 0; i < list->count; i++)
        pthread_cond_signal(list->cvs[i]);
}
static pthread_cond_t *self_cv(void) {
    static __thread pthread_cond_t *cv;
    if (!cv) {
        cv = malloc(sizeof *cv);
        pthread_cond_init(cv, NULL);
    }
    return cv;
}

void I_kernel32_dll_CloseHandle(CPU *c) {
    h_release(A0);
    RET(1);
}
void I_kernel32_dll_DuplicateHandle(CPU *c) {
    // (srcProc, src, dstProc, *dst, access, inherit, options)
    uint64_t src = A1;
    if (src == CURRENT_THREAD_HANDLE)
        src = thread_self_handle();
    // the standard handles (GetStdHandle's 'STD0'..'STD2' values) are no objects: the duplicate is the same value.
    // The UCRT's _dup (stdout redirection) duplicates them, and its failure path indexes the fd table with -1.
    if ((src >> 32) >= 0x53544430u && (src >> 32) <= 0x53544432u && !(uint32_t)src) {
        if (A3)
            wr64(A3, src);
        RET(1);
        return;
    }
    pthread_mutex_lock(&handles_mutex);
    HObj *object = h_get(src);
    if (object)
        object->refs++;
    pthread_mutex_unlock(&handles_mutex);
    if (A3)
        wr64(A3, object ? src : 0);
    RET(object != NULL);
}

// ---------------- waiting ----------------
static int signaled(HObj *object, uint32_t tid) {
    switch (object->type) {
    case HT_EVENT:
        return object->state != 0;
    case HT_SEMAPHORE:
        return object->count > 0;
    case HT_MUTEX:
        return object->owner == 0 || object->owner == tid;
    case HT_THREAD:
        return object->state != 0;
    case HT_TIMER:
        return object->state != 0;
    case HT_FILE:
        return 1;
    default:
        return 1;
    }
}
static void acquire(HObj *object, uint32_t tid) {
    if (object->type == HT_EVENT && !object->manual)
        object->state = 0;
    else if (object->type == HT_SEMAPHORE)
        object->count--;
    else if (object->type == HT_MUTEX) {
        object->owner = tid;
        object->recursion++;
    } else if (object->type == HT_TIMER && !object->manual)
        object->state = 0;
}
static void deadline(struct timespec *out, uint32_t ms) {
    clock_gettime(CLOCK_REALTIME, out);
    out->tv_sec += ms / 1000;
    out->tv_nsec += (long)(ms % 1000) * 1000000;
    if (out->tv_nsec >= 1000000000) {
        out->tv_sec++;
        out->tv_nsec -= 1000000000;
    }
}
// The process main thread owns AppKit. When the game runs its loop on another thread and the main
// thread just waits for it, the wait must keep the main run loop going: window calls from the game
// thread are dispatched to it, and it pumps input events into the game thread's message queue.
extern void cocoa_pump(int wait_ms);
static int past(const struct timespec *when) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return now.tv_sec > when->tv_sec || (now.tv_sec == when->tv_sec && now.tv_nsec >= when->tv_nsec);
}
// what each thread is blocked on (for the watchdog)
#define MAX_WAITING_THREADS 1024
static struct {
    uint32_t tid;
    int count;
    int all;
    uint32_t ms;
    uint64_t handles[4];
} waiting[MAX_WAITING_THREADS];
// thread ids are multiples of 4, like handles
static void note_wait(uint32_t tid, int count, const uint64_t *handles, int all, uint32_t ms) {
    int i = (int)(tid / 4) % MAX_WAITING_THREADS;
    waiting[i].tid = tid;
    waiting[i].count = count;
    waiting[i].all = all;
    waiting[i].ms = ms;
    for (int k = 0; k < count && k < 4; k++)
        waiting[i].handles[k] = handles[k];
}
void h_describe_waits(uint32_t tid, char *out, size_t size) {
    int i = (int)(tid / 4) % MAX_WAITING_THREADS;
    out[0] = 0;
    if (waiting[i].tid != tid || !waiting[i].count)
        return;
    static const char *type_names[] = { "?", "event", "mutex", "sem", "thread", "file", "timer", "find", "other" };
    size_t length = (size_t)snprintf(out, size, " WAIT%s(%s", waiting[i].all ? "ALL" : "",
                                     waiting[i].ms == INFINITE ? "inf" : "timed");
    // each handle as handle:type/state, the state being a semaphore's count, a mutex's owner or the signaled state
    for (int k = 0; k < waiting[i].count && k < 4 && length < size; k++) {
        HObj *object = h_get(waiting[i].handles[k]);
        length +=
            (size_t)snprintf(out + length, size - length, " %llx:%s/%d", (unsigned long long)waiting[i].handles[k],
                             object && object->type <= 8 ? type_names[object->type] : "gone",
                             object ? (object->type == HT_SEMAPHORE ? (int)object->count
                                       : object->type == HT_MUTEX   ? (int)object->owner
                                                                    : object->state)
                                    : -1);
    }
    if (length < size)
        snprintf(out + length, size - length, ")");
}
// RT_THREAD_QOS=1: a thread's Windows priority and affinity choose its macOS quality-of-service class, which is how
// macOS decides between performance and efficiency cores (it has no thread pinning). A thread whose affinity mask
// holds efficiency cores only runs as utility (efficiency cores first); otherwise above-normal priority is user
// interactive, normal is user initiated, and below normal is utility. Unset, every thread keeps the default class and
// the scheduler treats a game's render thread and its background workers alike. A class can only be set by the
// thread itself: a change is applied at once when the thread sets its own, or at its next wait.
static int thread_qos_on(void) {
    static int on = -1;
    if (on < 0)
        on = getenv("RT_THREAD_QOS") != NULL;
    return on;
}
static __thread HObj *qos_self;   // this thread's object, once its priority or affinity has been set
static void thread_qos_apply(HObj *object) {
    object->qos_set = 0;
    qos_class_t cls = object->efficiency_only || object->priority < 0 ? QOS_CLASS_UTILITY
                      : object->priority > 0 ? QOS_CLASS_USER_INTERACTIVE : QOS_CLASS_USER_INITIATED;
    pthread_set_qos_class_self_np(cls, 0);
}
// The object whose priority and affinity a thread handle sets. GetCurrentThread's pseudo-handle must lead to the object
// the thread was created with: thread_self_handle makes a second one, and a class chosen from that would forget the
// priority the creating thread had set.
static HObj *thread_qos_object(uint64_t handle) {
    if (handle != CURRENT_THREAD_HANDLE)
        return h_get(handle);
    return qos_self ? qos_self : h_get(thread_self_handle());
}
static void thread_qos_changed(uint64_t handle, HObj *object) {
    if (!thread_qos_on() || !object || object->type != HT_THREAD)
        return;
    object->qos_set = 1;
    if (handle == CURRENT_THREAD_HANDLE || pthread_equal(object->pt, pthread_self())) {
        qos_self = object;
        thread_qos_apply(object);
    }
}
void h_thread_affinity(uint64_t handle, uint64_t mask) {
    if (!thread_qos_on())
        return;
    HObj *object = thread_qos_object(handle);
    if (!object || object->type != HT_THREAD)
        return;
    uint32_t levels = 1, fast = 0;
    size_t size = sizeof levels;
    sysctlbyname("hw.nperflevels", &levels, &size, NULL, 0);
    size = sizeof fast;
    if (levels < 2 || sysctlbyname("hw.perflevel0.physicalcpu", &fast, &size, NULL, 0) || fast >= 64)
        return;
    uint64_t fast_mask = (1ull << fast) - 1;   // the performance cores come first (kernel32.c, lp_entries)
    mask &= rt_cpu_mask();
    object->efficiency_only = mask && !(mask & fast_mask);
    thread_qos_changed(handle, object);
}
uint32_t h_wait(int count, const uint64_t *handles, int all, uint32_t ms) {
    if (qos_self && qos_self->qos_set)
        thread_qos_apply(qos_self);
    uint32_t tid = rt_thread_id();
    if (count > MAXIMUM_WAIT_OBJECTS)
        count = MAXIMUM_WAIT_OBJECTS;
    note_wait(tid, count, handles, all, ms);
    struct timespec until;
    deadline(&until, ms);
    int on_main = pthread_main_np();
    static uint64_t next_pump;   // main thread only
    pthread_cond_t *cv = self_cv();
    WNode nodes[MAXIMUM_WAIT_OBJECTS];
    HObj *registered_objects[MAXIMUM_WAIT_OBJECTS];
    int registered = 0;
    uint32_t result = WAIT_TIMEOUT;
    HObj *freelist = NULL;
    pthread_mutex_lock(&handles_mutex);
    for (;;) {
        HObj *objs[MAXIMUM_WAIT_OBJECTS];
        int signaled_count = 0;
        int first_signaled = -1;
        int invalid_handle = 0;
        for (int i = 0; i < count; i++) {
            objs[i] = h_get(handles[i] == CURRENT_THREAD_HANDLE ? thread_self_handle() : handles[i]);
            if (!objs[i]) {
                invalid_handle = 1;
                break;
            }
            if (signaled(objs[i], tid)) {
                signaled_count++;
                if (first_signaled < 0)
                    first_signaled = i;
            }
        }
        if (invalid_handle) {
            set_last_error(ERROR_INVALID_HANDLE);
            result = WAIT_FAILED;
            break;
        }
        if (all ? signaled_count == count : signaled_count > 0) {
            if (all)
                for (int i = 0; i < count; i++)
                    acquire(objs[i], tid);
            else
                acquire(objs[first_signaled], tid);
            result = all ? WAIT_OBJECT_0 : WAIT_OBJECT_0 + (uint32_t)first_signaled;
            break;
        }
        if (ms == 0)
            break;
        if (!registered) {   // register on every object; hold a reference so CloseHandle can't free it under us
            for (int i = 0; i < count; i++) {
                registered_objects[i] = objs[i];
                nodes[i].cv = cv;
                nodes[i].next = objs[i]->waiters;
                objs[i]->waiters = &nodes[i];
                objs[i]->refs++;
            }
            registered = 1;
            continue;   // re-check once registered
        }
        if (on_main) {
            // Wait in 4 ms slices and run the main run loop every 4 ms (driven by elapsed time, so frequent
            // wakeups can't starve it; AppKit calls from game threads, e.g. ShowCursor, wait on it).
            uint64_t now = host_uptime_ns();
            if (now >= next_pump) {
                next_pump = now + 4000000;
                pthread_mutex_unlock(&handles_mutex);
                cocoa_pump(0);
                pthread_mutex_lock(&handles_mutex);
                continue;
            }
            if (ms != INFINITE && past(&until))
                break;
            struct timespec slice;
            deadline(&slice, 4);
            if (ms != INFINITE &&
                (slice.tv_sec > until.tv_sec || (slice.tv_sec == until.tv_sec && slice.tv_nsec > until.tv_nsec)))
                slice = until;
            pthread_cond_timedwait(cv, &handles_mutex, &slice);
            continue;
        }
        if (ms == INFINITE)
            pthread_cond_wait(cv, &handles_mutex);
        else if (pthread_cond_timedwait(cv, &handles_mutex, &until) == ETIMEDOUT) {
            // last look: a wakeup may have raced the timeout
            int signaled_now = 0;
            int first_signaled_now = -1;
            for (int i = 0; i < count; i++) {
                HObj *object = h_get(handles[i] == CURRENT_THREAD_HANDLE ? thread_self_handle() : handles[i]);
                if (object && signaled(object, tid)) {
                    signaled_now++;
                    if (first_signaled_now < 0)
                        first_signaled_now = i;
                }
            }
            if (all ? signaled_now == count : signaled_now > 0)
                continue;
            break;
        }
    }
    if (registered) {
        for (int i = 0; i < count; i++) {
            HObj *object = registered_objects[i];
            for (WNode **link = &object->waiters; *link; link = &(*link)->next)
                if (*link == &nodes[i]) {
                    *link = nodes[i].next;
                    break;
                }
            if (--object->refs == 0) {   // closed while we waited: we held the last reference
                if (object->handle && handle_table[object->handle / 4] == object)
                    handle_table[object->handle / 4] = NULL;
                object->waiters = (WNode *)freelist;
                freelist = object;   // free after unlocking
            }
        }
        // a consumed wakeup meant for another waiter (semaphore/auto-reset event) must not be lost
        for (int i = 0; i < count; i++)
            if (registered_objects[i]->refs > 0 && signaled(registered_objects[i], 0) && registered_objects[i]->waiters)
                h_wake(registered_objects[i]);
    }
    pthread_mutex_unlock(&handles_mutex);
    while (freelist) {
        HObj *object = freelist;
        freelist = (HObj *)object->waiters;
        if (object->close)
            object->close(object);
        free(object->name);
        free(object);
    }
    waiting[(tid / 4) % MAX_WAITING_THREADS].count = 0;
    return result;
}
void I_kernel32_dll_WaitForSingleObject(CPU *c) {
    uint64_t handle = A0;
    RET(h_wait(1, &handle, 0, (uint32_t)A1));
}
void I_kernel32_dll_WaitForSingleObjectEx(CPU *c) {
    uint64_t handle = A0;
    RET(h_wait(1, &handle, 0, (uint32_t)A1));
}
void I_kernel32_dll_WaitForMultipleObjects(CPU *c) {
    uint32_t count = (uint32_t)A0;
    uint64_t handles[MAXIMUM_WAIT_OBJECTS];
    for (uint32_t i = 0; i < count && i < MAXIMUM_WAIT_OBJECTS; i++)
        handles[i] = rd64(A1 + 8 * i);
    RET(h_wait((int)count, handles, (int)A2, (uint32_t)A3));
}
void I_kernel32_dll_WaitForMultipleObjectsEx(CPU *c) {
    I_kernel32_dll_WaitForMultipleObjects(c);
}

// ---------------- events / mutexes / semaphores ----------------
static uint64_t make_event(int manual, int initial) {
    HObj *object = h_alloc(HT_EVENT);
    object->manual = manual;
    object->state = initial;
    return h_new(object);
}
void I_kernel32_dll_CreateEventW(CPU *c) {
    RET(make_event((int)A1, (int)A2));
}
void I_kernel32_dll_CreateEventA(CPU *c) {
    RET(make_event((int)A1, (int)A2));
}
// CreateEventExW(sec, name, flags, access): CREATE_EVENT_MANUAL_RESET 1, CREATE_EVENT_INITIAL_SET 2
void I_kernel32_dll_CreateEventExW(CPU *c) {
    uint32_t flags = (uint32_t)A2;
    RET(make_event(flags & 1, (flags >> 1) & 1));
}
void I_kernel32_dll_SetEvent(CPU *c) {
    WakeList list = { .count = 0 };
    pthread_mutex_lock(&handles_mutex);
    HObj *object = h_get(A0);
    if (object) {
        object->state = 1;
        wake_later(&list, object, INT64_MAX);
    }
    pthread_mutex_unlock(&handles_mutex);
    wake_noted(&list);
    RET(object != NULL);
}
void I_kernel32_dll_ResetEvent(CPU *c) {
    pthread_mutex_lock(&handles_mutex);
    HObj *object = h_get(A0);
    if (object)
        object->state = 0;
    pthread_mutex_unlock(&handles_mutex);
    RET(object != NULL);
}
void I_kernel32_dll_PulseEvent(CPU *c) {
    I_kernel32_dll_SetEvent(c);
}
void I_kernel32_dll_CreateMutexW(CPU *c) {
    HObj *object = h_alloc(HT_MUTEX);
    if (A1) {
        object->owner = rt_thread_id();
        object->recursion = 1;
    }
    RET(h_new(object));
}
void I_kernel32_dll_CreateMutexA(CPU *c) {
    I_kernel32_dll_CreateMutexW(c);
}
void I_kernel32_dll_ReleaseMutex(CPU *c) {
    pthread_mutex_lock(&handles_mutex);
    HObj *object = h_get(A0);
    if (object && object->owner == rt_thread_id() && --object->recursion == 0) {
        object->owner = 0;
        h_wake(object);
    }
    pthread_mutex_unlock(&handles_mutex);
    RET(object != NULL);
}
static uint64_t make_sem(int64_t initial, int64_t max) {
    HObj *object = h_alloc(HT_SEMAPHORE);
    object->count = initial;
    object->max = max;
    return h_new(object);
}
void I_kernel32_dll_CreateSemaphoreW(CPU *c) {
    RET(make_sem((int32_t)A1, (int32_t)A2));
}
void I_kernel32_dll_CreateSemaphoreA(CPU *c) {
    RET(make_sem((int32_t)A1, (int32_t)A2));
}
void I_kernel32_dll_CreateSemaphoreExW(CPU *c) {
    RET(make_sem((int32_t)A1, (int32_t)A2));
}
void I_kernel32_dll_ReleaseSemaphore(CPU *c) {
    WakeList list = { .count = 0 };
    pthread_mutex_lock(&handles_mutex);
    HObj *object = h_get(A0);
    if (object) {
        if (A2)
            wr32(A2, (uint32_t)object->count);
        object->count += (int32_t)A1;
        if (object->max && object->count > object->max)
            object->count = object->max;
        wake_later(&list, object, (int32_t)A1);
    }
    pthread_mutex_unlock(&handles_mutex);
    wake_noted(&list);
    RET(object != NULL);
}

// ---------------- SRW locks / condition variables / init-once (guest structs hold host pointers) ----------------
typedef struct {
    pthread_mutex_t m;
    pthread_cond_t c;
    int readers;
    int writer;
} SRW;
// the lock a guest SRWLOCK stands for, made on first use; the thread that loses the race to install one frees its own
static SRW *srw_of(uint64_t address) {
    SRW *lock = PTR(rd64(address));
    if (!lock) {
        SRW *fresh = calloc(1, sizeof *fresh);
        pthread_mutex_init(&fresh->m, NULL);
        pthread_cond_init(&fresh->c, NULL);
        uint64_t none = 0;
        if (!__atomic_compare_exchange_n(P64(address), &none, G(fresh), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            free(fresh);
        lock = PTR(rd64(address));
    }
    return lock;
}
static void srw_lock(SRW *lock, int exclusive) {
    pthread_mutex_lock(&lock->m);
    if (exclusive) {
        while (lock->writer || lock->readers)
            pthread_cond_wait(&lock->c, &lock->m);
        lock->writer = 1;
    } else {
        while (lock->writer)
            pthread_cond_wait(&lock->c, &lock->m);
        lock->readers++;
    }
    pthread_mutex_unlock(&lock->m);
}
static int srw_try(SRW *lock, int exclusive) {
    int acquired;
    pthread_mutex_lock(&lock->m);
    if (exclusive) {
        acquired = !lock->writer && !lock->readers;
        if (acquired)
            lock->writer = 1;
    } else {
        acquired = !lock->writer;
        if (acquired)
            lock->readers++;
    }
    pthread_mutex_unlock(&lock->m);
    return acquired;
}
static void srw_unlock(SRW *lock, int exclusive) {
    pthread_mutex_lock(&lock->m);
    if (exclusive)
        lock->writer = 0;
    else
        lock->readers--;
    pthread_cond_broadcast(&lock->c);
    pthread_mutex_unlock(&lock->m);
}
void I_kernel32_dll_InitializeSRWLock(CPU *c) {
    wr64(A0, 0);
}
void I_kernel32_dll_AcquireSRWLockExclusive(CPU *c) {
    srw_lock(srw_of(A0), 1);
}
void I_kernel32_dll_AcquireSRWLockShared(CPU *c) {
    srw_lock(srw_of(A0), 0);
}
void I_kernel32_dll_ReleaseSRWLockExclusive(CPU *c) {
    srw_unlock(srw_of(A0), 1);
}
void I_kernel32_dll_ReleaseSRWLockShared(CPU *c) {
    srw_unlock(srw_of(A0), 0);
}
void I_kernel32_dll_TryAcquireSRWLockExclusive(CPU *c) {
    RET(srw_try(srw_of(A0), 1));
}
void I_kernel32_dll_TryAcquireSRWLockShared(CPU *c) {
    RET(srw_try(srw_of(A0), 0));
}

typedef struct {
    pthread_mutex_t m;
    pthread_cond_t c;
    uint64_t seq;
} CV;
// the same for a guest CONDITION_VARIABLE
static CV *cv_of(uint64_t address) {
    CV *condition = PTR(rd64(address));
    if (!condition) {
        CV *fresh = calloc(1, sizeof *fresh);
        pthread_mutex_init(&fresh->m, NULL);
        pthread_cond_init(&fresh->c, NULL);
        uint64_t none = 0;
        if (!__atomic_compare_exchange_n(P64(address), &none, G(fresh), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            free(fresh);
        condition = PTR(rd64(address));
    }
    return condition;
}
void I_kernel32_dll_InitializeConditionVariable(CPU *c) {
    wr64(A0, 0);
}
void I_kernel32_dll_WakeConditionVariable(CPU *c) {
    CV *condition = cv_of(A0);
    pthread_mutex_lock(&condition->m);
    condition->seq++;
    pthread_cond_signal(&condition->c);
    pthread_mutex_unlock(&condition->m);
}
void I_kernel32_dll_WakeAllConditionVariable(CPU *c) {
    CV *condition = cv_of(A0);
    pthread_mutex_lock(&condition->m);
    condition->seq++;
    pthread_cond_broadcast(&condition->c);
    pthread_mutex_unlock(&condition->m);
}
// release the lock, wait for a wake (or timeout), reacquire; lost wakeups are impossible because
// the waiter holds the condition's mutex before it releases the caller's lock
static int cv_sleep(CV *condition, uint32_t ms, void (*unlock)(void *), void (*lock)(void *), void *lock_arg) {
    struct timespec ts;
    deadline(&ts, ms);
    pthread_mutex_lock(&condition->m);
    uint64_t seq_before = condition->seq;
    unlock(lock_arg);
    int timed_out = 0;
    while (condition->seq == seq_before && !timed_out) {
        if (ms == INFINITE)
            pthread_cond_wait(&condition->c, &condition->m);
        else if (pthread_cond_timedwait(&condition->c, &condition->m, &ts) == ETIMEDOUT)
            timed_out = 1;
    }
    pthread_mutex_unlock(&condition->m);
    lock(lock_arg);
    if (timed_out) {
        set_last_error(ERROR_TIMEOUT);
        return 0;
    }
    return 1;
}
static void srw_unlock_x(void *lock) {
    srw_unlock(lock, 1);
}
static void srw_lock_x(void *lock) {
    srw_lock(lock, 1);
}
static void srw_unlock_s(void *lock) {
    srw_unlock(lock, 0);
}
static void srw_lock_s(void *lock) {
    srw_lock(lock, 0);
}
#define CONDITION_VARIABLE_LOCKMODE_SHARED 1
void I_kernel32_dll_SleepConditionVariableSRW(CPU *c) {
    int shared = (uint32_t)A3 & CONDITION_VARIABLE_LOCKMODE_SHARED;
    SRW *lock = srw_of(A1);
    RET(cv_sleep(cv_of(A0), (uint32_t)A2, shared ? srw_unlock_s : srw_unlock_x, shared ? srw_lock_s : srw_lock_x,
                 lock));
}
void rt_cs_enter(CPU *c, uint64_t cs);
void rt_cs_leave(CPU *c, uint64_t cs);
typedef struct {
    CPU *c;
    uint64_t cs;
} CSRef;
static void cs_unlock(void *arg) {
    CSRef *ref = arg;
    rt_cs_leave(ref->c, ref->cs);
}
static void cs_lock(void *arg) {
    CSRef *ref = arg;
    rt_cs_enter(ref->c, ref->cs);
}
void I_kernel32_dll_SleepConditionVariableCS(CPU *c) {
    CSRef ref = { c, A1 };
    RET(cv_sleep(cv_of(A0), (uint32_t)A2, cs_unlock, cs_lock, &ref));
}

// InitOnceExecuteOnce(once, fn(once, param, ctx), param, ctx). Each INIT_ONCE is its own: 0 not run, 1 running,
// 2 done. The thread that moves it from 0 to 1 runs fn; others calling for the same object wait until it is done
// (or back to 0 when fn failed, and then try themselves). Nothing is held while fn runs, so a callback may run
// other one-time inits or wait for threads that do.
static pthread_mutex_t once_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t once_cv = PTHREAD_COND_INITIALIZER;
enum { ONCE_NOT_RUN, ONCE_RUNNING, ONCE_DONE };
void I_kernel32_dll_InitOnceExecuteOnce(CPU *c) {
    uint64_t once = A0;
    uint64_t fn = A1;
    uint64_t param = A2;
    uint64_t ctx = A3;
    uint64_t *state = PTR(once);
    for (;;) {
        uint64_t now = __atomic_load_n(state, __ATOMIC_ACQUIRE);
        if (now == ONCE_DONE) {
            RET(1);
            return;
        }
        if (now == ONCE_NOT_RUN) {
            uint64_t expected = ONCE_NOT_RUN;
            if (__atomic_compare_exchange_n(state, &expected, ONCE_RUNNING, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                break;
            continue;
        }
        pthread_mutex_lock(&once_mu);
        while (__atomic_load_n(state, __ATOMIC_ACQUIRE) == ONCE_RUNNING)
            pthread_cond_wait(&once_cv, &once_mu);
        pthread_mutex_unlock(&once_mu);
    }
    uint64_t args[3] = { once, param, ctx };
    int succeeded = (int)(guest_call(c, fn, 3, args) & 0xFFFFFFFF) != 0;
    pthread_mutex_lock(&once_mu);
    __atomic_store_n(state, succeeded ? ONCE_DONE : ONCE_NOT_RUN, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&once_cv);
    pthread_mutex_unlock(&once_mu);
    RET(succeeded);
}
void I_kernel32_dll_InitOnceInitialize(CPU *c) {
    wr64(A0, 0);
}

// Fiber-local storage: no per-fiber data needed by the CRT; map onto TLS slots
extern void I_kernel32_dll_TlsAlloc(CPU *), I_kernel32_dll_TlsFree(CPU *), I_kernel32_dll_TlsGetValue(CPU *),
    I_kernel32_dll_TlsSetValue(CPU *);
void I_kernel32_dll_FlsAlloc(CPU *c) {
    I_kernel32_dll_TlsAlloc(c);
}
void I_kernel32_dll_FlsFree(CPU *c) {
    I_kernel32_dll_TlsFree(c);
}
void I_kernel32_dll_FlsGetValue(CPU *c) {
    I_kernel32_dll_TlsGetValue(c);
}
void I_kernel32_dll_FlsSetValue(CPU *c) {
    I_kernel32_dll_TlsSetValue(c);
}
void I_kernel32_dll_FlushProcessWriteBuffers(CPU *c) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}
void I_kernel32_dll_GetCurrentProcessorNumber(CPU *c) {
    RET(0);
}

// ---------------- threads ----------------
typedef struct {
    CPU *cpu;
    uint64_t start;
    uint64_t param;
    HObj *obj;
    uint64_t handle;
} ThreadStart;
// the thread object of this guest thread (rt_create_thread), for ExitThread
static __thread HObj *current_thread_object;
// The thread has ended: its handle is signaled and GetExitCodeThread reports the code.
static void finish_thread_object(HObj *object, uint64_t exit_code) {
    h_lock();
    object->state = 1;
    object->exit_code = (uint32_t)exit_code;
    h_wake(object);
    h_unlock();
}
static void *thread_main(void *arg) {
    ThreadStart *start_info = arg;
    rt_thread_signals();
    rt_set_cur(start_info->cpu);
    current_thread_object = start_info->obj;
    qos_self = start_info->obj;
    h_lock();
    while (start_info->obj->suspended)
        pthread_cond_wait(&handles_cond, &handles_mutex);
    h_unlock();
    uint64_t args[1] = { start_info->param };
    uint64_t exit_code = guest_call(start_info->cpu, start_info->start, 1, args);
    finish_thread_object(start_info->obj, exit_code);
    return NULL;
}
static __thread uint64_t self_handle;
uint64_t thread_self_handle(void) {
    if (!self_handle) {
        HObj *object = h_alloc(HT_THREAD);
        object->tid = rt_thread_id();
        object->pt = pthread_self();
        self_handle = h_new(object);
    }
    return self_handle;
}
#define CREATE_SUSPENDED 4
#define MIN_THREAD_STACK (1u << 20)   // also the default
#define TEB_THREAD_ID 0x48   // ClientId.UniqueThread
// A guest thread running start(param): its handle (0 on failure), and its id in *tid. Also std::thread (_Thrd_start).
uint64_t rt_create_thread(uint64_t stack, uint64_t start, uint64_t param, uint32_t flags, uint32_t *tid) {
    if (stack < MIN_THREAD_STACK)
        stack = MIN_THREAD_STACK;
    ThreadStart *start_info = calloc(1, sizeof *start_info);
    start_info->cpu = cpu_new(stack);
    start_info->start = start;
    start_info->param = param;
    start_info->obj = h_alloc(HT_THREAD);
    start_info->obj->suspended = (flags & CREATE_SUSPENDED) != 0;
    start_info->obj->tid = rd32(start_info->cpu->gsbase + TEB_THREAD_ID);
    start_info->obj->refs = 0;
    uint64_t handle = h_new(start_info->obj);
    start_info->obj->refs = 2;   // the caller's handle + the running thread
    if (tid)
        *tid = start_info->obj->tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u << 20);   // host stack for nested C frames
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    if (pthread_create(&thread, &attr, thread_main, start_info))
        return 0;
    start_info->obj->pt = thread;
    return handle;
}
// CreateThread(sec, stack, start, param, flags, *tid)
void I_kernel32_dll_CreateThread(CPU *c) {
    uint32_t tid = 0;
    uint64_t tid_out = AN(5);
    uint64_t handle = rt_create_thread(A1 ? A1 : MIN_THREAD_STACK, A2, A3, (uint32_t)AN(4), &tid);
    if (handle && tid_out)
        wr32(tid_out, tid);
    RET(handle);
}
void I_kernel32_dll_OpenThread(CPU *c) {
    uint32_t tid = (uint32_t)A2;
    uint64_t handle = 0;
    h_lock();
    for (uint64_t i = 1; i < HANDLE_SLOTS && !handle; i++) {
        HObj *object = h_get(i * 4);
        if (object && object->type == HT_THREAD && object->tid == tid) {
            object->refs++;
            handle = i * 4;
        }
    }
    h_unlock();
    if (!handle && tid == rt_thread_id())
        handle = thread_self_handle();
    if (!handle)
        set_last_error(ERROR_INVALID_PARAMETER);
    RET(handle);
}
void I_kernel32_dll_ResumeThread(CPU *c) {
    h_lock();
    HObj *object = h_get(A0);
    uint32_t prev = object ? object->suspended : 0;
    if (object)
        object->suspended = 0;
    h_signal_all();
    h_unlock();
    RET(prev);
}
void I_kernel32_dll_SuspendThread(CPU *c) {
    RET(0);
}
void I_kernel32_dll_GetExitCodeThread(CPU *c) {
    h_lock();
    HObj *object = h_get(A0);
    if (A1)
        wr32(A1, object && object->state ? object->exit_code : STILL_ACTIVE);
    h_unlock();
    RET(object != NULL);
}
void I_kernel32_dll_GetThreadId(CPU *c) {
    HObj *object = h_get(A0 == CURRENT_THREAD_HANDLE ? thread_self_handle() : A0);
    RET(object ? object->tid : 0);
}
void I_kernel32_dll_SetThreadPriority(CPU *c) {
    HObj *object = thread_qos_object(A0);
    if (object && object->type == HT_THREAD) {
        object->priority = (int)(int32_t)A1;
        thread_qos_changed(A0, object);
    }
    RET(1);
}
void I_kernel32_dll_GetThreadPriority(CPU *c) {
    RET(0);
}
void I_kernel32_dll_SetThreadAffinityMask(CPU *c) {
    h_thread_affinity(A0, A1);
    RET(rt_cpu_mask());
}
void I_kernel32_dll_SetThreadIdealProcessor(CPU *c) {
    RET(0);
}
void I_kernel32_dll_SetThreadDescription(CPU *c) {
    RET(0);
}
void I_kernel32_dll_SetThreadPriorityBoost(CPU *c) {
    RET(1);
}
void I_kernel32_dll_SetPriorityClass(CPU *c) {
    RET(1);
}
#define NORMAL_PRIORITY_CLASS 0x20
void I_kernel32_dll_GetPriorityClass(CPU *c) {
    RET(NORMAL_PRIORITY_CLASS);
}
void I_kernel32_dll_GetProcessAffinityMask(CPU *c) {
    if (A1)
        wr64(A1, rt_cpu_mask());
    if (A2)
        wr64(A2, rt_cpu_mask());
    RET(1);
}
void I_kernel32_dll_ExitThread(CPU *c) {
    rt_log("[win32] ExitThread(%u)\n", (unsigned)A0);
    if (rt_game.exit_thread_signals_handle && current_thread_object)
        finish_thread_object(current_thread_object, A0);
    pthread_exit(NULL);
}
// FreeLibraryAndExitThread(module, exit code): how the C runtime ends a thread started from a DLL (_endthreadex).
// FreeLibrary keeps modules loaded here, so what's left is ExitThread with the exit code. It never returns: the
// game's code after the call is an int3.
void I_kernel32_dll_FreeLibraryAndExitThread(CPU *c) {
    uint64_t exit_code = A1;
    A0 = exit_code;   // where ExitThread takes it
    I_kernel32_dll_ExitThread(c);
}

// ---------------- waitable timers (host timers) ----------------
#include "host/timer.h"
static void timer_close(HObj *object) {
    if (object->data) {
        host_timer_stop(object->data);
        object->data = NULL;
    }
}
static void timer_fire(void *timer_object) {
    HObj *object = timer_object;
    pthread_mutex_lock(&handles_mutex);
    object->state = 1;
    h_wake(object);
    pthread_mutex_unlock(&handles_mutex);
}
// CreateWaitableTimer[Ex](sec, manualReset, name) — the Ex form takes (sec, name, flags, access)
void I_kernel32_dll_CreateWaitableTimerA(CPU *c) {
    HObj *object = h_alloc(HT_TIMER);
    object->manual = (int)A1 != 0;
    object->close = timer_close;
    RET(h_new(object));
}
void I_kernel32_dll_CreateWaitableTimerW(CPU *c) {
    I_kernel32_dll_CreateWaitableTimerA(c);
}
void I_kernel32_dll_CreateWaitableTimerExW(CPU *c) {
    HObj *object = h_alloc(HT_TIMER);
    object->manual = (uint32_t)A2 & 1;
    object->close = timer_close;
    RET(h_new(object));
}
// SetWaitableTimer(h, *dueTime, periodMs, completionRoutine, arg, resume): dueTime < 0 is relative (100 ns
// units), >= 0 an absolute FILETIME. Completion routines (APCs) are not supported.
void I_kernel32_dll_SetWaitableTimer(CPU *c) {
    HObj *object = h_get(A0);
    if (!object || object->type != HT_TIMER) {
        set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
        return;
    }
    if (A3)
        rt_log("[win32] SetWaitableTimer: completion routine ignored\n");
    int64_t due = (int64_t)rd64(A1);
    uint32_t period = (uint32_t)A2;
    int64_t ns;
    if (due < 0)
        ns = -due * 100;
    else {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        // FILETIME: 100 ns units since 1601, 11644473600 s before the Unix epoch
        int64_t now = ((int64_t)ts.tv_sec + 11644473600ll) * 10000000ll + ts.tv_nsec / 100;
        ns = due > now ? (due - now) * 100 : 0;
    }
    pthread_mutex_lock(&handles_mutex);
    timer_close(object);
    object->state = 0;
    // a timer due now fires on another thread, which waits for handles_mutex: object->data is set by then
    object->data = host_timer_start((uint64_t)ns, (uint64_t)period * 1000000ull, timer_fire, object);
    pthread_mutex_unlock(&handles_mutex);
    RET(1);
}
void I_kernel32_dll_SetWaitableTimerEx(CPU *c) {
    I_kernel32_dll_SetWaitableTimer(c);
}
void I_kernel32_dll_CancelWaitableTimer(CPU *c) {
    HObj *object = h_get(A0);
    if (!object || object->type != HT_TIMER) {
        set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
        return;
    }
    pthread_mutex_lock(&handles_mutex);
    timer_close(object);
    pthread_mutex_unlock(&handles_mutex);
    RET(1);
}
