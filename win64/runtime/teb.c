// Windows thread/process environment blocks for guest threads (reached through gs:).
#include "rt.h"
#include <pthread.h>
#include <sys/mman.h>

// TEB offsets (x64)
#define TEB_STACK_BASE 0x08
#define TEB_STACK_LIMIT 0x10
#define TEB_SELF 0x30
#define TEB_PID 0x40
#define TEB_TID 0x48
#define TEB_TLSPTR 0x58   // ThreadLocalStoragePointer: per-module static TLS blocks
#define TEB_PEB 0x60
#define TEB_LASTERROR 0x68
#define TEB_TLSSLOTS 0x1480   // TlsAlloc slots 0..63
#define TEB_TLSEXPANSION 0x1780   // TlsExpansionSlots: a pointer to the array of slots 64..1087
#define TEB_SIZE 0x2000
#define TEB_TLS_SLOT_COUNT 64

// PEB offsets (x64)
#define PEB_IMAGE_BASE 0x10   // ImageBaseAddress
#define PEB_PROCESS_PARAMETERS 0x20   // RTL_USER_PROCESS_PARAMETERS *
#define PEB_PROCESS_HEAP 0x30
#define PEB_SIZE 0x1000
// RTL_USER_PROCESS_PARAMETERS (x64): MaximumLength +0, Length +4, Flags +8, then the process's paths and handles.
// The C runtime reads Flags when a thread starts (bit 31: a packaged app, which this never is); the rest is zero.
#define PROCESS_PARAMETERS_SIZE 0x1000
#define PROCESS_PARAMETERS_MAXIMUM_LENGTH 0x0
#define PROCESS_PARAMETERS_LENGTH 0x4
#define PROCESS_PARAMETERS_FLAGS 0x8
#define PROCESS_PARAMETERS_NORMALIZED 0x1   // its pointers are addresses, as in every running process

// what the guest sees as its process ID; thread IDs count up from FIRST_THREAD_ID in steps of 4, as on Windows
#define PROCESS_ID 0x1000
#define FIRST_THREAD_ID 0x100
#define TLS_OUT_OF_INDEXES 0xFFFFFFFFu
#define CURRENT_PROCESS_HANDLE (~0ull)   // the pseudo-handles GetCurrentProcess and GetCurrentThread return
#define CURRENT_THREAD_HANDLE (~1ull)

static uint8_t *peb;
static __thread CPU *current_cpu;
static uint32_t next_thread_id = FIRST_THREAD_ID;
#define TLS_MODULES 64   // entries of each thread's ThreadLocalStoragePointer array
#define TLS_BLOCK_SPARE 64   // zeroed bytes allocated past the end of each thread's copy of a TLS block
static pthread_mutex_t modtls_mu = PTHREAD_MUTEX_INITIALIZER;
static void tls_add_thread(uint64_t *tls_array);

CPU *rt_cur(void) {
    return current_cpu;
}
void rt_set_cur(CPU *c) {
    current_cpu = c;
}
uint32_t rt_thread_id(void) {
    return current_cpu ? rd32(current_cpu->gsbase + TEB_TID) : 0;
}

void set_last_error(uint32_t error) {
    if (current_cpu)
        wr32(current_cpu->gsbase + TEB_LASTERROR, error);
}
uint32_t get_last_error(void) {
    return current_cpu ? rd32(current_cpu->gsbase + TEB_LASTERROR) : 0;
}

uint64_t g_process_heap;   // set by the kernel32 layer

