#include <pthread.h>
#include <execinfo.h>
// Core runtime: guest address space, image loader, dispatch, heap, setjmp.
#include "rt.h"
#include "tables.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <signal.h>
#include <unistd.h>

// an ebp frame: the caller's ebp, then the return address
#define FRAME_SAVED_EBP 0
#define FRAME_RETURN 4

_Thread_local CPU *rt_cur;
// ---- RT32_MEMWATCH: catch guest writes to an address range (debug) ----
static uint32_t mw_addr;
static uint32_t mw_len = 8;
static uint32_t mw_armed;
static uint32_t mw_hits;
static uint8_t *mw_page;
static size_t mw_pagesz;
// one bit per guest code address; must cover all of __text (BioShock Infinite: up to 0x13ec120)
uint8_t rt_watch[0x2000000 / 8];
static void mw_protect(int on) {
    mprotect(mw_page, mw_pagesz, on ? PROT_READ : PROT_READ | PROT_WRITE);
}
static int mw_reprotect_pending;
void rt_memwatch_tick(void) {
    if (mw_reprotect_pending) {
        mw_reprotect_pending = 0;
        mw_protect(1);
    }
}
// Full guest state on any fatal path: registers, thread, raw stack, raw ebp chain, bytes near esi, frame.
void rt_fatal_dump(CPU *c, const char *why) {
    if (!c)
        return;
    extern volatile int host_present_count;
    extern void rt_thread_desc(CPU *, char *, size_t);
    char thread_desc[160];
    rt_thread_desc(c, thread_desc, sizeof thread_desc);
    fprintf(stderr, "\n[fatal] %s | present #%d | %s | host thread %p\n", why, host_present_count, thread_desc,
            (void *)pthread_self());
    fprintf(stderr,
            "[fatal] eax=%08x ebx=%08x ecx=%08x edx=%08x esi=%08x edi=%08x esp=%08x ebp=%08x fn=%s (0x%x) "
            "stack=[%08x,%08x)\n",
            c->eax, c->ebx, c->ecx, c->edx, c->esi, c->edi, c->esp, c->ebp, rt_func_name(c->fn), c->fn, c->stack_lo,
            c->stack_hi);
    fprintf(stderr, "[fatal] stack words from esp:");
    for (int i = 0; i < 64 && c->esp + 4u * i < 0xF0000000u; i++) {
        if (i % 8 == 0)
            fprintf(stderr, "\n  %08x:", c->esp + 4 * i);
        fprintf(stderr, " %08x", rd32(c->esp + 4 * i));
    }
    fprintf(stderr, "\n[fatal] ebp chain (frame, ret, name):");
    uint32_t frame = c->ebp;
    int k = 0;
    for (; k < 24 && frame > 0x1000 && frame < 0xF0000000u; k++) {
        uint32_t next_frame = rd32(frame + FRAME_SAVED_EBP);
        uint32_t ret = rd32(frame + FRAME_RETURN);
        fprintf(stderr, "\n  %08x ret %08x %s", frame, ret, rt_func_name(ret));
        if (next_frame <= frame || (c->stack_hi && (next_frame < c->stack_lo || next_frame >= c->stack_hi))) {
            fprintf(stderr, "\n  chain breaks: next frame %08x", next_frame);
            break;
        }
        frame = next_frame;
    }
    uint32_t esi_bytes = (c->esi & ~3u) - 0x40;
    if (esi_bytes > 0x1000 && esi_bytes < 0xF0000000u) {
        fprintf(stderr, "\n[fatal] bytes around esi&~3 (%08x):", c->esi & ~3u);
        for (int i = 0; i < 0x100; i += 4) {
            if (i % 32 == 0)
                fprintf(stderr, "\n  %08x:", esi_bytes + i);
            fprintf(stderr, " %08x", rd32(esi_bytes + i));
        }
    }
    fprintf(stderr, "\n");
    fflush(stderr);
}
static void crash_handler(int sig, siginfo_t *info, void *context) {
    (void)context;
    uintptr_t fault_addr = (uintptr_t)info->si_addr;
    // GL buffer dirty-page tracking
    {
        extern int gl_dirty_fault(uintptr_t);
        if ((sig == SIGSEGV || sig == SIGBUS) && gl_dirty_fault(fault_addr))
            return;
    }
    if (mw_armed && (uint8_t *)fault_addr >= mw_page && (uint8_t *)fault_addr < mw_page + mw_pagesz) {
        uint32_t guest_addr = (uint32_t)(fault_addr - (uintptr_t)M);
        if (guest_addr >= mw_addr && guest_addr < mw_addr + mw_len) {
            CPU *c = rt_cur;
            fprintf(stderr, "[memwatch] write to 0x%x by %s (0x%x), caller %s\n", guest_addr,
                    c ? rt_func_name(c->fn) : "?", c ? c->fn : 0, c ? rt_func_name(rd32(c->esp)) : "?");
            // RT32_MEMWATCH_ONESHOT=1: show the guest registers and stack at the first watched write (otherwise the
            // 12th)
            if (++mw_hits >= 12 || getenv("RT32_MEMWATCH_ONESHOT")) {
                fprintf(stderr, "[memwatch] guest esp=%x ebp=%x eax=%x ecx=%x edx=%x esi=%x edi=%x; stack:", c->esp,
                        c->ebp, c->eax, c->ecx, c->edx, c->esi, c->edi);
                for (uint32_t frame = c->ebp, k = 0; frame && k < 12; frame = rd32(frame + FRAME_SAVED_EBP), k++)
                    fprintf(stderr, "\n    %s", rt_func_name(rd32(frame + FRAME_RETURN)));
                fprintf(stderr, "\n");
                signal(sig, SIG_DFL);
                raise(SIGABRT);
            }
        }
        mw_protect(0);
        mw_reprotect_pending = 1;   // let this write through; re-arm at the next function entry
        return;
    }
    CPU *c = rt_cur;
    fprintf(stderr, "\n[rt] signal %d at host %p", sig, info->si_addr);
    if (fault_addr >= (uintptr_t)M && fault_addr < (uintptr_t)M + (1ull << 32))
        fprintf(stderr, " (guest 0x%x)", (uint32_t)(fault_addr - (uintptr_t)M));
    if (c)
        rt_fatal_dump(c, "host signal");
    if (c)
        fprintf(stderr, "\n[rt] in guest %s (0x%x) eax=%x ecx=%x edx=%x ebx=%x esp=%x ebp=%x esi=%x edi=%x\n",
                rt_func_name(c->fn), c->fn, c->eax, c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi);
    if (c) {   // guest call chain (ebp frames), then the host stack (shows which runtime/shim code faulted)
        fprintf(stderr, "[rt] guest stack:");
        for (uint32_t frame = c->ebp, k = 0; frame > 0x1000 && frame < 0xF0000000u && k < 16;
             frame = rd32(frame + FRAME_SAVED_EBP), k++)
            fprintf(stderr, "\n    %s (ret 0x%x)", rt_func_name(rd32(frame + FRAME_RETURN)),
                    rd32(frame + FRAME_RETURN));
        fprintf(stderr, "\n");
    }
    {
        void *host_frames[32];
        int nframes = backtrace(host_frames, 32);
        fprintf(stderr, "[rt] host stack:\n");
        backtrace_symbols_fd(host_frames, nframes, 2);
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

uint8_t *M;

#define STACK_TOP 0xF0000000u
#define HEAP_BASE 0x10000000u
#define HEAP_END 0xE0000000u

void rt_shims_init(void);

int32_t cvtt_i32(double v) {
    if (!(v > -2147483649.0 && v < 2147483648.0))
        return INT32_MIN;   // x86 "integer indefinite"
    return (int32_t)v;
}

const char *rt_func_name(uint32_t a);
static const char *func_name(uint32_t a) {
    return rt_func_name(a);
}
const char *rt_func_name(uint32_t a) {
    int lo = 0;
    int hi = ngfuncs - 1;
    int best = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (gfuncs[mid].addr <= a) {
            best = mid;
            lo = mid + 1;
        } else
            hi = mid - 1;
    }
    return best >= 0 ? gfuncs[best].name : "?";
}

static int lax_mode = -1;
void unimpl_import(CPU *c, const char *name) {
    if (lax_mode < 0)
        lax_mode = getenv("RT32_STRICT") == NULL;   // players: log and continue; RT32_STRICT=1: abort
    if (lax_mode) {
        static const char *seen[4096];
        static int nseen;
        for (int i = 0; i < nseen; i++)
            if (seen[i] == name) {
                c->eax = 0;
                return;
            }
        if (nseen < 4096)
            seen[nseen++] = name;
        fprintf(stderr, "[lax] %s (from %s) -> 0\n", name, func_name(rd32(C.esp)));
        c->eax = 0;
        return;
    }
    fprintf(stderr, "[rt] unimplemented import %s (called from guest, ret=0x%x in %s)\n", name, rd32(C.esp),
            func_name(rd32(C.esp)));
    abort();
}
void missing_func(CPU *c, uint32_t addr, uint32_t from) {
    fprintf(stderr, "[rt] call to untranslated function 0x%x from 0x%x (in %s)\n", addr, from, func_name(from));
    abort();
}
void bad_jump(CPU *c, uint32_t target, uint32_t from) {
    fprintf(stderr, "[rt] bad indirect jump to 0x%x at 0x%x (%s)\n", target, from, func_name(from));
    abort();
}
void bad_insn(CPU *c, uint32_t a) {
    fprintf(stderr, "[rt] unsupported/ud2 instruction at 0x%x (%s)\n", a, func_name(a));
    abort();
}

// ---- native functions callable from guest code through synthetic addresses ----
#define HOSTFN_BASE 0xFF000000u
#define NHOSTFN 65536
static gfn hostfns[NHOSTFN];
static void (*hostfns_ctx[NHOSTFN])(CPU *, uint32_t);
static uint32_t hostctx[NHOSTFN];
static int nhostfn;
uint32_t rt_host_fn(gfn f) {
    int i = __atomic_fetch_add(&nhostfn, 1, __ATOMIC_SEQ_CST);
    hostfns[i] = f;
    return HOSTFN_BASE + 16u * (uint32_t)i;
}
uint32_t rt_host_fn_ctx(void (*f)(CPU *, uint32_t), uint32_t ctx) {
    int i = __atomic_fetch_add(&nhostfn, 1, __ATOMIC_SEQ_CST);
    hostfns_ctx[i] = f;
    hostctx[i] = ctx;
    return HOSTFN_BASE + 16u * (uint32_t)i;
}

// RT32_DUMP_MEM="addr:len,addr:len": hex + text dump of guest memory when the run stops (debug aid)
static void dump_mem(void) {
    const char *spec = getenv("RT32_DUMP_MEM");
    if (!spec)
        return;
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", spec);
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        uint32_t addr = (uint32_t)strtoul(tok, NULL, 16);
        uint32_t len = 64;
        char *colon = strchr(tok, ':');
        if (colon)
            len = (uint32_t)strtoul(colon + 1, NULL, 16);
        for (uint32_t offset = 0; offset < len && offset < 4096; offset += 16) {
            fprintf(stderr, "  [mem] %08x:", addr + offset);
            for (uint32_t k = 0; k < 16; k += 4)
                fprintf(stderr, " %08x", rd32(addr + offset + k));
            fprintf(stderr, "  ");
            for (uint32_t k = 0; k < 16; k++) {
                uint8_t byte = M[addr + offset + k];
                fputc(byte >= 32 && byte < 127 ? byte : '.', stderr);
            }
            fputc('\n', stderr);
        }
    }
}
// RT32_DIAG_RET1="<fn>:<until fn>" (diagnostic only): indirect calls to fn return 1 without running it,
// until the second function is first entered (then fn runs normally again)
uint32_t dr_fn;
uint32_t dr_until;
volatile int dr_off;
static uint32_t pe_getname;
static void pe_name(CPU *c, uint32_t obj, char *out, size_t n);
static void dr_init(void) {
    const char *spec = getenv("RT32_DIAG_RET1");
    if (!spec)
        return;
    char *end;
    dr_fn = (uint32_t)strtoul(spec, &end, 16);
    if (*end == ':')
        dr_until = (uint32_t)strtoul(end + 1, NULL, 16);
}
// ---------------- dispatch ----------------
gfn *rt_fast_tab;
uint32_t rt_fast_lo;
uint32_t rt_fast_n;

