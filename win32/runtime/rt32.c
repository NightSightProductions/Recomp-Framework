// win32 runtime core: the guest address space, image loader, import binding, indirect dispatch, guest heap,
// threads/TEB, CPU helpers (CPUID, x87/SSE rounding, 80-bit floats) and crash reporting.
#include "rt32.h"
#include <sys/mman.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <execinfo.h>

int rt_verbose;
static pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;
void rt_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    pthread_mutex_lock(&log_mu);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    pthread_mutex_unlock(&log_mu);
    va_end(ap);
}
void rt_fatal(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[rt] fatal: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    abort();
}

// ---------------- guest address space ----------------
// The whole 4 GiB window is reserved PROT_NONE at GUEST_BASE. vm_* hands out 64 KiB-granular regions of it, the
// way VirtualAlloc does; everything the guest allocates (heap, stacks, TEBs) comes from there.
// The window is never re-mmapped after startup (only mprotect and madvise): a GPU buffer wrapping guest memory
// (rt_guest_window_hook, e.g. a Metal renderer's newBufferWithBytesNoCopy) would keep seeing the old pages. Released
// regions are marked dirty and zeroed when they are handed out again.
#define VM_GRAN 0x10000u
#define VM_LO 0x01000000u   // above the image (0x400000 + ~10 MB)
#define VM_HI 0xFF000000u   // host-function trampolines live above
#define VM_UNITS ((VM_HI - VM_LO) / VM_GRAN)
static uint32_t vm_owner[VM_UNITS];   // unit -> first unit of its allocation + 1 (0 = free)
static uint32_t vm_len[VM_UNITS];   // at the first unit: allocation length in units
static uint8_t vm_commit_prot[VM_UNITS];
static uint8_t vm_dirty[VM_UNITS];   // released since its last use: zero it before handing it out
static pthread_mutex_t vm_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t vm_hint = 0;

static int host_prot(uint32_t protection) {
    switch (protection & 0xFF) {
    case 0x01:
        return PROT_NONE;   // PAGE_NOACCESS
    case 0x02:
    case 0x10:
    case 0x20:
        return PROT_READ;   // READONLY, EXECUTE, EXECUTE_READ
    default:
        return PROT_READ | PROT_WRITE;   // READWRITE, EXECUTE_READWRITE, WRITECOPY...
    }
}

uint32_t gvm_alloc(uint32_t addr, uint32_t size, int commit, uint32_t prot) {
    if (!size)
        return 0;
    uint32_t units = (uint32_t)(((uint64_t)size + VM_GRAN - 1) / VM_GRAN);
    pthread_mutex_lock(&vm_mu);
    uint32_t first = 0;
    if (addr) {
        uint32_t unit = (addr & ~(VM_GRAN - 1)) < VM_LO ? 0 : ((addr & ~(VM_GRAN - 1)) - VM_LO) / VM_GRAN;
        if (addr >= VM_LO && unit < VM_UNITS && vm_owner[unit]) {
            // commit inside an existing reservation
            uint32_t commit_start = addr & ~0xFFFu;
            uint32_t commit_end = (uint32_t)(((uint64_t)addr + size + 0xFFF) & ~0xFFFull);
            if (commit)
                mprotect(G2H(commit_start), commit_end - commit_start, host_prot(prot));
            pthread_mutex_unlock(&vm_mu);
            return addr & ~0xFFFu;
        }
        if (addr < VM_LO || unit + units > VM_UNITS) {
            pthread_mutex_unlock(&vm_mu);
            return 0;
        }
        for (uint32_t k = 0; k < units; k++)
            if (vm_owner[unit + k]) {
                pthread_mutex_unlock(&vm_mu);
                return 0;
            }
        first = unit;
    } else {
        uint32_t run = 0;
        uint32_t unit = vm_hint;
        uint32_t scanned = 0;
        for (; scanned < VM_UNITS; scanned++, unit++) {
            if (unit >= VM_UNITS) {
                unit = 0;
                run = 0;
            }
            if (vm_owner[unit]) {
                run = 0;
                continue;
            }
            if (++run == units) {
                first = unit + 1 - units;
                break;
            }
        }
        if (run != units) {
            pthread_mutex_unlock(&vm_mu);
            return 0;
        }
        vm_hint = first + units;
    }
    for (uint32_t k = 0; k < units; k++)
        vm_owner[first + k] = first + 1;
    vm_len[first] = units;
    vm_commit_prot[first] = (uint8_t)prot;
    uint32_t guest_address = VM_LO + first * VM_GRAN;
    // fresh memory reads as zero, like VirtualAlloc's
    for (uint32_t k = 0; k < units; k++)
        if (vm_dirty[first + k]) {
            uint8_t *host_page = G2H(guest_address + k * VM_GRAN);
            mprotect(host_page, VM_GRAN, PROT_READ | PROT_WRITE);
            // pages marked reusable can otherwise still be discarded later
            madvise(host_page, VM_GRAN, MADV_FREE_REUSE);
            memset(host_page, 0, VM_GRAN);
            mprotect(host_page, VM_GRAN, PROT_NONE);
            vm_dirty[first + k] = 0;
        }
    if (commit)
        mprotect(G2H(guest_address), (size_t)units * VM_GRAN, host_prot(prot));
    pthread_mutex_unlock(&vm_mu);
    return guest_address;
}

