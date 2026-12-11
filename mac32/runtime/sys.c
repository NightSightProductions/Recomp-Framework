// System shims: Mach, sysctl, pthreads (guest threads run on host threads, one CPU each).
#include "rt.h"
#include "tables.h"
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <sys/sysctl.h>
#include "host/time.h"
#include <sched.h>
#include <unistd.h>

#define RET(v) (c->eax = (uint32_t)(v))

// ---------- guest-object -> host-object map (mutexes, conds, threads) ----------
typedef struct {
    uint32_t key;
    void *value;
} MapEntry;
static MapEntry *map;
static uint32_t map_capacity;
static pthread_mutex_t map_lock = PTHREAD_MUTEX_INITIALIZER;
static void *map_get(uint32_t key, void *(*make)(uint32_t)) {
    pthread_mutex_lock(&map_lock);
    if (!map) {
        map_capacity = 1 << 16;
        map = calloc(map_capacity, sizeof(MapEntry));
    }
    uint32_t slot = (key * 2654435761u) & (map_capacity - 1);
    while (map[slot].key && map[slot].key != key)
        slot = (slot + 1) & (map_capacity - 1);
    void *value = map[slot].value;
    if (!map[slot].key && make) {
        value = make(key);
        map[slot].key = key;
        map[slot].value = value;
    }
    pthread_mutex_unlock(&map_lock);
    return value;
}
static void map_set(uint32_t key, void *value) {
    pthread_mutex_lock(&map_lock);
    if (!map) {
        map_capacity = 1 << 16;
        map = calloc(map_capacity, sizeof(MapEntry));
    }
    uint32_t slot = (key * 2654435761u) & (map_capacity - 1);
    while (map[slot].key && map[slot].key != key)
        slot = (slot + 1) & (map_capacity - 1);
    map[slot].key = key;
    map[slot].value = value;
    pthread_mutex_unlock(&map_lock);
}

// ---------- time / machine ----------
void I__mach_absolute_time(CPU *c) {
    uint64_t ticks = host_uptime_ticks();
    c->eax = (uint32_t)ticks;
    c->edx = (uint32_t)(ticks >> 32);
}
#define TIMEBASE_NUMER 0
#define TIMEBASE_DENOM 4
void I__mach_timebase_info(CPU *c) {
    HostTickLength tick_length = host_tick_length();
    wr32(ARG(0) + TIMEBASE_NUMER, tick_length.numer);
    wr32(ARG(0) + TIMEBASE_DENOM, tick_length.denom);
    RET(0);
}
void I__mach_host_self(CPU *c) {
    RET(1);
}
void I__mach_task_self(CPU *c) {
    RET(2);
}
void I__host_page_size(CPU *c) {
    wr32(ARG(1), 4096);
    RET(0);
}
#define VM_STATS_FREE_COUNT 0
#define VM_STATS_ACTIVE_COUNT 4
void I__host_statistics(CPU *c) {   // (host, flavor, info_out, count*) : report 1 GiB free, little used
    uint32_t out = ARG(2);
    uint32_t count = rd32(ARG(3));
    memset(M + out, 0, 4 * count);
    if (count > 0)
        wr32(out + VM_STATS_FREE_COUNT, (1u << 30) / 4096);
    if (count > 1)
        wr32(out + VM_STATS_ACTIVE_COUNT, (256u << 20) / 4096);
    RET(0);
}
void I__mstats(CPU *c) {   // struct mstats returned via hidden pointer (callee pops it)
    uint32_t out = ARG(0);
    memset(M + out, 0, 20);
    RET(out);
    c->esp += 4;
}
void I__sysctl(CPU *c) {   // (int *name, u_int namelen, void *oldp, size_t *oldlenp, void *newp, size_t newlen)
    int name[8];
    uint32_t name_len = ARG(1);
    if (name_len > 8) {
        RET(-1);
        return;
    }
    for (uint32_t i = 0; i < name_len; i++)
        name[i] = (int)rd32(ARG(0) + 4 * i);
    uint32_t oldp = ARG(2);
    uint32_t oldlenp = ARG(3);
    if (name_len == 2 && name[0] == CTL_HW && (name[1] == HW_PHYSMEM || name[1] == HW_USERMEM)) {
        if (oldp)
            wr32(oldp, 0x7FFFFFFFu);   // a 32-bit process sees at most 2 GiB
        if (oldlenp)
            wr32(oldlenp, 4);
        RET(0);
        return;
    }
    if (name_len == 2 && name[0] == CTL_HW && name[1] == HW_MEMSIZE) {
        if (oldp)
            wr64(oldp, 2ull << 30);
        if (oldlenp)
            wr32(oldlenp, 8);
        RET(0);
        return;
    }
    uint8_t buf[256];
    size_t len = sizeof buf;
    int result = sysctl(name, name_len, buf, &len, NULL, 0);
    if (result == 0 && oldp && oldlenp) {
        uint32_t cap = rd32(oldlenp);
        if (len > cap)
            len = cap;
        memcpy(M + oldp, buf, len);
        wr32(oldlenp, (uint32_t)len);
    }
    RET(result);
}
void I__sched_yield(CPU *c) {
    RET(sched_yield());
}
void I__usleep_UNIX2003(CPU *c) {
    RET(usleep(ARG(0)));
}
void I__usleep(CPU *c) {
    RET(usleep(ARG(0)));
}