// The table call_ind looks in first: one entry per 16 bytes of the translated code, from the first function to the
// last, holding the translated function that starts there. Compilers start most functions on 16 bytes; the others
// stay out and call_ind_slow finds them. RT32_DIAG_RET1's function also stays out, so the check for it still runs.
// RT32_NO_FAST_CALLS=1 leaves the table empty (every indirect call searches gfuncs, as before).
//
// Not every game's compiler aligns functions: in BioShock Infinite 86,334 of 101,840 start off the grid. For those,
// call_ind_slow uses rt_block_first: for each 16-byte block, 1 + the index in gfuncs of the first function starting in
// it (0: none). The few functions that can start in one block sit next to each other in gfuncs, so a lookup checks
// those instead of binary-searching all of gfuncs.
static uint32_t *rt_block_first;
static void fast_calls_init(void) {
    if (ngfuncs <= 0 || getenv("RT32_NO_FAST_CALLS"))
        return;
    uint32_t lo = gfuncs[0].addr & ~15u;
    uint32_t n = ((gfuncs[ngfuncs - 1].addr - lo) >> 4) + 1;
    gfn *table = calloc(n, sizeof *table);
    uint32_t *first = calloc(n, sizeof *first);
    if (!table || !first) {
        free(table);
        free(first);
        return;
    }
    int off_grid = 0;
    for (int i = 0; i < ngfuncs; i++) {
        uint32_t offset = gfuncs[i].addr - lo;
        if (!first[offset >> 4])
            first[offset >> 4] = (uint32_t)i + 1;
        if ((offset & 15) || (dr_fn && gfuncs[i].addr == dr_fn))
            off_grid++;
        else
            table[offset >> 4] = gfuncs[i].fn;
    }
    rt_block_first = first;
    rt_fast_tab = table;
    rt_fast_lo = lo;
    rt_fast_n = n;
    fprintf(stderr, "[rt] indirect calls: %d of %d functions in the fast table, %d off the 16-byte grid in the block "
            "index (%.1f MB)\n", ngfuncs - off_grid, ngfuncs, off_grid,
            (double)n * (sizeof *table + sizeof *first) / 1048576.0);
}

