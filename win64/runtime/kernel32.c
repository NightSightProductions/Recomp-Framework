#include <stdatomic.h>
// kernel32: process/startup, memory, strings, time, synchronization basics.
#include "rt.h"
#include "game.h"
#include <pthread.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "host/time.h"
#include <malloc/malloc.h>
#include <sched.h>
#include <errno.h>

#define ERROR_ACCESS_DENIED 5
#define ERROR_INVALID_HANDLE 6
#define ERROR_NOT_ENOUGH_MEMORY 8
#define ERROR_INVALID_PARAMETER 87
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_ALREADY_EXISTS 183
#define ERROR_INVALID_ADDRESS 487
#define INFINITE 0xFFFFFFFFu
#define INVALID_HANDLE_VALUE ~0ull
#define CURRENT_PROCESS_HANDLE ~0ull   // GetCurrentProcess()'s pseudo-handle, -1
#define CURRENT_THREAD_HANDLE ~1ull   // GetCurrentThread()'s, -2
// the Windows version reported: Windows 10 22H2
#define WINDOWS_MAJOR 10
#define WINDOWS_MINOR 0
#define WINDOWS_BUILD 19045
#define VER_PLATFORM_WIN32_NT 2

extern uint64_t g_process_heap;
static uint16_t *g_cmdline_w;
static char *g_cmdline_a;

// ---------------- UTF-16 helpers ----------------
size_t w16len(const uint16_t *w16) {
    size_t length = 0;
    if (w16)
        while (w16[length])
            length++;
    return length;
}
char *w16_to_utf8(const uint16_t *w16) {
    size_t length = w16len(w16);
    char *out = malloc(length * 3 + 1);
    char *cursor = out;
    for (size_t i = 0; i < length; i++) {
        uint32_t code_point = w16[i];
        if (code_point >= 0xD800 && code_point < 0xDC00 && i + 1 < length) {
            code_point = 0x10000 + ((code_point - 0xD800) << 10) + (w16[i + 1] - 0xDC00);
            i++;
        }
        if (code_point < 0x80)
            *cursor++ = (char)code_point;
        else if (code_point < 0x800) {
            *cursor++ = (char)(0xC0 | code_point >> 6);
            *cursor++ = (char)(0x80 | (code_point & 63));
        } else if (code_point < 0x10000) {
            *cursor++ = (char)(0xE0 | code_point >> 12);
            *cursor++ = (char)(0x80 | (code_point >> 6 & 63));
            *cursor++ = (char)(0x80 | (code_point & 63));
        } else {
            *cursor++ = (char)(0xF0 | code_point >> 18);
            *cursor++ = (char)(0x80 | (code_point >> 12 & 63));
            *cursor++ = (char)(0x80 | (code_point >> 6 & 63));
            *cursor++ = (char)(0x80 | (code_point & 63));
        }
    }
    *cursor = 0;
    return out;
}
uint16_t *utf8_to_w16(const char *utf8) {
    size_t length = strlen(utf8);
    uint16_t *out = malloc((length + 1) * 2);
    uint16_t *cursor = out;
    const unsigned char *in = (const unsigned char *)utf8;
    while (*in) {
        uint32_t code_point;
        if (*in < 0x80)
            code_point = *in++;
        else if ((*in & 0xE0) == 0xC0) {
            code_point = (*in & 31) << 6 | (in[1] & 63);
            in += 2;
        } else if ((*in & 0xF0) == 0xE0) {
            code_point = (*in & 15) << 12 | (in[1] & 63) << 6 | (in[2] & 63);
            in += 3;
        } else {
            code_point = (*in & 7) << 18 | (in[1] & 63) << 12 | (in[2] & 63) << 6 | (in[3] & 63);
            in += 4;
        }
        if (code_point >= 0x10000) {
            code_point -= 0x10000;
            *cursor++ = (uint16_t)(0xD800 + (code_point >> 10));
            *cursor++ = (uint16_t)(0xDC00 + (code_point & 1023));
        } else
            *cursor++ = (uint16_t)code_point;
    }
    *cursor = 0;
    return out;
}

// ---------------- startup ----------------
void win32_init(int argc, char **argv) {
    char buf[4096];
    snprintf(buf, sizeof buf, "%s", rt_game.exe);
    for (int i = 1; i < argc; i++) {
        strlcat(buf, " ", sizeof buf);
        strlcat(buf, argv[i], sizeof buf);
    }
    g_cmdline_a = strdup(buf);
    g_cmdline_w = utf8_to_w16(buf);
    g_process_heap = 0x4845415000000001ull;   // pseudo handle; HeapAlloc ignores it
}
void I_kernel32_dll_GetCommandLineA(CPU *c) {
    RET(G(g_cmdline_a));
}
void I_kernel32_dll_GetCommandLineW(CPU *c) {
    RET(G(g_cmdline_w));
}
#define STARTUPINFOW_SIZE 104
void I_kernel32_dll_GetStartupInfoW(CPU *c) {
    memset(PTR(A0), 0, STARTUPINFOW_SIZE);
    wr32(A0, STARTUPINFOW_SIZE);   // cb
}
void I_kernel32_dll_IsDebuggerPresent(CPU *c) {
    RET(0);
}
// the features reported; others, PF_FASTFAIL_AVAILABLE (23) among them, are not
#define PF_MMX_INSTRUCTIONS_AVAILABLE 3
#define PF_XMMI_INSTRUCTIONS_AVAILABLE 6
#define PF_RDTSC_INSTRUCTION_AVAILABLE 8
#define PF_XMMI64_INSTRUCTIONS_AVAILABLE 10
#define PF_NX_ENABLED 12
#define PF_SSE3_INSTRUCTIONS_AVAILABLE 13
void I_kernel32_dll_IsProcessorFeaturePresent(CPU *c) {
    uint32_t feature = (uint32_t)A0;
    RET(feature == PF_XMMI_INSTRUCTIONS_AVAILABLE || feature == PF_XMMI64_INSTRUCTIONS_AVAILABLE ||
        feature == PF_SSE3_INSTRUCTIONS_AVAILABLE || feature == PF_MMX_INSTRUCTIONS_AVAILABLE ||
        feature == PF_RDTSC_INSTRUCTION_AVAILABLE || feature == PF_NX_ENABLED);
}
void I_kernel32_dll_SetUnhandledExceptionFilter(CPU *c) {
    RET(0);
}
void I_kernel32_dll_UnhandledExceptionFilter(CPU *c) {
    RET(0);
}
void I_kernel32_dll_ExitProcess(CPU *c) {
    rt_log("[win32] ExitProcess(%u)\n", (unsigned)A0);
    exit((int)A0);
}
void I_kernel32_dll_TerminateProcess(CPU *c) {
    rt_log("[win32] TerminateProcess(0x%x) on thread %u\n", (unsigned)A1, rt_thread_id());
    if ((uint32_t)A1 >= 0xC0000000u)
        rt_backtrace(c);   // NTSTATUS error: e.g. 0xC0000409 = /GS cookie or __fastfail
    exit((int)A1);
}
// OSVERSIONINFO: dwOSVersionInfoSize, dwMajorVersion, dwMinorVersion, dwBuildNumber, dwPlatformId, ...
#define OSVERSIONINFO_MAJOR 4
#define OSVERSIONINFO_MINOR 8
#define OSVERSIONINFO_BUILD 12
#define OSVERSIONINFO_PLATFORM 16
void I_kernel32_dll_GetVersionExA(CPU *c) {
    wr32(A0 + OSVERSIONINFO_MAJOR, WINDOWS_MAJOR);
    wr32(A0 + OSVERSIONINFO_MINOR, WINDOWS_MINOR);
    wr32(A0 + OSVERSIONINFO_BUILD, WINDOWS_BUILD);
    wr32(A0 + OSVERSIONINFO_PLATFORM, VER_PLATFORM_WIN32_NT);
    RET(1);
}
void I_kernel32_dll_GetVersionExW(CPU *c) {
    wr32(A0 + OSVERSIONINFO_MAJOR, WINDOWS_MAJOR);
    wr32(A0 + OSVERSIONINFO_MINOR, WINDOWS_MINOR);
    wr32(A0 + OSVERSIONINFO_BUILD, WINDOWS_BUILD);
    wr32(A0 + OSVERSIONINFO_PLATFORM, VER_PLATFORM_WIN32_NT);
    RET(1);
}

// ---------------- time ----------------
// FILETIME: 100 ns units since 1601, 11644473600 s before the Unix epoch
static uint64_t filetime_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return ((uint64_t)ts.tv_sec + 11644473600ull) * 10000000ull + (uint64_t)ts.tv_nsec / 100;
}
void I_kernel32_dll_GetSystemTimeAsFileTime(CPU *c) {
    wr64(A0, filetime_now());
}
void I_kernel32_dll_GetSystemTimePreciseAsFileTime(CPU *c) {
    wr64(A0, filetime_now());
}
void I_kernel32_dll_QueryPerformanceFrequency(CPU *c) {
    wr64(A0, 1000000000ull);
    RET(1);
}
void I_kernel32_dll_QueryPerformanceCounter(CPU *c) {
    wr64(A0, host_uptime_ns());
    RET(1);
}
void I_kernel32_dll_GetTickCount(CPU *c) {
    RET((uint32_t)(host_uptime_ns() / 1000000));
}
void I_kernel32_dll_GetTickCount64(CPU *c) {
    RET(host_uptime_ns() / 1000000);
}
static void long_sleep_note(CPU *c, uint32_t ms) {
    if (ms <= 1000)
        return;
    rt_log("[win32] Sleep(%u ms) on thread %u\n", ms, rt_thread_id());
    rt_backtrace(c);
}
// usleep takes at most ~4295 s per call and the multiplication overflows past 4294 ms: sleep in nanoseconds
static void sleep_ms(uint32_t ms) {
    if (ms == INFINITE) {
        for (;;)
            pause();
    }
    struct timespec remaining = { ms / 1000, (long)(ms % 1000) * 1000000 };
    while (nanosleep(&remaining, &remaining) && errno == EINTR) {
    }
}
void I_kernel32_dll_Sleep(CPU *c) {
    uint32_t ms = (uint32_t)A0;
    long_sleep_note(c, ms);
    if (ms)
        sleep_ms(ms);
    else
        sched_yield();
}
void I_kernel32_dll_SleepEx(CPU *c) {
    uint32_t ms = (uint32_t)A0;
    long_sleep_note(c, ms);
    if (ms)
        sleep_ms(ms);
    else
        sched_yield();
    RET(0);
}
// The engine waits for frame/job completion in `while (flag) SwitchToThread();` loops. Yielding in a tight
// loop keeps a core busy (and on Apple Silicon competes with the job workers for performance cores), so once a
// thread has yielded many times in a row within microseconds it naps briefly instead: at most ~20 us of extra
// wake-up latency, and the core is free meanwhile. RT_SPIN_YIELD=1 restores plain yielding.
void I_kernel32_dll_SwitchToThread(CPU *c) {
    static int plain_yield = -1;
    if (plain_yield < 0)
        plain_yield = getenv("RT_SPIN_YIELD") != NULL;
    static __thread uint64_t last_ns;
    static __thread uint32_t calls_in_a_row;
    uint64_t now = host_uptime_ns();
    calls_in_a_row =
        now - last_ns < 50000 ? calls_in_a_row + 1 : 0;   // consecutive calls less than 50 us apart: a wait loop
    last_ns = now;
    static int log_stats = -1;
    // RT_YIELD_STATS=1: log how many yields there were, and how many slept as part of a wait loop
    if (log_stats < 0)
        log_stats = getenv("RT_YIELD_STATS") != NULL;
    if (log_stats) {
        static _Atomic uint64_t calls;
        static _Atomic uint64_t naps;
        calls++;
        if (calls_in_a_row > 64)
            naps++;
        if (calls % 200000 == 0)
            rt_log("[yield] %llu calls, %llu naps\n", (unsigned long long)calls, (unsigned long long)naps);
    }
    if (!plain_yield && calls_in_a_row > 64) {
        struct timespec nap = { 0, 20000 };
        nanosleep(&nap, NULL);
    } else
        sched_yield();
    RET(1);
}