void teb_init(CPU *c) {
    if (!peb) {
        peb = calloc(1, PEB_SIZE);
        wr64(G(peb) + PEB_IMAGE_BASE, gimage_base);
        uint8_t *parameters = calloc(1, PROCESS_PARAMETERS_SIZE);
        wr32(G(parameters) + PROCESS_PARAMETERS_MAXIMUM_LENGTH, PROCESS_PARAMETERS_SIZE);
        wr32(G(parameters) + PROCESS_PARAMETERS_LENGTH, PROCESS_PARAMETERS_SIZE);
        wr32(G(parameters) + PROCESS_PARAMETERS_FLAGS, PROCESS_PARAMETERS_NORMALIZED);
        wr64(G(peb) + PEB_PROCESS_PARAMETERS, G(parameters));
    }
    wr64(G(peb) + PEB_PROCESS_HEAP, g_process_heap);
    uint8_t *teb_memory = calloc(1, TEB_SIZE);
    uint64_t teb = G(teb_memory);
    c->gsbase = teb;
    wr64(teb + TEB_SELF, teb);
    wr64(teb + TEB_STACK_BASE, c->stack_hi);
    wr64(teb + TEB_STACK_LIMIT, c->stack_lo);
    wr64(teb + TEB_PEB, G(peb));
    wr64(teb + TEB_PID, PROCESS_ID);
    wr64(teb + TEB_TID, __atomic_fetch_add(&next_thread_id, 4, __ATOMIC_SEQ_CST));
    // static TLS (.tls template): the exe is module index 0; translated DLLs get 1, 2, ... when they load
    uint64_t template_size = gtls_end - gtls_start;
    uint8_t *block = calloc(1, template_size + TLS_BLOCK_SPARE);
    if (template_size)
        memcpy(block, PTR(gtls_start), template_size);
    uint64_t *tls_array = calloc(TLS_MODULES, sizeof(uint64_t));
    tls_array[0] = G(block);
    wr64(teb + TEB_TLSPTR, G(tls_array));
    if (gtls_index)
        wr32(gtls_index, 0);
    tls_add_thread(tls_array);
}

// ---------------- static TLS of translated DLLs ----------------
// The Windows loader gives each module with a .tls directory an index (written to its _tls_index) and puts a
// copy of its template in ThreadLocalStoragePointer[index] of every thread, including threads that already
// exist when the DLL is loaded. MSVC's thread-safe statics depend on it: their per-thread epoch lives there.
typedef struct {
    const GModule *module;
    uint64_t start;   // the template
    uint64_t end;
    uint64_t index;   // guest address of the module's _tls_index
    uint32_t zero_fill;   // bytes after the template that start zeroed
    uint32_t slot;   // its ThreadLocalStoragePointer index once loaded; 0 before
} ModTls;
#define MAX_REGISTERED_TLS_MODULES 32
static ModTls modtls[MAX_REGISTERED_TLS_MODULES];
static int modtls_count;
static uint64_t **thread_tls_arrays;   // every thread's ThreadLocalStoragePointer array
static int thread_tls_array_count;
static int thread_tls_array_capacity;
static uint32_t next_tls_slot = 1;
// a new thread's copy of a module's TLS template
static uint64_t tls_block(const ModTls *tls) {
    uint64_t template_size = tls->end - tls->start;
    uint8_t *block = calloc(1, template_size + tls->zero_fill + TLS_BLOCK_SPARE);
    if (template_size)
        memcpy(block, PTR(tls->start), template_size);
    return G(block);
}
static void tls_add_thread(uint64_t *tls_array) {
    pthread_mutex_lock(&modtls_mu);
    for (int i = 0; i < modtls_count; i++)
        if (modtls[i].slot)
            tls_array[modtls[i].slot] = tls_block(&modtls[i]);
    if (thread_tls_array_count == thread_tls_array_capacity) {
        thread_tls_array_capacity = thread_tls_array_capacity ? thread_tls_array_capacity * 2 : 256;
        thread_tls_arrays = realloc(thread_tls_arrays, (size_t)thread_tls_array_capacity * sizeof *thread_tls_arrays);
    }
    thread_tls_arrays[thread_tls_array_count++] = tls_array;
    pthread_mutex_unlock(&modtls_mu);
}
// called at startup by the module's generated tables.c
void rt_register_module_tls(const GModule *module, uint64_t start, uint64_t end, uint64_t index,
                            uint32_t zero_fill) {
    pthread_mutex_lock(&modtls_mu);
    if (modtls_count < MAX_REGISTERED_TLS_MODULES)
        modtls[modtls_count++] = (ModTls){ module, start, end, index, zero_fill, 0 };
    pthread_mutex_unlock(&modtls_mu);
}
// called by the loader once the module image is mapped and relocated, before its DllMain
void rt_module_tls_attach(const GModule *module) {
    pthread_mutex_lock(&modtls_mu);
    for (int i = 0; i < modtls_count; i++) {
        ModTls *tls = &modtls[i];
        if (tls->module != module || tls->slot)
            continue;
        if (next_tls_slot >= TLS_MODULES) {
            rt_log("[rt] %s: out of TLS module slots\n", module->name);
            break;
        }
        tls->slot = next_tls_slot++;
        wr32(tls->index, tls->slot);
        for (int k = 0; k < thread_tls_array_count; k++)
            thread_tls_arrays[k][tls->slot] = tls_block(tls);
        rt_log("[rt] %s: TLS index %u (%llu bytes, %d threads)\n", module->name, tls->slot,
               (unsigned long long)(tls->end - tls->start), thread_tls_array_count);
    }
    pthread_mutex_unlock(&modtls_mu);
}

