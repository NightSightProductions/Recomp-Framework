// C++ exception handling for translated i386 code (Itanium ABI, gcc/clang Mach-O). Added for BioShock Infinite. throw:
// walk the guest frame chain (ebp), find each frame's call site in the LSDA tables, and jump to the first landing pad
// that either catches the thrown type or runs cleanups. Callee-saved registers are restored from each skipped frame's
// prologue pushes. Cleanups end in _Unwind_Resume, which continues the walk from that frame.
// Simplifications: single phase (cleanups run even if nothing catches); type matching by mangled name with
// pointer-qualification and single/multiple-inheritance base walks; exception specifications are ignored.
#include "rt.h"
#include "tables.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Thread_local EHReg *eh_top;
#define HDR 32   // header before the thrown object: magic, typeinfo, dest, handlers, next, rethrown
#define HDR_MAGIC 0
#define HDR_TYPEINFO 4
#define HDR_DESTRUCTOR 8
#define HDR_HANDLERS 12   // how many catch blocks hold it
#define HDR_RETHROWN 20
#define EXC_MAGIC 0x43584345u   // 'ECXC'
// std::type_info and its subclasses (i386 Itanium ABI)
#define TI_NAME 4
#define SI_BASE 8   // __si_class_type_info
#define VMI_COUNT 12   // __vmi_class_type_info: flags +8, base count +12, then { base, offset_flags } pairs
#define VMI_BASES 16
#define VMI_BASE_SIZE 8
#define POINTER_POINTEE 12   // __pointer_type_info: flags +8, pointee +12
// an ebp frame: the caller's ebp, then the return address
#define FRAME_SAVED_EBP 0
#define FRAME_RETURN 4
static _Thread_local uint32_t caught[64];
static _Thread_local int ncaught;
static int eh_debug = -1;

static const GFde *fde_for(uint32_t pc) {
    int lo = 0;
    int hi = ngfdes - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (gfdes[mid].hi <= pc)
            lo = mid + 1;
        else if (gfdes[mid].lo > pc)
            hi = mid - 1;
        else
            return &gfdes[mid];
    }
    return NULL;
}
static const GEHSite *site_for(uint32_t pc) {
    int lo = 0;
    int hi = ngehsites - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (gehsites[mid].hi <= pc)
            lo = mid + 1;
        else if (gehsites[mid].lo > pc)
            hi = mid - 1;
        else
            return &gehsites[mid];
    }
    return NULL;
}
static const char *ti_name(uint32_t ti) {
    uint32_t name = ti ? rd32(ti + TI_NAME) : 0;
    return name ? (const char *)G2H(name) : "?";
}
static void norm(const char *in, char *out, size_t cap) {   // drop cv-qualifiers on pointees: PKw -> Pw
    size_t length = 0;
    for (const char *ch = in; *ch && length + 1 < cap; ch++) {
        if ((*ch == 'K' || *ch == 'V') && ch > in && (ch[-1] == 'P' || ch[-1] == 'K' || ch[-1] == 'V'))
            continue;
        out[length++] = *ch;
    }
    out[length] = 0;
}
static int name_eq(uint32_t a, uint32_t b) {
    char name_a[512];
    char name_b[512];
    norm(ti_name(a), name_a, sizeof name_a);
    norm(ti_name(b), name_b, sizeof name_b);
    // some names carry a leading '*' (local types)
    const char *bare_a = name_a[0] == '*' ? name_a + 1 : name_a;
    const char *bare_b = name_b[0] == '*' ? name_b + 1 : name_b;
    return !strcmp(bare_a, bare_b);
}
// Base classes: __si_class_type_info {vt, name, base}; __vmi_class_type_info {vt, name, flags, count, {base,
// offflags}...}. The kind is guessed from the layout (a heuristic): a word at +8 that is itself a
// typeinfo-looking pointer -> si.
static int is_ti(uint32_t ti) {
    if (ti < 0x1000 || ti >= 0xF0000000u)
        return 0;
    uint32_t name_address = rd32(ti + TI_NAME);
    if (name_address < 0x1000 || name_address >= 0xF0000000u)
        return 0;
    const char *name = G2H(name_address);
    return name[0] && name[0] < 0x7f;
}
static int derives(uint32_t thrown, uint32_t want, int depth) {
    if (!thrown || depth > 8)
        return 0;
    if (thrown == want || name_eq(thrown, want))
        return 1;
    const char *name = ti_name(thrown);
    if (name[0] == 'P')
        return 0;   // pointers: only exact (qualification) matches
    uint32_t si_base = rd32(thrown + SI_BASE);
    if (is_ti(si_base))
        return derives(si_base, want, depth + 1);
    uint32_t base_count = rd32(thrown + VMI_COUNT);
    if (base_count > 0 && base_count < 16)
        for (uint32_t i = 0; i < base_count; i++) {
            uint32_t base = rd32(thrown + VMI_BASES + VMI_BASE_SIZE * i);
            if (is_ti(base) && derives(base, want, depth + 1))
                return 1;
        }
    return 0;
}
static int ptr_match(uint32_t thrown, uint32_t want) {   // T* caught as Base* / const T* / void*
    const char *thrown_name = ti_name(thrown);
    const char *want_name = ti_name(want);
    if (thrown_name[0] != 'P' || want_name[0] != 'P')
        return 0;
    if (name_eq(thrown, want))
        return 1;
    char want_normalized[512];
    norm(want_name, want_normalized, sizeof want_normalized);
    if (!strcmp(want_normalized, "Pv"))
        return 1;
    uint32_t thrown_pointee = rd32(thrown + POINTER_POINTEE);
    uint32_t want_pointee = rd32(want + POINTER_POINTEE);
    return is_ti(thrown_pointee) && is_ti(want_pointee) && derives(thrown_pointee, want_pointee, 0);
}
static int catches(uint32_t thrown, uint32_t want) {
    return !want || derives(thrown, want, 0) || ptr_match(thrown, want);
}