// ---------- mutexes (all made recursive-capable per attr type) ----------
// guest pthread_mutexattr_t: { signature, ... }; we keep the type in the word after the signature
#define MUTEXATTR_SIGNATURE 0
#define MUTEXATTR_TYPE 4
void I__pthread_mutexattr_init(CPU *c) {
    wr32(ARG(0) + MUTEXATTR_SIGNATURE, 0);
    wr32(ARG(0) + MUTEXATTR_TYPE, 0);
    RET(0);
}
void I__pthread_mutexattr_destroy(CPU *c) {
    RET(0);
}
void I__pthread_mutexattr_settype(CPU *c) {
    wr32(ARG(0) + MUTEXATTR_TYPE, ARG(1));
    RET(0);
}
static pthread_mutex_t *new_mutex(int type) {
    pthread_mutex_t *mutex = malloc(sizeof *mutex);
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, type == PTHREAD_MUTEX_RECURSIVE ? PTHREAD_MUTEX_RECURSIVE : PTHREAD_MUTEX_NORMAL);
    pthread_mutex_init(mutex, &attr);
    return mutex;
}
static void *make_mutex(uint32_t key) {
    (void)key;
    return new_mutex(PTHREAD_MUTEX_NORMAL);
}
static pthread_mutex_t *host_mutex(uint32_t guest_mutex) {
    return map_get(guest_mutex, make_mutex);
}
void I__pthread_mutex_init(CPU *c) {
    uint32_t attr = ARG(1);
    map_set(ARG(0), new_mutex(attr ? (int)rd32(attr + MUTEXATTR_TYPE) : 0));
    RET(0);
}
void I__pthread_mutex_destroy(CPU *c) {
    RET(0);
}
void I__pthread_mutex_lock(CPU *c) {
    RET(pthread_mutex_lock(host_mutex(ARG(0))));
}
void I__pthread_mutex_trylock(CPU *c) {
    RET(pthread_mutex_trylock(host_mutex(ARG(0))));
}
void I__pthread_mutex_unlock(CPU *c) {
    RET(pthread_mutex_unlock(host_mutex(ARG(0))));
}

// ---------- condition variables ----------
static void *make_cond(uint32_t key) {
    (void)key;
    pthread_cond_t *cond = malloc(sizeof *cond);
    pthread_cond_init(cond, NULL);
    return cond;
}
static pthread_cond_t *host_cond(uint32_t guest_cond) {
    return map_get(guest_cond, make_cond);
}
void I__pthread_cond_init_UNIX2003(CPU *c) {
    map_set(ARG(0), make_cond(0));
    RET(0);
}
void I__pthread_cond_init(CPU *c) {
    map_set(ARG(0), make_cond(0));
    RET(0);
}
void I__pthread_cond_destroy(CPU *c) {
    RET(0);
}
void I__pthread_cond_signal(CPU *c) {
    RET(pthread_cond_signal(host_cond(ARG(0))));
}
void I__pthread_cond_broadcast(CPU *c) {
    RET(pthread_cond_broadcast(host_cond(ARG(0))));
}
void I__pthread_cond_wait_UNIX2003(CPU *c) {
    RET(pthread_cond_wait(host_cond(ARG(0)), host_mutex(ARG(1))));
}
#define TIMESPEC_SEC 0
#define TIMESPEC_NSEC 4
void I__pthread_cond_timedwait_UNIX2003(CPU *c) {
    struct timespec ts = { (time_t)(int32_t)rd32(ARG(2) + TIMESPEC_SEC), (long)(int32_t)rd32(ARG(2) + TIMESPEC_NSEC) };
    RET(pthread_cond_timedwait(host_cond(ARG(0)), host_mutex(ARG(1)), &ts));
}