int gvm_free(uint32_t addr) {
    if (addr < VM_LO || addr >= VM_HI)
        return 0;
    pthread_mutex_lock(&vm_mu);
    uint32_t unit = (addr - VM_LO) / VM_GRAN;
    if (!vm_owner[unit] || vm_owner[unit] != unit + 1) {
        pthread_mutex_unlock(&vm_mu);
        return 0;
    }
    uint32_t units = vm_len[unit];
    for (uint32_t k = 0; k < units; k++) {
        vm_owner[unit + k] = 0;
        vm_dirty[unit + k] = 1;
    }
    mprotect(G2H(addr), (size_t)units * VM_GRAN, PROT_READ | PROT_WRITE);
    madvise(G2H(addr), (size_t)units * VM_GRAN, MADV_FREE_REUSABLE);   // give the pages back; zeroed on reuse
    mprotect(G2H(addr), (size_t)units * VM_GRAN, PROT_NONE);
    if (unit < vm_hint)
        vm_hint = unit;
    pthread_mutex_unlock(&vm_mu);
    return 1;
}

int gvm_protect(uint32_t addr, uint32_t size, uint32_t prot) {
    uint32_t start = addr & ~0xFFFu;
    uint64_t end = ((uint64_t)addr + size + 0xFFF) & ~0xFFFull;
    return mprotect(G2H(start), (size_t)(end - start), host_prot(prot)) == 0;
}

int gvm_query(uint32_t addr, uint32_t *base, uint32_t *size, uint32_t *state, uint32_t *prot) {
    if (addr < VM_LO || addr >= VM_HI) {   // MEM_FREE
        *base = addr & ~0xFFFFu;
        *size = VM_GRAN;
        *state = 0x10000;
        *prot = 1;
        return 1;
    }
    uint32_t unit = (addr - VM_LO) / VM_GRAN;
    if (!vm_owner[unit]) {
        uint32_t free_end = unit;
        while (free_end < VM_UNITS && !vm_owner[free_end])
            free_end++;
        *base = VM_LO + unit * VM_GRAN;
        *size = (free_end - unit) * VM_GRAN;
        *state = 0x10000;
        *prot = 1;
        return 1;
    }
    uint32_t first = vm_owner[unit] - 1;
    *base = VM_LO + first * VM_GRAN;
    *size = vm_len[first] * VM_GRAN;
    *state = 0x1000;
    *prot = vm_commit_prot[first] ? vm_commit_prot[first] : 4;
    return 1;
}