void call_ind_slow(CPU *c, uint32_t target) {
    if (__builtin_expect(target == dr_fn && dr_fn && !dr_off, 0)) {
        static int forced_calls;
        if (!forced_calls++)
            fprintf(stderr, "[diag] %s forced to return 1 until %s\n", rt_func_name(target), rt_func_name(dr_until));
        C.eax = 1;
        C.esp += 4;
        return;
    }
    if (target >= HOSTFN_BASE && target < HOSTFN_BASE + 16u * NHOSTFN) {
        uint32_t i = (target - HOSTFN_BASE) / 16;
        if (hostfns[i])
            hostfns[i](c);
        else
            hostfns_ctx[i](c, hostctx[i]);
        C.esp += 4;
        return;
    }
    uint32_t block = (target - rt_fast_lo) >> 4;
    if (rt_block_first && block < rt_fast_n && rt_block_first[block]) {
        for (int i = (int)rt_block_first[block] - 1; i < ngfuncs && (gfuncs[i].addr - rt_fast_lo) >> 4 == block; i++)
            if (gfuncs[i].addr == target) {
                gfuncs[i].fn(c);
                return;
            }
    }
    int lo = 0;
    int hi = ngfuncs - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (gfuncs[mid].addr == target) {
            gfuncs[mid].fn(c);
            return;
        }
        if (gfuncs[mid].addr < target)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    lo = 0;
    hi = ngstubs - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (gstubs[mid].addr == target) {
            gstubs[mid].fn(c);
            C.esp += 4;
            return;
        }
        if (gstubs[mid].addr < target)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    fprintf(stderr,
            "[rt] indirect call to unknown 0x%x (ret=0x%x) eax=%x ebx=%x ecx=%x edx=%x esi=%x edi=%x\n  stack:", target,
            rd32(C.esp), C.eax, C.ebx, C.ecx, C.edx, C.esi, C.edi);
    rt_fatal_dump(c, "indirect call to unknown target");
    if (getenv("RT32_DUMP_CALL_OBJ")) {   // debug: the first argument as a C++ object (vtable, slots, raw words)
        uint32_t obj = rd32(C.esp + 4);
        uint32_t vtable = obj > 0x1000 && obj < 0xF0000000u ? rd32(obj) : 0;
        if (getenv("RT32_DUMP_GLOBALS")) {   // "addr,addr,...": raw words at the fault
            char buf[256];
            snprintf(buf, sizeof buf, "%s", getenv("RT32_DUMP_GLOBALS"));
            for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
                uint32_t addr = (uint32_t)strtoul(tok, NULL, 16);
                fprintf(stderr, "\n  [0x%x] = 0x%x", addr, rd32(addr));
            }
        }
        fprintf(stderr, "\n  arg0 0x%x vtable 0x%x (%s)\n  words:", obj, vtable, vtable ? rt_func_name(vtable) : "-");
        for (int i = 0; obj > 0x1000 && obj < 0xF0000000u && i < 16; i++)
            fprintf(stderr, " %08x", rd32(obj + 4 * i));
        fprintf(stderr, "\n  slots:");
        for (int i = 0; vtable > 0x1000 && vtable < 0xF0000000u && i < 12; i++)
            fprintf(stderr, " [%d]%s", i, rt_func_name(rd32(vtable + 4 * i)));
        fprintf(stderr, "\n");
        // RT32_DUMP_CALL_OBJ=<GetName hex>: also name the object and the UObjects its words point at (UE3 debugging)
        uint32_t getname_fn = (uint32_t)strtoul(getenv("RT32_DUMP_CALL_OBJ"), NULL, 16);
        if (getname_fn > 1 && obj > 0x1000) {
            pe_getname = getname_fn;
            {
                char name[128];
                pe_name(c, obj, name, sizeof name);
                fprintf(stderr, "  object name '%s'\n", name);
            }
            for (int i = 1; i < 16; i++) {
                uint32_t word = rd32(obj + 4 * i);
                if (word < 0x10000000u || word >= 0xF0000000u)
                    continue;
                // only things whose first word looks like a vtable in __DATA
                uint32_t word_vtable = rd32(word);
                if (word_vtable < 0x1000000u || word_vtable > 0x1d00000u)
                    continue;
                char name[128];
                pe_name(c, word, name, sizeof name);
                fprintf(stderr, "  word[%d] 0x%x -> UObject '%s' (vtable %s)\n", i, word, name,
                        rt_func_name(word_vtable));
            }
        }
    }
    for (uint32_t frame = C.ebp, k = 0; frame > 0x1000 && k < 12; frame = rd32(frame + FRAME_SAVED_EBP), k++)
        fprintf(stderr, "\n    %s", rt_func_name(rd32(frame + FRAME_RETURN)));
    fprintf(stderr, "\n");
    dump_mem();
    if (getenv("RT32_DUMP_PTRS")) {   // debug: "addr,addr,..." -> print *addr, **addr, ***addr
        char buf[512];
        snprintf(buf, sizeof buf, "%s", getenv("RT32_DUMP_PTRS"));
        for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
            uint32_t addr = (uint32_t)strtoul(tok, NULL, 16);
            uint32_t v1 = rd32(addr);
            uint32_t v2 = v1 > 0x1000 ? rd32(v1) : 0;
            uint32_t v3 = v2 > 0x1000 ? rd32(v2) : 0;
            fprintf(stderr, "  [dump] *%x=%x **=%x ***=%x (%s)\n", addr, v1, v2, v3, v3 ? rt_func_name(v3) : "-");
        }
    }
    abort();
}

uint32_t guest_func(const char *sym) {
    for (int i = 0; i < ngfuncs; i++)
        if (!strcmp(gfuncs[i].name, sym))
            return gfuncs[i].addr;
    fprintf(stderr, "[rt] no guest function %s\n", sym);
    abort();
}

uint32_t guest_call(CPU *c, uint32_t addr, int nargs, const uint32_t *args) {
    CPU *saved = rt_cur;
    rt_cur = c;
    // Mac i386 ABI: esp is a multiple of 16 at every call instruction (after the arguments are pushed).
    // Compiled code relies on it (e.g. OR-for-ADD addressing of aligned locals in
    // FMaterialUniformExpressionComponentMask::GetNumberValue), so align here and restore the caller's esp after.
    uint32_t caller_esp = C.esp;
    C.esp = ((C.esp - 4u * (uint32_t)nargs) & ~15u) + 4u * (uint32_t)nargs;
    for (int i = nargs - 1; i >= 0; i--)
        PUSH(args[i]);
    PUSH(0xDEAD0000u);
    call_ind(c, addr);
    C.esp = caller_esp;
    rt_cur = saved;
    return C.eax;
}

// ---- MEMCHECK builds: report guest writes into [RT32_MC_LO, RT32_MC_HI) once armed ----
uint32_t rt_mc_lo = 0;
uint32_t rt_mc_hi = 0;
static uint32_t mc_lo_cfg;
static uint32_t mc_hi_cfg;
static uint32_t mc_arm_fn;
void rt_mc_hit(uint32_t a, uint32_t n) {
    CPU *c = rt_cur;
    fprintf(stderr, "[memcheck] %u-byte write to 0x%x in %s\n", n, a, c ? rt_func_name(c->fn) : "?");
    if (c) {
        fprintf(stderr, "    called from:");
        for (uint32_t frame = c->ebp, k = 0; frame > 0x1000 && k < 10; frame = rd32(frame + FRAME_SAVED_EBP), k++)
            fprintf(stderr, "\n      %s", rt_func_name(rd32(frame + FRAME_RETURN)));
        fprintf(stderr, "\n");
    }
    static int hits;
    // RT32_MC_MAX=n: abort after n MEMCHECK reports (default 1)
    if (++hits >= (getenv("RT32_MC_MAX") ? atoi(getenv("RT32_MC_MAX")) : 1))
        abort();
}