// ---------- threads ----------
// guest pthread_t is a small integer handle; attr keeps the stack size in word 1
#define ATTR_SIGNATURE 0
#define ATTR_STACK_SIZE 4
#define DEFAULT_STACK_SIZE (512 * 1024)
#define MIN_STACK_SIZE (256 * 1024)
typedef struct {
    pthread_t host;
    CPU *cpu;
    uint32_t start;   // the guest thread function, its argument and its return value
    uint32_t arg;
    uint32_t ret;
} GThread;
static GThread threads[256];
static int nthreads = 1;   // handle 1 = main thread
static _Thread_local uint32_t cur_handle = 1;
static void *thread_main(void *arg) {
    GThread *thread = arg;
    cur_handle = (uint32_t)(thread - threads) + 1;
    uint32_t args[1] = { thread->arg };
    thread->ret = guest_call(thread->cpu, thread->start, 1, args);
    return NULL;
}
void I__pthread_attr_init(CPU *c) {
    wr32(ARG(0) + ATTR_SIGNATURE, 0);
    wr32(ARG(0) + ATTR_STACK_SIZE, DEFAULT_STACK_SIZE);
    RET(0);
}
void I__pthread_attr_destroy(CPU *c) {
    RET(0);
}
void I__pthread_attr_setstacksize(CPU *c) {
    wr32(ARG(0) + ATTR_STACK_SIZE, ARG(1));
    RET(0);
}
void I__pthread_create(CPU *c) {   // (pthread_t *thr, attr, start, arg)
    int index = __atomic_fetch_add(&nthreads, 1, __ATOMIC_SEQ_CST);
    GThread *thread = &threads[index];
    uint32_t stack_size = ARG(1) ? rd32(ARG(1) + ATTR_STACK_SIZE) : DEFAULT_STACK_SIZE;
    if (stack_size < MIN_STACK_SIZE)
        stack_size = MIN_STACK_SIZE;
    thread->cpu = cpu_new(stack_size);
    thread->start = ARG(2);
    thread->arg = ARG(3);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8 << 20);   // host stack for deep recursion
    int result = pthread_create(&thread->host, &attr, thread_main, thread);
    wr32(ARG(0), (uint32_t)index + 1);
    RET(result);
}
void I__pthread_join_UNIX2003(CPU *c) {
    GThread *thread = &threads[ARG(0) - 1];
    int result = pthread_join(thread->host, NULL);
    if (ARG(1))
        wr32(ARG(1), thread->ret);
    RET(result);
}
void I__pthread_self(CPU *c) {
    RET(cur_handle);
}
void I__pthread_exit(CPU *c) {
    pthread_exit(NULL);
}
void I__pthread_detach(CPU *c) {
    RET(0);
}

// UNIX2003 variants and small pthread/rlimit shims (BioShock Infinite)
void I__pthread_mutexattr_destroy_UNIX2003(CPU *c) {
    RET(0);
}
void I__pthread_cancel_UNIX2003(CPU *c) {   // threads are never cancelled
    RET(0);
}
void I__pthread_testcancel_UNIX2003(CPU *c) {
    (void)c;
}
#define RLIMIT_CUR 0
#define RLIMIT_MAX 8
#define GUEST_RLIM_INFINITY 0x7FFFFFFFFFFFFFFFull
void I__getrlimit_UNIX2003(CPU *c) {   // struct rlimit { rlim_t cur, max; } with 64-bit rlim_t: report "unlimited"
    uint32_t out = ARG(1);
    if (out) {
        wr64(out + RLIMIT_CUR, GUEST_RLIM_INFINITY);
        wr64(out + RLIMIT_MAX, GUEST_RLIM_INFINITY);
    }
    RET(0);
}
void I__setrlimit_UNIX2003(CPU *c) {
    RET(0);
}

