// Runtime core: guest image, dispatch, host-function thunks, CPU helpers, guest calls.
#include <sys/sysctl.h>
#include "rt.h"
#include "host/time.h"
#include <limits.h>
#include "game.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <sys/mman.h>
#include <pthread.h>
#include <signal.h>
#include <fenv.h>
#include <spawn.h>
#include <dlfcn.h>
#include <sys/ucontext.h>
#include "host/dialog.h"
#include "host/hash.h"
#include "host/process.h"
#include <crt_externs.h>
#include <unistd.h>

int rt_strict;   // RT_STRICT=1: abort on unimplemented imports

// ---------------- logging ----------------
// RT_LOGTIME=1: prefix lines with seconds since start (for timing startup phases)
FILE *rt_log_copy;   // launched from a terminal: the log file as well (boot.c)
void rt_log(const char *fmt, ...) {
    static int timed = -1;
    static uint64_t start_ns;
    if (timed < 0) {
        timed = getenv("RT_LOGTIME") != NULL;
        start_ns = host_uptime_ns();
    }
    if (timed)
        fprintf(stderr, "%8.3f ", (host_uptime_ns() - start_ns) / 1e9);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    if (rt_log_copy) {
        va_start(ap, fmt);
        vfprintf(rt_log_copy, fmt, ap);
        va_end(ap);
    }
}

// ---------------- host functions callable from guest code ----------------
// Each native function gets a synthetic guest address in a reserved, inaccessible range,
// so it can be stored in function pointers / the IAT and reached through call_ind.
#define MAX_HOST_FUNCTIONS 8192
static struct {
    gfn fn;
    const char *name;
} host_functions[MAX_HOST_FUNCTIONS];
static int host_function_count;
static pthread_mutex_t host_functions_mutex = PTHREAD_MUTEX_INITIALIZER;
uint64_t rt_host_fn(gfn function, const char *name) {
    pthread_mutex_lock(&host_functions_mutex);
    for (int i = 0; i < host_function_count; i++)
        if (host_functions[i].fn == function) {
            pthread_mutex_unlock(&host_functions_mutex);
            return HOSTFN_BASE + 16ull * i;
        }
    if (host_function_count == MAX_HOST_FUNCTIONS) {
        rt_log("[rt] host function table full\n");
        abort();
    }
    int i = host_function_count++;
    host_functions[i].fn = function;
    host_functions[i].name = name;
    pthread_mutex_unlock(&host_functions_mutex);
    return HOSTFN_BASE + 16ull * i;
}
const char *rt_host_name(uint64_t address) {
    if (address >= HOSTFN_BASE && address < HOSTFN_BASE + 16ull * host_function_count)
        return host_functions[(address - HOSTFN_BASE) / 16].name;
    return NULL;
}

// ---------------- guest function lookup / dispatch ----------------
static gfn find_in(const GFunc *funcs, int count, uint64_t address) {
    int lo = 0;
    int hi = count - 1;
    while (lo <= hi) {
        int middle = (lo + hi) / 2;
        if (funcs[middle].addr == address)
            return funcs[middle].fn;
        if (funcs[middle].addr < address)
            lo = middle + 1;
        else
            hi = middle - 1;
    }
    return NULL;
}
// translated DLLs (registered by their generated tables.c at startup)
#define MAX_MODULES 64   // translated DLLs (was 8; a UE4 game with PhysX, APEX, audio and DXVK needs 14)
static const GModule *modules[MAX_MODULES];
static int module_count;
static int module_loaded[MAX_MODULES];
void rt_register_module(const GModule *module) {
    if (module_count < MAX_MODULES)
        modules[module_count++] = module;
    else
        fprintf(stderr, "[rt] too many translated DLLs: %s not registered (raise MAX_MODULES)\n", module->name);
}
// Direct lookup for 16-byte-aligned function addresses (nearly all of them): one load instead of a
// binary search over ~144k entries on every indirect call. Read-only after startup.
gfn *rt_fast_tab;
uint64_t rt_fast_lo;   // the table covers .text only (~16 MB)
uint64_t rt_fast_n;
__attribute__((constructor(102))) static void fast_init(void) {
    for (int i = 0; i < ngsections; i++)
        if (!strcmp(gsections[i].name, ".text")) {
            rt_fast_lo = gsections[i].va;
            rt_fast_n = (gsections[i].vsize + 15) / 16;
        }
    if (!rt_fast_n)
        return;
    rt_fast_tab = calloc(rt_fast_n, sizeof(gfn));
    for (int i = 0; i < ngfuncs; i++) {
        uint64_t offset = gfuncs[i].addr - rt_fast_lo;
        if (gfuncs[i].addr >= rt_fast_lo && !(offset & 15) && offset / 16 < rt_fast_n)
            rt_fast_tab[offset / 16] = gfuncs[i].fn;
    }
}
gfn rt_find_func(uint64_t address) {
    if (address >= gimage_base && address < gimage_base + gimage_size) {
        uint64_t offset = address - rt_fast_lo;
        if (rt_fast_tab && !(offset & 15) && offset / 16 < rt_fast_n) {
            gfn function = rt_fast_tab[offset / 16];
            if (function)
                return function;
        }
        return find_in(gfuncs, ngfuncs, address);
    }
    for (int i = 0; i < module_count; i++)
        if (module_loaded[i] && address >= modules[i]->base && address < modules[i]->base + modules[i]->size)
            return find_in(modules[i]->funcs, modules[i]->nfuncs, address);
    return NULL;
}