// TlsAlloc / TlsGetValue / TlsSetValue: slots 0..63 live in each TEB, slots 64..1087 in an array the TEB points to
// (TlsExpansionSlots), made for a thread when it first sets one. A game with many DLLs that each carry a static CRT
// (one FLS slot apiece) runs past the first 64.
#define TLS_EXPANSION 1024
static uint64_t tls_used[1 + TLS_EXPANSION / 64];   // bitmap of the slots, 64 to a word
static pthread_mutex_t tls_mu = PTHREAD_MUTEX_INITIALIZER;
void I_kernel32_dll_TlsAlloc(CPU *c) {
    pthread_mutex_lock(&tls_mu);
    for (int slot = 0; slot < TEB_TLS_SLOT_COUNT + TLS_EXPANSION; slot++)
        if (!(tls_used[slot / 64] >> (slot % 64) & 1)) {
            tls_used[slot / 64] |= 1ull << (slot % 64);
            pthread_mutex_unlock(&tls_mu);
            RET(slot);
            return;
        }
    pthread_mutex_unlock(&tls_mu);
    RET(TLS_OUT_OF_INDEXES);
}
void I_kernel32_dll_TlsFree(CPU *c) {
    uint32_t slot = (uint32_t)A0;
    pthread_mutex_lock(&tls_mu);
    if (slot < TEB_TLS_SLOT_COUNT + TLS_EXPANSION)
        tls_used[slot / 64] &= ~(1ull << (slot % 64));
    pthread_mutex_unlock(&tls_mu);
    RET(1);
}
void I_kernel32_dll_TlsGetValue(CPU *c) {
    uint32_t slot = (uint32_t)A0;
    set_last_error(0);
    if (slot < TEB_TLS_SLOT_COUNT) {
        RET(rd64(c->gsbase + TEB_TLSSLOTS + 8 * slot));
        return;
    }
    uint64_t expansion = rd64(c->gsbase + TEB_TLSEXPANSION);
    int in_expansion = slot < TEB_TLS_SLOT_COUNT + TLS_EXPANSION;
    RET(expansion && in_expansion ? rd64(expansion + 8 * (slot - TEB_TLS_SLOT_COUNT)) : 0);
}
void I_kernel32_dll_TlsSetValue(CPU *c) {
    uint32_t slot = (uint32_t)A0;
    if (slot < TEB_TLS_SLOT_COUNT) {
        wr64(c->gsbase + TEB_TLSSLOTS + 8 * slot, A1);
        RET(1);
        return;
    }
    if (slot >= TEB_TLS_SLOT_COUNT + TLS_EXPANSION) {
        RET(0);
        return;
    }
    uint64_t expansion = rd64(c->gsbase + TEB_TLSEXPANSION);
    if (!expansion) {   // this thread's first slot past 63
        expansion = (uint64_t)(uintptr_t)calloc(TLS_EXPANSION, 8);
        wr64(c->gsbase + TEB_TLSEXPANSION, expansion);
    }
    wr64(expansion + 8 * (slot - TEB_TLS_SLOT_COUNT), A1);
    RET(1);
}
void I_kernel32_dll_GetLastError(CPU *c) {
    RET(get_last_error());
}
void I_kernel32_dll_SetLastError(CPU *c) {
    set_last_error((uint32_t)A0);
}
void I_kernel32_dll_GetCurrentThreadId(CPU *c) {
    RET(rd32(c->gsbase + TEB_TID));
}
void I_kernel32_dll_GetCurrentProcessId(CPU *c) {
    RET(PROCESS_ID);
}
void I_kernel32_dll_GetCurrentProcess(CPU *c) {
    RET(CURRENT_PROCESS_HANDLE);
}
void I_kernel32_dll_GetCurrentThread(CPU *c) {
    RET(CURRENT_THREAD_HANDLE);
}