// ---- RT32_WATCH: log entry into selected guest functions ----
#include <stdio.h>
extern char *__cxa_demangle(const char *, char *, size_t *, int *);
static uint32_t mw_arm_fn;
// RT32_WATCH_STATE="fn:off<b|w|f>,off<b|w|f>,...": on each entry of guest function fn (hex), read fields of
// its first argument (this) and log them only when they change (state-machine tracing without log floods)
static uint32_t ws_fn;
static uint32_t ws_arg = 1;
static int ws_count;
static uint32_t ws_offset[8];
static char ws_type[8];
static uint32_t ws_last[8];
static uint32_t ws_this;
static int ws_have;
static void ws_init(void) {
    const char *spec = getenv("RT32_WATCH_STATE");
    if (!spec)
        return;
    char buf[256];
    snprintf(buf, sizeof buf, "%s", spec);
    char *colon = strchr(buf, ':');
    if (!colon)
        return;
    *colon = 0;
    // fn@N: base = Nth stack arg
    {
        char *end;
        ws_fn = (uint32_t)strtoul(buf, &end, 16);
        if (*end == '@')
            ws_arg = (uint32_t)atoi(end + 1);
    }
    for (char *tok = strtok(colon + 1, ","); tok && ws_count < 8; tok = strtok(NULL, ",")) {
        // "8/b": offset 8, byte ("8b" alone would read as hex 0x8b)
        char *end;
        ws_offset[ws_count] = (uint32_t)strtoul(tok, &end, 16);
        if (*end == '/')
            end++;
        ws_type[ws_count] = *end ? *end : 'w';
        ws_count++;
    }
    rt_watch[ws_fn >> 3] |= (uint8_t)(1u << (ws_fn & 7));
}
static int ws_step(CPU *c, uint32_t a) {
    if (!ws_fn || a != ws_fn)
        return 0;
    uint32_t self = rd32(c->esp + 4 * ws_arg);
    uint32_t values[8];
    int changed = !ws_have || self != ws_this;
    for (int i = 0; i < ws_count; i++) {
        uint32_t addr = self + ws_offset[i];
        values[i] = ws_type[i] == 'b' ? rd8(addr) : rd32(addr);
        if (values[i] != ws_last[i])
            changed = 1;
    }
    static int budget = 400;
    if (changed && budget-- > 0) {
        extern volatile int host_present_count;
        fprintf(stderr, "[state] %s this=%08x present#%d:", rt_func_name(a), self, host_present_count);
        for (int i = 0; i < ws_count; i++) {
            if (ws_type[i] == 'f') {
                float value;
                memcpy(&value, &values[i], 4);
                fprintf(stderr, " +%x=%g", ws_offset[i], value);
            } else
                fprintf(stderr, " +%x=%u", ws_offset[i], values[i]);
        }
        fprintf(stderr, "\n");
    }
    memcpy(ws_last, values, sizeof values);
    ws_this = self;
    ws_have = 1;
    return 1;
}
// RT32_PE_TRACE="<ProcessEvent hex>:<GetName hex>": log each distinct (function, object) pair dispatched
// through UObject::ProcessEvent(this, UFunction*, Parms, Result), first time only, with the present number.
// GetName is FString GetName() const: hidden return pointer first, callee pops it (ret 4).
static uint32_t pe_fn;
static int pe_busy;
static void pe_init(void) {
    const char *spec = getenv("RT32_PE_TRACE");
    if (!spec)
        return;
    char *end;
    pe_fn = (uint32_t)strtoul(spec, &end, 16);
    if (*end == ':')
        pe_getname = (uint32_t)strtoul(end + 1, NULL, 16);
    if (pe_fn && pe_getname)
        rt_watch[pe_fn >> 3] |= (uint8_t)(1u << (pe_fn & 7));
}
static void pe_name(CPU *c, uint32_t obj, char *out, size_t out_size) {
    out[0] = 0;
    if (!obj) {
        snprintf(out, out_size, "null");
        return;
    }
    uint32_t caller_esp = C.esp;
    uint32_t sret = gmalloc(16);
    wr32(sret, 0);
    wr32(sret + 4, 0);
    wr32(sret + 8, 0);
    uint32_t args[2] = { sret, obj };
    guest_call(c, pe_getname, 2, args);
    C.esp = caller_esp;
    uint32_t chars = rd32(sret);
    uint32_t length = rd32(sret + 4);
    size_t len = 0;
    for (uint32_t i = 0; chars && i < length && len + 1 < out_size; i++) {
        uint32_t ch = rd32(chars + 4 * i);
        if (!ch)
            break;
        out[len++] = ch < 128 ? (char)ch : '?';
    }
    out[len] = 0;
    gfree(sret);   // the FString's own buffer is leaked (debug only)
}
static int pe_step(CPU *c, uint32_t a) {
    if (!pe_fn || a != pe_fn || pe_busy)
        return 0;
    uint32_t self = rd32(c->esp + 4);
    uint32_t fn = rd32(c->esp + 8);
    static uint32_t seen[65536];
    uint32_t start_slot = ((fn * 2654435761u) ^ (self >> 4) * 40503u) & 65535;
    uint32_t slot = start_slot;
    uint32_t key = fn ^ (self * 31u);
    while (seen[slot] && seen[slot] != key) {
        slot = (slot + 1) & 65535;
        if (slot == start_slot)
            return 1;
    }
    if (seen[slot])
        return 1;
    seen[slot] = key;
    static int budget = 3000;
    if (budget-- <= 0)
        return 1;
    pe_busy = 1;
    char function_name[128];
    char object_name[128];
    pe_name(c, fn, function_name, sizeof function_name);
    pe_name(c, self, object_name, sizeof object_name);
    pe_busy = 0;
    extern volatile int host_present_count;
    fprintf(stderr, "[event] present#%d %s.%s\n", host_present_count, object_name, function_name);
    return 1;
}
// RT32_DIAG_CALL="<hook fn>:<target fn>:<present#>" (diagnostic only): the first time the hook function is
// entered at or after that present, call target(this) once from there (this = the hook's first argument)
static uint32_t dc_hook;
static uint32_t dc_target;
static int dc_present = -1;
static int dc_done;
static void dc_init(void) {
    const char *spec = getenv("RT32_DIAG_CALL");
    if (!spec)
        return;
    char *end;
    dc_hook = (uint32_t)strtoul(spec, &end, 16);
    if (*end != ':')
        return;
    dc_target = (uint32_t)strtoul(end + 1, &end, 16);
    if (*end != ':')
        return;
    dc_present = atoi(end + 1);
    rt_watch[dc_hook >> 3] |= (uint8_t)(1u << (dc_hook & 7));
}
static void dc_step(CPU *c, uint32_t a) {
    extern volatile int host_present_count;
    if (dc_done || a != dc_hook || dc_present < 0 || host_present_count < dc_present)
        return;
    dc_done = 1;
    uint32_t self = rd32(c->esp + 4);
    uint32_t caller_esp = C.esp;
    uint32_t args[1] = { self };
    fprintf(stderr, "[diag] present#%d: calling %s(0x%x) from %s\n", host_present_count, rt_func_name(dc_target), self,
            rt_func_name(a));
    guest_call(c, dc_target, 1, args);
    C.esp = caller_esp;
    fprintf(stderr, "[diag] returned\n");
}
// RT32_DIAG_POKE="<hook fn>:<offset>:<value>:<present#>" (diagnostic only): once, write a 32-bit value at this+offset
static uint32_t dp_hook;
static uint32_t dp_offset;
static uint32_t dp_value;
static int dp_present = -1;
static int dp_done;
static void dp_init(void) {
    const char *spec = getenv("RT32_DIAG_POKE");
    if (!spec)
        return;
    char *end;
    dp_hook = (uint32_t)strtoul(spec, &end, 16);
    if (*end != ':')
        return;
    dp_offset = (uint32_t)strtoul(end + 1, &end, 16);
    if (*end != ':')
        return;
    dp_value = (uint32_t)strtoul(end + 1, &end, 0);
    if (*end != ':')
        return;
    dp_present = atoi(end + 1);
    rt_watch[dp_hook >> 3] |= (uint8_t)(1u << (dp_hook & 7));
}
static void dp_step(CPU *c, uint32_t a) {
    extern volatile int host_present_count;
    if (dp_done || a != dp_hook || dp_present < 0 || host_present_count < dp_present)
        return;
    dp_done = 1;
    uint32_t self = rd32(c->esp + 4);
    fprintf(stderr, "[diag] present#%d: [0x%x+0x%x] %u -> %u\n", host_present_count, self, dp_offset,
            rd32(self + dp_offset), dp_value);
    wr32(self + dp_offset, dp_value);
}
// RT32_SLOT_WATCH="<array global>:<index>:<GetName>:<hook fn>[,<hook fn>...]" (all hex): on entry of each hook
// function, look at element <index> of the pointer array whose data pointer is stored at <array global>
// (e.g. GObjObjects) and log when the slot's object changes, or when that object's first word changes.
static uint32_t sw_last_obj_pub;   // object under RT32_SLOT_WATCH: report when it is freed
static uint32_t sw_array_global;
static uint32_t sw_index;
static uint32_t sw_last_obj;
static uint32_t sw_last_word0;
static uint32_t sw_prev_fn;
static int sw_on;
static void sw_init(void) {
    const char *spec = getenv("RT32_SLOT_WATCH");
    if (!spec)
        return;
    char *end;
    sw_array_global = (uint32_t)strtoul(spec, &end, 16);
    if (*end != ':')
        return;
    sw_index = (uint32_t)strtoul(end + 1, &end, 16);
    if (*end != ':')
        return;
    pe_getname = (uint32_t)strtoul(end + 1, &end, 16);
    if (*end != ':')
        return;
    for (char *cursor = end + 1; *cursor;) {
        uint32_t fn_addr = (uint32_t)strtoul(cursor, &cursor, 16);
        rt_watch[fn_addr >> 3] |= (uint8_t)(1u << (fn_addr & 7));
        if (*cursor == ',')
            cursor++;
        else
            break;
    }
    sw_on = 1;
}
static void sw_stack(CPU *c) {
    fprintf(stderr, "    stack:");
    for (uint32_t frame = C.ebp, k = 0; frame > 0x1000 && frame < 0xF0000000u && k < 10;
         frame = rd32(frame + FRAME_SAVED_EBP), k++)
        fprintf(stderr, " %s", rt_func_name(rd32(frame + FRAME_RETURN)));
    fprintf(stderr, "\n");
}
static void sw_step(CPU *c, uint32_t a) {
    if (!sw_on)
        return;
    static int busy;
    static int budget = 300;
    if (busy || budget <= 0)
        return;
    uint32_t array = rd32(sw_array_global);
    if (array < 0x1000)
        return;
    uint32_t obj = rd32(array + 4 * sw_index);
    extern volatile int host_present_count;
    busy = 1;
    if (obj != sw_last_obj) {
        budget--;
        fprintf(stderr, "[slot] present#%d at entry of %s: slot 0x%x now 0x%x (was 0x%x)\n", host_present_count,
                rt_func_name(a), sw_index, obj, sw_last_obj);
        if (obj > 0x1000 && obj < 0xF0000000u) {
            fprintf(stderr, "    words:");
            for (int i = 0; i < 12; i++)
                fprintf(stderr, " %08x", rd32(obj + 4 * i));
            fprintf(stderr, "\n");
            char name[128];
            char class_name[128] = "-";
            pe_name(c, obj, name, sizeof name);
            uint32_t class_obj = rd32(obj + 0x20);
            if (class_obj > 0x1000 && class_obj < 0xF0000000u)
                pe_name(c, class_obj, class_name, sizeof class_name);
            fprintf(stderr, "    name '%s' class '%s' vtable %s\n", name, class_name, rt_func_name(rd32(obj)));
        }
        sw_stack(c);
        sw_last_obj = obj;
        sw_last_obj_pub = obj;
        sw_last_word0 = obj > 0x1000 && obj < 0xF0000000u ? rd32(obj) : 0;
    } else if (obj > 0x1000 && obj < 0xF0000000u && rd32(obj) != sw_last_word0) {
        budget--;
        // RT32_SLOT_FINE: after the first change, check at every function entry to find the writing function
        static int fine;
        if (!fine && getenv("RT32_SLOT_FINE")) {
            fine = 1;
            memset(rt_watch, 0xFF, 0x2000000 / 8);
            budget = 60;
            fprintf(stderr, "[slot] fine mode: checking at every function entry\n");
        }
        if (fine && budget <= 1) {
            fprintf(stderr, "[slot] enough data, exiting\n");
            fflush(stderr);
            _exit(3);
        }
        fprintf(stderr, "[slot] present#%d at entry of %s (previous entry %s): object 0x%x word0 0x%x -> 0x%x\n",
                host_present_count, rt_func_name(a), rt_func_name(sw_prev_fn), obj, sw_last_word0, rd32(obj));
        sw_stack(c);
        sw_last_word0 = rd32(obj);
    }
    busy = 0;
}
// RT32_FENCE_AT="fn,fn": full memory barrier at entry of these guest functions (x86 store-ordering proof tests)
// RT32_ABORT_ON="fn,fn": stop the process at entry of these functions (e.g. the engine's critical-error handler)
static uint32_t fence_fns[8];
static uint32_t abort_fns[8];
static int nfence;
static int nabort;
static void list_init(const char *env, uint32_t *out, int *count) {
    const char *spec = getenv(env);
    if (!spec)
        return;
    for (const char *cursor = spec; *cursor && *count < 8;) {
        uint32_t fn_addr = (uint32_t)strtoul(cursor, (char **)&cursor, 16);
        out[(*count)++] = fn_addr;
        rt_watch[fn_addr >> 3] |= (uint8_t)(1u << (fn_addr & 7));
        if (*cursor == ',')
            cursor++;
        else
            break;
    }
}
// RT32_MSG_CAPTURE="<fn>": remember argument 2 (an output struct pointer) at each entry of fn; cf.c's
// ReleaseEvent prints that struct, i.e. what fn produced from the event (BioShock Infinite: sub_1096a, the
// Carbon-event -> Win32-message converter)
uint32_t rt_msg_capture_ptr;
static uint32_t msgcap_fn;
static void msgcap_init(void) {
    const char *spec = getenv("RT32_MSG_CAPTURE");
    if (!spec)
        return;
    msgcap_fn = (uint32_t)strtoul(spec, NULL, 16);
    rt_watch[msgcap_fn >> 3] |= (uint8_t)(1u << (msgcap_fn & 7));
}
void rt_on_watch(CPU *c, uint32_t a) {
    if (msgcap_fn && a == msgcap_fn) {
        rt_msg_capture_ptr = rd32(c->esp + 8);
        return;
    }
    for (int i = 0; i < nfence; i++)
        if (a == fence_fns[i]) {
            __sync_synchronize();
            return;
        }
    for (int i = 0; i < nabort; i++)
        if (a == abort_fns[i]) {
            fprintf(stderr, "[rt] stopping at %s (RT32_ABORT_ON)\n", rt_func_name(a));
            for (int k = 1; k <= 2; k++) {
                uint32_t str = rd32(c->esp + 4 * k);
                if (str < 0x1000 || str >= 0xF0000000u)
                    continue;
                char text[400];
                int len = 0;
                for (; len < 399; len++) {
                    uint32_t ch = rd32(str + 4 * len);
                    if (!ch || ch > 0xFFFF)
                        break;
                    text[len] = ch < 128 ? (char)ch : '?';
                }
                text[len] = 0;
                if (len > 2)
                    fprintf(stderr, "    arg%d L\"%s\"\n", k, text);
            }
            fflush(stderr);
            abort();
        }
    sw_step(c, a);
    sw_prev_fn = a;
    if (dr_until && a == dr_until && !dr_off) {
        extern volatile int host_present_count;
        dr_off = 1;
        fprintf(stderr, "[diag] present#%d: %s entered; %s back to normal\n", host_present_count, rt_func_name(a),
                rt_func_name(dr_fn));
    }
    dp_step(c, a);
    dc_step(c, a);
    if (pe_step(c, a))
        return;
    if (ws_step(c, a))
        return;
    if (mc_arm_fn && a == mc_arm_fn) {   // arm MEMCHECK range on entry of the arm function
        static int arm_entries;
        // RT32_MC_ARM_N=n: arm MEMCHECK on the n-th entry into the RT32_MC_ARM function instead of the first
        int want = getenv("RT32_MC_ARM_N") ? atoi(getenv("RT32_MC_ARM_N")) : 1;
        if (++arm_entries == want) {
            rt_mc_lo = mc_lo_cfg;
            rt_mc_hi = mc_hi_cfg;
            fprintf(stderr, "[memcheck] armed 0x%x-0x%x\n", rt_mc_lo, rt_mc_hi);
        }
    }
    if (mw_reprotect_pending)
        rt_memwatch_tick();
    if (mw_arm_fn && a == mw_arm_fn && !mw_armed) {
        /* arm on the first call */
        mw_armed = 1;
        // every function entry re-arms protection
        if (!getenv("RT32_MEMWATCH_ONESHOT"))
            memset(rt_watch, 0xFF, sizeof rt_watch);
        mw_pagesz = (size_t)getpagesize();
        mw_page = (uint8_t *)(((uintptr_t)(M + mw_addr)) & ~(mw_pagesz - 1));
        mw_protect(1);
        fprintf(stderr, "[memwatch] armed on 0x%x\n", mw_addr);
        return;
    }
    if (mw_armed)
        return;

    int status;
    char *demangled = __cxa_demangle(rt_func_name(a) + 1, NULL, NULL, &status);
    {
        extern volatile int host_present_count;
        static int budget = 2000;
        if (budget-- <= 0) {
            free(demangled);
            return;
        }
        fprintf(stderr, "[watch] present#%d ", host_present_count);
    }
    if (getenv("RT32_WATCH_DUMP_ARG")) {   // "n:words": also print `words` words at the pointer in argument n (1-based)
        int arg_index = 0;
        int word_count = 0;
        sscanf(getenv("RT32_WATCH_DUMP_ARG"), "%d:%d", &arg_index, &word_count);
        uint32_t arg_ptr = rd32(c->esp + 4 * arg_index);
        if (arg_ptr > 0x1000 && arg_ptr < 0xF0000000u) {
            fprintf(stderr, "[watch]   *arg%d:", arg_index);
            for (int i = 0; i < word_count && i < 16; i++)
                fprintf(stderr, " %08x", rd32(arg_ptr + 4 * i));
            fprintf(stderr, "\n");
        }
    }
    // debug: show the first two arguments as wide (UTF-32) strings when they look like one
    if (getenv("RT32_WATCH_WSTR")) {
        for (int k = 1; k <= 2; k++) {
            uint32_t str = rd32(c->esp + 4 * k);
            if (str < 0x1000 || str >= 0xF0000000u)
                continue;
            char text[300];
            int i = 0;
            for (; i < 299; i++) {
                uint32_t ch = rd32(str + 4 * i);
                if (!ch || ch > 0xFFFF)
                    break;
                text[i] = ch < 128 ? (char)ch : '?';
            }
            text[i] = 0;
            if (i > 2)
                fprintf(stderr, "[watch]   arg%d L\"%s\"\n", k, text);
        }
        fprintf(stderr, "[watch]   stack:");
        for (uint32_t frame = C.ebp, k = 0; frame > 0x1000 && frame < 0xF0000000u && k < 10;
             frame = rd32(frame + FRAME_SAVED_EBP), k++)
            fprintf(stderr, " %s", rt_func_name(rd32(frame + FRAME_RETURN)));
        fprintf(stderr, "\n");
    }
    fprintf(stderr, "%s  <- %s  args %08x %08x %08x %08x\n", demangled ? demangled : rt_func_name(a),
            rt_func_name(rd32(c->esp)), rd32(c->esp + 4), rd32(c->esp + 8), rd32(c->esp + 12), rd32(c->esp + 16));
    free(demangled);
    if (strstr(rt_func_name(a), "St4list") && strstr(rt_func_name(a), "6remove")) {
        uint32_t head = rd32(c->esp + 4);
        uint32_t node = rd32(head);
        uint32_t text_buffer = head - 4 + 0x1030;
        fprintf(stderr, "          TextBuffer@%08x:", text_buffer);
        for (int k = 0; k < 8; k++)
            fprintf(stderr, " %08x", rd32(text_buffer + 4 * k));
        fprintf(stderr, "\n");
        fprintf(stderr, "          around: \"");
        for (uint32_t addr = head - 0x6000; addr < head - 0x4800; addr++) {
            uint8_t ch = rd8(addr);
            if ((addr & 63) == 0)
                fprintf(stderr, "\n            %08x ", addr);
            fputc(ch >= 32 && ch < 127 ? ch : '.', stderr);
        }
        fprintf(stderr, "\"\n");
        fprintf(stderr, "          list %08x next %08x prev %08x:", head, rd32(head), rd32(head + 4));
        for (int i = 0; i < 12 && node != head; i++) {
            fprintf(stderr, " [%08x n=%08x p=%08x]", node, rd32(node), rd32(node + 4));
            node = rd32(node);
        }
        fprintf(stderr, "\n");
    }
    if (strstr(rt_func_name(a), "IntrusiveSet") && strstr(rt_func_name(a), "4find")) {
        // boost::intrusive rbtree: header {parent|color, left, right}; node key (Symbol) at +0x10
        uint32_t set = rd32(c->esp + 8);
        uint32_t key = rd32(c->esp + 12);
        uint64_t want = rd64(key);
        uint32_t stack[256];
        int depth = 0;
        int keys = 0;
        int found = 0;
        int bad = 0;
        uint32_t cur = rd32(set) & ~1u;
        while ((cur || depth) && keys < 100000) {
            while (cur && depth < 256) {
                stack[depth++] = cur;
                cur = rd32(cur + 4);
            }
            if (!depth)
                break;
            cur = stack[--depth];
            keys++;
            if (rd64(cur + 0x10) == want)
                found = 1;
            if (cur < 0x1000) {
                bad = 1;
                break;
            }
            cur = rd32(cur + 8);
        }
        fprintf(stderr, "          set %08x: %d keys, key %016llx %s%s\n", set, keys, (unsigned long long)want,
                found ? "PRESENT" : "absent", bad ? " (corrupt)" : "");
    }
    for (int i = 0; i < 6; i++) {   // show arguments that point at printable strings
        uint32_t arg = rd32(c->esp + 4 + 4 * i);
        if (arg < 0x1000 || arg >= 0xF0000000u)
            continue;
        const uint8_t *str = M + arg;
        int len = 0;
        while (len < 200 && str[len] >= 0x20 && str[len] < 0x7f)
            len++;
        if (len >= 4 && (str[len] == 0 || str[len] == '\n'))
            fprintf(stderr, "          arg%d: \"%.*s\"\n", i, len, str);
        else {   // 4-byte wide string (wchar_t on Mac): print ASCII, mark anything else as \x{..}
            int k = 0;
            char wide[200];
            int wide_len = 0;
            int odd = 0;
            for (; k < 60; k++) {
                uint32_t ch = rd32(arg + 4 * k);
                if (!ch)
                    break;
                if (ch < 0x20 || ch > 0x10FFFF) {
                    odd = 1;
                    break;
                }
                wide_len += (ch < 0x7f) ? snprintf(wide + wide_len, sizeof wide - wide_len, "%c", (char)ch)
                                        : snprintf(wide + wide_len, sizeof wide - wide_len, "\\x{%x}", ch);
                if (wide_len > 180)
                    break;
            }
            if (!odd && k >= 2)
                fprintf(stderr, "          arg%d: L\"%s\"\n", i, wide);
        }
    }
}
static void watch_init(void) {
    // RT32_MC_LO=hex (MEMCHECK builds): report guest writes into [RT32_MC_LO, RT32_MC_HI) once RT32_MC_ARM arms it
    // RT32_MC_HI=hex: the end of that range (default RT32_MC_LO + 4)
    // RT32_MC_ARM=name: arm it at the first entry into the guest function whose name contains this
    if (getenv("RT32_MC_LO") && getenv("RT32_MC_ARM")) {
        mc_lo_cfg = (uint32_t)strtoul(getenv("RT32_MC_LO"), NULL, 16);
        mc_hi_cfg = getenv("RT32_MC_HI") ? (uint32_t)strtoul(getenv("RT32_MC_HI"), NULL, 16) : mc_lo_cfg + 4;
        for (int i = 0; i < ngfuncs; i++)
            if (strstr(gfuncs[i].name, getenv("RT32_MC_ARM"))) {
                mc_arm_fn = gfuncs[i].addr;
                rt_watch[mc_arm_fn >> 3] |= (uint8_t)(1u << (mc_arm_fn & 7));
                break;
            }
    }
    // RT32_MEMWATCH=hex: log writes to the 8 bytes at this guest address once RT32_MEMWATCH_ARM arms it
    // RT32_MEMWATCH_ARM=name: arm it at the first entry into the guest function whose name contains this
    if (getenv("RT32_MEMWATCH") && getenv("RT32_MEMWATCH_ARM")) {
        mw_addr = (uint32_t)strtoul(getenv("RT32_MEMWATCH"), NULL, 16);
        for (int i = 0; i < ngfuncs; i++)
            if (strstr(gfuncs[i].name, getenv("RT32_MEMWATCH_ARM"))) {
                mw_arm_fn = gfuncs[i].addr;
                rt_watch[mw_arm_fn >> 3] |= (uint8_t)(1u << (mw_arm_fn & 7));
                break;
            }
    }
    ws_init();
    pe_init();
    dc_init();
    dp_init();
    dr_init();
    sw_init();
    list_init("RT32_FENCE_AT", fence_fns, &nfence);
    list_init("RT32_ABORT_ON", abort_fns, &nabort);
    msgcap_init();
    if (dr_until)
        rt_watch[dr_until >> 3] |= (uint8_t)(1u << (dr_until & 7));
    const char *list = getenv("RT32_WATCH");
    if (!list)
        return;
    char buf[4096];
    snprintf(buf, sizeof buf, "%s", list);
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ","))
        for (int i = 0; i < ngfuncs; i++)
            if (strstr(gfuncs[i].name, tok)) {
                uint32_t addr = gfuncs[i].addr;
                rt_watch[addr >> 3] |= (uint8_t)(1u << (addr & 7));
            }
}