// thread-local storage keys and the remaining pthread attribute shims (BioShock Infinite)
// The guest key is the host pthread_key_t value; stored values are 32-bit guest words. Destructors are not run.
void I__pthread_key_create(CPU *c) {
    pthread_key_t key;
    int result = pthread_key_create(&key, NULL);
    if (result == 0)
        wr32(ARG(0), (uint32_t)key);
    RET(result);
}
void I__pthread_key_delete(CPU *c) {
    RET(pthread_key_delete((pthread_key_t)ARG(0)));
}
void I__pthread_getspecific(CPU *c) {
    RET((uint32_t)(uintptr_t)pthread_getspecific((pthread_key_t)ARG(0)));
}
void I__pthread_setspecific(CPU *c) {
    RET(pthread_setspecific((pthread_key_t)ARG(0), (void *)(uintptr_t)ARG(1)));
}
void I__pthread_main_np(CPU *c) {
    RET(pthread_main_np());
}
void I__pthread_equal(CPU *c) {
    RET(ARG(0) == ARG(1));
}
void I__pthread_setname_np(CPU *c) {
    RET(0);
}
void I__pthread_condattr_init(CPU *c) {
    RET(0);
}
void I__pthread_condattr_destroy(CPU *c) {
    RET(0);
}
void I__pthread_attr_setdetachstate(CPU *c) {
    RET(0);
}
void I__pthread_attr_setinheritsched(CPU *c) {
    RET(0);
}
void I__pthread_attr_setschedparam(CPU *c) {
    RET(0);
}
void I__pthread_attr_setschedpolicy(CPU *c) {
    RET(0);
}
void I__pthread_attr_getinheritsched(CPU *c) {
    if (ARG(1))
        wr32(ARG(1), 0);
    RET(0);
}
void I__pthread_attr_getschedparam(CPU *c) {
    if (ARG(1))
        wr32(ARG(1), 0);
    RET(0);
}