int (*rt_unknown_call)(CPU *c, uint64_t target);
void call_ind_slow(CPU *c, uint64_t target) {
    if (target >= HOSTFN_BASE && target < HOSTFN_BASE + 16ull * host_function_count) {
        // native function: cdecl-like, the caller's return address is still on the guest stack
        host_functions[(target - HOSTFN_BASE) / 16].fn(c);
        c->rsp += 8;
        return;
    }
    gfn function = rt_find_func(target);
    if (function) {
        function(c);
        return;
    }
    if (rt_unknown_call && rt_unknown_call(c, target))
        return;
    rt_log("[rt] indirect call to unknown address 0x%llx (from function 0x%llx, return 0x%llx)\n",
           (unsigned long long)target, (unsigned long long)c->fn, (unsigned long long)rd64(c->rsp));
    rt_backtrace(c);
    abort();
}

void bad_insn(CPU *c, uint64_t address, const char *what) {
    rt_log("[rt] unsupported instruction at 0x%llx: %s (function 0x%llx)\n", (unsigned long long)address, what,
           (unsigned long long)c->fn);
    rt_backtrace(c);
    abort();
}
void bad_jump(CPU *c, uint64_t target, uint64_t from) {
    rt_log("[rt] jump table miss: 0x%llx -> 0x%llx\n", (unsigned long long)from, (unsigned long long)target);
    abort();
}
void missing_func(CPU *c, uint64_t target, uint64_t from) {
    gfn function = rt_find_func(target);
    if (function) {
        function(c);
        return;
    }
    rt_log("[rt] call to untranslated code 0x%llx from 0x%llx\n", (unsigned long long)target, (unsigned long long)from);
    rt_backtrace(c);
    abort();
}
void cpu_syscall_trap(CPU *c, uint64_t address) {
    rt_log("[rt] int/syscall at 0x%llx (function 0x%llx)\n", (unsigned long long)address, (unsigned long long)c->fn);
    abort();
}

// Unimplemented imports: log once, return 0 (lax) or abort (RT_STRICT=1).
void unimpl_import(CPU *c, const char *name) {
    static const char *seen[4096];
    static int seen_count;
    int already_seen = 0;
    for (int i = 0; i < seen_count; i++)
        if (seen[i] == name) {
            already_seen = 1;
            break;
        }
    if (!already_seen && seen_count < 4096)
        seen[seen_count++] = name;
    if (!already_seen || rt_strict)
        rt_log("[rt] unimplemented import %s (return 0x%llx)\n", name, (unsigned long long)rd64(c->rsp));
    if (rt_strict)
        abort();
    c->rax = 0;
}

// Rough guest backtrace: scan the guest stack for return addresses inside .text.
void rt_backtrace(CPU *c) {
    rt_log("  in function 0x%llx; stack:", (unsigned long long)c->fn);
    int found = 0;
    for (uint64_t slot = c->rsp; slot < c->stack_hi && slot < c->rsp + 0x2000 && found < 16; slot += 8) {
        uint64_t value = rd64(slot);
        // inside the exe's .text (its range from the fast lookup table; DOOM 2016's size was hard-coded here before)
        if (value >= rt_fast_lo && value < rt_fast_lo + 16 * rt_fast_n) {
            rt_log(" %llx", (unsigned long long)value);
            found++;
        }
    }
    rt_log("\n");
}