// Saved callee-saved registers of a frame: standard prologue push ebp; mov ebp,esp; then push ebx/esi/edi in any order.
#define OP_PUSH_EBP 0x55
#define OP_MOV 0x89
#define MODRM_EBP_ESP 0xE5   // mov ebp, esp
#define OP_PUSH_EBX 0x53
#define OP_PUSH_ESI 0x56
#define OP_PUSH_EDI 0x57
static int restore_saved(uint32_t function_start, uint32_t ebp, void *saved_registers) {
    struct {
        uint32_t ebx;
        uint32_t esi;
        uint32_t edi;
    } *saved = saved_registers;
    const uint8_t *code = (const uint8_t *)G2H(function_start);
    if (!(code[0] == OP_PUSH_EBP && code[1] == OP_MOV && code[2] == MODRM_EBP_ESP))
        return 0;
    uint32_t slot = ebp - 4;
    for (int i = 3; i < 3 + 4; i++, slot -= 4) {
        if (code[i] == OP_PUSH_EBX)
            saved->ebx = rd32(slot);
        else if (code[i] == OP_PUSH_ESI)
            saved->esi = rd32(slot);
        else if (code[i] == OP_PUSH_EDI)
            saved->edi = rd32(slot);
        else
            break;
    }
    return 1;
}
static void die(const char *why, uint32_t header, uint32_t pc) {
    fprintf(stderr, "[eh] %s (type %s, last frame %s)\n", why, header ? ti_name(rd32(header + HDR_TYPEINFO)) : "?",
            rt_func_name(pc));
    if (header) {
        uint32_t object = header + HDR;
        uint32_t text = rd32(object);
        char msg[600];
        int length = 0;
        if (text > 0x1000 && text < 0xF0000000u)
            for (uint32_t i = 0; i < 300 && length < 590; i++) {
                uint32_t ch = rd32(text + 4 * i);
                if (!ch)
                    break;
                msg[length++] = ch < 0x80 ? (char)ch : '?';
            }
        msg[length] = 0;
        if (length)
            fprintf(stderr, "[eh] message (if it is a wide string): %s\n", msg);
    }
    abort();
}