// ---------------- guest heap ----------------
// Size classes of 16-byte steps up to 1 KiB, then powers of two up to 256 KiB, carved from 4 MiB arenas; larger
// blocks are their own vm regions. Each block has an 8-byte header {size class or 0xFFFF, size}.
#define NCLASS 80
static uint32_t heap_free[NCLASS];
static uint32_t arena_cur;
static uint32_t arena_end;
static pthread_mutex_t heap_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t class_size(int class_index) {
    return class_index < 64 ? 16u * (uint32_t)(class_index + 1) : 1024u << (class_index - 63);
}
static int size_class(uint32_t size) {
    if (size <= 1024)
        return size ? (int)((size + 15) / 16) - 1 : 0;
    int class_index = 64;
    uint32_t class_bytes = 2048;
    while (class_bytes < size) {
        class_bytes <<= 1;
        class_index++;
    }
    return class_index < NCLASS ? class_index : -1;
}
uint32_t gmalloc(uint32_t size) {
    int class_index = size_class(size);
    if (class_index < 0 || class_size(class_index) > 256 * 1024) {
        uint32_t region = gvm_alloc(0, size + 16, 1, 4);
        if (!region)
            return 0;
        wrs32(region + 8, 0xFFFF);
        wrs32(region + 12, size);   // same header slots (block-8, block-4) as class blocks
        return region + 16;   // 16-byte aligned like the x86 CRT
    }
    uint32_t block_size = class_size(class_index);
    pthread_mutex_lock(&heap_mu);
    uint32_t block = heap_free[class_index];
    if (block)
        heap_free[class_index] = rds32(block);
    else {
        uint32_t need = block_size + 16;
        if (arena_cur + need > arena_end) {
            uint32_t region = gvm_alloc(0, 4u << 20, 1, 4);
            if (!region) {
                pthread_mutex_unlock(&heap_mu);
                return 0;
            }
            arena_cur = region;
            arena_end = region + (4u << 20);
        }
        block = arena_cur + 16;
        arena_cur += need;
    }
    pthread_mutex_unlock(&heap_mu);
    wrs32(block - 8, (uint32_t)class_index);
    wrs32(block - 4, size);
    return block;
}
uint32_t gmsize(uint32_t block) {
    return block ? rds32(block - 4) : 0;
}
void gfree(uint32_t block) {
    if (!block)
        return;
    uint32_t class_index = rds32(block - 8);
    if (class_index == 0xFFFF) {
        gvm_free(block - 16);
        return;
    }
    if (class_index >= NCLASS) {
        rt_log("[heap] free of bad pointer 0x%x", block);
        return;
    }
    pthread_mutex_lock(&heap_mu);
    wrs32(block, heap_free[class_index]);
    heap_free[class_index] = block;
    pthread_mutex_unlock(&heap_mu);
}
uint32_t gcalloc(uint32_t count, uint32_t size) {
    uint64_t total = (uint64_t)count * size;
    if (total > 0xFFFFFFF0u)
        return 0;
    uint32_t block = gmalloc((uint32_t)total);
    if (block)
        memset(G2H(block), 0, (size_t)total);
    return block;
}
uint32_t grealloc(uint32_t block, uint32_t size) {
    if (!block)
        return gmalloc(size);
    if (!size) {
        gfree(block);
        return 0;
    }
    uint32_t old_size = gmsize(block);
    uint32_t class_index = rds32(block - 8);
    if (class_index < NCLASS && size <= class_size((int)class_index)) {
        wrs32(block - 4, size);
        return block;
    }
    uint32_t moved = gmalloc(size);
    if (!moved)
        return 0;
    memcpy(G2H(moved), G2H(block), old_size < size ? old_size : size);
    gfree(block);
    return moved;
}
uint32_t gstrdup(const char *s) {
    size_t size = strlen(s) + 1;
    uint32_t copy = gmalloc((uint32_t)size);
    memcpy(G2H(copy), s, size);
    return copy;
}

// ---------------- host functions callable from the guest ----------------
// Import shims and runtime callbacks get synthetic guest addresses in [HOSTFN_BASE, +16*NHOSTFN): calling one
// (an IAT slot, a GetProcAddress result) dispatches to the native function.
#define HOSTFN_BASE 0xFF000000u
#define NHOSTFN 65536
static gfn hostfns[NHOSTFN];
static void (*hostfns_ctx[NHOSTFN])(CPU *, uintptr_t);
static uintptr_t hostctx[NHOSTFN];
static const char *hostnames[NHOSTFN];
static int nhostfn;
uint32_t rt_host_fn_ctx(void (*function)(CPU *, uintptr_t), uintptr_t ctx, const char *name) {
    int i = __atomic_fetch_add(&nhostfn, 1, __ATOMIC_SEQ_CST);
    if (i >= NHOSTFN)
        rt_fatal("too many host functions");
    hostfns_ctx[i] = function;
    hostctx[i] = ctx;
    hostnames[i] = name;
    return HOSTFN_BASE + 16u * (uint32_t)i;
}
uint32_t rt_host_fn(gfn function, const char *name) {
    for (int i = 0; i < nhostfn; i++)
        if (hostfns[i] == function)
            return HOSTFN_BASE + 16u * (uint32_t)i;
    int i = __atomic_fetch_add(&nhostfn, 1, __ATOMIC_SEQ_CST);
    if (i >= NHOSTFN)
        rt_fatal("too many host functions");
    hostfns[i] = function;
    hostnames[i] = name;
    return HOSTFN_BASE + 16u * (uint32_t)i;
}

