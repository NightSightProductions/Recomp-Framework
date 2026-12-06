// I/O completion ports (kernel32): CreateIoCompletionPort, GetQueuedCompletionStatus(Ex), PostQueuedCompletionStatus.
//
// Overlapped file I/O completes synchronously here (files.c), inside the ReadFile/WriteFile call that starts it. A
// file associated with a port gets a completion packet queued at that point, as Windows queues one for every overlapped
// operation on such a file (also when the call itself returns TRUE), unless the OVERLAPPED's hEvent has its low bit
// set. id Tech 7 runs its disk I/O this way: "Io Disk" issues reads, "Io Iocp" waits on the port for the packets.
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "rt.h"
#include "handles.h"

typedef struct { uint64_t key, ovl; uint32_t bytes, status; } Packet;
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    Packet *q; size_t head, n, cap;   // ring buffer
    int closed;
} Port;

static void port_close(HObj *o) {
    Port *p = o->data;
    if (!p) return;
    // Windows wakes threads blocked on a closed port (ERROR_ABANDONED_WAIT_0). The Port itself is never freed: a
    // waiter may still hold it; ports are few and live as long as the game.
    pthread_mutex_lock(&p->mu); p->closed = 1; pthread_cond_broadcast(&p->cv); pthread_mutex_unlock(&p->mu);
    o->data = NULL;
}

static Port *port_of(uint64_t h) {
    h_lock();
    HObj *o = h_get(h);
    Port *p = o && o->close == port_close ? o->data : NULL;
    h_unlock();
    return p;
}

static void push(Port *p, Packet k) {
    pthread_mutex_lock(&p->mu);
    if (p->n == p->cap) {
        size_t cap = p->cap ? p->cap * 2 : 64;
        Packet *q = malloc(cap * sizeof *q);
        for (size_t i = 0; i < p->n; i++) q[i] = p->q[(p->head + i) % p->cap];
        free(p->q); p->q = q; p->head = 0; p->cap = cap;
    }
    p->q[(p->head + p->n) % p->cap] = k; p->n++;
    pthread_cond_signal(&p->cv);
    pthread_mutex_unlock(&p->mu);
}

// files.c: an overlapped operation on file `o` finished (status: NTSTATUS, 0 = success)
void rt_iocp_complete(HObj *o, uint64_t ovl, uint32_t status, uint64_t bytes) {
    if (!o || !o->iocp || (rd64(ovl + 24) & 1)) return;
    Port *p = port_of(o->iocp);
    if (p) push(p, (Packet){o->iocp_key, ovl, (uint32_t)bytes, status});
}