// Unwind from a call made at return address 'pc' in the frame with base 'ebp'; esp_after = esp once that call returned.
static void unwind(CPU *c, uint32_t header, uint32_t pc, uint32_t ebp, uint32_t esp_after) {
    // RT32_EH_DEBUG=1: log the frames a thrown C++ exception unwinds through
    if (eh_debug < 0)
        eh_debug = getenv("RT32_EH_DEBUG") != NULL;
    uint32_t thrown = rd32(header + HDR_TYPEINFO);
    struct {
        uint32_t ebx;
        uint32_t esi;
        uint32_t edi;
    } regs = { c->ebx, c->esi, c->edi };   // tracked as frames are skipped
    for (int depth = 0; depth < 4096; depth++) {
        if (pc < 0x1000 || pc == 0xDEAD0000u || ebp < 0x1000)
            die("uncaught C++ exception", header, pc);
        const GEHSite *site = site_for(pc - 1);
        if (site) {
            int32_t selector = -1;
            int cleanup = site->nact == 0;
            for (int i = 0; i < site->nact && selector < 0; i++) {
                const GEHAct *action = &gehacts[site->act + i];
                if (action->filter == 0)
                    cleanup = 1;
                else if (action->filter > 0) {
                    uint32_t want = action->ti ? (action->indirect ? rd32(action->ti) : action->ti) : 0;
                    if (catches(thrown, want))
                        selector = action->filter;
                }
            }
            if (selector >= 0 || cleanup) {
                EHReg *registration = eh_top;
                while (registration && !(registration->fn == site->fn && registration->esp == ebp + 4))
                    registration = registration->prev;
                if (!registration) {
                    fprintf(stderr, "[eh] %s has a landing pad at 0x%x but no registration (fn 0x%x ebp 0x%x)\n",
                            rt_func_name(pc), site->lp, site->fn, ebp);
                    die("cannot unwind", header, pc);
                }
                if (eh_debug)
                    fprintf(stderr, "[eh] -> %s landing pad 0x%x (%s, selector %d)\n", rt_func_name(pc), site->lp,
                            selector >= 0 ? "catch" : "cleanup", selector >= 0 ? selector : 0);
                c->esp = esp_after;
                c->ebp = ebp;
                c->ebx = regs.ebx;
                c->esi = regs.esi;
                c->edi = regs.edi;
                c->eax = header;
                c->edx = (uint32_t)(selector >= 0 ? selector : 0);
                eh_top = registration;
                registration->lp = site->lp;
                _longjmp(registration->jb, 1);
            }
        }
        // skip this frame: restore what it saved for its caller, then step to the caller
        const GFde *fde = fde_for(pc - 1);
        if (!fde)
            die("return address outside known functions", header, pc);
        if (!restore_saved(fde->lo, ebp, &regs)) {
            fprintf(stderr, "[eh] %s: unexpected prologue\n", rt_func_name(fde->lo));
            die("cannot unwind", header, pc);
        }
        esp_after = ebp + 8;
        pc = rd32(ebp + FRAME_RETURN);
        ebp = rd32(ebp + FRAME_SAVED_EBP);
    }
    die("unwind depth exceeded", header, pc);
}

void I____cxa_allocate_exception(CPU *c) {
    uint32_t size = ARG(0);
    uint32_t header = gmalloc(size + HDR);
    memset(G2H(header), 0, size + HDR);
    wr32(header + HDR_MAGIC, EXC_MAGIC);
    c->eax = header + HDR;
}
void I____cxa_free_exception(CPU *c) {
    gfree(ARG(0) - HDR);
}
void I____cxa_throw(CPU *c) {   // (obj, typeinfo, destructor)
    uint32_t header = ARG(0) - HDR;
    wr32(header + HDR_TYPEINFO, ARG(1));
    wr32(header + HDR_DESTRUCTOR, ARG(2));
    wr32(header + HDR_HANDLERS, 0);
    if (eh_debug < 0)
        eh_debug = getenv("RT32_EH_DEBUG") != NULL;
    if (eh_debug)
        fprintf(stderr, "[eh] throw %s from %s\n", ti_name(ARG(1)), rt_func_name(rd32(c->esp)));
    unwind(c, header, rd32(c->esp), c->ebp, c->esp + 4);
}
// (exception) from a cleanup pad
void I___Unwind_Resume(CPU *c) {
    unwind(c, ARG(0), rd32(c->esp), c->ebp, c->esp + 4);
}
void I____cxa_begin_catch(CPU *c) {
    uint32_t header = ARG(0);
    if (rd32(header + HDR_MAGIC) != EXC_MAGIC) {
        c->eax = 0;
        fprintf(stderr, "[eh] begin_catch on foreign exception 0x%x\n", header);
        return;
    }
    wr32(header + HDR_HANDLERS, rd32(header + HDR_HANDLERS) + 1);
    if (ncaught < 64)
        caught[ncaught++] = header;
    c->eax = header + HDR;
}
void I____cxa_end_catch(CPU *c) {
    if (!ncaught)
        return;
    uint32_t header = caught[ncaught - 1];
    uint32_t handlers = rd32(header + HDR_HANDLERS) - 1;
    wr32(header + HDR_HANDLERS, handlers);
    if (handlers == 0) {
        ncaught--;
        if (!rd32(header + HDR_RETHROWN)) {   // not being rethrown: destroy
            uint32_t destructor = rd32(header + HDR_DESTRUCTOR);
            uint32_t object = header + HDR;
            if (destructor)
                guest_call(c, destructor, 1, &object);
            gfree(header);
        } else
            wr32(header + HDR_RETHROWN, 0);
    }
}
void I____cxa_rethrow(CPU *c) {
    if (!ncaught)
        die("rethrow with no active exception", 0, rd32(c->esp));
    uint32_t header = caught[ncaught - 1];
    wr32(header + HDR_RETHROWN, 1);   // rethrown: the end_catch run by the handler's cleanup must not destroy it
    unwind(c, header, rd32(c->esp), c->ebp, c->esp + 4);
}
void I____cxa_get_exception_ptr(CPU *c) {
    c->eax = ARG(0) + HDR;
}
void I____cxa_call_unexpected(CPU *c) {
    die("exception violated an exception specification", ARG(0), rd32(c->esp));
}
void I___ZSt9terminatev(CPU *c) {
    die("std::terminate called", 0, rd32(c->esp));
}