// ---- setjmp slots ----
#define NJMP 256
static GJmp jmps[NJMP];
GJmp *gjmp_slot(uint32_t buf) {
    for (int i = 0; i < NJMP; i++)
        if (jmps[i].guest_buf == buf)
            return &jmps[i];
    for (int i = 0; i < NJMP; i++)
        if (!jmps[i].guest_buf) {
            jmps[i].guest_buf = buf;
            return &jmps[i];
        }
    fprintf(stderr, "[rt] out of jmp slots\n");
    abort();
}

// ---- guest heap: power-of-two size classes, 16-byte header keeps 16-byte alignment ----
static uint32_t heap_top = HEAP_BASE;
// The guest heap is one growing region [HEAP_BASE, 0xE0000000) = 3328 MB. heap_top is its high-water mark: the heap
// never shrinks, so this is "the most the game has ever needed", not what is in use right now.
// guest heap high-water mark, for the [mem] line (the guest has a 4 GB ceiling)
uint32_t rt_heap_used_mb(void) {
    return (heap_top - HEAP_BASE) >> 20;
}
static uint32_t freelist[40];
// Header (16 bytes): word0 = size class (<= 20) or 0xFF for large; word1 = free-list link;
// word2 = total block size for large blocks; word3 = state (ALOC / FREE) to catch double/bad frees.
#define BLK_ALLOC 0x434F4C41u
#define BLK_FREE 0x45455246u
#define BLK_CLASS 0
#define BLK_NEXT 4
#define BLK_SIZE 8
#define BLK_STATE 12
#define BLK_HEADER 16
#include <pthread.h>
static pthread_mutex_t heap_lock = PTHREAD_MUTEX_INITIALIZER;
#define LARGE 0xFFu
static uint32_t large_free;   // singly linked, first fit
static int size_class(uint32_t size) {
    int class_bits = 4;
    while ((1u << class_bits) < size + 16)
        class_bits++;
    return class_bits;
}
static uint32_t bump(uint32_t size) {
    uint32_t block = heap_top;
    heap_top += size;
    if (heap_top > HEAP_END || heap_top < block) {
        fprintf(stderr, "[rt] guest heap exhausted (%u bytes)\n", size);
        abort();
    }
    return block;
}
uint32_t gmalloc(uint32_t size) {
    uint32_t block;
    // like macOS: at least 16 usable bytes, multiples of 16 (malloc(0) callers may write there)
    size = size < 16 ? 16 : (size + 15u) & ~15u;
    pthread_mutex_lock(&heap_lock);
    if (size + 16 <= (1u << 20)) {
        int class_bits = size_class(size);
        if (freelist[class_bits]) {
            block = freelist[class_bits];
            freelist[class_bits] = rd32(block + BLK_NEXT);
        } else
            block = bump(1u << class_bits);
        wr32(block + BLK_CLASS, (uint32_t)class_bits);
    } else {
        uint32_t block_size = (size + 16 + 0xFFFu) & ~0xFFFu;
        uint32_t *prev = &large_free;
        block = 0;
        for (uint32_t cur = large_free; cur; prev = (uint32_t *)(M + cur + BLK_NEXT), cur = rd32(cur + BLK_NEXT))
            if (rd32(cur + BLK_SIZE) >= block_size) {
                block = cur;
                *prev = rd32(cur + BLK_NEXT);
                break;
            }
        if (!block) {
            block = bump(block_size);
            wr32(block + BLK_SIZE, block_size);
        }
        wr32(block + BLK_CLASS, LARGE);
    }
    wr32(block + BLK_STATE, BLK_ALLOC);
    pthread_mutex_unlock(&heap_lock);
    return block + BLK_HEADER;
}
static uint32_t gsize(uint32_t ptr) {
    uint32_t class_bits = rd32(ptr - BLK_HEADER + BLK_CLASS);
    return class_bits == LARGE ? rd32(ptr - BLK_HEADER + BLK_SIZE) - BLK_HEADER : (1u << class_bits) - BLK_HEADER;
}
uint32_t gmalloc_usable(uint32_t ptr) {
    return ptr ? gsize(ptr) : 0;
}
void gfree(uint32_t ptr) {
    if (!ptr)
        return;
    if (ptr == sw_last_obj_pub && rt_cur) {
        CPU *c = rt_cur;
        extern volatile int host_present_count;
        fprintf(stderr, "[slot] present#%d: watched object 0x%x is being FREED (in %s)\n    stack:", host_present_count,
                ptr, rt_func_name(c->fn));
        for (uint32_t frame = C.ebp, k = 0; frame > 0x1000 && frame < 0xF0000000u && k < 14;
             frame = rd32(frame + FRAME_SAVED_EBP), k++)
            fprintf(stderr, " %s", rt_func_name(rd32(frame + FRAME_RETURN)));
        fprintf(stderr, "\n");
    }
    uint32_t block = ptr - BLK_HEADER;
    uint32_t class_bits = rd32(block + BLK_CLASS);
    pthread_mutex_lock(&heap_lock);
    uint32_t state = (ptr >= HEAP_BASE + BLK_HEADER && ptr < heap_top) ? rd32(block + BLK_STATE) : 0;
    if (state != BLK_ALLOC) {
        // macOS would report "pointer being freed was not allocated"; ignoring keeps the heap intact
        static int bad_frees;
        CPU *cur = rt_cur;
        if (bad_frees++ < 50 || bad_frees % 1000 == 0)
            fprintf(stderr, "[rt] %s free #%d of 0x%x ignored (in %s, called from %s)\n",
                    state == BLK_FREE ? "double" : "invalid", bad_frees, ptr, cur ? rt_func_name(cur->fn) : "?",
                    cur ? rt_func_name(rd32(cur->esp)) : "?");
        pthread_mutex_unlock(&heap_lock);
        return;
    }
    wr32(block + BLK_STATE, BLK_FREE);
    if (class_bits == LARGE) {
        wr32(block + BLK_NEXT, large_free);
        large_free = block;
    } else {
        wr32(block + BLK_NEXT, freelist[class_bits]);
        freelist[class_bits] = block;
    }
    pthread_mutex_unlock(&heap_lock);
}
uint32_t grealloc(uint32_t ptr, uint32_t size) {
    if (!ptr)
        return gmalloc(size);
    if (!size) {
        gfree(ptr);
        return 0;
    }
    uint32_t have = gsize(ptr);
    if (have >= size)
        return ptr;
    uint32_t moved = gmalloc(size);
    memcpy(M + moved, M + ptr, have);
    gfree(ptr);
    return moved;
}
uint32_t gstrdup(const char *s) {
    uint32_t size = (uint32_t)strlen(s) + 1;
    uint32_t copy = gmalloc(size);
    memcpy(M + copy, s, size);
    return copy;
}

