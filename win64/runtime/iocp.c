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

#define INVALID_HANDLE ~0ull
#define INFINITE 0xFFFFFFFFu
#define ERROR_INVALID_HANDLE 6
#define ERROR_INVALID_PARAMETER 87
#define ERROR_HANDLE_EOF 38
#define ERROR_GEN_FAILURE 31
#define WAIT_TIMEOUT 258
#define ERROR_ABANDONED_WAIT_0 735
#define STATUS_END_OF_FILE 0xC0000011u

#define OVERLAPPED_hEvent 24
#define OVERLAPPED_ENTRY_lpCompletionKey 0
#define OVERLAPPED_ENTRY_lpOverlapped 8
#define OVERLAPPED_ENTRY_Internal 16
#define OVERLAPPED_ENTRY_dwNumberOfBytesTransferred 24
#define OVERLAPPED_ENTRY_SIZE 32

#define INITIAL_QUEUE_CAPACITY 64
#define MAX_PACKETS_PER_CALL 64   // GetQueuedCompletionStatusEx takes at most this many at once

typedef struct {
    uint64_t key;
    uint64_t overlapped;
    uint32_t bytes;
    uint32_t status;
} Packet;

typedef struct {
    pthread_mutex_t mutex;
    pthread_cond_t packet_arrived;
    // ring buffer
    Packet *queue;
    size_t head;
    size_t count;
    size_t capacity;
    int closed;
} Port;

static void port_close(HObj *object) {
    Port *port = object->data;
    if (!port)
        return;
    // Windows wakes threads blocked on a closed port (ERROR_ABANDONED_WAIT_0). The Port itself is never freed: a
    // waiter may still hold it; ports are few and live as long as the game.
    pthread_mutex_lock(&port->mutex);
    port->closed = 1;
    pthread_cond_broadcast(&port->packet_arrived);
    pthread_mutex_unlock(&port->mutex);
    object->data = NULL;
}

static Port *port_of_handle(uint64_t handle) {
    h_lock();
    HObj *object = h_get(handle);
    Port *port = object && object->close == port_close ? object->data : NULL;
    h_unlock();
    return port;
}

static void push(Port *port, Packet packet) {
    pthread_mutex_lock(&port->mutex);
    if (port->count == port->capacity) {
        size_t capacity = port->capacity ? port->capacity * 2 : INITIAL_QUEUE_CAPACITY;
        Packet *queue = malloc(capacity * sizeof *queue);
        for (size_t i = 0; i < port->count; i++)
            queue[i] = port->queue[(port->head + i) % port->capacity];
        free(port->queue);
        port->queue = queue;
        port->head = 0;
        port->capacity = capacity;
    }
    port->queue[(port->head + port->count) % port->capacity] = packet;
    port->count++;
    pthread_cond_signal(&port->packet_arrived);
    pthread_mutex_unlock(&port->mutex);
}

// files.c: an overlapped operation on `file` finished (status: NTSTATUS, 0 = success)
void rt_iocp_complete(HObj *file, uint64_t overlapped, uint32_t status, uint64_t bytes) {
    if (!file || !file->iocp || (rd64(overlapped + OVERLAPPED_hEvent) & 1))
        return;
    Port *port = port_of_handle(file->iocp);
    if (port)
        push(port, (Packet){ file->iocp_key, overlapped, (uint32_t)bytes, status });
}

// Wait for up to `max` packets; returns how many were taken (0: timeout or closed, *closed tells which)
static size_t take(Port *port, Packet *out, size_t max, uint32_t timeout_ms, int *closed) {
    struct timespec deadline;
    if (timeout_ms != INFINITE) {
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += timeout_ms / 1000;
        deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
    }
    pthread_mutex_lock(&port->mutex);
    while (!port->count && !port->closed) {
        if (timeout_ms == 0)
            break;
        if (timeout_ms == INFINITE)
            pthread_cond_wait(&port->packet_arrived, &port->mutex);
        else if (pthread_cond_timedwait(&port->packet_arrived, &port->mutex, &deadline) == ETIMEDOUT)
            break;
    }
    size_t taken = 0;
    for (; taken < max && port->count; taken++) {
        out[taken] = port->queue[port->head];
        port->head = (port->head + 1) % port->capacity;
        port->count--;
    }
    *closed = port->closed;
    pthread_mutex_unlock(&port->mutex);
    return taken;
}