// Wait for up to `max` packets; returns how many were taken (0: timeout or closed, *closed tells which)
static size_t take(Port *p, Packet *out, size_t max, uint32_t ms, int *closed) {
    struct timespec ts;
    if (ms != 0xFFFFFFFFu) {
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += ms / 1000; ts.tv_nsec += (long)(ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    }
    pthread_mutex_lock(&p->mu);
    while (!p->n && !p->closed) {
        if (ms == 0) break;
        if (ms == 0xFFFFFFFFu) pthread_cond_wait(&p->cv, &p->mu);
        else if (pthread_cond_timedwait(&p->cv, &p->mu, &ts) == ETIMEDOUT) break;
    }
    size_t k = 0;
    for (; k < max && p->n; k++) { out[k] = p->q[p->head]; p->head = (p->head + 1) % p->cap; p->n--; }
    *closed = p->closed;
    pthread_mutex_unlock(&p->mu);
    return k;
}

#define INVALID_HANDLE ~0ull
#define ERROR_INVALID_HANDLE 6
#define ERROR_INVALID_PARAMETER 87
#define ERROR_HANDLE_EOF 38
#define ERROR_GEN_FAILURE 31
#define WAIT_TIMEOUT 258
#define ERROR_ABANDONED_WAIT_0 735

// CreateIoCompletionPort(file, existingPort, key, concurrentThreads) -> port
//   file == INVALID_HANDLE_VALUE: a new port (existingPort must be NULL)
//   otherwise: associate the file with existingPort (or a new port) under `key`
void I_kernel32_dll_CreateIoCompletionPort(CPU *c) {
    uint64_t file = A0, port = A1, key = A2;
    if (!port) {
        HObj *o = h_alloc(HT_OTHER);
        Port *p = calloc(1, sizeof *p);
        pthread_mutex_init(&p->mu, NULL); pthread_cond_init(&p->cv, NULL);
        o->data = p; o->close = port_close;
        port = h_new(o);
    } else if (!port_of(port)) { set_last_error(ERROR_INVALID_HANDLE); RET(0); return; }
    if (file != INVALID_HANDLE) {
        h_lock();
        HObj *f = h_get(file);
        if (f && f->type == HT_FILE) { f->iocp = port; f->iocp_key = key; }
        h_unlock();
        if (!f || f->type != HT_FILE) { set_last_error(ERROR_INVALID_HANDLE); RET(0); return; }
    }
    RET(port);
}

static uint32_t err_of(uint32_t status) { return status == 0xC0000011u ? ERROR_HANDLE_EOF : ERROR_GEN_FAILURE; }

// GetQueuedCompletionStatus(port, *bytes, *key, **ovl, ms) -> BOOL
void I_kernel32_dll_GetQueuedCompletionStatus(CPU *c) {
    uint64_t pbytes = A1, pkey = A2, povl = A3; uint32_t ms = (uint32_t)AN(4);
    Port *p = port_of(A0);
    if (!p) { if (povl) wr64(povl, 0); set_last_error(ERROR_INVALID_HANDLE); RET(0); return; }
    Packet k; int closed;
    if (!take(p, &k, 1, ms, &closed)) {
        if (povl) wr64(povl, 0);
        set_last_error(closed ? ERROR_ABANDONED_WAIT_0 : WAIT_TIMEOUT); RET(0); return;
    }
    if (pbytes) wr32(pbytes, k.bytes);
    if (pkey) wr64(pkey, k.key);
    if (povl) wr64(povl, k.ovl);
    if (k.status) { set_last_error(err_of(k.status)); RET(0); return; }   // a failed operation: FALSE, *ovl set
    RET(1);
}

// GetQueuedCompletionStatusEx(port, OVERLAPPED_ENTRY[], count, *removed, ms, alertable) -> BOOL
// OVERLAPPED_ENTRY: lpCompletionKey +0, lpOverlapped +8, Internal +16, dwNumberOfBytesTransferred +24 (32 bytes)
void I_kernel32_dll_GetQueuedCompletionStatusEx(CPU *c) {
    uint64_t ents = A1, premoved = A3; uint32_t count = (uint32_t)A2, ms = (uint32_t)AN(4);
    Port *p = port_of(A0);
    if (premoved) wr32(premoved, 0);
    if (!p) { set_last_error(ERROR_INVALID_HANDLE); RET(0); return; }
    if (!count || !ents) { set_last_error(ERROR_INVALID_PARAMETER); RET(0); return; }
    Packet ks[64]; int closed;
    size_t n = take(p, ks, count < 64 ? count : 64, ms, &closed);
    if (!n) { set_last_error(closed ? ERROR_ABANDONED_WAIT_0 : WAIT_TIMEOUT); RET(0); return; }
    for (size_t i = 0; i < n; i++) {
        uint64_t e = ents + 32 * i;
        wr64(e, ks[i].key); wr64(e + 8, ks[i].ovl); wr64(e + 16, ks[i].status); wr32(e + 24, ks[i].bytes);
    }
    if (premoved) wr32(premoved, (uint32_t)n);
    RET(1);
}

// PostQueuedCompletionStatus(port, bytes, key, ovl) -> BOOL
void I_kernel32_dll_PostQueuedCompletionStatus(CPU *c) {
    Port *p = port_of(A0);
    if (!p) { set_last_error(ERROR_INVALID_HANDLE); RET(0); return; }
    push(p, (Packet){A2, A3, (uint32_t)A1, 0});
    RET(1);
}