// ---------------- heap: process heap maps to malloc (guest pointers are host pointers) ----------------
// Each block carries a 16-byte header with the size the program asked for: HeapSize (and the CRT's _msize)
// must return exactly that, not malloc's rounded-up size, or code that derives an element count from it
// walks into uninitialized memory. The header keeps the block 16-byte aligned, as Windows heaps are.
#define HEAP_ZERO_MEMORY 0x08
#define HEAP_REALLOC_IN_PLACE_ONLY 0x10
#define HEAP_HEADER_SIZE 16
#define HEAP_BLOCK_MAGIC 0x48454150424c4b31ull   // "HEAPBLK1"
static void *heap_block_init(void *raw, size_t size) {
    uint64_t *header = raw;
    header[0] = size;
    header[1] = HEAP_BLOCK_MAGIC;
    return (char *)raw + HEAP_HEADER_SIZE;
}
static uint64_t *heap_block_header(void *block) {
    uint64_t *header = (uint64_t *)((char *)block - HEAP_HEADER_SIZE);
    return header[1] == HEAP_BLOCK_MAGIC ? header : NULL;
}
void *rt_heap_alloc(size_t size, int zero) {
    void *raw = zero ? calloc(1, size + HEAP_HEADER_SIZE) : malloc(size + HEAP_HEADER_SIZE);
    return raw ? heap_block_init(raw, size) : NULL;
}
void rt_heap_free(void *block) {
    if (!block)
        return;
    uint64_t *header = heap_block_header(block);
    if (header) {
        header[1] = 0;
        free(header);
    } else
        free(block);   // a block not made here (runtime-allocated buffers)
}
size_t rt_heap_size(void *block) {
    uint64_t *header = heap_block_header(block);
    return header ? header[0] : malloc_size(block);
}
void *rt_heap_realloc(void *old, size_t size, int zero) {
    if (!old)
        return rt_heap_alloc(size, zero);
    uint64_t *header = heap_block_header(old);
    if (!header)
        return realloc(old, size ? size : 1);
    size_t old_size = header[0];
    size_t capacity = malloc_size(header) - HEAP_HEADER_SIZE;
    if (size <= capacity) {
        if (zero && size > old_size)
            memset((char *)old + old_size, 0, size - old_size);
        header[0] = size;
        return old;
    }
    void *raw = realloc(header, size + HEAP_HEADER_SIZE);
    if (!raw)
        return NULL;
    if (zero && size > old_size)
        memset((char *)raw + HEAP_HEADER_SIZE + old_size, 0, size - old_size);
    return heap_block_init(raw, size);
}
void I_kernel32_dll_GetProcessHeap(CPU *c) {
    RET(g_process_heap);
}
// Every heap is the one allocator underneath (HeapAlloc ignores its handle), but each HeapCreate gets a handle of its
// own: engines tell their heaps apart by handle. id Tech 7 compares the current allocation scope's heap with its map
// and persistent heaps to decide how long registered names live; with one shared handle every name looked map-scoped
// and the first map change purged the joint-name registry under the models still using it.
void I_kernel32_dll_HeapCreate(CPU *c) {
    static _Atomic uint64_t heap_count = 1;
    RET(g_process_heap + 0x100 * ++heap_count);   // 'HEAP' tag kept; never equal to the process heap
}
void I_kernel32_dll_HeapDestroy(CPU *c) {
    RET(1);
}
void I_kernel32_dll_HeapAlloc(CPU *c) {
    RET(G(rt_heap_alloc(A2, (A1 & HEAP_ZERO_MEMORY) != 0)));
}
void I_kernel32_dll_HeapReAlloc(CPU *c) {
    void *old = PTR(A2);
    size_t size = A3;
    uint32_t flags = (uint32_t)A1;
    if (!old) {
        RET(G(rt_heap_alloc(size, (flags & HEAP_ZERO_MEMORY) != 0)));
        return;
    }
    uint64_t *header = heap_block_header(old);
    if (!header) {
        RET(G(realloc(old, size ? size : 1)));
        return;
    }
    size_t old_size = header[0];
    size_t capacity = malloc_size(header) - HEAP_HEADER_SIZE;
    if (size <= capacity) {   // fits in the block: in place, as Windows would
        if ((flags & HEAP_ZERO_MEMORY) && size > old_size)
            memset((char *)old + old_size, 0, size - old_size);
        header[0] = size;
        RET(G(old));
        return;
    }
    if (flags & HEAP_REALLOC_IN_PLACE_ONLY) {   // must not move: fail
        set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        RET(0);
        return;
    }
    void *raw = realloc(header, size + HEAP_HEADER_SIZE);
    if (!raw) {
        RET(0);
        return;
    }
    if ((flags & HEAP_ZERO_MEMORY) && size > old_size)
        memset((char *)raw + HEAP_HEADER_SIZE + old_size, 0, size - old_size);
    RET(G(heap_block_init(raw, size)));
}
void I_kernel32_dll_HeapFree(CPU *c) {
    rt_heap_free(PTR(A2));
    RET(1);
}
void I_kernel32_dll_HeapSize(CPU *c) {
    if (!A2) {
        RET(~0ull);
        return;
    }
    uint64_t *header = heap_block_header(PTR(A2));
    RET(header ? header[0] : malloc_size(PTR(A2)));
}
void I_kernel32_dll_HeapValidate(CPU *c) {
    RET(1);
}
void I_kernel32_dll_HeapSetInformation(CPU *c) {
    RET(1);
}
void I_kernel32_dll_LocalFree(CPU *c) {
    rt_heap_free(PTR(A0));
    RET(0);
}
void I_kernel32_dll_GlobalFree(CPU *c) {
    rt_heap_free(PTR(A0));
    RET(0);
}
#define LMEM_ZEROINIT 0x40   // and GMEM_ZEROINIT
void I_kernel32_dll_LocalAlloc(CPU *c) {
    RET(G(rt_heap_alloc(A1, (A0 & LMEM_ZEROINIT) != 0)));
}
void I_kernel32_dll_GlobalAlloc(CPU *c) {
    RET(G(rt_heap_alloc(A1, (A0 & LMEM_ZEROINIT) != 0)));
}