// ---------------- dispatch ----------------
gfn *rt_fast_tab;
uint32_t rt_fast_lo;
uint32_t rt_fast_n;

static const char *func_name(uint32_t address, char *buf, size_t size) {
    if (address >= HOSTFN_BASE && address < HOSTFN_BASE + 16u * NHOSTFN) {
        const char *name = hostnames[(address - HOSTFN_BASE) / 16];
        snprintf(buf, size, "%s", name ? name : "host fn");
        return buf;
    }
    int lo = 0;
    int hi = ngfuncs - 1;
    int best = -1;
    while (lo <= hi) {
        int middle = (lo + hi) / 2;
        if (gfuncs[middle].addr <= address) {
            best = middle;
            lo = middle + 1;
        } else
            hi = middle - 1;
    }
    if (best < 0)
        snprintf(buf, size, "0x%x", address);
    else
        snprintf(buf, size, "F_%x+0x%x", gfuncs[best].addr, address - gfuncs[best].addr);
    return buf;
}

static void guest_backtrace(CPU *c) {
    char name_buffer[96];
    fprintf(stderr, "[rt]   in %s  eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x\n",
            func_name(c->fn, name_buffer, sizeof name_buffer), c->eax, c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi,
            c->edi);
    fprintf(stderr, "[rt]   stack:");
    for (int k = 0; k < 24; k++) {
        uint32_t slot = c->esp + 4 * k;
        if (slot < c->stack_lo || slot + 4 > c->stack_hi)
            break;
        uint32_t value = rds32(slot);
        if ((value >= gimage_base && value < gimage_base + gimage_size))
            fprintf(stderr, " [%d]%s", k, func_name(value, name_buffer, sizeof name_buffer));
    }
    fprintf(stderr, "\n");
}

void call_ind_slow(CPU *c, uint32_t target) {
    if (target >= HOSTFN_BASE && target < HOSTFN_BASE + 16u * NHOSTFN &&
        (hostfns[(target - HOSTFN_BASE) / 16] || hostfns_ctx[(target - HOSTFN_BASE) / 16])) {
        uint32_t i = (target - HOSTFN_BASE) / 16;
        if (hostfns[i])
            hostfns[i](c);
        else
            hostfns_ctx[i](c, hostctx[i]);
        c->esp += 4;   // the guest `ret` of a native function: pop the return address the caller pushed
        return;
    }
    int lo = 0;
    int hi = ngfuncs - 1;
    while (lo <= hi) {
        int middle = (lo + hi) / 2;
        if (gfuncs[middle].addr == target) {
            gfuncs[middle].fn(c);
            return;
        }
        if (gfuncs[middle].addr < target)
            lo = middle + 1;
        else
            hi = middle - 1;
    }
    char name_buffer[96];
    fprintf(stderr, "[rt] indirect call/jump to unknown address 0x%x (return address %s)\n", target,
            func_name(rds32(c->esp), name_buffer, sizeof name_buffer));
    guest_backtrace(c);
    // after the game asked to quit (PostQuitMessage): a call through an object its teardown already freed, which
    // Windows' heap usually lets slip by (freed memory keeps its contents for a while): end the process cleanly
    extern volatile int rt_quitting;
    if (rt_quitting && !(target >= gimage_base && target < gimage_base + gimage_size)) {
        fprintf(stderr, "[rt] the game is shutting down: exiting\n");
        exit(0);
    }
    abort();
}

void bad_insn(CPU *c, uint32_t addr, const char *what) {
    char name_buffer[96];
    fprintf(stderr, "[rt] unsupported instruction at 0x%x (%s): %s\n", addr,
            func_name(addr, name_buffer, sizeof name_buffer), what);
    guest_backtrace(c);
    abort();
}
void bad_jump(CPU *c, uint32_t target, uint32_t from) {
    fprintf(stderr, "[rt] bad jump to 0x%x at 0x%x\n", target, from);
    guest_backtrace(c);
    abort();
}
void missing_func(CPU *c, uint32_t target, uint32_t from) {
    // not found by the translator's discovery: try the dispatch table (a start found only at run time is a bug
    // to report, so the translator can learn its pattern)
    char name_buffer[96];
    fprintf(stderr, "[rt] call to untranslated code 0x%x from 0x%x (%s)\n", target, from,
            func_name(from, name_buffer, sizeof name_buffer));
    guest_backtrace(c);
    abort();
}
void cpu_int(CPU *c, uint32_t addr, int vector) {
    if (vector == 0x29) {
        fprintf(stderr, "[rt] __fastfail(%u) at 0x%x\n", c->ecx, addr);
        guest_backtrace(c);
        abort();
    }
    fprintf(stderr, "[rt] int 0x%x at 0x%x\n", vector, addr);
    guest_backtrace(c);
    abort();
}