// ---------- OSAtomic* on guest memory, and Mach semaphores (port names are 32-bit, so they pass straight through)
#include <mach/mach.h>
#include <mach/semaphore.h>
#include <pthread.h>
static pthread_mutex_t atom64_lock = PTHREAD_MUTEX_INITIALIZER;   // fallback for 64-bit values not 8-byte aligned
#define A64(slot) ((int64_t)((uint64_t)ARG(slot) | ((uint64_t)ARG((slot) + 1) << 32)))
static void ret64(CPU *c, int64_t v) {
    c->eax = (uint32_t)(uint64_t)v;
    c->edx = (uint32_t)((uint64_t)v >> 32);
}
void I__OSAtomicAdd32(CPU *c) {
    c->eax = (uint32_t)__atomic_add_fetch((int32_t *)G2H(ARG(1)), (int32_t)ARG(0), __ATOMIC_SEQ_CST);
}
void I__OSAtomicAdd32Barrier(CPU *c) {
    I__OSAtomicAdd32(c);
}
void I__OSAtomicAdd64(CPU *c) {   // (int64_t amount, volatile int64_t *p) -> new value
    uint32_t p = ARG(2);
    int64_t amount = A64(0);
    int64_t result;
    if ((p & 7) == 0)
        result = __atomic_add_fetch((int64_t *)G2H(p), amount, __ATOMIC_SEQ_CST);
    else {
        pthread_mutex_lock(&atom64_lock);
        int64_t current;
        memcpy(&current, G2H(p), 8);
        result = current + amount;
        memcpy(G2H(p), &result, 8);
        pthread_mutex_unlock(&atom64_lock);
    }
    ret64(c, result);
}
void I__OSAtomicCompareAndSwap32Barrier(CPU *c) {   // (old, new, volatile int32_t *p) -> bool
    int32_t old = (int32_t)ARG(0);
    c->eax = __atomic_compare_exchange_n((int32_t *)G2H(ARG(2)), &old, (int32_t)ARG(1), 0, __ATOMIC_SEQ_CST,
                                         __ATOMIC_SEQ_CST);
}
void I__OSAtomicCompareAndSwap64Barrier(CPU *c) {   // (int64 old, int64 new, volatile int64_t *p) -> bool
    uint32_t p = ARG(4);
    int64_t old = A64(0);
    int64_t new_value = A64(2);
    int swapped;
    if ((p & 7) == 0)
        swapped =
            __atomic_compare_exchange_n((int64_t *)G2H(p), &old, new_value, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    else {
        pthread_mutex_lock(&atom64_lock);
        int64_t current;
        memcpy(&current, G2H(p), 8);
        swapped = current == old;
        if (swapped)
            memcpy(G2H(p), &new_value, 8);
        pthread_mutex_unlock(&atom64_lock);
    }
    c->eax = (uint32_t)swapped;
}
void I__semaphore_create(CPU *c) {   // (task, semaphore_t *out, policy, value)
    semaphore_t semaphore = 0;
    kern_return_t result = semaphore_create(mach_task_self(), &semaphore, (int)ARG(2), (int)ARG(3));
    if (ARG(1))
        wr32(ARG(1), (uint32_t)semaphore);
    c->eax = (uint32_t)result;
}
void I__semaphore_destroy(CPU *c) {
    c->eax = (uint32_t)semaphore_destroy(mach_task_self(), (semaphore_t)ARG(1));
}
void I__semaphore_signal(CPU *c) {
    c->eax = (uint32_t)semaphore_signal((semaphore_t)ARG(0));
}
void I__semaphore_wait(CPU *c) {
    c->eax = (uint32_t)semaphore_wait((semaphore_t)ARG(0));
}
// Scheduling policy limits: host values (macOS reports the same range the 2013 game expected).
void I__sched_get_priority_max(CPU *c) {
    c->eax = (uint32_t)sched_get_priority_max((int)ARG(0));
}
void I__sched_get_priority_min(CPU *c) {
    c->eax = (uint32_t)sched_get_priority_min((int)ARG(0));
}

// ---------- zlib: one-shot calls, plus streams with a host z_stream behind each guest (32-bit) z_stream ----------
// Guest z_stream layout (56 bytes): next_in 0, avail_in 4, total_in 8, next_out 12, avail_out 16, total_out 20, msg 24,
// state 28, zalloc 32, zfree 36, opaque 40, data_type 44, adler 48, reserved 52. Guest zalloc/zfree are ignored.
#include <zlib.h>
#define NZS 256
static struct {
    uint32_t guest;   // the guest's z_stream
    z_stream host;
    int used;
    int deflate;
} zs[NZS];
static pthread_mutex_t zs_lock = PTHREAD_MUTEX_INITIALIZER;
static int zs_find(uint32_t guest) {
    for (int i = 0; i < NZS; i++)
        if (zs[i].used && zs[i].guest == guest)
            return i;
    return -1;
}
static int zs_new(uint32_t guest, int is_deflate) {
    pthread_mutex_lock(&zs_lock);
    int i = zs_find(guest);
    if (i < 0)
        for (i = 0; i < NZS && zs[i].used; i++)
            ;
    if (i == NZS) {
        pthread_mutex_unlock(&zs_lock);
        fprintf(stderr, "[zlib] too many streams\n");
        abort();
    }
    memset(&zs[i].host, 0, sizeof zs[i].host);
    zs[i].guest = guest;
    zs[i].used = 1;
    zs[i].deflate = is_deflate;
    pthread_mutex_unlock(&zs_lock);
    return i;
}
// the guest's z_stream (32-bit)
#define ZS_NEXT_IN 0
#define ZS_AVAIL_IN 4
#define ZS_TOTAL_IN 8
#define ZS_NEXT_OUT 12
#define ZS_AVAIL_OUT 16
#define ZS_TOTAL_OUT 20
#define ZS_MSG 24
#define ZS_STATE 28   // here: ZS_STATE_TAG | the index of the host stream
#define ZS_DATA_TYPE 44
#define ZS_ADLER 48
#define ZS_STATE_TAG 0x5A000000u
static void zs_in(int i) {   // guest -> host buffer positions
    uint32_t guest = zs[i].guest;
    z_stream *host = &zs[i].host;
    host->next_in = rd32(guest + ZS_NEXT_IN) ? (Bytef *)G2H(rd32(guest + ZS_NEXT_IN)) : Z_NULL;
    host->avail_in = rd32(guest + ZS_AVAIL_IN);
    host->next_out = rd32(guest + ZS_NEXT_OUT) ? (Bytef *)G2H(rd32(guest + ZS_NEXT_OUT)) : Z_NULL;
    host->avail_out = rd32(guest + ZS_AVAIL_OUT);
}
static void zs_out(int i, uint32_t next_in_before, uint32_t avail_in_before, uint32_t next_out_before,
                   uint32_t avail_out_before) {   // host -> guest progress
    uint32_t guest = zs[i].guest;
    z_stream *host = &zs[i].host;
    uint32_t used_in = avail_in_before - host->avail_in;
    uint32_t used_out = avail_out_before - host->avail_out;
    wr32(guest + ZS_NEXT_IN, next_in_before + used_in);
    wr32(guest + ZS_AVAIL_IN, host->avail_in);
    wr32(guest + ZS_TOTAL_IN, rd32(guest + ZS_TOTAL_IN) + used_in);
    wr32(guest + ZS_NEXT_OUT, next_out_before + used_out);
    wr32(guest + ZS_AVAIL_OUT, host->avail_out);
    wr32(guest + ZS_TOTAL_OUT, rd32(guest + ZS_TOTAL_OUT) + used_out);
    wr32(guest + ZS_MSG, 0);
    wr32(guest + ZS_DATA_TYPE, (uint32_t)host->data_type);
    wr32(guest + ZS_ADLER, (uint32_t)host->adler);
}
static int zs_get(CPU *c, uint32_t guest) {
    int i = zs_find(guest);
    if (i < 0) {
        fprintf(stderr, "[zlib] unknown stream 0x%x\n", guest);
        abort();
    }
    return i;
}
void I__inflateInit_(CPU *c) {   // (strm, version, stream_size)
    int i = zs_new(ARG(0), 0);
    wr32(ARG(0) + ZS_TOTAL_IN, 0);
    wr32(ARG(0) + ZS_TOTAL_OUT, 0);
    zs_in(i);
    int result = inflateInit(&zs[i].host);
    wr32(ARG(0) + ZS_STATE, ZS_STATE_TAG | (uint32_t)i);
    c->eax = (uint32_t)result;
}
void I__inflateInit2_(CPU *c) {   // (strm, windowBits, version, stream_size)
    int i = zs_new(ARG(0), 0);
    wr32(ARG(0) + ZS_TOTAL_IN, 0);
    wr32(ARG(0) + ZS_TOTAL_OUT, 0);
    zs_in(i);
    int result = inflateInit2(&zs[i].host, (int)ARG(1));
    wr32(ARG(0) + ZS_STATE, ZS_STATE_TAG | (uint32_t)i);
    c->eax = (uint32_t)result;
}
void I__deflateInit2_(CPU *c) {   // (strm, level, method, windowBits, memLevel, strategy, version, stream_size)
    int i = zs_new(ARG(0), 1);
    wr32(ARG(0) + ZS_TOTAL_IN, 0);
    wr32(ARG(0) + ZS_TOTAL_OUT, 0);
    zs_in(i);
    int result = deflateInit2(&zs[i].host, (int)ARG(1), (int)ARG(2), (int)ARG(3), (int)ARG(4), (int)ARG(5));
    wr32(ARG(0) + ZS_STATE, ZS_STATE_TAG | (uint32_t)i);
    c->eax = (uint32_t)result;
}
void I__inflate(CPU *c) {
    uint32_t guest = ARG(0);
    int i = zs_get(c, guest);
    uint32_t next_in = rd32(guest + ZS_NEXT_IN);
    uint32_t avail_in = rd32(guest + ZS_AVAIL_IN);
    uint32_t next_out = rd32(guest + ZS_NEXT_OUT);
    uint32_t avail_out = rd32(guest + ZS_AVAIL_OUT);
    zs_in(i);
    int result = inflate(&zs[i].host, (int)ARG(1));
    zs_out(i, next_in, avail_in, next_out, avail_out);
    c->eax = (uint32_t)result;
}
void I__deflate(CPU *c) {
    uint32_t guest = ARG(0);
    int i = zs_get(c, guest);
    uint32_t next_in = rd32(guest + ZS_NEXT_IN);
    uint32_t avail_in = rd32(guest + ZS_AVAIL_IN);
    uint32_t next_out = rd32(guest + ZS_NEXT_OUT);
    uint32_t avail_out = rd32(guest + ZS_AVAIL_OUT);
    zs_in(i);
    int result = deflate(&zs[i].host, (int)ARG(1));
    zs_out(i, next_in, avail_in, next_out, avail_out);
    c->eax = (uint32_t)result;
}
void I__inflateReset(CPU *c) {
    int i = zs_get(c, ARG(0));
    int result = inflateReset(&zs[i].host);
    wr32(ARG(0) + ZS_TOTAL_IN, 0);
    wr32(ARG(0) + ZS_TOTAL_OUT, 0);
    c->eax = (uint32_t)result;
}
static void zs_free(int i) {
    pthread_mutex_lock(&zs_lock);
    zs[i].used = 0;
    zs[i].guest = 0;
    pthread_mutex_unlock(&zs_lock);
}
void I__inflateEnd(CPU *c) {
    int i = zs_find(ARG(0));
    if (i < 0) {
        c->eax = (uint32_t)Z_STREAM_ERROR;
        return;
    }
    c->eax = (uint32_t)inflateEnd(&zs[i].host);
    zs_free(i);
}
void I__deflateEnd(CPU *c) {
    int i = zs_find(ARG(0));
    if (i < 0) {
        c->eax = (uint32_t)Z_STREAM_ERROR;
        return;
    }
    c->eax = (uint32_t)deflateEnd(&zs[i].host);
    zs_free(i);
}
void I__uncompress(CPU *c) {   // (dest, uLongf *destLen (32-bit), source, sourceLen)
    uLongf dest_len = rd32(ARG(1));
    int result = uncompress((Bytef *)G2H(ARG(0)), &dest_len, (const Bytef *)G2H(ARG(2)), (uLong)ARG(3));
    wr32(ARG(1), (uint32_t)dest_len);
    c->eax = (uint32_t)result;
}
void I__compress2(CPU *c) {   // (dest, uLongf *destLen, source, sourceLen, level)
    uLongf dest_len = rd32(ARG(1));
    int result = compress2((Bytef *)G2H(ARG(0)), &dest_len, (const Bytef *)G2H(ARG(2)), (uLong)ARG(3), (int)ARG(4));
    wr32(ARG(1), (uint32_t)dest_len);
    c->eax = (uint32_t)result;
}

// Debug: on SIGTERM / SIGUSR1, show where every guest thread is (current function + ebp call chain). Racy by nature.
CPU *rt_main_cpu;
// an ebp frame: the caller's ebp, then the return address
#define FRAME_SAVED_EBP 0
#define FRAME_RETURN 4
static void dump_one(const char *tag, CPU *c) {
    if (!c)
        return;
    fprintf(stderr, "[threads] %s: in %s (0x%x) esp=%x\n", tag, rt_func_name(c->fn), c->fn, c->esp);
    for (uint32_t frame = c->ebp, k = 0; frame > 0x1000 && frame < 0xF0000000u && k < 14;
         frame = rd32(frame + FRAME_SAVED_EBP), k++)
        fprintf(stderr, "            %s\n", rt_func_name(rd32(frame + FRAME_RETURN)));
}
void rt_dump_threads(void) {
    dump_one("main", rt_main_cpu);
    for (int i = 1; i < nthreads && i < 256; i++) {
        char tag[64];
        snprintf(tag, sizeof tag, "thread %d (start %s)", i + 1, rt_func_name(threads[i].start));
        dump_one(tag, threads[i].cpu);
    }
}

// ---- RT32_PROF=<seconds>: built-in sampling profiler ----
// A host thread reads every guest thread's current function (CPU.fn, set at each guest function entry) 1000x a
// second and prints, every <seconds>, the busiest threads with their top functions. A sample is counted as
// "[host GL]" when that thread is inside a generated GL wrapper. Note: CPU.fn is the most recently ENTERED
// function, so time after a callee returns is charged to that callee (approximate self time).
extern volatile CPU *gl_in_cpu;
extern volatile uint64_t gl_ticks_total;
#define PROF_SLOTS 8192
// RT32_PROF_FRAMES=1: attribute by stack frame (return address) instead of last-entered function
static int prof_frames;
typedef struct {
    uint32_t fn[PROF_SLOTS];
    uint32_t samples[PROF_SLOTS];
    uint32_t total;
    uint32_t gl;   // samples inside a generated GL wrapper
} ProfTab;
static ProfTab *prof[257];
static void prof_add(ProfTab *table, uint32_t fn) {
    uint32_t slot = (fn * 2654435761u) & (PROF_SLOTS - 1);
    for (int k = 0; k < 64; k++, slot = (slot + 1) & (PROF_SLOTS - 1)) {
        if (table->fn[slot] == fn) {
            table->samples[slot]++;
            return;
        }
        if (!table->fn[slot]) {
            table->fn[slot] = fn;
            table->samples[slot] = 1;
            return;
        }
    }
}
static void prof_report(int secs) {
    static uint64_t gl_last;
    HostTickLength tick_length = host_tick_length();
    uint64_t gl_now = gl_ticks_total;
    double gl_ms = (double)(gl_now - gl_last) * tick_length.numer / tick_length.denom / 1e6;
    gl_last = gl_now;
    fprintf(stderr, "[prof] ---- last %d s: %.0f ms inside host GL calls (%.1f%% of one core) ----\n", secs, gl_ms,
            gl_ms / (secs * 10.0));
    for (int i = 0; i < 257; i++) {
        ProfTab *table = prof[i];
        if (!table || !table->total)
            continue;
        // skip threads that spent > 97% in a single function (idle waiters)
        uint32_t best = 0;
        for (int k = 0; k < PROF_SLOTS; k++)
            if (table->samples[k] > best)
                best = table->samples[k];
        if (best * 100 > table->total * 97 && !table->gl) {
            memset(table, 0, sizeof *table);
            continue;
        }
        fprintf(stderr, "[prof] thread %d (%s): %u samples, %.1f%% in host GL\n", i + 1,
                i == 0 ? "main" : rt_func_name(threads[i].start), table->total, 100.0 * table->gl / table->total);
        for (int rank = 0; rank < 15; rank++) {
            int busiest = -1;
            uint32_t busiest_samples = 0;
            for (int k = 0; k < PROF_SLOTS; k++)
                if (table->samples[k] > busiest_samples) {
                    busiest_samples = table->samples[k];
                    busiest = k;
                }
            if (busiest < 0 || busiest_samples * 200 < table->total)
                break;
            fprintf(stderr, "[prof]     %5.1f%%  %s (0x%x)\n", 100.0 * busiest_samples / table->total,
                    table->fn[busiest] == 0xFFFFFFFEu ? "[host GL]"
                    : prof_frames                     ? "frame ret"
                                                      : rt_func_name(table->fn[busiest]),
                    table->fn[busiest]);
            table->samples[busiest] = 0;
        }
        memset(table, 0, sizeof *table);
    }
}
static void *prof_thread(void *arg) {
    int secs = (int)(intptr_t)arg;
    uint64_t ticks = 0;
    for (;;) {
        usleep(1000);
        for (int i = 0; i < nthreads && i < 256; i++) {
            CPU *c = i == 0 ? rt_main_cpu : threads[i].cpu;
            if (!c)
                continue;
            if (!prof[i])
                prof[i] = calloc(1, sizeof(ProfTab));
            ProfTab *table = prof[i];
            table->total++;
            if (gl_in_cpu == c) {
                table->gl++;
                prof_add(table, 0xFFFFFFFEu);
            }
            // key = return address of the current stack frame: the call site whose callee is running
            else if (prof_frames) {
                uint32_t ebp = c->ebp;
                prof_add(table, (ebp > 0x1000 && ebp < 0xF0000000u) ? rd32(ebp + FRAME_RETURN) : 0xFFFFFFFDu);
            } else
                prof_add(table, c->fn);
        }
        if (++ticks % (uint64_t)(secs * 1000) == 0)
            prof_report(secs);
    }
    return NULL;
}
void rt_prof_start(void) {
    const char *setting = getenv("RT32_PROF");
    if (!setting)
        return;
    int secs = atoi(setting);
    if (secs <= 0)
        secs = 10;
    prof_frames = getenv("RT32_PROF_FRAMES") != NULL;
    pthread_t thread;
    pthread_create(&thread, NULL, prof_thread, (void *)(intptr_t)secs);
    pthread_detach(thread);
    fprintf(stderr, "[prof] sampling profiler on, report every %d s\n", secs);
}

// Which guest thread a CPU belongs to (for fatal dumps)
void rt_thread_desc(CPU *c, char *buf, size_t size) {
    if (c == rt_main_cpu) {
        snprintf(buf, size, "main thread");
        return;
    }
    for (int i = 1; i < nthreads && i < 256; i++)
        if (threads[i].cpu == c) {
            snprintf(buf, size, "guest thread %d (start %s)", i + 1, rt_func_name(threads[i].start));
            return;
        }
    snprintf(buf, size, "unregistered CPU %p (callback/host-created?)", (void *)c);
}