// CreateIoCompletionPort(file, existingPort, key, concurrentThreads) -> port
//   file == INVALID_HANDLE_VALUE: a new port (existingPort must be NULL)
//   otherwise: associate the file with existingPort (or a new port) under `key`
void I_kernel32_dll_CreateIoCompletionPort(CPU *c) {
    uint64_t file_handle = A0;
    uint64_t port_handle = A1;
    uint64_t key = A2;
    if (!port_handle) {
        HObj *object = h_alloc(HT_OTHER);
        Port *port = calloc(1, sizeof *port);
        pthread_mutex_init(&port->mutex, NULL);
        pthread_cond_init(&port->packet_arrived, NULL);
        object->data = port;
        object->close = port_close;
        port_handle = h_new(object);
    } else if (!port_of_handle(port_handle)) {
        set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
        return;
    }
    if (file_handle != INVALID_HANDLE) {
        h_lock();
        HObj *file = h_get(file_handle);
        if (file && file->type == HT_FILE) {
            file->iocp = port_handle;
            file->iocp_key = key;
        }
        h_unlock();
        if (!file || file->type != HT_FILE) {
            set_last_error(ERROR_INVALID_HANDLE);
            RET(0);
            return;
        }
    }
    RET(port_handle);
}

// The Win32 error GetQueuedCompletionStatus reports for a failed operation's NTSTATUS
static uint32_t error_of_status(uint32_t status) {
    return status == STATUS_END_OF_FILE ? ERROR_HANDLE_EOF : ERROR_GEN_FAILURE;
}

// GetQueuedCompletionStatus(port, *bytes, *key, **ovl, ms) -> BOOL
void I_kernel32_dll_GetQueuedCompletionStatus(CPU *c) {
    uint64_t bytes_out = A1;
    uint64_t key_out = A2;
    uint64_t overlapped_out = A3;
    uint32_t timeout_ms = (uint32_t)AN(4);
    Port *port = port_of_handle(A0);
    if (!port) {
        if (overlapped_out)
            wr64(overlapped_out, 0);
        set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
        return;
    }
    Packet packet;
    int closed;
    if (!take(port, &packet, 1, timeout_ms, &closed)) {
        if (overlapped_out)
            wr64(overlapped_out, 0);
        set_last_error(closed ? ERROR_ABANDONED_WAIT_0 : WAIT_TIMEOUT);
        RET(0);
        return;
    }
    if (bytes_out)
        wr32(bytes_out, packet.bytes);
    if (key_out)
        wr64(key_out, packet.key);
    if (overlapped_out)
        wr64(overlapped_out, packet.overlapped);
    if (packet.status) {
        // a failed operation: FALSE, *ovl set
        set_last_error(error_of_status(packet.status));
        RET(0);
        return;
    }
    RET(1);
}

// GetQueuedCompletionStatusEx(port, OVERLAPPED_ENTRY[], count, *removed, ms, alertable) -> BOOL
void I_kernel32_dll_GetQueuedCompletionStatusEx(CPU *c) {
    uint64_t entries = A1;
    uint64_t removed_out = A3;
    uint32_t count = (uint32_t)A2;
    uint32_t timeout_ms = (uint32_t)AN(4);
    Port *port = port_of_handle(A0);
    if (removed_out)
        wr32(removed_out, 0);
    if (!port) {
        set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
        return;
    }
    if (!count || !entries) {
        set_last_error(ERROR_INVALID_PARAMETER);
        RET(0);
        return;
    }
    Packet packets[MAX_PACKETS_PER_CALL];
    int closed;
    size_t taken =
        take(port, packets, count < MAX_PACKETS_PER_CALL ? count : MAX_PACKETS_PER_CALL, timeout_ms, &closed);
    if (!taken) {
        set_last_error(closed ? ERROR_ABANDONED_WAIT_0 : WAIT_TIMEOUT);
        RET(0);
        return;
    }
    for (size_t i = 0; i < taken; i++) {
        uint64_t entry = entries + OVERLAPPED_ENTRY_SIZE * i;
        wr64(entry + OVERLAPPED_ENTRY_lpCompletionKey, packets[i].key);
        wr64(entry + OVERLAPPED_ENTRY_lpOverlapped, packets[i].overlapped);
        wr64(entry + OVERLAPPED_ENTRY_Internal, packets[i].status);
        wr32(entry + OVERLAPPED_ENTRY_dwNumberOfBytesTransferred, packets[i].bytes);
    }
    if (removed_out)
        wr32(removed_out, (uint32_t)taken);
    RET(1);
}

// PostQueuedCompletionStatus(port, bytes, key, ovl) -> BOOL
void I_kernel32_dll_PostQueuedCompletionStatus(CPU *c) {
    Port *port = port_of_handle(A0);
    if (!port) {
        set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
        return;
    }
    push(port, (Packet){ A2, A3, (uint32_t)A1, 0 });
    RET(1);
}