// ---------------- virtual memory ----------------
// Reservations are tracked so release frees all of one and VirtualQuery can describe it. Memory is always
// readable/writable once reserved (committing is free); decommitting maps fresh zero pages over the range,
// because Windows hands out zeroed pages when they are committed again and allocators rely on that.
#define MEM_COMMIT 0x1000
#define MEM_RESERVE 0x2000
#define MEM_DECOMMIT 0x4000
#define MEM_RELEASE 0x8000
#define MEM_PRIVATE 0x20000
#define MEM_IMAGE 0x1000000
#define PAGE_READWRITE 4
typedef struct {
    uint64_t base;
    uint64_t size;
} Region;
static Region regions[65536];
static int region_count;
static pthread_mutex_t regions_mutex = PTHREAD_MUTEX_INITIALIZER;
static Region *region_of(uint64_t address) {
    for (int i = 0; i < region_count; i++)
        if (address >= regions[i].base && address < regions[i].base + regions[i].size)
            return &regions[i];
    return NULL;
}
void I_kernel32_dll_VirtualAlloc(CPU *c) {
    uint64_t addr = A0;
    uint64_t size = (A1 + 0xFFF) & ~0xFFFull;
    uint32_t type = (uint32_t)A2;
    if (addr && !(type & MEM_RESERVE)) {   // commit inside an earlier reservation: already readable/writable
        RET(addr & ~0xFFFull);
        return;
    }
    if (addr)
        addr &= ~0xFFFFull;   // reservations start on the 64 KB allocation granularity
    void *mapping;
    if (addr)
        mapping = mmap(PTR(addr), size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    else {   // Windows reservations are 64 KB aligned, and allocators rely on it (UE4's FMallocBinned2 finds a
        // block's header by masking its address to 64 KB); mmap only aligns to the 16 KB page, so over-map and trim
        size_t mapped_size = size + 0x10000;
        size_t page_size = (size_t)getpagesize();
        char *raw = mmap(NULL, mapped_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (raw == MAP_FAILED)
            mapping = MAP_FAILED;
        else {
            uint64_t mapped_start = G(raw);
            uint64_t aligned = (mapped_start + 0xFFFF) & ~0xFFFFull;
            uint64_t mapped_end = mapped_start + mapped_size;
            uint64_t aligned_end = (aligned + size + page_size - 1) & ~(uint64_t)(page_size - 1);
            if (aligned > mapped_start)
                munmap(raw, aligned - mapped_start);
            if (mapped_end > aligned_end)
                munmap(PTR(aligned_end), mapped_end - aligned_end);
            mapping = PTR(aligned);
        }
    }
    if (mapping == MAP_FAILED ||
        (addr && G(mapping) != addr)) {   // a fixed address that is not free fails, as on Windows
        if (mapping != MAP_FAILED)
            munmap(mapping, size);
        set_last_error(ERROR_INVALID_ADDRESS);
        RET(0);
        return;
    }
    pthread_mutex_lock(&regions_mutex);
    if (region_count < 65536)
        regions[region_count++] = (Region){ G(mapping), size };
    pthread_mutex_unlock(&regions_mutex);
    RET(G(mapping));
}
// rt_game.decommit_within_host_pages: [lo, hi) holds fresh zeros, and nothing outside it changes. Only the host
// pages wholly inside it are remapped; the pieces at its ends that share a host page with other data are zeroed.
// known: the range is in a reservation the runtime made (so its memory is there to be written).
static void decommit_within_host_pages(uint64_t lo, uint64_t hi, int known) {
    uint64_t page = (uint64_t)getpagesize();
    uint64_t first_whole = (lo + page - 1) & ~(page - 1);
    uint64_t end_of_whole = hi & ~(page - 1);
    if (end_of_whole > first_whole)
        mmap(PTR(first_whole), end_of_whole - first_whole, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED,
             -1, 0);
    if (!known)
        return;
    if (end_of_whole <= first_whole) {   // no whole host page inside: all of it is zeroed
        memset(PTR(lo), 0, hi - lo);
        return;
    }
    memset(PTR(lo), 0, first_whole - lo);
    memset(PTR(end_of_whole), 0, hi - end_of_whole);
}

void I_kernel32_dll_VirtualFree(CPU *c) {
    uint64_t address = A0;
    uint32_t type = (uint32_t)A2;
    pthread_mutex_lock(&regions_mutex);
    Region *region = region_of(address);
    if (type & MEM_RELEASE) {
        if (region && region->base == address) {
            munmap(PTR(region->base), region->size);
            *region = regions[--region_count];
        }
        pthread_mutex_unlock(&regions_mutex);
        RET(1);
        return;
    }
    pthread_mutex_unlock(&regions_mutex);
    // MEM_DECOMMIT: fresh zero pages (and the old ones go back to the system)
    uint64_t lo = address & ~0xFFFull;
    uint64_t hi = (address + A1 + 0xFFF) & ~0xFFFull;
    if (!A1 && region)
        hi = region->base + region->size;   // size 0: the whole region from that address
    if (hi > lo && rt_game.decommit_within_host_pages)
        decommit_within_host_pages(lo, hi, region != NULL);
    else if (hi > lo)
        mmap(PTR(lo), hi - lo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    RET(1);
}
void I_kernel32_dll_VirtualProtect(CPU *c) {
    if (A3)
        wr32(A3, PAGE_READWRITE);   // the old protection
    RET(1);
}
// VirtualQuery(addr, MEMORY_BASIC_INFORMATION*, size). Inside a tracked reservation: the rest of it, committed.
#define MBI_BASE_ADDRESS 0
#define MBI_ALLOCATION_BASE 8
#define MBI_ALLOCATION_PROTECT 16
#define MBI_REGION_SIZE 24
#define MBI_STATE 32
#define MBI_PROTECT 36
#define MBI_TYPE 40
#define MBI_SIZE 48
void I_kernel32_dll_VirtualQuery(CPU *c) {
    uint64_t info = A1;
    uint64_t page = A0 & ~0xFFFull;
    memset(PTR(info), 0, MBI_SIZE);
    pthread_mutex_lock(&regions_mutex);
    Region *region = region_of(A0);
    uint64_t base = region ? region->base : page;
    uint64_t size = region ? region->base + region->size - page : 0x1000;
    pthread_mutex_unlock(&regions_mutex);
    wr64(info + MBI_BASE_ADDRESS, page);
    wr64(info + MBI_ALLOCATION_BASE, base);
    wr32(info + MBI_ALLOCATION_PROTECT, PAGE_READWRITE);
    wr64(info + MBI_REGION_SIZE, size);
    wr32(info + MBI_STATE, MEM_COMMIT);
    wr32(info + MBI_PROTECT, PAGE_READWRITE);
    wr32(info + MBI_TYPE, region ? MEM_PRIVATE : MEM_IMAGE);
    RET(MBI_SIZE);
}
// SYSTEM_INFO
#define SYSINFO_ARCHITECTURE 0
#define SYSINFO_PAGE_SIZE 4
#define SYSINFO_MIN_ADDRESS 8
#define SYSINFO_MAX_ADDRESS 16
#define SYSINFO_ACTIVE_MASK 24
#define SYSINFO_PROCESSORS 32
#define SYSINFO_PROCESSOR_TYPE 36
#define SYSINFO_GRANULARITY 40
#define SYSINFO_LEVEL 44
#define SYSINFO_REVISION 46
#define SYSINFO_SIZE 48
#define PROCESSOR_ARCHITECTURE_AMD64 9
#define PROCESSOR_AMD_X8664 8664
void I_kernel32_dll_GetSystemInfo(CPU *c) {
    uint64_t info = A0;
    memset(PTR(info), 0, SYSINFO_SIZE);
    wr16(info + SYSINFO_ARCHITECTURE, PROCESSOR_ARCHITECTURE_AMD64);
    wr32(info + SYSINFO_PAGE_SIZE, 0x1000);
    wr64(info + SYSINFO_MIN_ADDRESS, 0x10000);
    wr64(info + SYSINFO_MAX_ADDRESS, 0x7FFFFFFEFFFFull);
    wr64(info + SYSINFO_ACTIVE_MASK, rt_cpu_mask());
    wr32(info + SYSINFO_PROCESSORS, rt_ncpu());
    wr32(info + SYSINFO_PROCESSOR_TYPE, PROCESSOR_AMD_X8664);
    wr32(info + SYSINFO_GRANULARITY, 0x10000);
    wr16(info + SYSINFO_LEVEL, 6);   // family 6, as cpu_cpuid reports
    wr16(info + SYSINFO_REVISION, 0x3A09);   // model 0x3A, stepping 9
}

// ---------------- CPU topology (host cores; logical CPUs = cores, no SMT) ----------------
#include <sys/sysctl.h>
static uint32_t sysctl_u32(const char *name, uint32_t fallback) {
    uint64_t value = 0;
    size_t size = sizeof value;
    if (sysctlbyname(name, &value, &size, NULL, 0) || !size)
        return fallback;
    return size == 4 ? (uint32_t)*(uint32_t *)&value : (uint32_t)value;
}
uint32_t rt_ncpu(void) {
    static uint32_t cpu_count;
    if (!cpu_count) {
        uint32_t count = sysctl_u32("hw.logicalcpu", 8);
        // RT_NCPU=n: tell the game the computer has n logical CPUs
        const char *override = getenv("RT_NCPU");   // for debugging
        if (override && atoi(override) > 0)
            count = (uint32_t)atoi(override);
        cpu_count = count ? (count > 64 ? 64 : count) : 8;
    }
    return cpu_count;
}
uint64_t rt_cpu_mask(void) {
    uint32_t count = rt_ncpu();
    return count >= 64 ? ~0ull : (1ull << count) - 1;
}
void I_kernel32_dll_GetActiveProcessorCount(CPU *c) {
    RET(rt_ncpu());
}
void I_kernel32_dll_GetMaximumProcessorCount(CPU *c) {
    RET(rt_ncpu());
}

// GetLogicalProcessorInformation(SYSTEM_LOGICAL_PROCESSOR_INFORMATION*, *bytes). Each 32-byte entry:
// ProcessorMask, Relationship, then a union (core: Flags; cache: Level, Associativity, LineSize, Size, Type).
// Performance levels become core clusters, each with its own shared L2; cores get private L1 data and instruction
// caches.
#define LPI_MASK 0
#define LPI_RELATIONSHIP 8
#define LPI_CACHE_LEVEL 16
#define LPI_CACHE_ASSOCIATIVITY 17
#define LPI_CACHE_LINE_SIZE 18
#define LPI_CACHE_SIZE 20
#define LPI_CACHE_TYPE 24
#define LPI_SIZE 32
enum { RELATION_PROCESSOR_CORE, RELATION_NUMA_NODE, RELATION_CACHE, RELATION_PROCESSOR_PACKAGE, RELATION_GROUP };
#define RELATION_ALL 0xffff
enum { CACHE_UNIFIED, CACHE_INSTRUCTION, CACHE_DATA };
// The topology both calls report: entries in GetLogicalProcessorInformation's order. efficiency: the core's efficiency
// class (higher is faster: performance level 0, Apple's P cores, gets the highest).
typedef struct {
    uint64_t mask;
    uint32_t relation;
    uint8_t level;
    uint8_t associativity;
    uint16_t line_size;
    uint32_t size;
    uint32_t type;
    uint8_t efficiency;
} LpEntry;
#define LP_MAX_ENTRIES (64 * 3 + 16)
static int lp_entries(LpEntry *entries) {
    uint32_t cpu_count = rt_ncpu();
    uint32_t line = sysctl_u32("hw.cachelinesize", 64);
    uint32_t level_count = sysctl_u32("hw.nperflevels", 1);
    if (level_count < 1)
        level_count = 1;
    if (level_count > 4)
        level_count = 4;
    int entry_count = 0;
    uint32_t cpu = 0;
    for (uint32_t level = 0; level < level_count && cpu < cpu_count; level++) {
        char key[64];
#define LV(field, fallback)                                                                                            \
    (snprintf(key, sizeof key, level_count > 1 ? "hw.perflevel%u." field : "hw." field, level),                        \
     sysctl_u32(key, fallback))
        uint32_t cores = level_count > 1 ? LV("physicalcpu", cpu_count) : cpu_count;
        uint32_t l1d = LV("l1dcachesize", 65536);
        uint32_t l1i = LV("l1icachesize", 131072);
        uint32_t l2 = LV("l2cachesize", 4u << 20);
        uint32_t per_l2 = level_count > 1 ? LV("cpusperl2", cores) : cores;
#undef LV
        uint8_t efficiency = (uint8_t)(level_count - 1 - level);
        if (cpu + cores > cpu_count)
            cores = cpu_count - cpu;
        if (!per_l2)
            per_l2 = cores;
        for (uint32_t i = 0; i < cores; i++) {
            uint64_t mask = 1ull << (cpu + i);
            entries[entry_count++] =
                (LpEntry){ mask, RELATION_PROCESSOR_CORE, 0, 0, 0, 0, 0, efficiency };   // Flags 0: no SMT
            entries[entry_count++] =
                (LpEntry){ mask, RELATION_CACHE, 1, 8, (uint16_t)line, l1d, CACHE_DATA, efficiency };
            entries[entry_count++] =
                (LpEntry){ mask, RELATION_CACHE, 1, 8, (uint16_t)line, l1i, CACHE_INSTRUCTION, efficiency };
        }
        for (uint32_t i = 0; i < cores; i += per_l2) {
            uint32_t span = cores - i < per_l2 ? cores - i : per_l2;
            uint64_t mask = (span >= 64 ? ~0ull : (1ull << span) - 1) << (cpu + i);
            entries[entry_count++] =
                (LpEntry){ mask, RELATION_CACHE, 2, 16, (uint16_t)line, l2, CACHE_UNIFIED, efficiency };   // shared L2
        }
        cpu += cores;
    }
    entries[entry_count++] = (LpEntry){ rt_cpu_mask(), RELATION_PROCESSOR_PACKAGE, 0, 0, 0, 0, 0, 0 };
    entries[entry_count++] = (LpEntry){ rt_cpu_mask(), RELATION_NUMA_NODE, 0, 0, 0, 0, 0, 0 };   // node 0
    return entry_count;
}
void I_kernel32_dll_GetLogicalProcessorInformation(CPU *c) {
    uint64_t buffer = A0;
    uint64_t bytes = A1;
    LpEntry entries[LP_MAX_ENTRIES];
    int entry_count = lp_entries(entries);
    uint32_t need = (uint32_t)entry_count * LPI_SIZE;
    if (!buffer || rd32(bytes) < need) {
        wr32(bytes, need);
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        RET(0);
        return;
    }
    memset(PTR(buffer), 0, need);
    for (int i = 0; i < entry_count; i++) {
        uint64_t entry = buffer + (uint64_t)LPI_SIZE * i;
        wr64(entry + LPI_MASK, entries[i].mask);
        wr32(entry + LPI_RELATIONSHIP, entries[i].relation);
        if (entries[i].relation == RELATION_CACHE) {
            wr8(entry + LPI_CACHE_LEVEL, entries[i].level);
            wr8(entry + LPI_CACHE_ASSOCIATIVITY, entries[i].associativity);
            wr16(entry + LPI_CACHE_LINE_SIZE, entries[i].line_size);
            wr32(entry + LPI_CACHE_SIZE, entries[i].size);
            wr32(entry + LPI_CACHE_TYPE, entries[i].type);
        }
    }
    wr32(bytes, need);
    RET(1);
}
// GetLogicalProcessorInformationEx(relationship, SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*, *bytes): variable-size
// entries, Relationship and Size first, then by kind (one processor group, group 0):
//   core / package: Flags, EfficiencyClass, GroupCount, GROUP_AFFINITY (Mask, Group)
//   NUMA node:      NodeNumber, GroupCount, GROUP_AFFINITY
//   cache:          Level, Associativity, LineSize, CacheSize, Type, GroupCount, GROUP_AFFINITY
//   group:          MaximumGroupCount, ActiveGroupCount, PROCESSOR_GROUP_INFO (MaximumProcessorCount,
//                   ActiveProcessorCount, ActiveProcessorMask)
// relationship RELATION_ALL: every kind.
#define LPIX_RELATIONSHIP 0
#define LPIX_SIZE 4
#define LPIX_EFFICIENCY_CLASS 9   // core
#define LPIX_GROUP_COUNT 30   // core, package, NUMA node
#define LPIX_GROUP_MASK 32
#define LPIX_CACHE_LEVEL 8
#define LPIX_CACHE_ASSOCIATIVITY 9
#define LPIX_CACHE_LINE_SIZE 10
#define LPIX_CACHE_SIZE 12
#define LPIX_CACHE_TYPE 16
#define LPIX_CACHE_GROUP_COUNT 38
#define LPIX_CACHE_GROUP_MASK 40
#define LPIX_MAX_GROUP_COUNT 8   // group
#define LPIX_ACTIVE_GROUP_COUNT 10
#define LPIX_GROUP_MAX_PROCESSORS 32   // the one PROCESSOR_GROUP_INFO
#define LPIX_GROUP_ACTIVE_PROCESSORS 33
#define LPIX_GROUP_ACTIVE_MASK 72
#define LPIX_GROUP_ENTRY_SIZE 80
#define LPIX_CACHE_ENTRY_SIZE 56u
#define LPIX_ENTRY_SIZE 48u   // core, package, NUMA node
void I_kernel32_dll_GetLogicalProcessorInformationEx(CPU *c) {
    uint32_t want = (uint32_t)A0;
    uint64_t buffer = A1;
    uint64_t bytes = A2;
    LpEntry entries[LP_MAX_ENTRIES];
    int entry_count = lp_entries(entries);
    uint32_t need = 0;
#define WANTS(relation) (want == RELATION_ALL || want == (relation))
#define ENTRY_SIZE(relation) ((relation) == RELATION_CACHE ? LPIX_CACHE_ENTRY_SIZE : LPIX_ENTRY_SIZE)
    for (int i = 0; i < entry_count; i++)
        if (WANTS(entries[i].relation))
            need += ENTRY_SIZE(entries[i].relation);
    if (WANTS(RELATION_GROUP))
        need += LPIX_GROUP_ENTRY_SIZE;
    if (!buffer || rd32(bytes) < need) {
        wr32(bytes, need);
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        RET(0);
        return;
    }
    memset(PTR(buffer), 0, need);
    uint64_t entry = buffer;
    for (int i = 0; i < entry_count; i++) {
        uint32_t relation = entries[i].relation;
        if (!WANTS(relation))
            continue;
        wr32(entry + LPIX_RELATIONSHIP, relation);
        wr32(entry + LPIX_SIZE, ENTRY_SIZE(relation));
        if (relation == RELATION_CACHE) {
            wr8(entry + LPIX_CACHE_LEVEL, entries[i].level);
            wr8(entry + LPIX_CACHE_ASSOCIATIVITY, entries[i].associativity);
            wr16(entry + LPIX_CACHE_LINE_SIZE, entries[i].line_size);
            wr32(entry + LPIX_CACHE_SIZE, entries[i].size);
            wr32(entry + LPIX_CACHE_TYPE, entries[i].type);
            wr16(entry + LPIX_CACHE_GROUP_COUNT, 1);
            wr64(entry + LPIX_CACHE_GROUP_MASK, entries[i].mask);
        } else {
            if (relation == RELATION_PROCESSOR_CORE)
                wr8(entry + LPIX_EFFICIENCY_CLASS, entries[i].efficiency);
            wr16(entry + LPIX_GROUP_COUNT, 1);
            wr64(entry + LPIX_GROUP_MASK, entries[i].mask);
        }
        entry += ENTRY_SIZE(relation);
    }
    if (WANTS(RELATION_GROUP)) {
        wr32(entry + LPIX_RELATIONSHIP, RELATION_GROUP);
        wr32(entry + LPIX_SIZE, LPIX_GROUP_ENTRY_SIZE);
        wr16(entry + LPIX_MAX_GROUP_COUNT, 1);
        wr16(entry + LPIX_ACTIVE_GROUP_COUNT, 1);
        wr8(entry + LPIX_GROUP_MAX_PROCESSORS, (uint8_t)rt_ncpu());
        wr8(entry + LPIX_GROUP_ACTIVE_PROCESSORS, (uint8_t)rt_ncpu());
        wr64(entry + LPIX_GROUP_ACTIVE_MASK, rt_cpu_mask());
    }
#undef WANTS
#undef ENTRY_SIZE
    wr32(bytes, need);
    RET(1);
}

// ---------------- critical sections ----------------
// The lock lives in the guest's 40-byte CRITICAL_SECTION itself, like on Windows (no host allocation,
// no pointer chase): +8 LockCount = futex word (0 free, 1 held, 2 held with waiters),
// +12 RecursionCount, +16 OwningThread = guest thread id (so it follows the thread, not the fiber).
// Uncontended enter/leave is one CAS; contended waits park in the kernel (host_wait_on_address).
#include "host/wait.h"
#define CS_LOCK 8
#define CS_RECURSION 12
#define CS_OWNER 16
#define CS_SIZE 40
enum { CS_FREE, CS_HELD, CS_HELD_WITH_WAITERS };   // the lock word
#define TEB_THREAD_ID 0x48   // ClientId.UniqueThread
static inline uint32_t cs_self(CPU *c) {
    return rd32(c->gsbase + TEB_THREAD_ID);
}
static void cs_wait(_Atomic uint32_t *lock_word) {
    uint32_t state = 0;
    for (int i = 0; i < 64; i++) {   // brief spin: most guest critical sections are short
        state = atomic_load_explicit(lock_word, memory_order_relaxed);
        if (state == CS_FREE && atomic_compare_exchange_weak_explicit(lock_word, &state, CS_HELD, memory_order_acquire,
                                                                      memory_order_relaxed))
            return;
        __builtin_arm_yield();
    }
    state = atomic_exchange_explicit(lock_word, CS_HELD_WITH_WAITERS, memory_order_acquire);
    while (state != CS_FREE) {
        host_wait_on_address(lock_word, CS_HELD_WITH_WAITERS);
        state = atomic_exchange_explicit(lock_word, CS_HELD_WITH_WAITERS, memory_order_acquire);
    }
}
void rt_cs_enter(CPU *c, uint64_t cs) {
    uint32_t me = cs_self(c);
    _Atomic uint32_t *lock_word = (_Atomic uint32_t *)P32(cs + CS_LOCK);
    if (atomic_load_explicit((_Atomic uint64_t *)P64(cs + CS_OWNER), memory_order_relaxed) == me) {
        (*P32(cs + CS_RECURSION))++;
        return;
    }
    uint32_t expected = CS_FREE;
    if (!atomic_compare_exchange_strong_explicit(lock_word, &expected, CS_HELD, memory_order_acquire,
                                                 memory_order_relaxed))
        cs_wait(lock_word);
    atomic_store_explicit((_Atomic uint64_t *)P64(cs + CS_OWNER), me, memory_order_relaxed);
    *P32(cs + CS_RECURSION) = 1;
}
int rt_cs_try(CPU *c, uint64_t cs) {
    uint32_t me = cs_self(c);
    if (atomic_load_explicit((_Atomic uint64_t *)P64(cs + CS_OWNER), memory_order_relaxed) == me) {
        (*P32(cs + CS_RECURSION))++;
        return 1;
    }
    uint32_t expected = CS_FREE;
    if (!atomic_compare_exchange_strong_explicit((_Atomic uint32_t *)P32(cs + CS_LOCK), &expected, CS_HELD,
                                                 memory_order_acquire, memory_order_relaxed))
        return 0;
    atomic_store_explicit((_Atomic uint64_t *)P64(cs + CS_OWNER), me, memory_order_relaxed);
    *P32(cs + CS_RECURSION) = 1;
    return 1;
}
void rt_cs_leave(CPU *c, uint64_t cs) {
    (void)c;
    if (--(*P32(cs + CS_RECURSION)))
        return;
    atomic_store_explicit((_Atomic uint64_t *)P64(cs + CS_OWNER), 0, memory_order_relaxed);
    if (atomic_exchange_explicit((_Atomic uint32_t *)P32(cs + CS_LOCK), 0, memory_order_release) ==
        CS_HELD_WITH_WAITERS)
        host_wake_one((_Atomic uint32_t *)P32(cs + CS_LOCK));
}
void I_kernel32_dll_InitializeCriticalSection(CPU *c) {
    memset(PTR(A0), 0, CS_SIZE);
}
void I_kernel32_dll_InitializeCriticalSectionAndSpinCount(CPU *c) {
    memset(PTR(A0), 0, CS_SIZE);
    RET(1);
}
void I_kernel32_dll_InitializeCriticalSectionEx(CPU *c) {
    memset(PTR(A0), 0, CS_SIZE);
    RET(1);
}
void I_kernel32_dll_EnterCriticalSection(CPU *c) {
    rt_cs_enter(c, A0);
}
void I_kernel32_dll_TryEnterCriticalSection(CPU *c) {
    RET(rt_cs_try(c, A0));
}
void I_kernel32_dll_LeaveCriticalSection(CPU *c) {
    rt_cs_leave(c, A0);
}
void I_kernel32_dll_DeleteCriticalSection(CPU *c) {
}

// ---------------- environment / locale ----------------
static const uint16_t env_block[] = { 0, 0 };
void I_kernel32_dll_GetEnvironmentStringsW(CPU *c) {
    RET(G(env_block));
}
void I_kernel32_dll_FreeEnvironmentStringsW(CPU *c) {
    RET(1);
}
// The guest environment: with rt_game.windows_env, the usual Windows variables, pointing into the virtual C: drive
// (files.c maps C:\users\Player and C:\Temp under ~/Library/Application Support/<data_name>/c), plus host variables
// meant for the translated graphics stack (DXVK_*, MESA_*, VKD3D_*). Windows variable names are case-insensitive.
const char *rt_guest_env(const char *name) {
    static const struct {
        const char *name;
        const char *value;
    } fixed[] = {
        { "LOCALAPPDATA", "C:\\users\\Player\\AppData\\Local" },
        { "APPDATA", "C:\\users\\Player\\AppData\\Roaming" },
        { "USERPROFILE", "C:\\users\\Player" },
        { "HOMEDRIVE", "C:" },
        { "HOMEPATH", "\\users\\Player" },
        { "USERNAME", "Player" },
        { "TEMP", "C:\\Temp" },
        { "TMP", "C:\\Temp" },
        { "ProgramData", "C:\\ProgramData" },
        { "ALLUSERSPROFILE", "C:\\ProgramData" },
        { "PUBLIC", "C:\\users\\Public" },
        { "SystemDrive", "C:" },
        { "SystemRoot", "C:\\Windows" },
        { "windir", "C:\\Windows" },
        { "OS", "Windows_NT" },
        { "PROCESSOR_ARCHITECTURE", "AMD64" },
        { "COMPUTERNAME", "MAC" },
    };
    if (rt_game.windows_env) {
        for (size_t i = 0; i < sizeof fixed / sizeof *fixed; i++)
            if (!strcasecmp(name, fixed[i].name))
                return fixed[i].value;
    }
    if (rt_game.windows_env && !strcasecmp(name, "NUMBER_OF_PROCESSORS")) {
        static char processor_count[16];
        snprintf(processor_count, sizeof processor_count, "%u", rt_ncpu());
        return processor_count;
    }
    if (!strncasecmp(name, "DXVK_", 5) || !strncasecmp(name, "MESA_", 5) || !strncasecmp(name, "VKD3D_", 6))
        return getenv(name);
    return NULL;
}
// GetEnvironmentVariable(name, buffer, size): characters copied (without the null), or the size needed (with it)
#define ERROR_ENVVAR_NOT_FOUND 203
void I_kernel32_dll_GetEnvironmentVariableA(CPU *c) {
    const char *value = A0 ? rt_guest_env(PTR(A0)) : NULL;
    if (!value) {
        set_last_error(ERROR_ENVVAR_NOT_FOUND);
        RET(0);
        return;
    }
    uint32_t length = (uint32_t)strlen(value);
    uint32_t capacity = (uint32_t)A2;
    if (!A1 || capacity <= length) {
        RET(length + 1);
        return;
    }
    memcpy(PTR(A1), value, length + 1);
    RET(length);
}
void I_kernel32_dll_GetEnvironmentVariableW(CPU *c) {
    char *name = A0 ? w16_to_utf8(PTR(A0)) : NULL;
    const char *value = name ? rt_guest_env(name) : NULL;
    free(name);
    if (!value) {
        set_last_error(ERROR_ENVVAR_NOT_FOUND);
        RET(0);
        return;
    }
    uint16_t *wide = utf8_to_w16(value);
    uint32_t length = (uint32_t)w16len(wide);
    uint32_t capacity = (uint32_t)A2;
    if (!A1 || capacity <= length) {
        free(wide);
        RET(length + 1);
        return;
    }
    memcpy(PTR(A1), wide, (length + 1) * 2);
    free(wide);
    RET(length);
}
void I_kernel32_dll_SetEnvironmentVariableA(CPU *c) {
    RET(1);
}
void I_kernel32_dll_SetEnvironmentVariableW(CPU *c) {
    RET(1);
}
#define CP_UTF8 65001
void I_kernel32_dll_GetACP(CPU *c) {
    RET(CP_UTF8);
}
void I_kernel32_dll_GetOEMCP(CPU *c) {
    RET(CP_UTF8);
}
void I_kernel32_dll_IsValidCodePage(CPU *c) {
    RET(1);
}
// CPINFO { MaxCharSize, DefaultChar[2], LeadByte[12] }: UTF-8's
void I_kernel32_dll_GetCPInfo(CPU *c) {
    uint64_t info = A1;
    memset(PTR(info), 0, 20);
    wr32(info, 4);
    wr8(info + 4, '?');
    RET(1);
}
#define LANG_EN_US 0x409   // also the LCID
void I_kernel32_dll_GetUserDefaultLCID(CPU *c) {
    RET(LANG_EN_US);
}
void I_kernel32_dll_GetUserDefaultLangID(CPU *c) {
    RET(LANG_EN_US);
}
void I_kernel32_dll_GetSystemDefaultLangID(CPU *c) {
    RET(LANG_EN_US);
}
void I_kernel32_dll_GetUserDefaultUILanguage(CPU *c) {
    RET(LANG_EN_US);
}

// MultiByteToWideChar(cp, flags, src, srclen, dst, dstlen) - treated as UTF-8 (or Latin-1 for cp 1252)
void I_kernel32_dll_MultiByteToWideChar(CPU *c) {
    const char *src = PTR(A2);
    int src_length = (int)A3;
    uint64_t dst = AN(4);
    int dst_length = (int)AN(5);
    size_t byte_count = src_length < 0 ? strlen(src) + 1 : (size_t)src_length;
    char *terminated = malloc(byte_count + 1);
    memcpy(terminated, src, byte_count);
    terminated[byte_count] = 0;
    uint16_t *wide = utf8_to_w16(terminated);
    size_t wide_length = w16len(wide) + (src_length < 0 ? 1 : 0);
    if (src_length >= 0) {   // embedded NULs: count them
        size_t nul_count = 0;
        for (size_t i = 0; i < byte_count; i++)
            if (!terminated[i])
                nul_count++;
        wide_length += nul_count;
    }
    if (dst_length) {
        size_t copied = wide_length < (size_t)dst_length ? wide_length : (size_t)dst_length;
        memcpy(PTR(dst), wide, copied * 2);
    }
    free(terminated);
    free(wide);
    RET(dst_length && (size_t)dst_length < wide_length ? 0 : wide_length);
}
// WideCharToMultiByte(cp, flags, src, srclen, dst, dstlen, default, used)
void I_kernel32_dll_WideCharToMultiByte(CPU *c) {
    // encoded by length, not as a C string: an explicit srclen may include NULs (the CRT converts its whole
    // environment block, "a=b\0c=d\0\0", in one call, and an empty block is a single NUL)
    const uint16_t *src = PTR(A2);
    int src_length = (int)A3;
    uint64_t dst = AN(4);
    int dst_length = (int)AN(5);
    size_t char_count = src_length < 0 ? w16len(src) + 1 : (size_t)src_length;
    char *utf8 = malloc(char_count * 3 + 1);
    size_t utf8_length = 0;
    for (size_t i = 0; i < char_count; i++) {
        uint32_t ch = src[i];
        if (ch >= 0xD800 && ch < 0xDC00 && i + 1 < char_count && src[i + 1] >= 0xDC00 && src[i + 1] < 0xE000)
            ch = 0x10000 + ((ch - 0xD800) << 10) + (src[++i] - 0xDC00);
        else if (ch >= 0xD800 && ch < 0xE000)
            ch = 0xFFFD;
        if (ch < 0x80)
            utf8[utf8_length++] = (char)ch;
        else if (ch < 0x800) {
            utf8[utf8_length++] = (char)(0xC0 | ch >> 6);
            utf8[utf8_length++] = (char)(0x80 | (ch & 63));
        } else if (ch < 0x10000) {
            utf8[utf8_length++] = (char)(0xE0 | ch >> 12);
            utf8[utf8_length++] = (char)(0x80 | (ch >> 6 & 63));
            utf8[utf8_length++] = (char)(0x80 | (ch & 63));
        } else {
            utf8[utf8_length++] = (char)(0xF0 | ch >> 18);
            utf8[utf8_length++] = (char)(0x80 | (ch >> 12 & 63));
            utf8[utf8_length++] = (char)(0x80 | (ch >> 6 & 63));
            utf8[utf8_length++] = (char)(0x80 | (ch & 63));
        }
    }
    if (AN(7))
        wr32(AN(7), 0);
    if (dst_length && (size_t)dst_length < utf8_length) {
        free(utf8);
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        RET(0);
        return;
    }
    if (dst_length)
        memcpy(PTR(dst), utf8, utf8_length);
    free(utf8);
    RET(utf8_length);
}
// the CT_CTYPE1 character types
#define C1_UPPER 0x1
#define C1_LOWER 0x2
#define C1_DIGIT 0x4
#define C1_SPACE 0x8
#define C1_PUNCT 0x10
#define C1_CNTRL 0x20
#define C1_BLANK 0x40
#define C1_XDIGIT 0x80
#define C1_ALPHA 0x100
void I_kernel32_dll_GetStringTypeW(CPU *c) {
    const uint16_t *str = PTR(A1);
    int count = (int)A2;
    uint64_t out = A3;
    if (count < 0)
        count = (int)w16len(str) + 1;
    for (int i = 0; i < count; i++) {
        uint16_t ch = str[i];
        uint16_t type = 0;
        if (ch >= 'A' && ch <= 'Z')
            type = C1_UPPER | C1_ALPHA;
        else if (ch >= 'a' && ch <= 'z')
            type = C1_LOWER | C1_ALPHA;
        else if (ch >= '0' && ch <= '9')
            type = C1_DIGIT;
        else if (ch == ' ' || (ch >= 9 && ch <= 13))
            type = C1_SPACE | (ch == ' ' ? C1_BLANK : 0);
        else if (ch < 32 || ch == 127)
            type = C1_CNTRL;
        else if (ch < 128)
            type = C1_PUNCT;
        else
            type = C1_ALPHA;
        wr16(out + 2 * i, type);
    }
    RET(1);
}
// LCMapStringEx/LCMapStringW: upper/lower case mapping only
#define LCMAP_LOWERCASE 0x100
#define LCMAP_UPPERCASE 0x200
static void lcmap(CPU *c, uint32_t flags, const uint16_t *src, int src_length, uint64_t dst, int dst_length) {
    if (src_length < 0)
        src_length = (int)w16len(src) + 1;
    if (!dst_length) {
        RET(src_length);
        return;
    }
    for (int i = 0; i < src_length && i < dst_length; i++) {
        uint16_t ch = src[i];
        if ((flags & LCMAP_UPPERCASE) && ch >= 'a' && ch <= 'z')
            ch -= 32;
        if ((flags & LCMAP_LOWERCASE) && ch >= 'A' && ch <= 'Z')
            ch += 32;
        wr16(dst + 2 * i, ch);
    }
    RET(src_length);
}
void I_kernel32_dll_LCMapStringW(CPU *c) {
    lcmap(c, (uint32_t)A1, PTR(A2), (int)A3, AN(4), (int)AN(5));
}

// HeapWalk(heap, entry): heaps are malloc underneath and cannot be enumerated: no more entries
#define ERROR_NO_MORE_ITEMS 259
void I_kernel32_dll_HeapWalk(CPU *c) {
    set_last_error(ERROR_NO_MORE_ITEMS);
    RET(0);
}

// RtlPcToFileHeader(pc, *base): the image containing pc. MSVC's x64 C++ throw uses it, since the throw info is
// image-relative; a 0 base makes every catch miss.
void I_kernel32_dll_RtlPcToFileHeader(CPU *c) {
    uint64_t pc = A0;
    uint64_t base = 0;
    if (pc >= gimage_base && pc < gimage_base + gimage_size)
        base = gimage_base;
    else {
        const GModule *module = rt_module_at(pc);
        if (module)
            base = module->base;
    }
    if (A1)
        wr64(A1, base);
    RET(base);
}

// ANSI variants (older MSVC CRTs, e.g. VS2010's, initialize through these)
static const char env_block_a[] = { 0, 0 };
void I_kernel32_dll_GetEnvironmentStrings(CPU *c) {
    RET(G(env_block_a));
}
void I_kernel32_dll_FreeEnvironmentStringsA(CPU *c) {
    RET(1);
}
void I_kernel32_dll_GetStartupInfoA(CPU *c) {   // STARTUPINFOA has the same size
    memset(PTR(A0), 0, STARTUPINFOW_SIZE);
    wr32(A0, STARTUPINFOW_SIZE);
}
void I_kernel32_dll_SetHandleCount(CPU *c) {
    RET(A0);
}
// GetVersion: build << 16 | minor << 8 | major (high bit clear: NT), matching GetVersionEx
void I_kernel32_dll_GetVersion(CPU *c) {
    RET(((uint32_t)WINDOWS_BUILD << 16) | (WINDOWS_MINOR << 8) | WINDOWS_MAJOR);
}
static uint16_t ctype_of(unsigned ch) {
    if (ch >= 'A' && ch <= 'Z')
        return C1_UPPER | C1_ALPHA;
    if (ch >= 'a' && ch <= 'z')
        return C1_LOWER | C1_ALPHA;
    if (ch >= '0' && ch <= '9')
        return C1_DIGIT | C1_XDIGIT;
    if (ch == ' ' || (ch >= 9 && ch <= 13))
        return C1_SPACE | (ch == ' ' ? C1_BLANK : C1_CNTRL);
    if (ch < 32 || ch == 127)
        return C1_CNTRL;
    if (ch < 128)
        return C1_PUNCT;
    return C1_ALPHA;
}
// GetStringTypeA(lcid, type, src, n, out): CT_CTYPE1 only
void I_kernel32_dll_GetStringTypeA(CPU *c) {
    const uint8_t *str = PTR(A2);
    int count = (int)A3;
    uint64_t out = AN(4);
    if (count < 0)
        count = (int)strlen((const char *)str) + 1;
    for (int i = 0; i < count; i++)
        wr16(out + 2 * i, ctype_of(str[i]));
    RET(1);
}
// LCMapStringA(lcid, flags, src, srclen, dst, dstlen): upper/lower case mapping only
void I_kernel32_dll_LCMapStringA(CPU *c) {
    uint32_t flags = (uint32_t)A1;
    const char *src = PTR(A2);
    int src_length = (int)A3;
    uint64_t dst = AN(4);
    int dst_length = (int)AN(5);
    if (src_length < 0)
        src_length = (int)strlen(src) + 1;
    if (!dst_length) {
        RET(src_length);
        return;
    }
    for (int i = 0; i < src_length && i < dst_length; i++) {
        uint8_t ch = (uint8_t)src[i];
        if ((flags & LCMAP_UPPERCASE) && ch >= 'a' && ch <= 'z')
            ch -= 32;
        if ((flags & LCMAP_LOWERCASE) && ch >= 'A' && ch <= 'Z')
            ch += 32;
        wr8(dst + i, ch);
    }
    RET(src_length < dst_length ? src_length : dst_length);
}
// GetLocaleInfoA(lcid, type, buf, n): the few values a CRT asks for, as en-US
#define LOCALE_ILANGUAGE 0x0001
#define LOCALE_IDEFAULTCODEPAGE 0x000B
#define LOCALE_SDECIMAL 0x000E
#define LOCALE_STHOUSAND 0x000F
#define LOCALE_SGROUPING 0x0010
#define LOCALE_SISO639LANGNAME 0x0059
#define LOCALE_SISO3166CTRYNAME 0x005A
#define LOCALE_SENGLANGUAGE 0x1001
#define LOCALE_SENGCOUNTRY 0x1002
#define LOCALE_IDEFAULTANSICODEPAGE 0x1004
void I_kernel32_dll_GetLocaleInfoA(CPU *c) {
    uint32_t type = (uint32_t)A1 & 0xFFFF;
    uint64_t buffer = A2;
    int size = (int)A3;
    const char *value = "";
    switch (type) {
    case LOCALE_ILANGUAGE:
        value = "0409";
        break;
    case 0x0004:
    case LOCALE_SENGLANGUAGE:
        value = "English";
        break;
    case 0x0007:
    case LOCALE_SENGCOUNTRY:
        value = "United States";
        break;
    case LOCALE_SISO639LANGNAME:
        value = "en";
        break;
    case LOCALE_SISO3166CTRYNAME:
        value = "US";
        break;
    case LOCALE_IDEFAULTCODEPAGE:
        value = "437";
        break;
    case LOCALE_IDEFAULTANSICODEPAGE:
        value = "1252";
        break;
    case LOCALE_SDECIMAL:
        value = ".";
        break;
    case LOCALE_STHOUSAND:
        value = ",";
        break;
    case LOCALE_SGROUPING:
        value = "3;0";
        break;
    }
    int length = (int)strlen(value) + 1;
    if (!size) {
        RET(length);
        return;
    }
    if (size < length) {
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        RET(0);
        return;
    }
    memcpy(PTR(buffer), value, (size_t)length);
    RET(length);
}
// GetLocaleInfoEx(name, type, wide buf, n): GetLocaleInfoA's values in UTF-16; LOCALE_RETURN_NUMBER gives a DWORD
#define LOCALE_RETURN_NUMBER 0x20000000
#define LCID_EN_US 0x409
#define ERROR_INVALID_FLAGS 1004
void I_kernel32_dll_GetLocaleInfoEx(CPU *c) {
    uint32_t type = (uint32_t)A1;
    uint64_t buffer = A2;
    int size = (int)A3;
    char text[64];
    uint64_t text_address = G(text);
    CPU saved = *c;
    c->rcx = LCID_EN_US;
    c->rdx = type & 0xFFFF;
    c->r8 = text_address;
    c->r9 = sizeof text;
    I_kernel32_dll_GetLocaleInfoA(c);
    int length = (int)c->rax;
    *c = saved;
    if (length <= 0) {
        set_last_error(ERROR_INVALID_FLAGS);
        RET(0);
        return;
    }
    if (type & LOCALE_RETURN_NUMBER) {
        uint32_t number = (uint32_t)strtoul(text, NULL, (type & 0xFFFF) == LOCALE_ILANGUAGE ? 16 : 10);
        if (!size) {
            RET(2);
            return;
        }
        if (size < 2) {
            set_last_error(ERROR_INSUFFICIENT_BUFFER);
            RET(0);
            return;
        }
        wr32(buffer, number);
        RET(2);
        return;
    }
    if (!size) {
        RET(length);
        return;
    }
    if (size < length) {
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        RET(0);
        return;
    }
    for (int i = 0; i < length; i++)
        wr16(buffer + 2ull * i, (uint8_t)text[i]);
    RET(length);
}
// CompareStringW(lcid, flags, s1, n1, s2, n2): ordinal, NORM_IGNORECASE folds ASCII
#define NORM_IGNORECASE 1
#define CSTR_LESS_THAN 1
#define CSTR_EQUAL 2
#define CSTR_GREATER_THAN 3
void I_kernel32_dll_CompareStringW(CPU *c) {
    uint32_t flags = (uint32_t)A1;
    const uint16_t *first = PTR(A2);
    const uint16_t *second = PTR(AN(4));
    int first_length = (int)A3;
    int second_length = (int)AN(5);
    if (first_length < 0)
        first_length = (int)w16len(first);
    if (second_length < 0)
        second_length = (int)w16len(second);
    for (int i = 0; i < first_length && i < second_length; i++) {
        unsigned x = first[i];
        unsigned y = second[i];
        if (flags & NORM_IGNORECASE) {
            if (x - 'A' < 26u)
                x += 32;
            if (y - 'A' < 26u)
                y += 32;
        }
        if (x != y) {
            RET(x < y ? CSTR_LESS_THAN : CSTR_GREATER_THAN);
            return;
        }
    }
    RET(first_length == second_length ? CSTR_EQUAL : first_length < second_length ? CSTR_LESS_THAN : CSTR_GREATER_THAN);
}
void I_kernel32_dll_LCMapStringEx(CPU *c) {
    lcmap(c, (uint32_t)A1, PTR(A2), (int)A3, AN(4), (int)AN(5));
}

// ---------------- module / dynamic loading ----------------
// path of a module handle: the exe, a translated DLL (next to it), or a pseudo system DLL
static const char *module_name(uint64_t module);
static void module_path(uint64_t module, char *out, size_t size) {
    const GModule *translated = module ? rt_module_at(module) : NULL;
    const char *system_dll = module ? module_name(module) : NULL;
    if (translated)
        snprintf(out, size, "%s\\%s.dll", rt_exe_win_dir(), translated->name);
    else if (system_dll)
        snprintf(out, size, "C:\\Windows\\System32\\%s.dll", system_dll);
    else
        snprintf(out, size, "%s\\%s", rt_game.win_dir, rt_game.exe);
    for (char *cursor = out; *cursor; cursor++)
        if (*cursor == '/')
            *cursor = '\\';   // rt_game.exe uses '/': Windows code splits paths at '\\'
}
// GetModuleFileName(module, buffer, size): the path, cut to fit and always terminated
void I_kernel32_dll_GetModuleFileNameW(CPU *c) {
    char path[512];
    module_path(A0, path, sizeof path);
    uint16_t *utf16 = utf8_to_w16(path);
    size_t length = w16len(utf16);
    size_t capacity = A2;
    if (capacity) {
        size_t copied = length < capacity - 1 ? length : capacity - 1;
        memcpy(PTR(A1), utf16, copied * 2);
        wr16(A1 + 2 * copied, 0);
    }
    free(utf16);
    RET(length);
}
void I_kernel32_dll_GetModuleFileNameA(CPU *c) {
    char path[512];
    module_path(A0, path, sizeof path);
    size_t length = strlen(path);
    size_t capacity = A2;
    if (capacity) {
        size_t copied = length < capacity - 1 ? length : capacity - 1;
        memcpy(PTR(A1), path, copied);
        wr8(A1 + copied, 0);
    }
    RET(length);
}
// Dynamic loading: system DLLs are pseudo modules whose exports are our native shims.
// GetProcAddress(module, "Name") -> I_<dll>_dll_<Name>, looked up with dlsym in this executable.
#include <dlfcn.h>
#include <ctype.h>
#define ERROR_MOD_NOT_FOUND 126
#define ERROR_PROC_NOT_FOUND 127
#define ERROR_DLL_INIT_FAILED 1114
#define PSEUDO_MOD_BASE 0x7FE000000000ull
#define PSEUDO_MOD_STRIDE 0x10000   // pseudo module i + 1 is at PSEUDO_MOD_BASE + (i + 1) * PSEUDO_MOD_STRIDE
// cchromaeditorlibrary: the Razer Chroma plugin a game ships, whose every export reports "not initialized"
static const char *known_dlls[] = { "kernel32",  "kernelbase", "ntdll",     "user32",      "gdi32",
                                    "advapi32",  "shell32",    "ole32",     "oleaut32",    "shlwapi",
                                    "winmm",     "xinput1_4",  "xinput1_3", "xinput9_1_0", "xaudio2_9",
                                    "xaudio2_8", "xaudio2_7",  "dinput8",   "vulkan-1",    "bcrypt",
                                    "dbghelp",   "uxtheme",    "dwmapi",    "imm32",       "setupapi",
                                    "ws2_32",    "wsock32",    "winhttp",   "iphlpapi",    "steam_api64",
                                    "bink2w64",  "version",    "powrprof",  "combase",     "cchromaeditorlibrary",
                                    "pdh",       "security",   "secur32",   "sspicli",     "mmdevapi",
                                    NULL };
static void dll_base(const char *name, char *out, size_t size) {
    // "C:\x\KERNEL32.DLL" -> "kernel32"; api-ms-win-core-* -> kernel32
    const char *file_name = name;
    for (const char *cursor = name; *cursor; cursor++)
        if (*cursor == '\\' || *cursor == '/')
            file_name = cursor + 1;
    size_t length = 0;
    for (; file_name[length] && length < size - 1; length++)
        out[length] = (char)tolower((unsigned char)file_name[length]);
    out[length] = 0;
    char *dot = strrchr(out, '.');
    if (dot && (!strcmp(dot, ".dll") || !strcmp(dot, ".drv")))
        *dot = 0;
    if (!strncmp(out, "api-ms-win-", 11) || !strncmp(out, "ext-ms-win-", 11))
        snprintf(out, size, "kernel32");
    if (!strcmp(out, "xaudio2_9redist"))
        snprintf(out, size, "xaudio2_9");   // the redistributable copy games ship
}
static uint64_t pseudo_module(const char *name) {
    char base_name[128];
    dll_base(name, base_name, sizeof base_name);
    for (int i = 0; known_dlls[i]; i++)
        if (!strcmp(known_dlls[i], base_name))
            return PSEUDO_MOD_BASE + (uint64_t)PSEUDO_MOD_STRIDE * (i + 1);
    rt_log("[win32] LoadLibrary(%s) -> not available\n", name);
    set_last_error(ERROR_MOD_NOT_FOUND);
    return 0;
}
// Translated DLLs shipped with the game (gen_<name>/): mapped at their base on first LoadLibrary, then DllMain.
#define DLL_PROCESS_ATTACH 1
static uint64_t real_module(CPU *c, const char *name, int load) {
    char base_name[128];
    dll_base(name, base_name, sizeof base_name);
    const GModule *module = rt_find_module(base_name);
    if (!module)
        return 0;
    if (rt_module_loaded(module))
        return module->base;
    if (!load)
        return 0;
    char win_path[1024];
    int has_dir = strchr(name, '\\') || strchr(name, '/') || strchr(name, ':');
    const char *dot = strrchr(name, '.');
    snprintf(win_path, sizeof win_path, "%s%s%s%s", has_dir ? "" : rt_exe_win_dir(), has_dir ? "" : "\\", name,
             dot && !strpbrk(dot, "\\/") ? "" : ".dll");
    char *host_path = rt_module_file(module, win_path);
    int loaded = host_path && rt_load_module(module, host_path);
    free(host_path);
    if (!loaded) {
        set_last_error(ERROR_MOD_NOT_FOUND);
        return 0;
    }
    if (module->entry) {
        uint64_t args[3] = { module->base, DLL_PROCESS_ATTACH, 0 };   // DllMain(module, reason, reserved)
        if (!(uint32_t)guest_call(c, module->entry, 3, args)) {
            rt_log("[win32] %s: DllMain failed\n", module->name);
            set_last_error(ERROR_DLL_INIT_FAILED);
            return 0;
        }
    }
    return module->base;
}
static uint64_t load_library(CPU *c, const char *name) {
    // No Steam app ID (game.c): UE4's Steam plugin loads steam_api64.dll by its full ThirdParty path and must be told
    // "not there" (it does not survive SteamAPI_Init failing), while the game's own delay-load asks by bare name and
    // must get the DLL (a delay-load failure throws). The loaded DLL's SteamAPI_Init then reports false.
    char base_name[128];
    dll_base(name, base_name, sizeof base_name);
    if (!rt_game.steam_app_id && !strcasecmp(base_name, "steam_api64") && (strchr(name, '\\') || strchr(name, '/'))) {
        rt_log("[win32] LoadLibrary(%s) -> refused (no Steam app ID: engine plugin disabled)\n", name);
        set_last_error(ERROR_MOD_NOT_FOUND);
        return 0;
    }
    uint64_t module = real_module(c, name, 1);
    return module ? module : pseudo_module(name);
}
static uint64_t module_handle(CPU *c, const char *name) {
    uint64_t module = real_module(c, name, 0);
    if (module)
        return module;
    char base_name[128];
    dll_base(name, base_name, sizeof base_name);
    if (rt_find_module(base_name)) {   // a translated DLL that is not loaded yet
        set_last_error(ERROR_MOD_NOT_FOUND);
        return 0;
    }
    return pseudo_module(name);
}
static const char *module_name(uint64_t module) {
    if (module >= PSEUDO_MOD_BASE + PSEUDO_MOD_STRIDE && module < PSEUDO_MOD_BASE + (uint64_t)PSEUDO_MOD_STRIDE * 64) {
        uint64_t i = (module - PSEUDO_MOD_BASE) / PSEUDO_MOD_STRIDE - 1;
        return known_dlls[i];
    }
    return NULL;
}
void I_kernel32_dll_LoadLibraryA(CPU *c) {
    RET(load_library(c, PTR(A0)));
}
void I_kernel32_dll_LoadLibraryW(CPU *c) {
    char *name = w16_to_utf8(PTR(A0));
    RET(load_library(c, name));
    free(name);
}
void I_kernel32_dll_LoadLibraryExW(CPU *c) {
    char *name = w16_to_utf8(PTR(A0));
    RET(load_library(c, name));
    free(name);
}
void I_kernel32_dll_LoadLibraryExA(CPU *c) {
    RET(load_library(c, PTR(A0)));
}
void I_kernel32_dll_GetModuleHandleW(CPU *c) {
    if (!A0) {
        RET(gimage_base);
        return;
    }
    char *name = w16_to_utf8(PTR(A0));
    RET(module_handle(c, name));
    free(name);
}
void I_kernel32_dll_GetModuleHandleA(CPU *c) {
    RET(A0 ? module_handle(c, PTR(A0)) : gimage_base);
}
#define GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS 4
void I_kernel32_dll_GetModuleHandleExW(CPU *c) {
    uint64_t module_base = gimage_base;
    if (A0 & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) {
        const GModule *module = rt_module_at(A1);
        if (module)
            module_base = module->base;
    } else if (A1) {
        char *name = w16_to_utf8(PTR(A1));
        module_base = module_handle(c, name);
        free(name);
    }
    if (A2)
        wr64(A2, module_base);
    RET(module_base != 0);
}
void I_kernel32_dll_FreeLibrary(CPU *c) {
    RET(1);
}
static void chroma_stub(CPU *c) {   // FALSE / RZRESULT 0 / NULL, depending on the export
    RET(0);
}
void I_kernel32_dll_GetProcAddress(CPU *c) {
    const GModule *translated = rt_module_at(A0);
    if (translated && A0 == translated->base) {   // translated DLL: its own export table
        uint64_t address = rt_module_export(A0, A1);
        if (!address) {
            rt_log("[win32] GetProcAddress(%s, %s) -> not exported\n", translated->name,
                   A1 >> 16 ? (const char *)PTR(A1) : "#ordinal");
            set_last_error(ERROR_PROC_NOT_FOUND);
        }
        RET(address);
        return;
    }
    const char *dll_name = module_name(A0);
    if (dll_name && !(A1 >> 16) && !strcmp(dll_name, "xaudio2_9")) {   // xaudio2_9redist.lib imports by ordinal
        static const char *by_ordinal[] = {
            NULL,       "XAudio2Create",     "CreateAudioReverb", "CreateAudioVolumeMeter",
            "CreateFX", "X3DAudioCalculate", "X3DAudioInitialize"
        };
        char sym[96];
        void *shim = NULL;
        if (A1 >= 1 && A1 <= 6) {
            snprintf(sym, sizeof sym, "I_xaudio2_9_dll_%s", by_ordinal[A1]);
            shim = dlsym(RTLD_DEFAULT, sym);
        }
        if (shim) {
            RET(rt_host_fn((gfn)shim, strdup(sym)));
            return;
        }
        rt_log("[win32] GetProcAddress(xaudio2_9, ordinal %llu) -> not implemented\n", (unsigned long long)A1);
        set_last_error(ERROR_PROC_NOT_FOUND);
        RET(0);
        return;
    }
    if (!dll_name) {
        rt_log("[win32] GetProcAddress(%llx, %s) -> 0\n", (unsigned long long)A0,
               A1 >> 16 ? (const char *)PTR(A1) : "#ordinal");
        set_last_error(ERROR_PROC_NOT_FOUND);
        RET(0);
        return;
    }
    // an export asked for by its ordinal: the runtime names those I_<dll>_dll__<number>, as the translator does
    char export_name[64];
    if (A1 >> 16)
        snprintf(export_name, sizeof export_name, "%s", (const char *)PTR(A1));
    else
        snprintf(export_name, sizeof export_name, "_%u", (uint32_t)A1);
    char sym[256];
    char c_name[64];   // the DLL's name as it appears in C symbols
    snprintf(c_name, sizeof c_name, "%s", dll_name);
    for (char *cursor = c_name; *cursor; cursor++)
        if (*cursor == '-')
            *cursor = '_';
    if (!strcmp(c_name, "kernelbase"))
        snprintf(c_name, sizeof c_name, "kernel32");
    snprintf(sym, sizeof sym, "I_%s_dll_%s", c_name, export_name);
    void *address = dlsym(RTLD_DEFAULT, sym);
    if (!address && !strcmp(c_name, "cchromaeditorlibrary")) {
        RET(rt_host_fn(chroma_stub, "CChromaEditorLibrary.dll!*"));
        return;
    }
    if (!address) {
        rt_log("[win32] GetProcAddress(%s, %s) -> not implemented\n", dll_name, export_name);
        set_last_error(ERROR_PROC_NOT_FOUND);
        RET(0);
        return;
    }
    RET(rt_host_fn((gfn)address, strdup(sym)));
}

// ---------------- interlocked singly-linked lists / misc ----------------
void I_kernel32_dll_EncodePointer(CPU *c) {
    RET(A0);
}
void I_kernel32_dll_DecodePointer(CPU *c) {
    RET(A0);
}
// Debug output, with identical repeated lines collapsed (some messages repeat every frame):
// the first 3 are shown, then one summary per 1000.
// a game's hook on every debug line (watching for engine messages); the game defines it to use it
__attribute__((weak)) void rt_debug_line(const char *line) {
    (void)line;
}
static void debug_out(const char *line) {
    rt_debug_line(line);
    static pthread_mutex_t seen_mutex = PTHREAD_MUTEX_INITIALIZER;
    static struct {
        uint64_t hash;
        uint64_t count;
    } seen[512];
    uint64_t hash = 1469598103934665603ull;   // FNV-1a
    for (const char *cursor = line; *cursor; cursor++)
        hash = (hash ^ (uint8_t)*cursor) * 1099511628211ull;
    pthread_mutex_lock(&seen_mutex);
    int i = (int)(hash % 512);
    if (seen[i].hash != hash) {
        seen[i].hash = hash;
        seen[i].count = 0;
    }
    uint64_t count = ++seen[i].count;
    pthread_mutex_unlock(&seen_mutex);
    if (count <= 3)
        rt_log("[debug] %s", line);
    else if (count % 1000 == 0)
        rt_log("[debug] (repeated %llu times) %s", (unsigned long long)count, line);
}
void I_kernel32_dll_OutputDebugStringA(CPU *c) {
    debug_out(PTR(A0));
}
void I_kernel32_dll_OutputDebugStringW(CPU *c) {
    char *line = w16_to_utf8(PTR(A0));
    debug_out(line);
    free(line);
}
// MSVC's "set thread name" exception, whose arguments are a THREADNAME_INFO { dwType, szName, dwThreadID, dwFlags }
#define MS_VC_EXCEPTION 0x406D1388u
#define THREADNAME_INFO_TYPE 0x1000
#define THREADNAME_CALLING_THREAD 0xFFFFFFFFu
// A C++ throw ("msc" with the high bits of an exception code)
#define CXX_EXCEPTION 0xE06D7363u
#define CXX_EXCEPTION_ARGUMENTS 3
void rt_cxx_throw(CPU *c, uint64_t object, uint64_t throw_info);
void I_kernel32_dll_RaiseException(CPU *c) {
    if ((uint32_t)A0 == MS_VC_EXCEPTION) {
        uint64_t info = A3;
        if (info && (uint32_t)rd64(info) == THREADNAME_INFO_TYPE) {
            const char *name = PTR(rd64(info + 8));
            uint32_t tid = (uint32_t)rd64(info + 16);
            if (name && (tid == THREADNAME_CALLING_THREAD || tid == rt_thread_id()))
                pthread_setname_np(name);
            rt_log("[win32] thread %u named \"%s\"\n", tid == THREADNAME_CALLING_THREAD ? rt_thread_id() : tid,
                   name ? name : "");
        }
        return;   // handled: the game's __except block would ignore it
    }
    // A game with the C runtime linked in has its own _CxxThrowException, which raises this code with
    // { magic, thrown object, ThrowInfo, image base }. A rethrow ("throw;") has no object and no ThrowInfo.
    if ((uint32_t)A0 == CXX_EXCEPTION && A2 >= CXX_EXCEPTION_ARGUMENTS && A3) {
        uint64_t object = rd64(A3 + 8);
        uint64_t throw_info = rd64(A3 + 16);
        rt_cxx_throw(c, object, throw_info);   // returns only when no catch takes it
    }
    rt_log("[win32] RaiseException(code 0x%x, flags %u, %u args) from 0x%llx\n", (unsigned)A0, (unsigned)A1,
           (unsigned)A2, (unsigned long long)rd64(c->rsp));
    rt_backtrace(c);
    abort();
}

// ---------------- std handles / SList / misc startup ----------------
// the standard handles: not objects, but values that read 'STD0' to 'STD2' (handles.c's DuplicateHandle knows them)
#define STD_INPUT_HANDLE -10
#define STD_OUTPUT_HANDLE -11
#define STD_ERROR_HANDLE -12
void I_kernel32_dll_GetStdHandle(CPU *c) {
    int32_t which = (int32_t)A0;
    if (which == STD_INPUT_HANDLE)
        RET(0x5354443000000000ull);   // 'STD0'
    else if (which == STD_OUTPUT_HANDLE)
        RET(0x5354443100000000ull);   // 'STD1'
    else
        RET(0x5354443200000000ull);   // 'STD2'
}
// SLIST_HEADER, kept simple: the first entry, then the depth. One lock guards every list; an entry starts with its
// next pointer.
#define SLIST_HEADER_SIZE 16
#define SLIST_HEAD_FIRST 0
#define SLIST_HEAD_DEPTH 8
void I_kernel32_dll_InitializeSListHead(CPU *c) {
    memset(PTR(A0), 0, SLIST_HEADER_SIZE);
}
static pthread_mutex_t slist_mutex = PTHREAD_MUTEX_INITIALIZER;
void I_kernel32_dll_InterlockedPushEntrySList(CPU *c) {
    pthread_mutex_lock(&slist_mutex);
    uint64_t old = rd64(A0 + SLIST_HEAD_FIRST);
    wr64(A1, old);
    wr64(A0 + SLIST_HEAD_FIRST, A1);
    wr16(A0 + SLIST_HEAD_DEPTH, rd16(A0 + SLIST_HEAD_DEPTH) + 1);
    pthread_mutex_unlock(&slist_mutex);
    RET(old);
}
void I_kernel32_dll_InterlockedPopEntrySList(CPU *c) {
    pthread_mutex_lock(&slist_mutex);
    uint64_t top = rd64(A0 + SLIST_HEAD_FIRST);
    if (top) {
        wr64(A0 + SLIST_HEAD_FIRST, rd64(top));
        wr16(A0 + SLIST_HEAD_DEPTH, rd16(A0 + SLIST_HEAD_DEPTH) - 1);
    }
    pthread_mutex_unlock(&slist_mutex);
    RET(top);
}
void I_kernel32_dll_InterlockedFlushSList(CPU *c) {
    pthread_mutex_lock(&slist_mutex);
    uint64_t top = rd64(A0 + SLIST_HEAD_FIRST);
    wr64(A0 + SLIST_HEAD_FIRST, 0);
    wr16(A0 + SLIST_HEAD_DEPTH, 0);
    pthread_mutex_unlock(&slist_mutex);
    RET(top);
}
#define CONTEXT_SIZE 0x4d0   // the x64 CONTEXT
void I_kernel32_dll_RtlCaptureContext(CPU *c) {
    memset(PTR(A0), 0, CONTEXT_SIZE);
}
void I_kernel32_dll_RtlLookupFunctionEntry(CPU *c) {
    if (A1)
        wr64(A1, gimage_base);
    RET(0);
}
void I_kernel32_dll_RtlVirtualUnwind(CPU *c) {
    RET(0);
}

#define FILE_TYPE_DISK 1
#define FILE_TYPE_CHAR 2
void I_kernel32_dll_GetFileType(CPU *c) {
    uint64_t handle = A0;   // the standard handles (GetStdHandle's 'STD0' to 'STD2') are the console
    RET((handle >> 32) == 0x53544430 || (handle >> 32) == 0x53544431 || (handle >> 32) == 0x53544432 ? FILE_TYPE_CHAR
                                                                                                     : FILE_TYPE_DISK);
}
// MEMORYSTATUSEX (64 bytes) and the x64 MEMORYSTATUS (56), whose fields line up: 16 GB of memory, 12 GB free
#define MEMSTATUS_LENGTH 0
#define MEMSTATUS_LOAD 4
#define MEMSTATUS_TOTAL_PHYS 8
#define MEMSTATUS_AVAIL_PHYS 16
#define MEMSTATUS_TOTAL_PAGEFILE 24
#define MEMSTATUS_AVAIL_PAGEFILE 32
#define MEMSTATUS_TOTAL_VIRTUAL 40
#define MEMSTATUS_AVAIL_VIRTUAL 48
#define MEMSTATUS_AVAIL_EXTENDED 56   // MEMORYSTATUSEX only
#define MEMORYSTATUS_SIZE 56
void I_kernel32_dll_GlobalMemoryStatusEx(CPU *c) {
    uint64_t status = A0;
    uint64_t total = 16ull << 30;
    uint64_t avail = 12ull << 30;
    wr32(status + MEMSTATUS_LOAD, 25);   // percent
    wr64(status + MEMSTATUS_TOTAL_PHYS, total);
    wr64(status + MEMSTATUS_AVAIL_PHYS, avail);
    wr64(status + MEMSTATUS_TOTAL_PAGEFILE, total * 2);
    wr64(status + MEMSTATUS_AVAIL_PAGEFILE, avail * 2);
    wr64(status + MEMSTATUS_TOTAL_VIRTUAL, 128ull << 40);
    wr64(status + MEMSTATUS_AVAIL_VIRTUAL, 120ull << 40);
    wr64(status + MEMSTATUS_AVAIL_EXTENDED, 0);
    RET(1);
}
void I_kernel32_dll_GlobalMemoryStatus(CPU *c) {
    uint64_t status = A0;
    wr32(status + MEMSTATUS_LENGTH, MEMORYSTATUS_SIZE);
    wr32(status + MEMSTATUS_LOAD, 25);
    wr64(status + MEMSTATUS_TOTAL_PHYS, 16ull << 30);
    wr64(status + MEMSTATUS_AVAIL_PHYS, 12ull << 30);
    wr64(status + MEMSTATUS_TOTAL_PAGEFILE, 32ull << 30);
    wr64(status + MEMSTATUS_AVAIL_PAGEFILE, 24ull << 30);
    wr64(status + MEMSTATUS_TOTAL_VIRTUAL, 128ull << 40);
    wr64(status + MEMSTATUS_AVAIL_VIRTUAL, 120ull << 40);
}

// GlobalAlloc/LocalAlloc return plain pointers, so the "handle" is the memory itself
void I_kernel32_dll_GlobalLock(CPU *c) {
    RET(A0);
}
void I_kernel32_dll_GlobalUnlock(CPU *c) {
    RET(1);
}
void I_kernel32_dll_GlobalHandle(CPU *c) {
    RET(A0);
}
void I_kernel32_dll_GlobalFlags(CPU *c) {
    RET(0);
}
size_t rt_heap_size(void *block);
void *rt_heap_realloc(void *old, size_t size, int zero);
void I_kernel32_dll_GlobalSize(CPU *c) {
    RET(A0 ? rt_heap_size(PTR(A0)) : 0);
}
void I_kernel32_dll_LocalSize(CPU *c) {
    RET(A0 ? rt_heap_size(PTR(A0)) : 0);
}
// GlobalReAlloc/LocalReAlloc(mem, bytes, flags): fixed memory only, as handles are pointers
void I_kernel32_dll_GlobalReAlloc(CPU *c) {
    RET(G(rt_heap_realloc(PTR(A0), A1, ((uint32_t)A2 & LMEM_ZEROINIT) != 0)));
}
void I_kernel32_dll_LocalReAlloc(CPU *c) {
    RET(G(rt_heap_realloc(PTR(A0), A1, ((uint32_t)A2 & LMEM_ZEROINIT) != 0)));
}

// ---------------- version checks ----------------
// VerSetConditionMask(mask, typeMask, condition): 3 bits per type, at the position of typeMask's lowest set bit
void I_kernel32_dll_VerSetConditionMask(CPU *c) {
    uint64_t mask = A0;
    uint32_t type = (uint32_t)A1;
    uint8_t condition = (uint8_t)A2;
    if (type) {
        int index = __builtin_ctz(type);
        if (index < 8)
            mask |= (uint64_t)(condition & 7) << (index * 3);
    }
    RET(mask);
}
// VerifyVersionInfoA(OSVERSIONINFOEXA*, typeMask, conditionMask) against the Windows 10 the runtime reports
// (10.0.19045, service pack 0). OSVERSIONINFOEXA continues OSVERSIONINFO with szCSDVersion[128],
// wServicePackMajor and wServicePackMinor.
#define VER_EQUAL 1
#define VER_GREATER 2
#define VER_GREATER_EQUAL 3
#define VER_LESS 4
#define VER_LESS_EQUAL 5
// the type mask bits, and the bit index of each (its condition's position in the mask)
#define VER_MINORVERSION 0x1
#define VER_MAJORVERSION 0x2
#define VER_BUILDNUMBER 0x4
#define VER_PLATFORMID 0x8
#define VER_SERVICEPACKMAJOR 0x20
#define VER_MINORVERSION_INDEX 0
#define VER_MAJORVERSION_INDEX 1
#define VER_BUILDNUMBER_INDEX 2
#define VER_PLATFORMID_INDEX 3
#define VER_SERVICEPACKMAJOR_INDEX 5
#define ERROR_OLD_WIN_VERSION 1150
static int ver_cond(uint64_t mask, int index, uint64_t have, uint64_t want) {
    switch ((mask >> (index * 3)) & 7) {
    case VER_EQUAL:
        return have == want;
    case VER_GREATER:
        return have > want;
    case VER_GREATER_EQUAL:
        return have >= want;
    case VER_LESS:
        return have < want;
    case VER_LESS_EQUAL:
        return have <= want;
    }
    return 1;
}
// wServicePackMajor's offset: the W form is the same up to szCSDVersion, which is WCHAR[128] there
#define OSVERSIONINFOEXA_SERVICE_PACK 148
#define OSVERSIONINFOEXW_SERVICE_PACK 276
static void verify_version(CPU *c, uint32_t service_pack_offset);
void I_kernel32_dll_VerifyVersionInfoA(CPU *c) {
    verify_version(c, OSVERSIONINFOEXA_SERVICE_PACK);
}
void I_kernel32_dll_VerifyVersionInfoW(CPU *c) {
    verify_version(c, OSVERSIONINFOEXW_SERVICE_PACK);
}
static void verify_version(CPU *c, uint32_t service_pack_offset) {
    uint64_t version_info = A0;
    uint64_t mask = A2;
    uint32_t type = (uint32_t)A1;   // (versionInfo, typeMask, conditionMask): all in registers
    // major.minor.servicepack compare together when they're all asked for, as Windows does
    uint64_t have = ((uint64_t)WINDOWS_MAJOR << 32);
    uint64_t want = ((uint64_t)rd32(version_info + OSVERSIONINFO_MAJOR) << 32) |
                    ((uint64_t)rd32(version_info + OSVERSIONINFO_MINOR) << 16) |
                    rd16(version_info + service_pack_offset);
    int ok = 1;
    if (type & (VER_MAJORVERSION | VER_MINORVERSION | VER_SERVICEPACKMAJOR)) {
        int index = (type & VER_MAJORVERSION)   ? VER_MAJORVERSION_INDEX
                    : (type & VER_MINORVERSION) ? VER_MINORVERSION_INDEX
                                                : VER_SERVICEPACKMAJOR_INDEX;
        ok = ver_cond(mask, index, have, want);
    }
    if (ok && (type & VER_BUILDNUMBER))
        ok = ver_cond(mask, VER_BUILDNUMBER_INDEX, WINDOWS_BUILD, rd32(version_info + OSVERSIONINFO_BUILD));
    if (ok && (type & VER_PLATFORMID))
        ok = ver_cond(mask, VER_PLATFORMID_INDEX, VER_PLATFORM_WIN32_NT, rd32(version_info + OSVERSIONINFO_PLATFORM));
    if (!ok)
        set_last_error(ERROR_OLD_WIN_VERSION);
    RET(ok);
}

// ---------------- file mappings ----------------
// CreateFileMappingA(file, sa, protect, sizeHigh, sizeLow, name): anonymous (file = INVALID_HANDLE_VALUE) memory, or a
// file's contents mapped copy-on-write (a private copy: writes through the view are not written back; a game's 4 GB
// pak file costs nothing until its pages are touched). Named mappings are
// shared within the process; a second create of a name returns the same object with ERROR_ALREADY_EXISTS.
#include "handles.h"
#include <sys/stat.h>
#include <sys/mman.h>
typedef struct {
    void *mem;
    uint64_t size;
    int mapped;
    char name[128];
} Mapping;
static pthread_mutex_t mappings_mutex = PTHREAD_MUTEX_INITIALIZER;
#define MAX_NAMED_MAPPINGS 64
static struct {
    char name[128];
    uint64_t handle;
} named_maps[MAX_NAMED_MAPPINGS];   // named mappings, for a second create of a name
static void mapping_close(HObj *object) {
    Mapping *mapping = object->data;
    if (mapping) {
        pthread_mutex_lock(&mappings_mutex);
        for (int i = 0; i < MAX_NAMED_MAPPINGS; i++)
            if (named_maps[i].handle == object->handle)
                named_maps[i].handle = 0;
        pthread_mutex_unlock(&mappings_mutex);
        if (mapping->mapped)
            munmap(mapping->mem, mapping->size);
        else
            free(mapping->mem);
        free(mapping);
    }
    object->data = NULL;
}
void I_kernel32_dll_CreateFileMappingA(CPU *c) {
    uint64_t file = A0;
    uint64_t size = ((uint64_t)(uint32_t)A3 << 32) | (uint32_t)AN(4);
    uint64_t name_address = AN(5);
    const char *name = name_address ? (const char *)PTR(name_address) : NULL;
    if (name && *name) {   // the same name again: the same mapping
        pthread_mutex_lock(&mappings_mutex);
        for (int i = 0; i < MAX_NAMED_MAPPINGS; i++) {
            if (!named_maps[i].handle || strcmp(named_maps[i].name, name))
                continue;
            HObj *object = h_get(named_maps[i].handle);
            if (object && object->close == mapping_close) {
                object->refs++;
                uint64_t handle = named_maps[i].handle;
                pthread_mutex_unlock(&mappings_mutex);
                set_last_error(ERROR_ALREADY_EXISTS);
                RET(handle);
                return;
            }
        }
        pthread_mutex_unlock(&mappings_mutex);
    }
    Mapping *mapping = calloc(1, sizeof *mapping);
    if (file != INVALID_HANDLE_VALUE && file) {
        HObj *file_object = h_get(file);
        if (!file_object || file_object->type != HT_FILE) {
            free(mapping);
            set_last_error(ERROR_INVALID_HANDLE);
            RET(0);
            return;
        }
        struct stat info;
        if (fstat(file_object->fd, &info)) {
            free(mapping);
            set_last_error(ERROR_ACCESS_DENIED);
            RET(0);
            return;
        }
        if (!size)
            size = (uint64_t)info.st_size;
        if (size && size <= (uint64_t)info.st_size) {
            mapping->mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE, file_object->fd, 0);
            if (mapping->mem == MAP_FAILED)
                mapping->mem = NULL;
            else
                mapping->mapped = 1;
        }
        if (!mapping->mem) {   // larger than the file (the rest reads as zero), or not mappable: a copy, read in pieces
            mapping->mem = calloc(1, size ? size : 1);   // (one read() takes at most 2 GB)
            uint64_t readable = (uint64_t)info.st_size < size ? (uint64_t)info.st_size : size;
            uint64_t done = 0;
            while (mapping->mem && done < readable) {
                ssize_t got = pread(file_object->fd, (uint8_t *)mapping->mem + done,
                                    (size_t)(readable - done < (1u << 30) ? readable - done : (1u << 30)), (off_t)done);
                if (got <= 0)
                    break;
                done += (uint64_t)got;
            }
        }
    } else {
        if (!size) {
            free(mapping);
            set_last_error(ERROR_INVALID_PARAMETER);
            RET(0);
            return;
        }
        mapping->mem = calloc(1, size);
    }
    if (!mapping->mem) {
        free(mapping);
        set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        RET(0);
        return;
    }
    mapping->size = size;
    if (name)
        snprintf(mapping->name, sizeof mapping->name, "%s", name);
    HObj *object = h_alloc(HT_OTHER);
    object->data = mapping;
    object->close = mapping_close;
    uint64_t handle = h_new(object);
    if (name && *name) {
        pthread_mutex_lock(&mappings_mutex);
        for (int i = 0; i < MAX_NAMED_MAPPINGS; i++)
            if (!named_maps[i].handle) {
                snprintf(named_maps[i].name, sizeof named_maps[i].name, "%s", name);
                named_maps[i].handle = handle;
                break;
            }
        pthread_mutex_unlock(&mappings_mutex);
    }
    set_last_error(0);
    RET(handle);
}
// MapViewOfFile(mapping, access, offsetHigh, offsetLow, bytes): views share the mapping's memory
void I_kernel32_dll_MapViewOfFile(CPU *c) {
    HObj *object = h_get(A0);
    if (!object || object->close != mapping_close || !object->data) {
        set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
        return;
    }
    Mapping *mapping = object->data;
    uint64_t offset = ((uint64_t)(uint32_t)A2 << 32) | (uint32_t)A3;
    if (offset > mapping->size) {
        set_last_error(ERROR_INVALID_PARAMETER);
        RET(0);
        return;
    }
    RET(G((uint8_t *)mapping->mem + offset));
}
void I_kernel32_dll_MapViewOfFileEx(CPU *c) {
    I_kernel32_dll_MapViewOfFile(c);
}
void I_kernel32_dll_UnmapViewOfFile(CPU *c) {   // the memory belongs to the mapping (freed when it closes)
    RET(1);
}

// ---------------- messages and processes ----------------
// FormatMessageA(flags, source, id, lang, buffer, size, args): system messages as "Error <n>." (no message
// tables); FORMAT_MESSAGE_ALLOCATE_BUFFER returns a LocalAlloc'd buffer through buffer
#define FORMAT_MESSAGE_ALLOCATE_BUFFER 0x100
#define FORMAT_MESSAGE_FROM_STRING 0x400
#define FORMAT_MESSAGE_FROM_HMODULE 0x800
#define ERROR_MR_MID_NOT_FOUND 317
void I_kernel32_dll_FormatMessageA(CPU *c) {
    uint32_t flags = (uint32_t)A0;
    uint32_t id = (uint32_t)A2;
    uint32_t size = (uint32_t)AN(5);
    uint64_t buffer = AN(4);
    char text[96];
    if (flags & FORMAT_MESSAGE_FROM_HMODULE) {   // no message tables
        set_last_error(ERROR_MR_MID_NOT_FOUND);
        RET(0);
        return;
    }
    if (flags & FORMAT_MESSAGE_FROM_STRING)
        snprintf(text, sizeof text, "%s", (const char *)PTR(A1));   // inserts left as is
    else
        snprintf(text, sizeof text, id == 0 ? "The operation completed successfully.\r\n" : "Error %u.\r\n", id);
    size_t length = strlen(text);
    if (flags & FORMAT_MESSAGE_ALLOCATE_BUFFER) {
        char *allocated = rt_heap_alloc(length + 1 > size ? length + 1 : size, 0);
        if (!allocated) {
            set_last_error(ERROR_NOT_ENOUGH_MEMORY);
            RET(0);
            return;
        }
        memcpy(allocated, text, length + 1);
        wr64(buffer, G(allocated));
    } else {
        if (!buffer || size <= length) {
            set_last_error(ERROR_INSUFFICIENT_BUFFER);
            RET(0);
            return;
        }
        memcpy(PTR(buffer), text, length + 1);
    }
    RET(length);
}
#define SELF_PID 0x1000   // what GetCurrentProcessId reports (teb.c)
// OpenProcess(access, inherit, pid): this process only (its pseudo handle); GetProcessId(handle)
void I_kernel32_dll_OpenProcess(CPU *c) {
    if ((uint32_t)A2 == SELF_PID) {
        RET(CURRENT_PROCESS_HANDLE);
        return;
    }
    set_last_error(ERROR_INVALID_PARAMETER);
    RET(0);
}
void I_kernel32_dll_GetProcessId(CPU *c) {
    if (A0 == CURRENT_PROCESS_HANDLE) {
        RET(SELF_PID);
        return;
    }
    set_last_error(ERROR_INVALID_HANDLE);
    RET(0);
}

// ---------------- psapi: this process and its modules ----------------
// EnumProcesses(pids, bytes, *needed)
void I_psapi_dll_EnumProcesses(CPU *c) {
    if ((uint32_t)A1 >= 4 && A0)
        wr32(A0, SELF_PID);
    if (A2)
        wr32(A2, 4);
    RET(1);
}
// EnumProcessModules(process, modules, bytes, *needed): the executable's image
void I_psapi_dll_EnumProcessModules(CPU *c) {
    if ((uint32_t)A2 >= 8 && A1)
        wr64(A1, gimage_base);
    if (A3)
        wr32(A3, 8);
    RET(1);
}
// GetModuleBaseNameA(process, module, name, size): the module file's name, as GetModuleFileName gives it
void I_psapi_dll_GetModuleBaseNameA(CPU *c) {
    char path[512];
    module_path(A1 ? A1 : gimage_base, path, sizeof path);
    const char *name = strrchr(path, '\\');
    name = name ? name + 1 : path;
    uint32_t size = (uint32_t)A3;
    if (!size || !A2) {
        RET(0);
        return;
    }
    size_t length = strlen(name);
    if (length >= size)
        length = size - 1;
    memcpy(PTR(A2), name, length);
    wr8(A2 + length, 0);
    RET(length);
}

// GetProfileIntA(app, key, default): there is no win.ini, so the default
void I_kernel32_dll_GetProfileIntA(CPU *c) {
    RET((uint32_t)A2);
}

// GetThreadTimes(thread, *creation, *exit, *kernel, *user): FILETIMEs in 100 ns units. The CPU times come from the
// host: the calling thread (GetCurrentThread's pseudo handle) or any running thread by its handle (the engine's
// performance overlay samples its worker threads this way: zeros hid their CPU rows).
#include "host/process.h"
// The CPU times of another running thread; 0 when the handle isn't one or the host can't tell.
static int other_thread_cpu_time(uint64_t handle, uint64_t *user_ns, uint64_t *kernel_ns) {
    h_lock();
    HObj *object = h_get(handle);
    int running = object && object->type == HT_THREAD && object->pt && !object->state;
    pthread_t thread = running ? object->pt : 0;
    h_unlock();
    return running && host_thread_cpu_time_of(thread, user_ns, kernel_ns);
}
void I_kernel32_dll_GetThreadTimes(CPU *c) {
    uint64_t kernel = 0;
    uint64_t user = 0;
    uint64_t user_ns;
    uint64_t kernel_ns;
    int known;
    if (A0 == CURRENT_THREAD_HANDLE)
        known = host_thread_cpu_time(&user_ns, &kernel_ns);
    else
        known = other_thread_cpu_time(A0, &user_ns, &kernel_ns);
    if (known) {   // FILETIME counts 100 ns units
        user = user_ns / 100;
        kernel = kernel_ns / 100;
    }
    if (A1)
        wr64(A1, 0);
    if (A2)
        wr64(A2, 0);
    if (A3)
        wr64(A3, kernel);
    if (AN(4))
        wr64(AN(4), user);
    RET(1);
}

// Add/RemoveVectoredExceptionHandler: guest exceptions are never dispatched to handlers here (a fault is reported by
// the runtime's own crash handler), so registration only hands back a non-NULL cookie, as the caller checks for one.
void I_kernel32_dll_AddVectoredExceptionHandler(CPU *c) {
    static uint64_t cookie;
    RET(G(&cookie));
}
void I_kernel32_dll_RemoveVectoredExceptionHandler(CPU *c) {
    RET(1);
}