// ---------------- CPU helpers ----------------
// CPUID leaf 1 feature bits. SSE4.2 is reported (string compares and crc32 are translated): id Tech 7 refuses to
// start without it. Not reported: PCLMUL; AVX, OSXSAVE, FMA and the rest only with rt_game.cpu_avx2.
#define CPUID_ECX_SSE3 (1u << 0)
#define CPUID_ECX_SSSE3 (1u << 9)
#define CPUID_ECX_CX16 (1u << 13)
#define CPUID_ECX_SSE41 (1u << 19)
#define CPUID_ECX_SSE42 (1u << 20)
#define CPUID_ECX_POPCNT (1u << 23)
// rt_game.cpu_avx2 only (translated by recomp64.py --avx)
#define CPUID_ECX_FMA (1u << 12)
#define CPUID_ECX_MOVBE (1u << 22)
#define CPUID_ECX_OSXSAVE (1u << 27)
#define CPUID_ECX_AVX (1u << 28)
#define CPUID_ECX_F16C (1u << 29)
#define CPUID_7_EBX_BMI1 (1u << 3)
#define CPUID_7_EBX_AVX2 (1u << 5)
#define CPUID_7_EBX_BMI2 (1u << 8)
#define CPUID_EXT_ECX_LZCNT (1u << 5)
#define CPUID_EDX_FPU (1u << 0)
#define CPUID_EDX_TSC (1u << 4)
#define CPUID_EDX_CX8 (1u << 8)
#define CPUID_EDX_CMOV (1u << 15)
#define CPUID_EDX_CLFSH (1u << 19)
#define CPUID_EDX_MMX (1u << 23)
#define CPUID_EDX_FXSR (1u << 24)
#define CPUID_EDX_SSE (1u << 25)
#define CPUID_EDX_SSE2 (1u << 26)
#define CPUID_EDX_HTT (1u << 28)
// leaf 0x80000001
#define CPUID_EXT_ECX_LAHF (1u << 0)
#define CPUID_EXT_EDX_NX (1u << 20)
#define CPUID_EXT_EDX_LM (1u << 29)
void cpu_cpuid(CPU *c) {
    uint32_t leaf = (uint32_t)c->rax;
    uint32_t subleaf = (uint32_t)c->rcx;
    uint32_t eax = 0;
    uint32_t ebx = 0;
    uint32_t ecx = 0;
    uint32_t edx = 0;
    switch (leaf) {
    case 0:   // the highest leaf, and the vendor "GenuineIntel" in ebx, edx, ecx
        eax = 7;
        ebx = 0x756e6547;
        edx = 0x49656e69;
        ecx = 0x6c65746e;
        break;
    case 1:
        eax = 0x000306A9;   // family 6 (Ivy Bridge-like)
        ebx = ((rt_ncpu() & 0xFF) << 16) | (8u << 8);   // logical CPU count, clflush 64
        ecx = CPUID_ECX_SSE3 | CPUID_ECX_SSSE3 | CPUID_ECX_CX16 | CPUID_ECX_SSE41 | CPUID_ECX_SSE42 |
              CPUID_ECX_POPCNT;
        if (rt_game.cpu_avx2)
            ecx |= CPUID_ECX_FMA | CPUID_ECX_MOVBE | CPUID_ECX_OSXSAVE | CPUID_ECX_AVX | CPUID_ECX_F16C;
        edx = CPUID_EDX_FPU | CPUID_EDX_TSC | CPUID_EDX_CX8 | CPUID_EDX_CMOV | CPUID_EDX_CLFSH | CPUID_EDX_MMX |
              CPUID_EDX_FXSR | CPUID_EDX_SSE | CPUID_EDX_SSE2 | CPUID_EDX_HTT;
        break;
    case 7:   // AVX2 and BMI only with rt_game.cpu_avx2 (subleaf 0); never AVX-512
        eax = 0;
        ebx = rt_game.cpu_avx2 && subleaf == 0 ? CPUID_7_EBX_BMI1 | CPUID_7_EBX_AVX2 | CPUID_7_EBX_BMI2 : 0;
        ecx = 0;
        edx = 0;
        break;
    case 0x80000000:   // the highest extended leaf
        eax = 0x80000004;
        break;
    case 0x80000001:
        ecx = CPUID_EXT_ECX_LAHF;
        if (rt_game.cpu_avx2)
            ecx |= CPUID_EXT_ECX_LZCNT;
        edx = CPUID_EXT_EDX_LM | CPUID_EXT_EDX_NX;
        break;
    case 0x80000002:
    case 0x80000003:
    case 0x80000004: {   // the brand string: the host's ("Apple M5"), 48 bytes, 16 per leaf
        static char brand[48];
        if (!brand[0]) {
            size_t size = sizeof brand - 1;
            if (sysctlbyname("machdep.cpu.brand_string", brand, &size, NULL, 0) || !brand[0])
                strcpy(brand, "Apple Silicon");
        }
        uint32_t words[4];
        memcpy(words, brand + 16 * (leaf - 0x80000002), 16);
        eax = words[0];
        ebx = words[1];
        ecx = words[2];
        edx = words[3];
        break;
    }
    default:
        break;
    }
    c->rax = eax;
    c->rbx = ebx;
    c->rcx = ecx;
    c->rdx = edx;
}

double fpu_round(CPU *c, double value) {
    switch ((c->fcw >> 10) & 3) {
    case 0:
        return nearbyint(value);
    case 1:
        return floor(value);
    case 2:
        return ceil(value);
    default:
        return trunc(value);
    }
}
double sse_round(CPU *c, double value) {
    switch ((c->mxcsr >> 13) & 3) {
    case 0:
        return nearbyint(value);
    case 1:
        return floor(value);
    case 2:
        return ceil(value);
    default:
        return trunc(value);
    }
}
// x87 80-bit extended values: a 64-bit mantissa with an explicit integer bit, then the sign and a 15-bit exponent
// biased by 16383
#define X87_EXPONENT_MASK 0x7FFF
#define X87_SIGN 0x8000
#define X87_EXPONENT_BIAS 16383
double rd80(uint64_t address) {
    uint64_t mantissa = rd64(address);
    uint16_t sign_exponent = rd16(address + 8);
    int exponent = sign_exponent & X87_EXPONENT_MASK;
    int negative = sign_exponent >> 15;
    double value;
    if (exponent == 0 && mantissa == 0)
        value = 0;
    else if (exponent == X87_EXPONENT_MASK)
        value = (mantissa << 1) ? NAN : INFINITY;
    else
        value = ldexp((double)mantissa, exponent - X87_EXPONENT_BIAS - 63);
    return negative ? -value : value;
}
void wr80(uint64_t address, double value) {
    uint64_t mantissa = 0;
    uint16_t sign_exponent = 0;
    if (value != value) {   // the default quiet NaN
        sign_exponent = X87_EXPONENT_MASK;
        mantissa = 0xC000000000000000ull;
    } else if (isinf(value)) {
        sign_exponent = (uint16_t)(X87_EXPONENT_MASK | (value < 0 ? X87_SIGN : 0));
        mantissa = 0x8000000000000000ull;
    } else if (value != 0) {
        int exponent;
        double fraction = frexp(fabs(value), &exponent);
        mantissa = (uint64_t)ldexp(fraction, 64);
        sign_exponent = (uint16_t)((exponent - 1 + X87_EXPONENT_BIAS) | (value < 0 ? X87_SIGN : 0));
    } else if (signbit(value))
        sign_exponent = X87_SIGN;
    wr64(address, mantissa);
    wr16(address + 8, sign_exponent);
}