static int lax = -1;
void unimpl_import(CPU *c, const char *name) {
    // RT_STRICT=1: a call to an unimplemented import prints a guest backtrace and aborts, instead of returning 0
    if (lax < 0)
        lax = getenv("RT_STRICT") == NULL;
    char name_buffer[96];
    if (!lax) {
        fprintf(stderr, "[rt] unimplemented import %s (called from %s)\n", name,
                func_name(rds32(c->esp), name_buffer, sizeof name_buffer));
        guest_backtrace(c);
        abort();
    }
    static const char *seen[2048];
    static int nseen;
    for (int i = 0; i < nseen; i++)
        if (seen[i] == name) {
            c->eax = 0;
            return;
        }
    if (nseen < 2048)
        seen[nseen++] = name;
    fprintf(stderr, "[lax] %s (from %s) -> 0   (stdcall arguments are NOT popped)\n", name,
            func_name(rds32(c->esp), name_buffer, sizeof name_buffer));
    c->eax = 0;
}

// ---------------- CPU helpers ----------------
void cpu_cpuid(CPU *c) {
    uint32_t leaf = c->eax;
    uint32_t eax = 0;
    uint32_t ebx = 0;
    uint32_t ecx = 0;
    uint32_t edx = 0;
    switch (leaf) {
    case 0:
        eax = 1;
        ebx = 0x756e6547;
        edx = 0x49656e69;
        ecx = 0x6c65746e;
        break;   // "GenuineIntel", max leaf 1
    case 1:
        eax = 0x000206A7;   // family 6 model 42 (a Sandy Bridge-class part, before AVX use)
        ebx = (8u << 16) | (1u << 8);   // 8 logical processors, clflush 8*8
        ecx = (1u << 0) | (1u << 9) | (1u << 13);   // SSE3, SSSE3, CMPXCHG16B
        edx = (1u << 0) | (1u << 4) | (1u << 8) | (1u << 15) | (1u << 19) | (1u << 23) | (1u << 24) | (1u << 25) |
            (1u << 26);
        break;   // FPU TSC CX8 CMOV CLFSH MMX FXSR SSE SSE2 (no SSE4/AVX: the translator doesn't do them)
    case 0x80000000:
        eax = 0x80000004;
        break;
    case 0x80000002:
    case 0x80000003:
    case 0x80000004: {
        static const char brand[48] = "Apple Silicon (recompiled)";
        const uint32_t *words = (const uint32_t *)(brand + 16 * (leaf - 0x80000002));
        eax = words[0];
        ebx = words[1];
        ecx = words[2];
        edx = words[3];
        break;
    }
    default:
        break;
    }
    c->eax = eax;
    c->ebx = ebx;
    c->ecx = ecx;
    c->edx = edx;
}

double fpu_round(CPU *c, double v) {
    switch ((c->fcw >> 10) & 3) {
    case 0:
        return nearbyint(v);
    case 1:
        return floor(v);
    case 2:
        return ceil(v);
    default:
        return trunc(v);
    }
}
double sse_round(CPU *c, double v) {
    switch ((c->mxcsr >> 13) & 3) {
    case 0:
        return nearbyint(v);
    case 1:
        return floor(v);
    case 2:
        return ceil(v);
    default:
        return trunc(v);
    }
}
double rd80(uint32_t addr) {
    uint64_t mantissa = rds64(addr);
    uint16_t sign_exponent = rds16(addr + 8);
    int sign = sign_exponent >> 15;
    int exponent = sign_exponent & 0x7FFF;
    if (!exponent && !mantissa)
        return sign ? -0.0 : 0.0;
    if (exponent == 0x7FFF)
        return (mantissa << 1) ? NAN : (sign ? -INFINITY : INFINITY);
    double value = ldexp((double)mantissa, exponent - 16383 - 63);
    return sign ? -value : value;
}
void wr80(uint32_t addr, double value) {
    uint16_t sign_exponent = signbit(value) ? 0x8000 : 0;
    uint64_t mantissa = 0;
    if (value != value) {
        sign_exponent |= 0x7FFF;
        mantissa = 0xC000000000000000ull;
    } else if (isinf(value)) {
        sign_exponent |= 0x7FFF;
        mantissa = 0x8000000000000000ull;
    } else if (value != 0) {
        int exponent;
        double fraction = frexp(fabs(value), &exponent);   // f in [0.5, 1)
        mantissa = (uint64_t)ldexp(fraction, 64);
        sign_exponent |= (uint16_t)(exponent - 1 + 16383);
    }
    wrs64(addr, mantissa);
    wrs16(addr + 8, sign_exponent);
}