// ---- CPUs (one per guest thread), each with its own guest stack ----
static uint32_t stack_next = STACK_TOP;
CPU *cpu_new(uint32_t stack_size) {
    CPU *c = calloc(1, sizeof(CPU));
    stack_size = (stack_size + 0xFFFFu) & ~0xFFFFu;
    c->stack_hi = __atomic_fetch_sub(&stack_next, stack_size + 0x10000u, __ATOMIC_SEQ_CST);
    c->stack_lo = c->stack_hi - stack_size;
    c->esp = c->stack_hi - 64;
    c->fcw = 0x37F;
    return c;
}

void cpu_cpuid(CPU *c) {
    c->eax = 1;
    c->ebx = c->ecx = c->edx = 0;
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

static void dump_only(int sig) {
    extern void rt_dump_threads(void);
    fprintf(stderr, "\n[threads] sample (signal %d)\n", sig);
    rt_dump_threads();
    fflush(stderr);
}
static void dump_and_exit(int sig) {
    extern void rt_dump_threads(void);
    fprintf(stderr, "\n[threads] signal %d: guest thread states\n", sig);
    rt_dump_threads();
    fflush(stderr);
    _exit(128 + sig);
}

#include <sys/resource.h>
CPU *rt_init(const char *binpath) {
    {
        struct rlimit limit;
        if (getrlimit(RLIMIT_NOFILE, &limit) == 0) {   // macOS default soft limit is 256 open files
            rlim_t want = limit.rlim_max < 10240 ? limit.rlim_max : 10240;
            if (want > limit.rlim_cur) {
                limit.rlim_cur = want;
                setrlimit(RLIMIT_NOFILE, &limit);
            }
        }
    }
    M = mmap(NULL, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (M == MAP_FAILED) {
        perror("mmap guest space");
        exit(1);
    }
    FILE *file = fopen(binpath, "rb");
    if (!file) {
        perror(binpath);
        exit(1);
    }
    for (int i = 0; i < ngsegs; i++) {
        const GSeg *seg = &gsegs[i];
        fseek(file, seg->fo, SEEK_SET);
        if (fread(M + seg->va, 1, seg->fs, file) != seg->fs) {
            fprintf(stderr, "short read %s\n", seg->name);
            exit(1);
        }
    }
    fclose(file);
    // Imported function pointers point at their stubs (call_ind resolves them);
    // pure data imports get a zeroed placeholder block until a shim provides the real object.
    for (int i = 0; i < ngptrs; i++)
        wr32(gptrs[i].addr, rt_import_addr(gptrs[i].name));
    // External relocations: slot += address of symbol (addend is stored in the slot).
    for (int i = 0; i < ngextrel; i++)
        wr32(gextrel[i].addr, rd32(gextrel[i].addr) + rt_import_addr(gextrel[i].name));
    struct sigaction action;
    memset(&action, 0, sizeof action);
    action.sa_sigaction = crash_handler;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    signal(SIGTERM, dump_and_exit);
    signal(SIGUSR1, dump_only);
    sigaction(SIGSEGV, &action, NULL);
    sigaction(SIGBUS, &action, NULL);
    sigaction(SIGILL, &action, NULL);
    sigaction(SIGFPE, &action, NULL);
    rt_shims_init();
    watch_init();
    fast_calls_init();   // after watch_init, which reads RT32_DIAG_RET1
    {
        extern CPU *rt_main_cpu;
        extern void rt_prof_start(void);
        rt_main_cpu = cpu_new(8u << 20);
        rt_prof_start();
        return rt_main_cpu;
    }
}
// std::type_info (i386 Itanium ABI) and __pointer_type_info's extra fields
#define TI_VTABLE 0
#define TI_NAME 4
#define POINTER_FLAGS 8
#define POINTER_POINTEE 12
#define POINTER_CONST 1   // __const_mask
#define POINTER_VOLATILE 2   // __volatile_mask
#define VT_ADDRESS_POINT 8

// ---- import name -> guest address ----
// BioShock Infinite: data symbols defined inside the game binary resolve to their real address
#define NIMPDATA 16384   // was 512; BioShock Infinite needs more (vtable imports)
static struct {
    const char *name;
    uint32_t addr;
} impdata[NIMPDATA];
static int nimpdata;
uint32_t rt_import_addr(const char *name) {
    for (int k = 0; k < ngdefs; k++)
        if (!strcmp(gdefs[k].name, name))
            return gdefs[k].addr;
    for (int k = 0; k < ngstubs; k++)
        if (!strcmp(gstubs[k].name, name))
            return gstubs[k].addr;
    for (int i = 0; i < nimpdata; i++)
        if (!strcmp(impdata[i].name, name))
            return impdata[i].addr;
    for (int k = 0; k < ngimports; k++)
        if (!strcmp(gimports[k].name, name) && gimports[k].fn) {   // function referenced only via data (vtables)
            uint32_t addr = rt_host_fn(gimports[k].fn);
            if (nimpdata >= NIMPDATA) {
                fprintf(stderr, "[rt] too many data imports (vtable path)\n");
                abort();
            }
            impdata[nimpdata].name = name;
            impdata[nimpdata].addr = addr;
            nimpdata++;
            return addr;
        }
    if (nimpdata == NIMPDATA) {
        fprintf(stderr, "[rt] too many data imports\n");
        abort();
    }
    uint32_t addr = gmalloc(256);
    memset(M + addr, 0, 256);
    impdata[nimpdata].name = name;
    impdata[nimpdata].addr = addr;
    nimpdata++;
    if (!strncmp(name, "__ZTI", 5)) {
        // imported RTTI object (libstdc++ type): {vptr, name} (+ flags, pointee for pointer types); its vptr is the
        // type_info class's vtable address point, 8 bytes in (after offset-to-top and typeinfo)
        const char *mangled = name + 5;
        wr32(addr + TI_NAME, gstrdup(mangled));
        if (mangled[0] == 'P') {
            uint32_t flags = 0;
            const char *cursor = mangled + 1;
            while (*cursor == 'K' || *cursor == 'V') {
                flags |= (*cursor == 'K') ? POINTER_CONST : POINTER_VOLATILE;
                cursor++;
            }
            char pointee[128];
            snprintf(pointee, sizeof pointee, "__ZTI%s", cursor);
            wr32(addr + TI_VTABLE, rt_import_addr("__ZTVN10__cxxabiv119__pointer_type_infoE") + VT_ADDRESS_POINT);
            wr32(addr + POINTER_FLAGS, flags);
            wr32(addr + POINTER_POINTEE, rt_import_addr(pointee));
        } else if (strlen(mangled) == 1) {
            wr32(addr + TI_VTABLE, rt_import_addr("__ZTVN10__cxxabiv123__fundamental_type_infoE") + VT_ADDRESS_POINT);
        } else {
            wr32(addr + TI_VTABLE, rt_import_addr("__ZTVN10__cxxabiv117__class_type_infoE") + VT_ADDRESS_POINT);
        }
    }
    return addr;
}

// data-import slots are filled by the shim layer
void rt_set_data_import(const char *name, uint32_t guest_addr) {
    for (int i = 0; i < ngptrs; i++)
        if (!strcmp(gptrs[i].name, name))
            wr32(gptrs[i].addr, guest_addr);
}

// ---- weak fallbacks ----
// Tables that recomp32.py writes into tables.c since C++ exception support: code translated by an older
// recomp32.py still links (no data symbols, no landing pads). The generated tables override these.
__attribute__((weak)) const GDef gdefs[1] = { { 0, 0 } };
__attribute__((weak)) const int ngdefs = 0;
__attribute__((weak)) const GFde gfdes[1] = { { 0, 0 } };
__attribute__((weak)) const int ngfdes = 0;
__attribute__((weak)) const GEHSite gehsites[1] = { { 0 } };
__attribute__((weak)) const int ngehsites = 0;
__attribute__((weak)) const GEHAct gehacts[1] = { { 0 } };
__attribute__((weak)) const int ngehacts = 0;
// Host and GL hooks the core runtime calls: a build without host.m and gl.c (a headless test linking only part of
// the runtime) gets these no-ops. host.m and gl.c define the real ones.
__attribute__((weak)) volatile int host_present_count;
__attribute__((weak)) volatile CPU *gl_in_cpu;
__attribute__((weak)) volatile uint64_t gl_ticks_total;
__attribute__((weak)) volatile uint64_t rt_hitch_io_ticks;
__attribute__((weak)) volatile uint64_t rt_hitch_io_bytes;
__attribute__((weak)) int gl_dirty_fault(uintptr_t fault_addr) {
    (void)fault_addr;
    return 0;
}
__attribute__((weak)) void rt_touch_write(uint32_t guest_addr, uint32_t len) {
    (void)guest_addr;
    (void)len;
}
__attribute__((weak)) void *host_cgl_context(void) {
    return NULL;
}
__attribute__((weak)) void host_note_gl_bind(void) {
}
__attribute__((weak)) const char *host_resources_dir(void) {
    return ".";
}
