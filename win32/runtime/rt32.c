// win32 runtime core: the guest address space, image loader, import binding, indirect dispatch, guest heap,
// threads/TEB, CPU helpers (CPUID, x87/SSE rounding, 80-bit floats) and crash reporting.
#include "rt32.h"
#include <sys/mman.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <execinfo.h>
#include <strings.h>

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
// A game project that has nothing to add defines no rt_game_on_fatal: this empty one stands in. The weak declaration
// alone doesn't do: the macOS linker still wants a definition of a function that is called.
__attribute__((weak)) void rt_game_on_fatal(void) {
}
void rt_fatal(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[rt] fatal: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    if (rt_game_on_fatal)
        rt_game_on_fatal();   // the game project can print what the game knew (an error message buffer)
    abort();
}

// ---------------- guest address space ----------------
// The whole 4 GiB window is reserved PROT_NONE at GUEST_BASE. vm_* hands out 64 KiB-granular regions of it, the
// way VirtualAlloc does; everything the guest allocates (heap, stacks, TEBs) comes from there.
// The window is never re-mmapped after startup (only mprotect and madvise): a GPU buffer wrapping guest memory
// (rt_guest_window_hook, e.g. a Metal renderer's newBufferWithBytesNoCopy) would keep seeing the old pages. Released
// regions are marked dirty and zeroed when they are handed out again.
#define VM_GRAN 0x10000u
#define VM_LO 0x01000000u   // above a typical image (0x400000 + ~10 MB); larger images are reserved at load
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