// ---------------- debugging ----------------
uint32_t rt_watch_addr;
void rt_watch_bulk(uint32_t dst, uint32_t n, const char *who) {
    if (rt_watch_addr - dst < n) {
        CPU *c = rt_cpu();
        char name_buffer[96];
        rt_log("[watch] %s writes 0x%x..0x%x over 0x%x (called from %s)", who, dst, dst + n, rt_watch_addr,
               c ? func_name(rds32(c->esp), name_buffer, sizeof name_buffer) : "?");
    }
}

// a place for debugger breakpoints: probes call it (e.g. when an object of interest is constructed)
__attribute__((noinline)) void rt_debug_hook(uint32_t value) {
    __asm__ volatile("" ::: "memory");
    (void)value;
}

// ---------------- threads and TEBs ----------------
static pthread_key_t thread_key;
uint32_t rt_peb;
uint32_t rt_process_heap;
static uint32_t next_tid = 0x100;
RtThread *rt_thread(void) {
    return pthread_getspecific(thread_key);
}
CPU *rt_cpu(void) {
    RtThread *thread = rt_thread();
    return thread ? thread->cpu : NULL;
}

// 32-bit TEB fields
#define TEB_EXCEPTION_LIST 0x00
#define TEB_STACK_BASE 0x04
#define TEB_STACK_LIMIT 0x08
#define TEB_SELF 0x18
#define TEB_PROCESS_ID 0x20   // ClientId.UniqueProcess
#define TEB_THREAD_ID 0x24   // ClientId.UniqueThread
#define TEB_TLS_POINTER 0x2C   // ThreadLocalStoragePointer
#define TEB_PEB 0x30
#define TEB_SIZE 0x2000
#define TEB_TLS_ARRAY 0x1000   // where the static TLS array goes, inside the TEB's allocation
#define SEH_CHAIN_END 0xFFFFFFFFu
#define PROCESS_ID 0x10
uint32_t rt_teb_alloc(RtThread *thread, uint32_t stack_lo, uint32_t stack_hi) {
    uint32_t teb = gvm_alloc(0, TEB_SIZE, 1, 4);
    wr32(teb + TEB_EXCEPTION_LIST, SEH_CHAIN_END);
    wr32(teb + TEB_STACK_BASE, stack_hi);
    wr32(teb + TEB_STACK_LIMIT, stack_lo);
    wr32(teb + TEB_SELF, teb);
    wr32(teb + TEB_PROCESS_ID, PROCESS_ID);
    wr32(teb + TEB_THREAD_ID, thread->tid);
    wr32(teb + TEB_TLS_POINTER, teb + TEB_TLS_ARRAY);   // the exe has no static TLS
    wr32(teb + TEB_PEB, rt_peb);
    thread->teb = teb;
    return teb;
}

RtThread *rt_thread_new(uint32_t stack_size) {
    RtThread *thread = calloc(1, sizeof *thread);
    CPU *c = calloc(1, sizeof *c);
    if (stack_size < 0x10000)
        stack_size = 0x100000;
    uint32_t stack = gvm_alloc(0, stack_size, 1, 4);
    if (!stack)
        rt_fatal("out of guest memory for a %u-byte stack", stack_size);
    c->stack_lo = stack;
    c->stack_hi = stack + stack_size;
    c->esp = c->stack_hi - 64;
    c->fcw = 0x27F;   // MSVC CRT default: double precision, round to nearest, all exceptions masked
    c->mxcsr = 0x1F80;
    c->thread = thread;
    thread->cpu = c;
    thread->tid = __atomic_fetch_add(&next_tid, 4, __ATOMIC_SEQ_CST);
    c->fsbase = rt_teb_alloc(thread, c->stack_lo, c->stack_hi);
    return thread;
}
void rt_thread_attach(RtThread *thread) {
    pthread_setspecific(thread_key, thread);
}