// ---------------- guest image ----------------
// Reserve the guest image range before the host allocator can place an arena there.
static int guest_reserved;
// The guest image range is part of the executable: a zero-fill segment that the Makefile links at
// 0x140000000 (-segaddr __GUEST). dyld maps it before any allocator runs, so nothing else can land
// there. With ASLR on it slides elsewhere, and rt_reexec_fixed_layout() restarts without ASLR.
#define GUEST_SEGMENT_SIZE 0x18000000
#ifdef HOST_IOS
// iOS loads an app at a random address and an app can't restart itself, so a segment would never be at the
// range: there is none, and reserve_guest_range maps the range itself, at startup, before anything else takes it.
#define rt_guest_segment ((char *)NULL)
#else
__asm__(".zerofill __GUEST,__image,_rt_guest_segment,"
        "0x18000000"
        ",14");
extern char rt_guest_segment[];
#endif
__attribute__((constructor(101))) static void reserve_guest_range(void) {
    if ((uint64_t)(uintptr_t)rt_guest_segment == gimage_base && gimage_size <= GUEST_SEGMENT_SIZE) {
        guest_reserved = 1;
        return;
    }
    void *want = (void *)(uintptr_t)gimage_base;
    void *mapped = mmap(want, gimage_size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mapped == want) {
        guest_reserved = 1;
        return;
    }
    if (mapped != MAP_FAILED)
        munmap(mapped, gimage_size);
}
// The image must sit at its preferred base: translated code uses absolute addresses.
void rt_load_image(const char *path) {
    void *want = (void *)(uintptr_t)gimage_base;
    // The range was reserved by reserve_guest_range() at startup; map over that reservation only.
    void *image = guest_reserved
                      ? mmap(want, gimage_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0)
                      : mmap(want, gimage_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (image != want) {
        rt_log("[rt] guest image range 0x%llx is not free (got %p); mappings in the way:\n",
               (unsigned long long)gimage_base, image);
        uint64_t address = gimage_base;
        uint64_t size;
        int prot;
        while (address < gimage_base + gimage_size) {
            if (!host_next_mapping(&address, &size, &prot))
                break;
            if (address >= gimage_base + gimage_size)
                break;
            rt_log("    %llx-%llx prot %d\n", (unsigned long long)address, (unsigned long long)(address + size), prot);
            address += size;
        }
        rt_log("    RT_FIXED_LAYOUT=%s\n", getenv("RT_FIXED_LAYOUT") ? getenv("RT_FIXED_LAYOUT") : "(unset)");
        exit(1);
    }
    FILE *file = fopen(path, "rb");
    if (!file) {
        perror(path);
        exit(1);
    }
    // headers (some code reads the PE header through __ImageBase)
    if (fread(image, 1, 0x1000, file) != 0x1000) {
        rt_log("short read: headers\n");
        exit(1);
    }
    for (int i = 0; i < ngsections; i++) {
        const GSection *section = &gsections[i];
        uint32_t length = section->fsize < section->vsize ? section->fsize : section->vsize;
        fseek(file, section->fo, SEEK_SET);
        if (length && fread((void *)(uintptr_t)section->va, 1, length, file) != length) {
            rt_log("short read: %s\n", section->name);
            exit(1);
        }
    }
    fclose(file);
    // imports: every IAT slot points at the native implementation (or its "unimplemented" stub)
    for (int i = 0; i < ngimports; i++) {
        uint64_t data = rt_data_import(gimports[i].name);
        wr64(gimports[i].slot, data ? data : rt_host_fn(gimports[i].fn, gimports[i].name));
    }
}

// ---------------- translated DLLs ----------------
// DLL images live in a second zero-fill segment (-segaddr __GUESTDLL 0x160000000). Not at 0x180000000, the usual
// 64-bit DLL base: on arm64 that is where the system's shared cache maps, and on macOS 26.7 a segment there
// keeps the cache from loading at all. DLLs are translated rebased into this range (--rebase).
#define DLL_SEGMENT_BASE 0x160000000ull
#define DLL_SEGMENT_SIZE 0x4000000ull
#ifdef HOST_IOS
// iOS (see rt_guest_segment): the range is mapped at startup instead, and this is where it is, if it was free
static char *rt_dll_segment;
__attribute__((constructor(101))) static void reserve_dll_range(void) {
    void *want = (void *)(uintptr_t)DLL_SEGMENT_BASE;
    void *mapped = mmap(want, DLL_SEGMENT_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mapped == want)
        rt_dll_segment = mapped;
    else if (mapped != MAP_FAILED)
        munmap(mapped, DLL_SEGMENT_SIZE);
}
#else
__asm__(".zerofill __GUESTDLL,__images,_rt_dll_segment,"
        "0x4000000"
        ",14");
extern char rt_dll_segment[];
#endif
const GModule *rt_find_module(const char *base_name) {
    for (int i = 0; i < module_count; i++)
        if (!strcmp(modules[i]->name, base_name))
            return modules[i];
    return NULL;
}
const GModule *rt_module_at(uint64_t address) {   // the loaded DLL containing the address (or with it as base)
    for (int i = 0; i < module_count; i++)
        if (module_loaded[i] && address >= modules[i]->base && address < modules[i]->base + modules[i]->size)
            return modules[i];
    return NULL;
}
int rt_module_loaded(const GModule *module) {
    for (int i = 0; i < module_count; i++)
        if (modules[i] == module)
            return module_loaded[i];
    return 0;
}
// Map a DLL at its preferred base from its host file, bind its imports. 0 on failure. DllMain is the caller's job.
int rt_load_module(const GModule *module, const char *host_path) {
    int module_index = -1;
    for (int i = 0; i < module_count; i++)
        if (modules[i] == module)
            module_index = i;
    if (module_index < 0)
        return 0;
    if (module_loaded[module_index])
        return 1;
    void *want = PTR(module->base);
    int in_segment = (uint64_t)(uintptr_t)rt_dll_segment == DLL_SEGMENT_BASE && module->base >= DLL_SEGMENT_BASE &&
                     module->base + module->size <= DLL_SEGMENT_BASE + DLL_SEGMENT_SIZE;
    void *image =
        mmap(want, module->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | (in_segment ? MAP_FIXED : 0), -1, 0);
    if (image != want) {
        rt_log("[rt] cannot map %s at 0x%llx (got %p)\n", module->name, (unsigned long long)module->base, image);
        if (image != MAP_FAILED)
            munmap(image, module->size);
        return 0;
    }
    FILE *file = fopen(host_path, "rb");
    if (!file) {
        rt_log("[rt] %s: %s not found\n", module->name, host_path);
        return 0;
    }
    if (fread(image, 1, 0x1000, file) != 0x1000) {
        fclose(file);
        return 0;
    }
    for (int i = 0; i < module->nsections; i++) {
        const GSection *section = &module->sections[i];
        uint32_t length = section->fsize < section->vsize ? section->fsize : section->vsize;
        fseek(file, section->fo, SEEK_SET);
        if (length && fread(PTR(section->va), 1, length, file) != length) {
            rt_log("[rt] %s: short read in %s\n", module->name, section->name);
            fclose(file);
            return 0;
        }
    }
    fclose(file);
    for (int i = 0; i < module->nrelocs; i++)
        wr64(module->relocs[i], rd64(module->relocs[i]) + (uint64_t)module->delta);   // rebased image
    for (int i = 0; i < module->nimports; i++) {
        uint64_t data = rt_data_import(module->imports[i].name);
        wr64(module->imports[i].slot, data ? data : rt_host_fn(module->imports[i].fn, module->imports[i].name));
    }
    rt_module_tls_attach(module);   // static TLS slot in every thread, before DllMain runs
    module_loaded[module_index] = 1;
    rt_log("[rt] loaded %s at 0x%llx (%d functions)\n", module->name, (unsigned long long)module->base, module->nfuncs);
    return 1;
}
// ---------------- checking the game's files ----------------
// Translated code only fits the files it was translated from: its addresses point into their sections. A game update
// that replaces the executable or a translated DLL leaves the app running old code against new data, which fails
// later in ways that are hard to trace. With rt_game.check_game_files, the files are compared at startup with the
// SHA-256 the translator recorded of what the loader reads (the first page, then each section's bytes).

// Adds `size` bytes at `offset` to the hash. 0 when the file is shorter.
static int hash_file_range(FILE *file, uint64_t offset, uint64_t size, HostSha256 *hash, uint8_t *buffer,
                           size_t buffer_size) {
    if (fseek(file, (long)offset, SEEK_SET))
        return 0;
    while (size > 0) {
        size_t want = size < buffer_size ? (size_t)size : buffer_size;
        if (fread(buffer, 1, want, file) != want)
            return 0;
        host_sha256_add(hash, buffer, want);
        size -= want;
    }
    return 1;
}

// 1: the file has the loaded bytes that were translated; 0: it differs; -1: it can't be read (the loader reports that).
static int file_matches(const char *path, const GSection *sections, int count, const char *expected_sha256) {
    FILE *file = fopen(path, "rb");
    if (!file)
        return -1;
    size_t buffer_size = 1 << 20;
    uint8_t *buffer = malloc(buffer_size);
    HostSha256 hash;
    host_sha256_start(&hash);
    int complete = hash_file_range(file, 0, 0x1000, &hash, buffer, buffer_size);
    for (int i = 0; complete && i < count; i++) {
        const GSection *section = &sections[i];
        // what rt_load_image reads
        uint32_t length = section->fsize < section->vsize ? section->fsize : section->vsize;
        complete = hash_file_range(file, section->fo, length, &hash, buffer, buffer_size);
    }
    free(buffer);
    fclose(file);
    char found[65];
    host_sha256_finish(&hash, found);
    int matches = complete && !strcmp(found, expected_sha256);
    if (!matches)
        rt_log("[rt] %s: sha256 %s, translated from %s\n", path, complete ? found : "(file too short)",
               expected_sha256);
    return matches;
}

// Stops with an alert naming the file.
static void stop_for_changed_file(const char *path) {
    rt_log("[rt] %s is not the file this app was translated from: the game was probably updated. Rebuild the app "
           "from the updated game; %s_SKIP_FILE_CHECK=1 starts it anyway (it will very likely crash).\n",
           path, rt_game.env_prefix);
    char title[256];
    char text[2048];
    snprintf(title, sizeof title, "%s has changed since this app was built", rt_game.name);
    snprintf(text, sizeof text,
             "This file is not the one the app was made from:\n%s\n\nA game update probably replaced it. Build the "
             "app again from your updated copy of the game.\n\nDetails are in the log file.",
             path);
    HostAlert alert = { .style = HOST_ALERT_CRITICAL,
                        .title = title,
                        .text = text,
                        .buttons = (const char *const[]){ "Quit" },
                        .button_count = 1 };
    host_alert(&alert);
    exit(1);
}

void rt_check_game_files(const char *exe, const char *game_dir) {
    if (!rt_game.check_game_files || rt_game_env("SKIP_FILE_CHECK"))
        return;
    uint64_t start = host_uptime_ns();
    if (!file_matches(exe, gsections, ngsections, gimage_sha256))
        stop_for_changed_file(exe);
    for (int i = 0; i < module_count; i++) {
        const GModule *module = modules[i];
        char *path = rt_module_file(module, NULL);   // $RT_MODULE_DIR's copy, else the game folder's
        if (!path) {
            path = malloc(PATH_MAX);
            snprintf(path, PATH_MAX, "%s/%s.dll", game_dir, module->name);
        }
        int matches = file_matches(path, module->sections, module->nsections, module->sha256);
        if (!matches)
            stop_for_changed_file(path);
        free(path);
    }
    rt_log("[rt] game files match the translation (%d files, %.0f ms)\n", 1 + module_count,
           (host_uptime_ns() - start) / 1e6);
}

// An export of a translated DLL called through another module's import (the generated I_<dll>_dll_<name>
// forwarders). Like the Windows loader, the DLL is mapped and its DllMain run before the first call.
// Calling convention: the caller pushed its return address and pops it after we return, and the
// translated function pops it too at its `ret`, so the stack pointer is adjusted back afterwards.
static pthread_mutex_t module_load_mutex = PTHREAD_MUTEX_INITIALIZER;
#define DLL_PROCESS_ATTACH 1
// The Windows folder the exe is in: win_dir, plus the folder part of rt_game.exe when the exe is not in the game
// folder's root (Unreal Engine: <game>\\Binaries\\Win64). The DLLs next to the exe load from there, as on Windows.
const char *rt_exe_win_dir(void) {
    static char dir[1024];
    if (!dir[0]) {
        char exe_path[1024];
        snprintf(exe_path, sizeof exe_path, "%s\\%s", rt_game.win_dir, rt_game.exe);
        for (char *cursor = exe_path; *cursor; cursor++)
            if (*cursor == '/')
                *cursor = '\\';
        char *slash = strrchr(exe_path, '\\');
        if (slash)
            *slash = 0;
        snprintf(dir, sizeof dir, "%s", exe_path);
    }
    return dir;
}
// Host file behind a translated DLL: $RT_MODULE_DIR/<name>.dll when that exists (DLLs the game folder does not
// have, e.g. a D3D11 implementation), else the guest path `win` mapped to the host. malloc'd, or NULL.
char *rt_module_file(const GModule *module, const char *win) {
    const char *dir = getenv("RT_MODULE_DIR");
    if (dir && *dir) {
        char path[PATH_MAX];
        snprintf(path, sizeof path, "%s/%s.dll", dir, module->name);
        if (access(path, R_OK) == 0)
            return strdup(path);
    }
    return win ? rt_host_path(win) : NULL;
}
void rt_module_call(CPU *c, const GModule *module, uint64_t addr) {
    if (!rt_module_loaded(module)) {
        pthread_mutex_lock(&module_load_mutex);
        if (!rt_module_loaded(module)) {
            char win[256];
            snprintf(win, sizeof win, "%s\\%s.dll", rt_exe_win_dir(), module->name);
            char *host = rt_module_file(module, win);
            CPU save = *c;   // DllMain runs on this CPU: keep the call's argument registers
            if (host && rt_load_module(module, host) && module->entry) {
                uint64_t args[3] = { module->base, DLL_PROCESS_ATTACH, 0 };   // DllMain(module, reason, reserved)
                guest_call(c, module->entry, 3, args);
            }
            *c = save;
            free(host);
        }
        pthread_mutex_unlock(&module_load_mutex);
    }
    gfn function = rt_find_func(addr);
    if (!function) {
        rt_log("[rt] %s: export 0x%llx not translated\n", module->name, (unsigned long long)addr);
        abort();
    }
    function(c);
    c->rsp -= 8;
}

// Export lookup through the image's own PE export directory: by name, or by ordinal (name < 0x10000).
#define DOS_HEADER_PE_OFFSET 0x3C   // e_lfanew
#define PE_EXPORT_DIRECTORY 0x88   // DataDirectory[0] of a PE32+ optional header: rva, then size
#define PE_EXPORT_DIRECTORY_SIZE 0x8C
// IMAGE_EXPORT_DIRECTORY
#define EXPORT_ORDINAL_BASE 0x10
#define EXPORT_FUNCTION_COUNT 0x14
#define EXPORT_NAME_COUNT 0x18
#define EXPORT_FUNCTIONS 0x1C
#define EXPORT_NAMES 0x20
#define EXPORT_NAME_ORDINALS 0x24
uint64_t rt_module_export(uint64_t base, uint64_t name) {
    uint64_t nt_headers = base + rd32(base + DOS_HEADER_PE_OFFSET);
    uint32_t rva = rd32(nt_headers + PE_EXPORT_DIRECTORY);
    uint32_t size = rd32(nt_headers + PE_EXPORT_DIRECTORY_SIZE);
    if (!rva)
        return 0;
    uint64_t dir = base + rva;
    uint32_t ordinal_base = rd32(dir + EXPORT_ORDINAL_BASE);
    uint32_t function_count = rd32(dir + EXPORT_FUNCTION_COUNT);
    uint32_t name_count = rd32(dir + EXPORT_NAME_COUNT);
    uint64_t functions = base + rd32(dir + EXPORT_FUNCTIONS);
    uint64_t names = base + rd32(dir + EXPORT_NAMES);
    uint64_t ordinals = base + rd32(dir + EXPORT_NAME_ORDINALS);
    uint32_t export_index = 0xFFFFFFFFu;
    if (name < 0x10000)
        export_index = (uint32_t)name - ordinal_base;
    else
        for (uint32_t i = 0; i < name_count; i++)
            if (!strcmp(PTR(base + rd32(names + 4ull * i)), PTR(name))) {
                export_index = rd16(ordinals + 2ull * i);
                break;
            }
    if (export_index >= function_count)
        return 0;
    uint32_t function = rd32(functions + 4ull * export_index);
    if (function >= rva && function < rva + size)
        return 0;   // forwarder: not supported
    return base + function;
}

// ---------------- CPUs / guest stacks ----------------
// every guest CPU, for the watchdog
#define MAX_CPUS 1024
#define STACK_GUARD 0x10000   // inaccessible, below each guest stack: an overflow faults
#define TEB_THREAD_ID 0x48   // ClientId.UniqueThread
static CPU *all_cpus[MAX_CPUS];
static int cpu_count;
CPU *cpu_new(uint64_t stack_size) {
    CPU *c = calloc(1, sizeof(CPU));
    {
        int i = __atomic_fetch_add(&cpu_count, 1, __ATOMIC_SEQ_CST);
        if (i < MAX_CPUS)
            all_cpus[i] = c;
    }
    stack_size = (stack_size + 0xFFFF) & ~0xFFFFull;
    uint8_t *stack = mmap(NULL, stack_size + STACK_GUARD, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (stack == MAP_FAILED) {
        perror("guest stack");
        abort();
    }
    mprotect(stack, STACK_GUARD, PROT_NONE);
    c->stack_lo = (uint64_t)(uintptr_t)stack + STACK_GUARD;
    c->stack_hi = c->stack_lo + stack_size;
    c->rsp = c->stack_hi - 64;
    c->fcw = 0x27F;   // Windows x64 default: double precision, round to nearest, exceptions masked
    c->mxcsr = 0x1F80;   // exceptions masked, round to nearest
    teb_init(c);
    return c;
}

// Call a guest function with the Win64 calling convention (first four integer args in registers).
uint64_t guest_call(CPU *c, uint64_t addr, int nargs, const uint64_t *args) {
    uint64_t save_rsp = c->rsp;
    uint64_t rsp = (c->rsp - 8 * (nargs > 4 ? nargs : 4) - 64) & ~0xFull;
    c->rsp = rsp;
    for (int i = 4; i < nargs; i++)
        wr64(rsp + 8 * i, args[i]);
    if (nargs > 0)
        c->rcx = args[0];
    if (nargs > 1)
        c->rdx = args[1];
    if (nargs > 2)
        c->r8 = args[2];
    if (nargs > 3)
        c->r9 = args[3];
    // floating-point args in the same positions (for callbacks taking floats)
    for (int i = 0; i < nargs && i < 4; i++)
        c->xmm[i].q[0] = args[i];
    PUSH(c, 0xDEADC0DE00000000ull);   // a return address no code has: the call ends at the function's ret
    uint64_t save_fn = c->fn;
    gfn function = rt_find_func(addr);
    if (function)
        function(c);
    else
        call_ind(c, addr);
    c->fn = save_fn;
    c->rsp = save_rsp;
    return c->rax;
}

static void crash(int sig, siginfo_t *info, void *context_arg) {
    CPU *c = rt_cur();
    ucontext_t *context = context_arg;
    uint64_t pc = context->uc_mcontext->__ss.__pc;
    uint64_t lr = context->uc_mcontext->__ss.__lr;
    Dl_info symbol;
    if (dladdr((void *)pc, &symbol) && symbol.dli_sname)
        rt_log("[rt] native pc in %s+0x%llx\n", symbol.dli_sname,
               (unsigned long long)(pc - (uint64_t)symbol.dli_saddr));
    if (dladdr((void *)lr, &symbol) && symbol.dli_sname)
        rt_log("[rt] native lr in %s+0x%llx\n", symbol.dli_sname,
               (unsigned long long)(lr - (uint64_t)symbol.dli_saddr));
    rt_log("[rt] signal %d at address %p (guest function 0x%llx)\n", sig, info->si_addr,
           c ? (unsigned long long)c->fn : 0ull);
    if (c) {
        rt_log("  rax=%llx rcx=%llx rdx=%llx rbx=%llx rsp=%llx rbp=%llx rsi=%llx rdi=%llx\n  r8=%llx r9=%llx r10=%llx "
               "r11=%llx r12=%llx r13=%llx r14=%llx r15=%llx\n",
               (unsigned long long)c->rax, (unsigned long long)c->rcx, (unsigned long long)c->rdx,
               (unsigned long long)c->rbx, (unsigned long long)c->rsp, (unsigned long long)c->rbp,
               (unsigned long long)c->rsi, (unsigned long long)c->rdi, (unsigned long long)c->r8,
               (unsigned long long)c->r9, (unsigned long long)c->r10, (unsigned long long)c->r11,
               (unsigned long long)c->r12, (unsigned long long)c->r13, (unsigned long long)c->r14,
               (unsigned long long)c->r15);
        rt_backtrace(c);
    }
    signal(sig, SIG_DFL);
}

// every thread gets an alternate signal stack so stack overflows are still reported
void rt_thread_signals(void) {
    stack_t alt_stack;
    alt_stack.ss_size = 256 << 10;
    alt_stack.ss_sp = malloc(alt_stack.ss_size);
    alt_stack.ss_flags = 0;
    sigaltstack(&alt_stack, NULL);
}
void rt_init(void) {
    rt_strict = getenv("RT_STRICT") != NULL;
    rt_thread_signals();
    struct sigaction action;
    memset(&action, 0, sizeof action);
    action.sa_sigaction = crash;
    action.sa_flags = SA_SIGINFO | SA_RESETHAND | SA_ONSTACK;
    sigaction(SIGSEGV, &action, NULL);
    sigaction(SIGBUS, &action, NULL);
    sigaction(SIGILL, &action, NULL);
    sigaction(SIGFPE, &action, NULL);
    sigaction(SIGABRT, &action, NULL);
}

// The translated code needs the guest image at 0x140000000. With ASLR the host binary can land
// there, so the process re-executes itself once (same PID) with ASLR disabled: the host binary then
// loads at its link address 0x100000000, well below the guest image.
#ifndef _POSIX_SPAWN_DISABLE_ASLR
#define _POSIX_SPAWN_DISABLE_ASLR 0x0100
#endif
void rt_reexec_fixed_layout(char **argv) {
#ifdef HOST_IOS
    // an iOS app can't start a copy of itself: it runs where it was loaded, with the guest ranges mapped at startup
    (void)argv;
    return;
#endif
    // RT_FIXED_LAYOUT is set by the runtime itself, not by a user: how many times this process re-executed itself
    const char *setting = getenv("RT_FIXED_LAYOUT");
    int tries = setting ? atoi(setting) : 0;
    if (tries && (guest_reserved || tries >= 4))
        return;
    char count[8];
    snprintf(count, sizeof count, "%d", tries + 1);
    setenv("RT_FIXED_LAYOUT", count, 1);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETEXEC | _POSIX_SPAWN_DISABLE_ASLR);
    char path[4096];
    if (!host_executable_path(path, sizeof path))
        return;
    posix_spawn(NULL, path, NULL, &attr, argv, *_NSGetEnviron());
    rt_log("[rt] re-exec without ASLR failed; continuing\n");
}

// ---------------- watchdog (RT_WATCHDOG=seconds): periodic dump of what every guest thread is doing ----------------
// Reads other threads' CPU state without stopping them (racy, for debugging only).
void h_describe_waits(uint32_t tid, char *out, size_t size);   // handles.c
static void *watchdog(void *arg) {
    int seconds = (int)(intptr_t)arg;
    for (;;) {
        sleep(seconds);
        rt_log("[watchdog] ---- %d CPUs ----\n", cpu_count);
        for (int i = 0; i < cpu_count && i < MAX_CPUS; i++) {
            CPU *c = all_cpus[i];
            if (!c || !c->gsbase)
                continue;
            uint32_t tid = rd32(c->gsbase + TEB_THREAD_ID);
            char waits[256];
            h_describe_waits(tid, waits, sizeof waits);
            rt_log("[watchdog] tid %u fn %llx%s stack:", tid, (unsigned long long)c->fn, waits);
            int found = 0;
            for (uint64_t slot = c->rsp;
                 slot >= c->stack_lo && slot < c->stack_hi && slot < c->rsp + 0x1000 && found < 8; slot += 8) {
                uint64_t value = rd64(slot);
                if (value >= gimage_base + 0x1000 && value < gimage_base + gimage_size) {
                    rt_log(" %llx", (unsigned long long)value);
                    found++;
                }
            }
            rt_log("\n");
        }
    }
    return NULL;
}
__attribute__((constructor)) static void watchdog_start(void) {
    const char *seconds = getenv("RT_WATCHDOG");
    if (!seconds || atoi(seconds) <= 0)
        return;
    pthread_t thread;
    pthread_create(&thread, NULL, watchdog, (void *)(intptr_t)atoi(seconds));
}

// getenv("<env_prefix>_<name>"): the game's environment settings (game.h)
#include "game.h"
const char *rt_game_env(const char *name) {
    char var[128];
    snprintf(var, sizeof var, "%s_%s", rt_game.env_prefix, name);
    return getenv(var);
}

int rt_started_by_recomp_launcher(void) {
    const char *launcher = getenv("RECOMPLAUNCHER");
    return rt_game.recomp_launcher && launcher && strcmp(launcher, "1") == 0;
}