// any of [addr, addr + size) already allocated or reserved (the image included): a MEM_RESERVE there fails on Windows
int gvm_taken(uint32_t addr, uint32_t size) {
    if (addr < VM_LO)
        return 1;   // below the allocator's range: the image, the PEB, nothing a reservation may get
    uint64_t end = (uint64_t)addr + (size ? size : 1);
    if (end > VM_HI)
        return 1;
    uint32_t first_unit = (addr - VM_LO) / VM_GRAN;
    uint32_t end_unit = (uint32_t)((end - VM_LO + VM_GRAN - 1) / VM_GRAN);
    pthread_mutex_lock(&vm_mu);
    int taken = 0;
    for (uint32_t unit = first_unit; unit < end_unit && !taken; unit++)
        taken = vm_owner[unit] != 0;
    pthread_mutex_unlock(&vm_mu);
    return taken;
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

// Mark [lo, hi) as one taken region so nothing is ever allocated there: the loaded image can reach above VM_LO
// (Blacklight: Retribution's ends at 0x1dc1000), and a stack or heap block placed on it would overwrite its data
static void gvm_reserve(uint32_t lo, uint32_t hi) {
    if (hi <= VM_LO)
        return;
    if (lo < VM_LO)
        lo = VM_LO;
    uint32_t first_unit = (lo - VM_LO) / VM_GRAN;
    uint32_t end_unit = (uint32_t)(((uint64_t)hi - VM_LO + VM_GRAN - 1) / VM_GRAN);
    if (end_unit > VM_UNITS)
        end_unit = VM_UNITS;
    pthread_mutex_lock(&vm_mu);
    for (uint32_t unit = first_unit; unit < end_unit; unit++)
        vm_owner[unit] = first_unit + 1;
    vm_len[first_unit] = end_unit - first_unit;
    vm_commit_prot[first_unit] = 0x04;   // PAGE_READWRITE (the image is mapped read/write)
    if (vm_hint < end_unit)
        vm_hint = end_unit;
    pthread_mutex_unlock(&vm_mu);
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
// gheap.c: the mimalloc heap, tried first
int gheap_on(void);
int gheap_owns(uint32_t block);
uint32_t gheap_malloc(uint32_t size);
void gheap_free(uint32_t block);
uint32_t gheap_size(uint32_t block);
uint32_t gheap_realloc(uint32_t block, uint32_t size);
static uint32_t cls_malloc(uint32_t size);
uint32_t gmalloc(uint32_t size) {
    if (gheap_on()) {
        uint32_t block = gheap_malloc(size);
        if (block)
            return block;
    }
    return cls_malloc(size);
}
static uint32_t cls_malloc(uint32_t size) {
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
    if (!block)
        return 0;
    if (gheap_owns(block))
        return gheap_size(block);
    return rds32(block - 4);
}
void gfree(uint32_t block) {
    if (!block)
        return;
    if (gheap_owns(block)) {
        gheap_free(block);
        return;
    }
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
    if (gheap_owns(block)) {
        uint32_t moved = gheap_realloc(block, size);
        if (moved)
            return moved;
    }
    uint32_t old_size = gmsize(block);
    uint32_t class_index = gheap_owns(block) ? 0xFFFFFFFFu : rds32(block - 8);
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

// ---------------- DLL modules (recompiled with the game: translator --module, rt_modules in modgen/modules.c) ------
// Each DLL is loaded from the game folder at the base it was translated for, with its base relocations applied the
// same way, so its data matches the code. Imports between modules (and the exe's imports from them) are bound to
// the exporting module's code; everything else goes to the shims. DllMain runs (DLL_PROCESS_ATTACH) before the
// exe's entry point, in rt_modules order.
// With RT_F2_MODULES_ON_LOAD, only the modules the exe imports load at startup; the others load when the game calls
// LoadLibrary on them (rt_module_load), from the file it names, as a game that unpacks its DLLs at run time needs.
__attribute__((weak)) const RtModule *const rt_modules[] = { 0 };
#define MAX_MODULES 256
static uint8_t module_loaded[MAX_MODULES];
static uint8_t module_attach_state[MAX_MODULES];   // 0 not yet, 1 in progress (an import cycle), 2 done
static char module_windows_path[MAX_MODULES][260];   // where a module loaded on demand was loaded from
int rt_module_is_loaded(const RtModule *m);
static int module_index(const RtModule *m) {
    for (int index = 0; rt_modules[index] && index < MAX_MODULES; index++)
        if (rt_modules[index] == m)
            return index;
    return -1;
}
static const RtModule *mod_containing(uint32_t address) {
    for (int i = 0; rt_modules[i]; i++)
        if (address >= rt_modules[i]->base && address < rt_modules[i]->base + rt_modules[i]->size)
            return rt_modules[i];
    return NULL;
}
// a path or name names this DLL: "C:\x\PhysXCore.dll", "physxcore" and "PHYSXCORE.DLL" all name "PhysXCore.dll"
static int name_is(const char *full, const char *dll) {
    const char *base_name = full;
    for (const char *cursor = full; *cursor; cursor++)
        if (*cursor == '\\' || *cursor == '/')
            base_name = cursor + 1;
    size_t name_length = strlen(base_name), dll_length = strlen(dll);
    if (name_length == dll_length && !strcasecmp(base_name, dll))
        return 1;
    return dll_length > 4 && name_length == dll_length - 4 && !strncasecmp(base_name, dll, name_length) &&
           !strcasecmp(dll + name_length, ".dll");
}
const RtModule *rt_module_find(const char *name) {
    if (!name)
        return NULL;
    for (int i = 0; rt_modules[i]; i++)
        if (name_is(name, rt_modules[i]->name))
            return rt_modules[i];
    return NULL;
}
// the loaded module whose image holds an address, or NULL
const RtModule *rt_module_containing(uint32_t address) {
    const RtModule *module = mod_containing(address);
    return module && rt_module_is_loaded(module) ? module : NULL;
}
const RtModule *rt_module_at(uint32_t base) {
    for (int i = 0; rt_modules[i]; i++)
        if (rt_modules[i]->base == base)
            return rt_modules[i];
    return NULL;
}
// Whether a module is in memory: always, unless the game loads its modules itself (RT_F2_MODULES_ON_LOAD)
int rt_module_is_loaded(const RtModule *m) {
    if (!(rt_game.features2 & RT_F2_MODULES_ON_LOAD))
        return 1;
    int i = module_index(m);
    return i >= 0 && module_loaded[i];
}
// The Windows path a module was loaded from, or NULL for one loaded from the game folder at startup
const char *rt_module_windows_path(const RtModule *m) {
    int index = module_index(m);
    return index >= 0 && module_windows_path[index][0] ? module_windows_path[index] : NULL;
}
uint32_t rt_module_export(const RtModule *m, const char *name, uint32_t ord) {
    for (int i = 0; i < m->nexports; i++)
        if (name ? (m->exports[i].name && !strcmp(m->exports[i].name, name)) : m->exports[i].ord == ord)
            return m->exports[i].va;
    return 0;
}
#define IMAGE_REL_BASED_HIGHLOW 3   // a base relocation entry's type: a 32-bit address to move by the delta
// Reads a module's image (headers and sections) from an open file into its place, and closes the file
static void read_module_image(const RtModule *m, int fd) {
    mprotect(G2H(m->base), (m->size + 0xFFF) & ~0xFFFu, PROT_READ | PROT_WRITE);
    pread(fd, G2H(m->base), 0x1000, 0);
    for (int i = 0; i < m->nsections; i++) {
        const GSection *section = &m->sections[i];
        uint32_t size = section->fsize < section->vsize ? section->fsize : section->vsize;
        if (!section->vsize)
            size = section->fsize;
        if (size && pread(fd, G2H(section->va), size, section->foff) != (ssize_t)size)
            rt_fatal("short read of %s in %s", section->name, m->name);
    }
    close(fd);
}
// Moves a module read at m->base from the base its file wants (its base relocations, as the translator applied them);
// returns how many addresses were moved
static uint32_t relocate_module(const RtModule *m) {
    uint32_t pe_header = m->base + rd32(m->base + 0x3C);
    uint32_t delta = m->base - m->pref_base;
    uint32_t relocated = 0;
    wr32(pe_header + 24 + 28, m->base);   // ImageBase
    uint32_t relocations_rva = rd32(pe_header + 24 + 96 + 5 * 8);
    uint32_t relocations_size = rd32(pe_header + 24 + 96 + 5 * 8 + 4);
    if (!delta || !relocations_rva)
        return relocated;
    for (uint32_t block = m->base + relocations_rva, end = block + relocations_size; block + 8 <= end;) {
        uint32_t page = rd32(block);
        uint32_t block_size = rd32(block + 4);
        if (block_size < 8)
            break;
        for (uint32_t k = 0; k < (block_size - 8) / 2; k++) {
            uint16_t entry = rd16(block + 8 + 2 * k);
            if (entry >> 12 == IMAGE_REL_BASED_HIGHLOW) {
                uint32_t address = m->base + page + (entry & 0xFFF);
                wr32(address, rd32(address) + delta);
                relocated++;
            }
        }
        block += block_size;
    }
    return relocated;
}
// Reads a module's image from an open file into its place, with its relocations applied
static void load_module_file(const RtModule *m, int fd) {
    read_module_image(m, fd);
    uint32_t relocated = relocate_module(m);
    rt_log("[rt] module %s at 0x%x (%d functions, %u relocations)", m->name, m->base, m->nfuncs, relocated);
}
static void load_module(const RtModule *m) {
    char path[1300];
    snprintf(path, sizeof path, "%s/%s", rt_game_dir, m->name);
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        rt_fatal("can't open the DLL %s: %s", path, strerror(errno));
    gvm_reserve(m->base, m->base + m->size);
    load_module_file(m, fd);
    module_loaded[module_index(m)] = 1;
}
// The modules imported by the exe, and the modules those import, marked in `needed`
static void mark_module_imports(const GImport *imports, int count, uint8_t *needed) {
    for (int k = 0; k < count; k++) {
        char dll[128];
        snprintf(dll, sizeof dll, "%.*s", (int)strcspn(imports[k].name, "!"), imports[k].name);
        const RtModule *module = rt_module_find(dll);
        int index = module ? module_index(module) : -1;
        if (index < 0 || needed[index])
            continue;
        needed[index] = 1;
        mark_module_imports(module->imports, module->nimports, needed);
    }
}
// At startup: every module, or with RT_F2_MODULES_ON_LOAD the ones the exe needs (all their address ranges are kept
// off the guest heap either way)
static void load_startup_modules(void) {
    uint8_t needed[MAX_MODULES] = { 0 };
    int on_load = (rt_game.features2 & RT_F2_MODULES_ON_LOAD) != 0;
    if (on_load)
        mark_module_imports(gimports, ngimports, needed);
    for (int i = 0; rt_modules[i] && i < MAX_MODULES; i++) {
        if (!on_load || needed[i])
            load_module(rt_modules[i]);
        else
            gvm_reserve(rt_modules[i]->base, rt_modules[i]->base + rt_modules[i]->size);
    }
}
static void bind_one(const GImport *import, int host_too) {
    char dll[64];
    const char *bang = strchr(import->name, '!');
    size_t dll_length = bang ? (size_t)(bang - import->name) : 0;
    if (dll_length >= sizeof dll)
        dll_length = sizeof dll - 1;
    memcpy(dll, import->name, dll_length);
    dll[dll_length] = 0;
    const RtModule *module = rt_module_find(dll);
    if (module) {
        const char *export_name = bang + 1;
        uint32_t address = export_name[0] == '#' ? rt_module_export(module, NULL, (uint32_t)atoi(export_name + 1))
                                                 : rt_module_export(module, export_name, 0);
        if (address) {
            wr32(import->slot, address);
            return;
        }
        rt_log("[rt] %s: no such export in %s (left to the shim)", import->name, module->name);
    }
    if (host_too)
        wr32(import->slot, rt_host_fn(import->fn, import->name));
}
static void bind_modules(void) {
    if (!rt_modules[0])
        return;
    for (int i = 0; i < ngimports; i++)
        bind_one(&gimports[i], 0);   // the exe's imports from modules
    void rt_bind_crt_data_tab(const GImport *im, int n);   // crt.c: CRT variables (_acmdln, _adjust_fdiv...)
    for (int j = 0; rt_modules[j]; j++) {
        if (!module_loaded[j])
            continue;
        for (int i = 0; i < rt_modules[j]->nimports; i++)
            bind_one(&rt_modules[j]->imports[i], 1);
        rt_bind_crt_data_tab(rt_modules[j]->imports, rt_modules[j]->nimports);
    }
}
// DllMains run dependencies first, as Windows does: a DLL's static constructors may call into the DLLs it imports
// (PhysXCore into cudart, whose CRT must be up first).
static void attach_one(CPU *c, int i, uint8_t *state) {   // state: 0 not yet, 1 in progress (an import cycle), 2 done
    if (state[i] || !module_loaded[i])
        return;
    state[i] = 1;
    const RtModule *module = rt_modules[i];
    for (int k = 0; k < module->nimports; k++) {
        char dll[128];
        snprintf(dll, sizeof dll, "%.*s", (int)strcspn(module->imports[k].name, "!"), module->imports[k].name);
        for (int j = 0; rt_modules[j]; j++)
            if (j != i && name_is(dll, rt_modules[j]->name))
                attach_one(c, j, state);
    }
    state[i] = 2;
    if (!module->entry || module->entry == module->base)
        return;
    uint32_t arguments[3] = { module->base, 1, 0 };   // DLL_PROCESS_ATTACH
    uint32_t result = guest_call(c, module->entry, 3, arguments);
    rt_log("[rt] %s DllMain(PROCESS_ATTACH) -> %u", module->name, result);
}
static void attach_modules(CPU *c) {
    for (int i = 0; rt_modules[i] && i < MAX_MODULES; i++)
        attach_one(c, i, module_attach_state);
}
// LoadLibrary of a module not loaded yet (RT_F2_MODULES_ON_LOAD): its image from the file the game names (or the
// game folder), then the modules it imports, its imports bound and its DllMain run, as Windows loads a DLL. Its base,
// or 0 when it isn't one of the modules or its file can't be read.
static pthread_mutex_t module_load_mutex;   // recursive: loading a module loads the modules it imports
static pthread_once_t module_load_once = PTHREAD_ONCE_INIT;
static void init_module_load_mutex(void) {
    pthread_mutexattr_t attributes;
    pthread_mutexattr_init(&attributes);
    pthread_mutexattr_settype(&attributes, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&module_load_mutex, &attributes);
}
// Opens a module's file for LoadLibrary(windows_path). A path is the file the game wrote or found. A bare name is
// looked for in the game's folder, then where the app ships its modules (its Resources, or next to the binary: a DLL
// the game itself unpacks later, from a copy the build unpacked the same way), then in the game's current directory.
// found_path: the Windows path it was opened from ("" for the app's own folders); host: the host path tried last.
static int open_module_file(const RtModule *module, const char *windows_path, char found_path[600], char host[1300]) {
    const char *rt_current_directory(void);   // kernel32.c
    int has_folder = strchr(windows_path, '\\') || strchr(windows_path, '/') || strchr(windows_path, ':');
    int fd = -1;
    if (has_folder) {
        snprintf(found_path, 600, "%s", windows_path);
        return open(rt_host_path(found_path, host, 1300), O_RDONLY);
    }
    const char *folders[3] = { rt_game_dir, NULL, rt_exe_dir };
    char resources[1100];
    snprintf(resources, sizeof resources, "%s/../Resources", rt_exe_dir);
    folders[1] = resources;
    for (int k = 0; k < 3 && fd < 0; k++) {
        snprintf(host, 1300, "%s/%s", folders[k], module->name);
        fd = open(host, O_RDONLY);
    }
    if (fd < 0) {
        snprintf(found_path, 600, "%s\\%s", rt_current_directory(), windows_path);
        fd = open(rt_host_path(found_path, host, 1300), O_RDONLY);
    }
    return fd;
}
uint32_t rt_module_load(CPU *c, const char *windows_path);
// The modules a module loaded from windows_path imports, from the same folder, as Windows looks next to the DLL first
static void load_module_dependencies(CPU *c, const RtModule *module, const char *windows_path, int has_folder) {
    for (int k = 0; k < module->nimports; k++) {
        char dll[128];
        snprintf(dll, sizeof dll, "%.*s", (int)strcspn(module->imports[k].name, "!"), module->imports[k].name);
        const RtModule *dependency = rt_module_find(dll);
        if (!dependency || module_loaded[module_index(dependency)])
            continue;
        char dependency_path[600];
        const char *slash = strrchr(windows_path, '\\');
        if (has_folder && slash)
            snprintf(dependency_path, sizeof dependency_path, "%.*s\\%s", (int)(slash - windows_path), windows_path,
                     dependency->name);
        else
            snprintf(dependency_path, sizeof dependency_path, "%s", dependency->name);
        rt_module_load(c, dependency_path);
    }
}
uint32_t rt_module_load(CPU *c, const char *windows_path) {
    if (!(rt_game.features2 & RT_F2_MODULES_ON_LOAD) || !windows_path)
        return 0;
    const RtModule *module = rt_module_find(windows_path);
    int index = module ? module_index(module) : -1;
    if (index < 0)
        return 0;
    pthread_once(&module_load_once, init_module_load_mutex);
    pthread_mutex_lock(&module_load_mutex);
    if (module_loaded[index]) {
        pthread_mutex_unlock(&module_load_mutex);
        return module->base;
    }
    char found_path[600] = "";
    char host[1300];
    int fd = open_module_file(module, windows_path, found_path, host);
    if (fd < 0) {
        rt_log("[rt] LoadLibrary %s: not found (last tried %s)", windows_path, host);
        pthread_mutex_unlock(&module_load_mutex);
        return 0;
    }
    load_module_file(module, fd);
    module_loaded[index] = 1;
    snprintf(module_windows_path[index], sizeof module_windows_path[index], "%s", found_path);
    windows_path = found_path[0] ? found_path : windows_path;
    load_module_dependencies(c, module, windows_path, found_path[0] != 0);
    void rt_bind_crt_data_tab(const GImport *im, int n);   // crt.c: CRT variables (_acmdln, _adjust_fdiv...)
    for (int k = 0; k < module->nimports; k++)
        bind_one(&module->imports[k], 1);
    rt_bind_crt_data_tab(module->imports, module->nimports);
    attach_one(c, index, module_attach_state);
    pthread_mutex_unlock(&module_load_mutex);
    return module->base;
}
static int mod_dispatch(CPU *c, uint32_t target) {   // an indirect call into a module's code
    const RtModule *module = mod_containing(target);
    if (!module)
        return 0;
    int lo = 0;
    int hi = module->nfuncs - 1;
    while (lo <= hi) {
        int middle = (lo + hi) / 2;
        if (module->funcs[middle].addr == target) {
            module->funcs[middle].fn(c);
            return 1;
        }
        if (module->funcs[middle].addr < target)
            lo = middle + 1;
        else
            hi = middle - 1;
    }
    return 0;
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
    const RtModule *module = mod_containing(address);
    if (module) {
        int lo = 0;
        int hi = module->nfuncs - 1;
        int best = -1;
        while (lo <= hi) {
            int middle = (lo + hi) / 2;
            if (module->funcs[middle].addr <= address) {
                best = middle;
                lo = middle + 1;
            } else
                hi = middle - 1;
        }
        if (best < 0)
            snprintf(buf, size, "%s!0x%x", module->name, address);
        else
            snprintf(buf, size, "%s!F_%x+0x%x", module->name, module->funcs[best].addr,
                     address - module->funcs[best].addr);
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

void guest_backtrace(CPU *c) {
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
        if ((value >= gimage_base && value < gimage_base + gimage_size) || mod_containing(value))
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
    if (mod_dispatch(c, target))
        return;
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

// Static TLS (__declspec(thread)): the image's TLS directory names a template (initialized data + zero fill) and the
// variable that receives the module's TLS index. Every thread gets its own copy of the template in slot 0 of the
// array at TEB+0x2C; the exe's index is 0. TLS callbacks are not run (logged if an image has any).
static uint32_t tls_start, tls_end, tls_zero;
static void rt_tls_init(void) {
    uint32_t pe = gimage_base + rd32(gimage_base + 0x3C);
    if (rd16(pe + 0x18) != 0x10B)   // PE32 optional header
        return;
    uint32_t rva = rd32(pe + 0x18 + 96 + 9 * 8);
    uint32_t size = rd32(pe + 0x18 + 96 + 9 * 8 + 4);
    if (!rva || !size)
        return;
    uint32_t directory = gimage_base + rva;
    tls_start = rd32(directory);
    tls_end = rd32(directory + 4);
    tls_zero = rd32(directory + 16);
    uint32_t index = rd32(directory + 8);
    uint32_t callbacks = rd32(directory + 12);
    if (index)
        wr32(index, 0);
    if (callbacks && rd32(callbacks))
        rt_log("[rt] the image has TLS callbacks (first 0x%x): not run", rd32(callbacks));
    if (rt_verbose)
        rt_log("[rt] static TLS: template 0x%x-0x%x + %u zero bytes, index at 0x%x", tls_start, tls_end, tls_zero,
               index);
}
static void rt_tls_thread_block(uint32_t array) {
    uint32_t data = tls_end > tls_start ? tls_end - tls_start : 0;
    uint32_t total = data + tls_zero;
    if (!total)
        return;
    uint32_t block = gcalloc(1, (total + 15) & ~15u);
    if (data)
        memcpy(G2H(block), G2H(tls_start), data);
    wr32(array, block);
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
    wr32(teb + TEB_TLS_POINTER, teb + TEB_TLS_ARRAY);   // static TLS array, slot 0 = the exe's block
    rt_tls_thread_block(teb + TEB_TLS_ARRAY);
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
    gvm_reserve(gimage_base, gimage_base + gimage_size);   // keep stacks and heap blocks off the image
    rt_tls_init();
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
    // the working directory is the exe's folder, as when Windows starts a game: relative paths ("..\\..\\FoxGame",
    // "*.*") must resolve inside the game, never in whatever folder the binary was started from
    if ((rt_game.features & RT_F_CHDIR_GAME_DIR) && rt_game_dir[0] && chdir(rt_game_dir))
        rt_log("[rt] can't enter the game folder %s", rt_game_dir);
    load_image(image_path);
    load_startup_modules();   // before anything allocates guest memory
    build_dispatch();
    process_init();
    rt_bind_imports();
    bind_modules();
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
    attach_modules(c);
    if (rt_verbose)
        rt_log("[rt] entering guest entry point 0x%x", gentry);
    guest_call(c, gentry, 0, NULL);
    rt_log("[rt] guest entry point returned 0x%x", c->eax);
    exit((int)c->eax);
}