uint32_t guest_call(CPU *c, uint32_t addr, int nargs, const uint32_t *args) {
    uint32_t saved_esp = c->esp;
    for (int i = nargs - 1; i >= 0; i--)
        PUSH(c, args[i]);
    PUSH(c, 0xFFFFFFF0u);   // return address nobody returns to (the C call returns instead)
    call_ind(c, addr);
    c->esp = saved_esp;   // cdecl or stdcall alike
    return c->eax;
}

// ---------------- crash reporting ----------------
static void crash_handler(int sig, siginfo_t *info, void *context) {
    (void)context;
    uintptr_t fault_address = (uintptr_t)info->si_addr;
    CPU *c = rt_cpu();
    fprintf(stderr, "\n[rt] signal %d at host address %p", sig, info->si_addr);
    if (fault_address >= GUEST_BASE && fault_address < GUEST_BASE + (1ull << 32))
        fprintf(stderr, " (guest 0x%x)", (uint32_t)(fault_address - GUEST_BASE));
    fprintf(stderr, "\n");
    if (c)
        guest_backtrace(c);
    void *frames[32];
    int frame_count = backtrace(frames, 32);
    backtrace_symbols_fd(frames, frame_count, 2);
    signal(sig, SIG_DFL);
    raise(sig);
}

// ---------------- image loading ----------------
static void build_dispatch(void) {
    uint32_t text_start = 0xFFFFFFFFu;
    uint32_t text_end = 0;
    for (int i = 0; i < ngsections; i++)
        if (gsections[i].flags & 0x20000000) {
            if (gsections[i].va < text_start)
                text_start = gsections[i].va;
            if (gsections[i].va + gsections[i].vsize > text_end)
                text_end = gsections[i].va + gsections[i].vsize;
        }
    rt_fast_lo = text_start;
    rt_fast_n = (text_end - text_start + 15) / 16;
    rt_fast_tab = calloc(rt_fast_n, sizeof(gfn));
    int unaligned = 0;
    for (int i = 0; i < ngfuncs; i++) {
        uint32_t offset = gfuncs[i].addr - text_start;
        if (!(offset & 15) && offset / 16 < rt_fast_n)
            rt_fast_tab[offset / 16] = gfuncs[i].fn;
        else
            unaligned++;
    }
    if (rt_verbose)
        rt_log("[rt] dispatch: %d functions, %d off the 16-byte grid", ngfuncs, unaligned);
}

void rt_bind_imports(void);   // imports.c: IAT slots -> host trampolines

static void load_image(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        rt_fatal("can't open the game image %s: %s", path, strerror(errno));
    // header page (the CRT and Steam read the PE header through GetModuleHandle(NULL))
    mprotect(G2H(gimage_base), (gimage_size + 0xFFF) & ~0xFFFu, PROT_READ | PROT_WRITE);   // untouched: reads as zero
    pread(fd, G2H(gimage_base), 0x1000, 0);
    for (int i = 0; i < ngsections; i++) {
        const GSection *section = &gsections[i];
        uint32_t bytes = section->fsize < section->vsize ? section->fsize : section->vsize;
        if (!section->vsize)
            bytes = section->fsize;
        if (bytes && pread(fd, G2H(section->va), bytes, section->foff) != (ssize_t)bytes)
            rt_fatal("short read of section %s", section->name);
    }
    close(fd);
}

// 32-bit PEB fields
#define PEB_IMAGE_BASE 0x08
#define PEB_PROCESS_HEAP 0x18
#define PEB_OS_MAJOR 0xA4
#define PEB_OS_MINOR 0xA8
#define PEB_OS_BUILD 0xAC
#define PEB_SIZE 0x1000
static void process_init(void) {
    // PEB: BeingDebugged = 0, ImageBaseAddress, ProcessHeap, OS version 6.1 (Windows 7) for VerifyVersionInfo paths
    rt_peb = gvm_alloc(0, PEB_SIZE, 1, 4);
    wr32(rt_peb + PEB_IMAGE_BASE, gimage_base);
    rt_process_heap = 0x00350000u;   // a handle value; HeapAlloc ignores which heap
    wr32(rt_peb + PEB_PROCESS_HEAP, rt_process_heap);
    wr32(rt_peb + PEB_OS_MAJOR, 6);
    wr32(rt_peb + PEB_OS_MINOR, 1);
    wr16(rt_peb + PEB_OS_BUILD, 7601);
}

char rt_game_dir[1024];
char rt_data_dir[1024];
char rt_exe_dir[1024];
// Launched from Finder or by Steam (stderr isn't a terminal): the log goes to ~/Library/Logs/<name>.log, with
// the previous sessions' logs kept as <name>.prev.log to .prev4.log (as the 64-bit runtime does);
// RT_LOG_STDERR=1 keeps it on stderr
void rt_log_to_file(const char *name) {
    if (isatty(2) || getenv("RT_LOG_STDERR"))
        return;   // RT_LOG_STDERR=1: scripts reading the output keep it
    char log[1100];
    char older[1100];
    char newer[1100];
    snprintf(log, sizeof log, "%s/Library/Logs/%s.log", getenv("HOME") ? getenv("HOME") : "/tmp", name);
    int stem = (int)(strlen(log) - 4);
    for (int k = 4; k >= 2; k--) {   // prev3 -> prev4, prev2 -> prev3, prev -> prev2
        if (k == 2)
            snprintf(older, sizeof older, "%.*s.prev.log", stem, log);
        else
            snprintf(older, sizeof older, "%.*s.prev%d.log", stem, log, k - 1);
        snprintf(newer, sizeof newer, "%.*s.prev%d.log", stem, log, k);
        rename(older, newer);
    }
    snprintf(older, sizeof older, "%.*s.prev.log", stem, log);
    rename(log, older);
    if (freopen(log, "w", stderr))
        setvbuf(stderr, NULL, _IONBF, 0);
}
void (*rt_guest_window_hook)(void *base, uint64_t size);
int rt_game_main(int argc, char **argv);   // game.c: settings, then rt_run

#include "host/process.h"
#include <libgen.h>
void rt_init(const char *image_path) {
    // RT_WATCH=hex: log the runtime's writes (memcpy, memset...) that cover this guest address
    if (getenv("RT_WATCH"))
        rt_watch_addr = (uint32_t)strtoul(getenv("RT_WATCH"), NULL, 16);
    pthread_key_create(&thread_key, NULL);
    {
        char exe[1024];
        if (host_executable_path(exe, sizeof exe))
            snprintf(rt_exe_dir, sizeof rt_exe_dir, "%s", dirname(exe));
    }
    char found[2048];
    if (!image_path) {   // rt_game.image: app bundle Resources, next to the binary, one folder up (build/<binary>)
        const char *folders[] = { "/../Resources/", "/", "/../" };
        for (int i = 0; i < 3 && !image_path; i++) {
            snprintf(found, sizeof found, "%s%s%s", rt_exe_dir, folders[i], rt_game.image);
            if (access(found, R_OK) == 0)
                image_path = found;
        }
        if (!image_path)
            rt_fatal("the game image %s was not found next to %s (build it with the game project's Makefile)",
                     rt_game.image, rt_exe_dir);
    }
    void *want = (void *)(uintptr_t)GUEST_BASE;
    // mapped read/write (lazily, nothing is committed) so a GPU API can wrap it, then protected
    void *window = mmap(want, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (window != want)
        rt_fatal("couldn't reserve the guest address space at %p (got %p)", want, window);
    if (rt_guest_window_hook)
        rt_guest_window_hook(window, 1ull << 32);
    mprotect(window, 1ull << 32, PROT_NONE);
    struct sigaction action = { 0 };
    action.sa_sigaction = crash_handler;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &action, NULL);
    sigaction(SIGBUS, &action, NULL);
    sigaction(SIGILL, &action, NULL);
    sigaction(SIGFPE, &action, NULL);
    load_image(image_path);
    build_dispatch();
    process_init();
    rt_bind_imports();
}

void rt_cocoa_run(void (*fn)(void));
static void game_main(void);
void rt_run(void) {   // AppKit keeps the main thread; the guest runs on a game thread
    rt_cocoa_run(game_main);
}
static void game_main(void) {
    // 4 MiB main stack (the exe's SizeOfStackReserve is 1 MiB; be generous)
    RtThread *thread = rt_thread_new(0x400000);
    rt_thread_attach(thread);
    CPU *c = thread->cpu;
    if (rt_verbose)
        rt_log("[rt] entering guest entry point 0x%x", gentry);
    guest_call(c, gentry, 0, NULL);
    rt_log("[rt] guest entry point returned 0x%x", c->eax);
    exit((int)c->eax);
}
