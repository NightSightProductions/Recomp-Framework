// C++ exceptions (MSVC x64, __CxxFrameHandler3 tables) for translated code.
// A throw walks the guest stack with the image's .pdata unwind codes, the way RtlVirtualUnwind does, restoring the
// non-volatile registers frame by frame. The first frame whose try block has a matching catch takes it: the frames
// below it run their destructors (unwind map actions), the catch object is built in the catching frame, and the
// catch block (a funclet) runs as a guest call on the stack below the throw, where the thrown object still lives.
// The catch block returns where the function goes on; that address is a function of its own (the translator makes
// every catch continuation a start), and the catching function's native frame holds a host jmp_buf set at its entry
// (rt_eh_site in funcs.h). The runtime jumps back into that frame with the frame's registers and runs the
// continuation, which returns as the catching function would have.
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "tables.h"

#define FH3_MAGIC_MIN 0x19930520u
#define FH3_MAGIC_MAX 0x19930522u
#define MAX_FRAMES 512
#define MAX_ACTIVE_CATCHES 16

// gpr[] index of rsp (the registers are in the CPU's order: rax, rcx, rdx, rbx, rsp, ...)
#define RSP 4

// ---- the Windows structures read here, as byte offsets ----
// PE headers
#define DOS_SIGNATURE 0x5A4D   // "MZ"
#define DOS_PE_HEADER_OFFSET 0x3C   // e_lfanew
#define PE_OPTIONAL_HEADER 24   // after the signature and the file header
#define OPTIONAL_DATA_DIRECTORIES 112   // in the PE32+ optional header
#define DIRECTORY_EXCEPTION 3   // the .pdata directory: RUNTIME_FUNCTION entries
#define DATA_DIRECTORY_SIZE 8
// RUNTIME_FUNCTION
#define RUNTIME_FUNCTION_BEGIN 0
#define RUNTIME_FUNCTION_END 4
#define RUNTIME_FUNCTION_UNWIND_INFO 8   // low bit set: points to another RUNTIME_FUNCTION instead
#define RUNTIME_FUNCTION_SIZE 12
// UNWIND_INFO: version and flags, prologue size, code count, frame register and offset, then the codes
#define UNWIND_INFO_FLAGS 0   // the top 5 bits
#define UNWIND_INFO_PROLOGUE_SIZE 1
#define UNWIND_INFO_CODE_COUNT 2
#define UNWIND_INFO_FRAME 3   // register in the low 4 bits, offset / 16 in the high 4
#define UNWIND_INFO_CODES 4
#define UNW_FLAG_EHANDLER 1
#define UNW_FLAG_UHANDLER 2
#define UNW_FLAG_CHAININFO 4
#define MAX_CHAINED_UNWIND_INFOS 32
// after the codes of a chained UNWIND_INFO: the primary function's RUNTIME_FUNCTION
#define CHAINED_UNWIND_INFO 8
// after the codes of a primary one with a handler: the handler, then its data (for C++: the FuncInfo)
#define HANDLER_DATA 4
// FuncInfo (__CxxFrameHandler3)
#define FUNCINFO_MAGIC 0
#define FUNCINFO_MAX_STATE 4
#define FUNCINFO_UNWIND_MAP 8
#define FUNCINFO_TRY_BLOCK_COUNT 12
#define FUNCINFO_TRY_BLOCK_MAP 16
#define FUNCINFO_IP_TO_STATE_COUNT 20
#define FUNCINFO_IP_TO_STATE_MAP 24
// IpToStateMapEntry: the state from this code offset on
#define IP_TO_STATE_IP 0
#define IP_TO_STATE_STATE 4
#define IP_TO_STATE_SIZE 8
// UnwindMapEntry: the state to go to next, and the action (destructor funclet) leaving this one
#define UNWIND_MAP_NEXT_STATE 0
#define UNWIND_MAP_ACTION 4
#define UNWIND_MAP_SIZE 8
// TryBlockMapEntry
#define TRY_BLOCK_LOW 0
#define TRY_BLOCK_HIGH 4
#define TRY_BLOCK_CATCH_COUNT 12
#define TRY_BLOCK_HANDLERS 16
#define TRY_BLOCK_SIZE 20
// HandlerType: one catch clause
#define HANDLER_ADJECTIVES 0
#define HANDLER_TYPE 4   // TypeDescriptor; 0 for catch (...)
#define HANDLER_CATCH_OBJECT 8   // frame offset of the catch object; 0 for none
#define HANDLER_ADDRESS 12   // the catch block funclet
#define HANDLER_SIZE 20
#define HANDLER_BY_REFERENCE 8   // in the adjectives
// ThrowInfo
#define THROW_INFO_DESTRUCTOR 4
#define THROW_INFO_CATCHABLE_TYPES 12
// CatchableTypeArray: a count, then the CatchableTypes
#define CATCHABLE_TYPES_COUNT 0
#define CATCHABLE_TYPES_FIRST 4
// CatchableType
#define CATCHABLE_PROPERTIES 0
#define CATCHABLE_TYPE 4
#define CATCHABLE_MEMBER_DISPLACEMENT 8   // PMD: where the subobject is
#define CATCHABLE_VBTABLE_POINTER 12
#define CATCHABLE_VBTABLE_DISPLACEMENT 16
#define CATCHABLE_SIZE 20
#define CATCHABLE_COPY_FUNCTION 24
#define CATCHABLE_SIMPLE_TYPE 1   // in the properties
#define CATCHABLE_HAS_VIRTUAL_BASE 4
// TypeDescriptor: vtable, spare, then the decorated name
#define TYPE_DESCRIPTOR_NAME 16

// x64 unwind codes (the op in the low 4 bits, its info in the high 4)
enum {
    UWOP_PUSH_NONVOL = 0,
    UWOP_ALLOC_LARGE = 1,
    UWOP_ALLOC_SMALL = 2,
    UWOP_SET_FPREG = 3,
    UWOP_SAVE_NONVOL = 4,
    UWOP_SAVE_NONVOL_FAR = 5,
    UWOP_EPILOG = 6,   // version 2
    UWOP_SPARE = 7,
    UWOP_SAVE_XMM128 = 8,
    UWOP_SAVE_XMM128_FAR = 9,
    UWOP_PUSH_MACHFRAME = 10,
};

typedef struct {
    uint64_t gpr[16];
    XMM xmm[16];
    uint64_t pc;
} Ctx;

// ---- native frames of functions that catch: a per-thread stack ordered by guest rsp ----
typedef struct {
    uint64_t rsp;
    jmp_buf host;
} EhSite;
static __thread EhSite *t_sites;
static __thread int t_site_count;
static __thread int t_site_capacity;
static __thread Ctx t_resume_ctx;
static __thread uint64_t t_resume_at;

jmp_buf *rt_eh_prepare(CPU *c) {
    uint64_t guest_rsp = c->rsp;
    while (t_site_count && t_sites[t_site_count - 1].rsp <= guest_rsp)
        t_site_count--;   // frames at or below this one have returned
    if (t_site_count == t_site_capacity) {
        t_site_capacity = t_site_capacity ? t_site_capacity * 2 : 64;
        t_sites = realloc(t_sites, (size_t)t_site_capacity * sizeof *t_sites);
    }
    t_sites[t_site_count].rsp = guest_rsp;
    return &t_sites[t_site_count++].host;
}
void rt_eh_resumed(CPU *c) {
    memcpy(&c->rax, t_resume_ctx.gpr, sizeof t_resume_ctx.gpr);
    memcpy(c->xmm, t_resume_ctx.xmm, sizeof t_resume_ctx.xmm);
    gfn continuation = rt_find_func(t_resume_at);
    if (!continuation) {
        rt_log("[eh] catch continuation 0x%llx is not a translated function\n", (unsigned long long)t_resume_at);
        abort();
    }
    continuation(c);
}

// ---- image lookups ----
static uint64_t module_base(uint64_t pc) {
    if (pc >= gimage_base && pc < gimage_base + gimage_size)
        return gimage_base;
    const GModule *module = rt_module_at(pc);
    return module ? module->base : 0;
}
// SizeOfImage from the module's PE header
#define OPTIONAL_SIZE_OF_IMAGE 56
static uint64_t module_size(uint64_t base) {
    if (rd16(base) != DOS_SIGNATURE)
        return 0;
    return rd32(base + rd32(base + DOS_PE_HEADER_OFFSET) + PE_OPTIONAL_HEADER + OPTIONAL_SIZE_OF_IMAGE);
}
// the RUNTIME_FUNCTION covering pc: begin, end and unwind info as guest addresses
static int find_runtime_function(uint64_t base, uint64_t pc, uint64_t *begin, uint64_t *end, uint64_t *unwind_info) {
    if (rd16(base) != DOS_SIGNATURE)
        return 0;
    uint64_t pe_header = base + rd32(base + DOS_PE_HEADER_OFFSET);
    uint64_t optional_header = pe_header + PE_OPTIONAL_HEADER;
    uint64_t directory = optional_header + OPTIONAL_DATA_DIRECTORIES + DIRECTORY_EXCEPTION * DATA_DIRECTORY_SIZE;
    uint32_t table_rva = rd32(directory);
    uint32_t table_size = rd32(directory + 4);
    if (!table_rva || !table_size)
        return 0;
    uint32_t offset = (uint32_t)(pc - base);
    int64_t low = 0;
    int64_t high = table_size / RUNTIME_FUNCTION_SIZE - 1;
    while (low <= high) {
        int64_t middle = (low + high) / 2;
        uint64_t entry = base + table_rva + RUNTIME_FUNCTION_SIZE * (uint64_t)middle;
        uint32_t begin_rva = rd32(entry + RUNTIME_FUNCTION_BEGIN);
        uint32_t end_rva = rd32(entry + RUNTIME_FUNCTION_END);
        if (offset < begin_rva) {
            high = middle - 1;
        } else if (offset >= end_rva) {
            low = middle + 1;
        } else {
            uint32_t unwind_rva = rd32(entry + RUNTIME_FUNCTION_UNWIND_INFO);
            if (unwind_rva & 1) {   // shares another entry's unwind info
                uint64_t shared = base + (unwind_rva & ~1u);
                begin_rva = rd32(shared + RUNTIME_FUNCTION_BEGIN);
                end_rva = rd32(shared + RUNTIME_FUNCTION_END);
                unwind_rva = rd32(shared + RUNTIME_FUNCTION_UNWIND_INFO);
            }
            *begin = base + begin_rva;
            *end = base + end_rva;
            *unwind_info = base + unwind_rva;
            return 1;
        }
    }
    return 0;
}
// the size of an UNWIND_INFO up to the end of its codes (their count is padded to an even number)
static uint32_t unwind_codes_end(uint64_t unwind_info) {
    uint8_t count = rd8(unwind_info + UNWIND_INFO_CODE_COUNT);
    return UNWIND_INFO_CODES + ((count + 1u) & ~1u) * 2;
}
static uint8_t unwind_flags(uint64_t unwind_info) {
    return rd8(unwind_info + UNWIND_INFO_FLAGS) >> 3;
}

// the address of an UNWIND_INFO's code slot `index`; a code with an operand keeps it in the slots after its own
static uint64_t unwind_slot(uint64_t unwind_info, int index) {
    return unwind_info + UNWIND_INFO_CODES + 2 * index;
}

// the establisher frame of a function at its current point (frame register based when it has one)
static uint64_t establisher(const Ctx *ctx, uint64_t unwind_info) {
    uint8_t frame = rd8(unwind_info + UNWIND_INFO_FRAME);
    return (frame & 15) ? ctx->gpr[frame & 15] - (uint64_t)(frame >> 4) * 16 : ctx->gpr[RSP];
}

// RtlVirtualUnwind: undo the function's prologue, then pop the return address
static int vunwind(uint64_t base, uint64_t begin, uint64_t unwind_info, Ctx *ctx) {
    uint64_t offset_in_function = ctx->pc - begin;
    int first = 1;
    for (int depth = 0; depth < MAX_CHAINED_UNWIND_INFOS; depth++) {
        uint8_t flags = unwind_flags(unwind_info);
        uint8_t prologue_size = rd8(unwind_info + UNWIND_INFO_PROLOGUE_SIZE);
        uint8_t count = rd8(unwind_info + UNWIND_INFO_CODE_COUNT);
        uint8_t frame_info = rd8(unwind_info + UNWIND_INFO_FRAME);
        uint64_t frame =
            (frame_info & 15) ? ctx->gpr[frame_info & 15] - (uint64_t)(frame_info >> 4) * 16 : ctx->gpr[RSP];
        for (int i = 0; i < count;) {
            uint8_t code_offset = rd8(unwind_slot(unwind_info, i));
            uint8_t op_and_info = rd8(unwind_slot(unwind_info, i) + 1);
            uint8_t op = op_and_info & 15;
            uint8_t info = op_and_info >> 4;
            // inside the prologue: this step hasn't happened yet
            int skip = first && offset_in_function < prologue_size && code_offset > offset_in_function;
            int slots = 1;
            switch (op) {
            case UWOP_PUSH_NONVOL:
                if (!skip) {
                    ctx->gpr[info] = rd64(ctx->gpr[RSP]);
                    ctx->gpr[RSP] += 8;
                }
                break;
            case UWOP_ALLOC_LARGE:
                if (info == 0) {
                    slots = 2;
                    if (!skip)
                        ctx->gpr[RSP] += (uint64_t)rd16(unwind_slot(unwind_info, i + 1)) * 8;
                } else {
                    slots = 3;
                    if (!skip)
                        ctx->gpr[RSP] += rd32(unwind_slot(unwind_info, i + 1));
                }
                break;
            case UWOP_ALLOC_SMALL:
                if (!skip)
                    ctx->gpr[RSP] += (uint64_t)info * 8 + 8;
                break;
            case UWOP_SET_FPREG:
                if (!skip)
                    ctx->gpr[RSP] = frame;
                break;
            case UWOP_SAVE_NONVOL:
                slots = 2;
                if (!skip)
                    ctx->gpr[info] = rd64(frame + (uint64_t)rd16(unwind_slot(unwind_info, i + 1)) * 8);
                break;
            case UWOP_SAVE_NONVOL_FAR:
                slots = 3;
                if (!skip)
                    ctx->gpr[info] = rd64(frame + rd32(unwind_slot(unwind_info, i + 1)));
                break;
            case UWOP_EPILOG:
                slots = 1;
                break;
            case UWOP_SPARE:
                slots = 2;
                break;
            case UWOP_SAVE_XMM128:
                slots = 2;
                if (!skip) {
                    uint64_t saved = frame + (uint64_t)rd16(unwind_slot(unwind_info, i + 1)) * 16;
                    ctx->xmm[info].q[0] = rd64(saved);
                    ctx->xmm[info].q[1] = rd64(saved + 8);
                }
                break;
            case UWOP_SAVE_XMM128_FAR:
                slots = 3;
                if (!skip) {
                    uint64_t saved = frame + rd32(unwind_slot(unwind_info, i + 1));
                    ctx->xmm[info].q[0] = rd64(saved);
                    ctx->xmm[info].q[1] = rd64(saved + 8);
                }
                break;
            case UWOP_PUSH_MACHFRAME:   // an interrupt frame, never in compiled code that throws
                return 0;
            default:
                return 0;
            }
            i += slots;
        }
        if (!(flags & UNW_FLAG_CHAININFO))
            break;
        // a chained UNWIND_INFO: the primary function's codes follow
        uint64_t primary = unwind_info + unwind_codes_end(unwind_info);
        begin = base + rd32(primary + RUNTIME_FUNCTION_BEGIN);
        unwind_info = base + rd32(primary + RUNTIME_FUNCTION_UNWIND_INFO);
        first = 0;
    }
    ctx->pc = rd64(ctx->gpr[RSP]);
    ctx->gpr[RSP] += 8;
    return 1;
}
// the primary unwind info (holding the handler) of a possibly chained one
static uint64_t primary_unwind_info(uint64_t base, uint64_t unwind_info) {
    for (int depth = 0; depth < MAX_CHAINED_UNWIND_INFOS && unwind_flags(unwind_info) & UNW_FLAG_CHAININFO; depth++)
        unwind_info = base + rd32(unwind_info + unwind_codes_end(unwind_info) + CHAINED_UNWIND_INFO);
    return unwind_info;
}
// what a function's handler data points to: its C++ FuncInfo if it has one, in either format; else 0
static uint64_t handler_func_info(uint64_t base, uint64_t unwind_info) {
    unwind_info = primary_unwind_info(base, unwind_info);
    if (!(unwind_flags(unwind_info) & (UNW_FLAG_EHANDLER | UNW_FLAG_UHANDLER)))
        return 0;   // no exception/termination handler
    uint64_t handler = unwind_info + unwind_codes_end(unwind_info);
    return base + rd32(handler + HANDLER_DATA);
}
static int is_fh3(uint64_t func_info) {
    uint32_t magic = rd32(func_info + FUNCINFO_MAGIC);
    return magic >= FH3_MAGIC_MIN && magic <= FH3_MAGIC_MAX;
}
// the function's state (which objects are alive, which try block it is in) at pc
static int fh3_state(uint64_t base, uint64_t func_info, uint64_t pc) {
    uint32_t count = rd32(func_info + FUNCINFO_IP_TO_STATE_COUNT);
    uint64_t map = base + rd32(func_info + FUNCINFO_IP_TO_STATE_MAP);
    uint32_t offset = (uint32_t)(pc - base);
    int state = -1;
    for (uint32_t k = 0; k < count; k++) {
        if (rd32(map + IP_TO_STATE_SIZE * k + IP_TO_STATE_IP) > offset)
            break;
        state = (int32_t)rd32(map + IP_TO_STATE_SIZE * k + IP_TO_STATE_STATE);
    }
    return state;
}
// run the unwind map actions (destructors) from state `from` down to `to`
static void fh3_unwind(CPU *c, uint64_t base, uint64_t func_info, int from, int to, uint64_t establisher_frame) {
    uint64_t unwind_map = base + rd32(func_info + FUNCINFO_UNWIND_MAP);
    int max_state = (int32_t)rd32(func_info + FUNCINFO_MAX_STATE);
    for (int guard = 0; from > to && from < max_state && guard < 4096; guard++) {
        uint64_t entry = unwind_map + UNWIND_MAP_SIZE * (uint64_t)from;
        int next = (int32_t)rd32(entry + UNWIND_MAP_NEXT_STATE);
        uint32_t action = rd32(entry + UNWIND_MAP_ACTION);
        if (action) {
            uint64_t args[2] = { 0, establisher_frame };
            guest_call(c, base + action, 2, args);
        }
        from = next;
    }
}

static const char *type_name(uint64_t type_descriptor) {
    return (const char *)PTR(type_descriptor + TYPE_DESCRIPTOR_NAME);
}

// One catch clause, as either table format describes it.
#define MAX_CONTINUATIONS 2
typedef struct {
    int try_low;                // the lowest state of its try block: the function is unwound down to it
    uint32_t adjectives;
    uint32_t type;              // TypeDescriptor (an offset from the module's base); 0 for catch (...)
    int32_t catch_object;       // frame offset of the catch object; 0 for none
    uint64_t funclet;           // the catch block
    // __CxxFrameHandler4: where the function goes on after the catch. The catch block returns the index of one
    // (__CxxFrameHandler3's returns the address itself).
    uint64_t continuation[MAX_CONTINUATIONS];
    int continuation_count;
} Catch;

// Whether the clause catches the thrown type: 1, with the CatchableType it binds to (0 for catch (...)).
// throw_base is the base of the module whose ThrowInfo describes the thrown type.
static int catch_takes(uint64_t base, uint32_t catch_type, uint64_t throw_base, uint64_t throw_info,
                       uint64_t *catchable_out) {
    if (!catch_type || !rd8(base + catch_type + TYPE_DESCRIPTOR_NAME)) {   // catch (...)
        *catchable_out = 0;
        return 1;
    }
    uint64_t catchable_types = throw_info ? throw_base + rd32(throw_info + THROW_INFO_CATCHABLE_TYPES) : 0;
    uint32_t catchable_count = catchable_types ? rd32(catchable_types + CATCHABLE_TYPES_COUNT) : 0;
    for (uint32_t k = 0; k < catchable_count; k++) {
        uint64_t catchable = throw_base + rd32(catchable_types + CATCHABLE_TYPES_FIRST + 4 * k);
        uint64_t thrown_type = throw_base + rd32(catchable + CATCHABLE_TYPE);
        if (thrown_type == base + catch_type || !strcmp(type_name(thrown_type), type_name(base + catch_type))) {
            *catchable_out = catchable;
            return 1;
        }
    }
    return 0;
}

// a matching catch for the thrown type in the try blocks the state is in
static int fh3_match(uint64_t base, uint64_t func_info, int state, uint64_t throw_base, uint64_t throw_info,
                     Catch *catch_out, uint64_t *catchable_out) {
    uint32_t try_count = rd32(func_info + FUNCINFO_TRY_BLOCK_COUNT);
    uint64_t try_map = base + rd32(func_info + FUNCINFO_TRY_BLOCK_MAP);
    for (uint32_t try_index = 0; try_index < try_count; try_index++) {
        uint64_t try_block = try_map + TRY_BLOCK_SIZE * (uint64_t)try_index;
        int low = (int32_t)rd32(try_block + TRY_BLOCK_LOW);
        int high = (int32_t)rd32(try_block + TRY_BLOCK_HIGH);
        if (state < low || state > high)
            continue;
        uint32_t handler_count = rd32(try_block + TRY_BLOCK_CATCH_COUNT);
        uint64_t handlers = base + rd32(try_block + TRY_BLOCK_HANDLERS);
        for (uint32_t handler_index = 0; handler_index < handler_count; handler_index++) {
            uint64_t handler = handlers + HANDLER_SIZE * (uint64_t)handler_index;
            uint32_t catch_type = rd32(handler + HANDLER_TYPE);
            if (!catch_takes(base, catch_type, throw_base, throw_info, catchable_out))
                continue;
            catch_out->try_low = low;
            catch_out->adjectives = rd32(handler + HANDLER_ADJECTIVES);
            catch_out->type = catch_type;
            catch_out->catch_object = (int32_t)rd32(handler + HANDLER_CATCH_OBJECT);
            catch_out->funclet = base + rd32(handler + HANDLER_ADDRESS);
            catch_out->continuation_count = 0;
            return 1;
        }
    }
    return 0;
}

// ---- __CxxFrameHandler4 (MSVC since 2019): the same tables, compressed ----
// A function's handler data is the offset of its FuncInfo4: a header byte, then only the fields the header says
// are there. Counts, states and small offsets are stored as "compressed unsigned" numbers of 1 to 5 bytes; offsets
// from the module's base as plain 32-bit ones.
#define FH4_IS_CATCH 0x01       // a catch block's own FuncInfo4
#define FH4_IS_SEPARATED 0x02   // the function is in several pieces, each with an IP-to-state map of its own
#define FH4_HAS_BBT 0x04
#define FH4_HAS_UNWIND_MAP 0x08
#define FH4_HAS_TRY_BLOCK_MAP 0x10
#define FH4_RESERVED 0x80
// an unwind map entry's type: what leaving the state runs
enum { FH4_NO_ACTION = 0, FH4_DESTRUCTOR_OF_OBJECT = 1, FH4_DESTRUCTOR_OF_POINTED_OBJECT = 2, FH4_FUNCLET = 3 };
// a handler entry's header byte
#define FH4_HANDLER_HAS_ADJECTIVES 0x01
#define FH4_HANDLER_HAS_TYPE 0x02
#define FH4_HANDLER_HAS_CATCH_OBJECT 0x04
#define FH4_HANDLER_CONTINUATION_IS_RVA 0x08
#define FH4_HANDLER_CONTINUATION_COUNT(header) (((header) >> 4) & 3)
#define FH4_MAX_ENTRIES 100000   // more than any real table has: a sanity limit

typedef struct {
    uint8_t header;
    // offsets from the module's base; 0 for none
    uint32_t unwind_map;
    uint32_t try_block_map;
    uint32_t ip_to_state_map;
    uint32_t frame_offset;   // a catch block: where its frame keeps the frame of the function it belongs to
} Fh4Info;

// A compressed unsigned number at *position, which moves past it. The low 4 bits of its first byte give its length;
// its value is the top bits of the 4 bytes that end where the number ends.
static uint32_t fh4_unsigned(uint64_t *position) {
    static const uint8_t length_of[16] = { 1, 2, 1, 3, 1, 2, 1, 4, 1, 2, 1, 3, 1, 2, 1, 5 };
    int length = length_of[rd8(*position) & 0xF];
    uint32_t last_four_bytes = rd32(*position + (uint64_t)length - 4);
    *position += (uint64_t)length;
    return length == 5 ? last_four_bytes : last_four_bytes >> (32 - 7 * length);
}
static uint32_t fh4_offset(uint64_t *position) {
    uint32_t value = rd32(*position);
    *position += 4;
    return value;
}

// Reads the FuncInfo4 at func_info, or returns 0 when what is there can't be one (other handlers keep other data
// in the same place: the header bytes of the image, a stack-cookie record...).
static int fh4_read_info(uint64_t base, uint64_t image_size, uint64_t func_info, Fh4Info *info) {
    if (func_info < base + 0x1000 || func_info >= base + image_size)
        return 0;
    uint64_t position = func_info;
    memset(info, 0, sizeof *info);
    info->header = rd8(position++);
    if (info->header & FH4_RESERVED)
        return 0;
    if (info->header & FH4_HAS_BBT)
        fh4_unsigned(&position);
    if (info->header & FH4_HAS_UNWIND_MAP)
        info->unwind_map = fh4_offset(&position);
    if (info->header & FH4_HAS_TRY_BLOCK_MAP)
        info->try_block_map = fh4_offset(&position);
    info->ip_to_state_map = fh4_offset(&position);
    if (info->header & FH4_IS_CATCH)
        info->frame_offset = fh4_unsigned(&position);
    uint32_t maps[3] = { info->unwind_map, info->try_block_map, info->ip_to_state_map };
    for (int k = 0; k < 3; k++)
        if (maps[k] && (maps[k] < 0x1000 || maps[k] >= image_size))
            return 0;
    return info->ip_to_state_map != 0;
}

// the function's state at pc; function_begin is the start of the piece of the function pc is in
static int fh4_state(uint64_t base, const Fh4Info *info, uint64_t function_begin, uint64_t pc) {
    uint64_t position = base + info->ip_to_state_map;
    uint32_t function_offset = (uint32_t)(function_begin - base);
    if (info->header & FH4_IS_SEPARATED) {   // a list of (piece start, its map): take this piece's
        uint32_t pieces = fh4_unsigned(&position);
        uint64_t map = 0;
        for (uint32_t k = 0; k < pieces && k < FH4_MAX_ENTRIES; k++) {
            uint32_t piece_start = fh4_offset(&position);
            uint32_t piece_map = fh4_offset(&position);
            if (piece_start == function_offset)
                map = base + piece_map;
        }
        if (!map)
            return -1;
        position = map;
    }
    uint32_t count = fh4_unsigned(&position);
    uint32_t ip = function_offset;   // each entry's IP is stored as the distance from the one before
    uint32_t offset = (uint32_t)(pc - base);
    int state = -1;
    for (uint32_t k = 0; k < count && k < FH4_MAX_ENTRIES; k++) {
        ip += fh4_unsigned(&position);
        if (ip > offset)
            break;
        state = (int)fh4_unsigned(&position) - 1;   // stored one higher, so that -1 fits
    }
    return state;
}

// run the unwind map actions (destructors) from state `from` down to `to`
static void fh4_unwind(CPU *c, uint64_t base, const Fh4Info *info, int from, int to, uint64_t establisher_frame) {
    if (!info->unwind_map || from <= to)
        return;
    uint64_t position = base + info->unwind_map;
    uint32_t count = fh4_unsigned(&position);
    if (!count || count > FH4_MAX_ENTRIES)
        return;
    typedef struct {
        uint64_t start;   // where the entry is: an entry names the state before it by the distance back to its entry
        int next;
        uint32_t type;
        uint32_t action;
        uint32_t object;
    } Entry;
    Entry *entries = calloc(count, sizeof(Entry));
    uint64_t first = position;
    for (uint32_t k = 0; k < count; k++) {
        Entry *entry = &entries[k];
        entry->start = position;
        uint32_t distance_and_type = fh4_unsigned(&position);
        entry->type = distance_and_type & 3;
        if (entry->type == FH4_DESTRUCTOR_OF_OBJECT || entry->type == FH4_DESTRUCTOR_OF_POINTED_OBJECT) {
            entry->action = fh4_offset(&position);
            entry->object = fh4_unsigned(&position);
        } else if (entry->type == FH4_FUNCLET) {
            entry->action = fh4_offset(&position);
        }
        uint64_t next_start = entry->start - (distance_and_type >> 2);
        entry->next = -1;   // the byte before the first entry stands for "no state"
        for (uint32_t earlier = 0; next_start != first - 1 && earlier <= k; earlier++)
            if (entries[earlier].start == next_start)
                entry->next = (int)earlier;
    }
    for (int guard = 0; from > to && from >= 0 && (uint32_t)from < count && guard < 4096; guard++) {
        const Entry *entry = &entries[from];
        if (entry->type == FH4_FUNCLET) {
            uint64_t args[2] = { 0, establisher_frame };
            guest_call(c, base + entry->action, 2, args);
        } else if (entry->type == FH4_DESTRUCTOR_OF_OBJECT) {
            uint64_t args[1] = { establisher_frame + entry->object };
            guest_call(c, base + entry->action, 1, args);
        } else if (entry->type == FH4_DESTRUCTOR_OF_POINTED_OBJECT) {
            uint64_t args[1] = { rd64(establisher_frame + entry->object) };
            guest_call(c, base + entry->action, 1, args);
        }
        from = entry->next;
    }
    free(entries);
}

// a matching catch for the thrown type in the try blocks the state is in
static int fh4_match(uint64_t base, const Fh4Info *info, uint64_t function_begin, int state, uint64_t throw_base,
                     uint64_t throw_info, Catch *catch_out, uint64_t *catchable_out) {
    if (!info->try_block_map)
        return 0;
    uint64_t position = base + info->try_block_map;
    uint32_t try_count = fh4_unsigned(&position);
    for (uint32_t try_index = 0; try_index < try_count && try_index < FH4_MAX_ENTRIES; try_index++) {
        int low = (int)fh4_unsigned(&position);
        int high = (int)fh4_unsigned(&position);
        fh4_unsigned(&position);   // the highest state of its catch blocks
        uint32_t handlers = fh4_offset(&position);
        if (state < low || state > high)
            continue;
        uint64_t handler = base + handlers;
        uint32_t handler_count = fh4_unsigned(&handler);
        for (uint32_t handler_index = 0; handler_index < handler_count && handler_index < FH4_MAX_ENTRIES;
             handler_index++) {
            Catch clause = { .try_low = low };
            uint8_t header = rd8(handler++);
            if (header & FH4_HANDLER_HAS_ADJECTIVES)
                clause.adjectives = fh4_unsigned(&handler);
            if (header & FH4_HANDLER_HAS_TYPE)
                clause.type = fh4_offset(&handler);
            if (header & FH4_HANDLER_HAS_CATCH_OBJECT)
                clause.catch_object = (int32_t)fh4_unsigned(&handler);
            clause.funclet = base + fh4_offset(&handler);
            clause.continuation_count = FH4_HANDLER_CONTINUATION_COUNT(header);
            for (int k = 0; k < clause.continuation_count && k < MAX_CONTINUATIONS; k++) {
                if (header & FH4_HANDLER_CONTINUATION_IS_RVA)
                    clause.continuation[k] = base + fh4_offset(&handler);
                else
                    clause.continuation[k] = function_begin + fh4_unsigned(&handler);
            }
            if (catch_takes(base, clause.type, throw_base, throw_info, catchable_out)) {
                *catch_out = clause;
                return 1;
            }
        }
    }
    return 0;
}

// the thrown object as the catch's type sees it (base class subobject)
static uint64_t adjust(uint64_t object, uint64_t catchable) {
    int32_t member_displacement = (int32_t)rd32(catchable + CATCHABLE_MEMBER_DISPLACEMENT);
    int32_t vbtable_pointer = (int32_t)rd32(catchable + CATCHABLE_VBTABLE_POINTER);
    int32_t vbtable_displacement = (int32_t)rd32(catchable + CATCHABLE_VBTABLE_DISPLACEMENT);
    uint64_t subobject = object + member_displacement;
    if (vbtable_pointer >= 0)
        subobject += (int64_t)(int32_t)rd32(rd64(object + vbtable_pointer) + vbtable_displacement) + vbtable_pointer;
    return subobject;
}
static void build_catch_object(CPU *c, uint64_t throw_base, const Catch *clause, uint64_t catchable,
                               uint64_t establisher_frame, uint64_t object) {
    uint32_t adjectives = clause->adjectives;
    uint32_t catch_type = clause->type;
    int32_t catch_object_offset = clause->catch_object;
    if (!catchable || !catch_type || !catch_object_offset)
        return;
    uint64_t destination = establisher_frame + catch_object_offset;
    uint32_t properties = rd32(catchable + CATCHABLE_PROPERTIES);
    if (adjectives & HANDLER_BY_REFERENCE) {
        wr64(destination, adjust(object, catchable));
        return;
    }
    if (properties & CATCHABLE_SIMPLE_TYPE) {   // a pointer too
        uint32_t size = rd32(catchable + CATCHABLE_SIZE);
        memcpy(PTR(destination), PTR(object), size);
        // a pointer type: its decorated name has a P in it
        if (size == 8 && rd32(catchable + CATCHABLE_TYPE) &&
            strchr(type_name(throw_base + rd32(catchable + CATCHABLE_TYPE)), 'P')) {
            uint64_t pointer = rd64(destination);
            if (pointer)
                wr64(destination, adjust(pointer, catchable));
        }
        return;
    }
    uint32_t copy_function = rd32(catchable + CATCHABLE_COPY_FUNCTION);
    if (copy_function) {
        uint64_t args[3] = { destination, adjust(object, catchable), 1 };
        guest_call(c, throw_base + copy_function, (properties & CATCHABLE_HAS_VIRTUAL_BASE) ? 3 : 2, args);
    } else {
        memcpy(PTR(destination), PTR(adjust(object, catchable)), rd32(catchable + CATCHABLE_SIZE));
    }
}

// the exception being handled by a catch block on this thread (for `throw;`), and the frames above that catch
typedef struct {
    uint64_t object;
    uint64_t throw_info;
    Ctx above;
    int have_above;
} Active;
static __thread Active t_active[MAX_ACTIVE_CATCHES];
static __thread int t_active_count;

static void log_type(const char *what, uint64_t throw_base, uint64_t throw_info) {
    const char *name = "?";
    if (throw_info) {
        uint64_t catchable_types = throw_base + rd32(throw_info + THROW_INFO_CATCHABLE_TYPES);
        if (rd32(catchable_types + CATCHABLE_TYPES_COUNT)) {
            uint64_t first = throw_base + rd32(catchable_types + CATCHABLE_TYPES_FIRST);
            name = type_name(throw_base + rd32(first + CATCHABLE_TYPE));
        }
    }
    rt_log("[eh] %s %s\n", what, name);
}

// Dispatch a throw from the import call in c (rsp at the return address). Returns only if nothing catches it.
void rt_cxx_throw(CPU *c, uint64_t thrown_object, uint64_t throw_info) {
    int rethrow = !throw_info;
    if (rethrow) {
        if (!t_active_count) {
            rt_log("[eh] rethrow with no exception being handled\n");
            return;
        }
        thrown_object = t_active[t_active_count - 1].object;
        throw_info = t_active[t_active_count - 1].throw_info;
    }
    uint64_t throw_base = module_base(throw_info);
    if (!throw_base)
        throw_base = gimage_base;

    // the frames walked so far, innermost first
    typedef struct {
        Ctx ctx;
        uint64_t base;
        uint64_t begin;
        uint64_t unwind_info;
        uint64_t establisher;
        uint64_t func_info;   // its C++ tables: __CxxFrameHandler3's FuncInfo (format 3), or 0
        Fh4Info info4;        // __CxxFrameHandler4's (format 4)
        int format;           // 3, 4, or 0 for a function with no C++ tables
        int state;
    } Frame;
    static __thread Frame *frames;
    if (!frames)
        frames = malloc(sizeof(Frame) * MAX_FRAMES);
    Ctx ctx;
    memcpy(ctx.gpr, &c->rax, sizeof ctx.gpr);
    memcpy(ctx.xmm, c->xmm, sizeof ctx.xmm);
    ctx.pc = rd64(ctx.gpr[RSP]);
    ctx.gpr[RSP] += 8;
    int frame_count = 0;
    int found = -1;
    int outer_used = 0;
    Catch clause = { 0 };
    uint64_t catchable = 0;
    while (frame_count < MAX_FRAMES) {
        uint64_t base = module_base(ctx.pc);
        uint64_t begin;
        uint64_t end;
        uint64_t unwind_info;
        if (!base) {
            // left the guest code this catch funclet runs in: a rethrow (or a new throw) from inside a catch block
            // continues in the frames above the function whose catch is running
            if (t_active_count && !outer_used && t_active[t_active_count - 1].have_above) {
                ctx = t_active[t_active_count - 1].above;
                outer_used = 1;
                continue;
            }
            break;
        }
        if (!find_runtime_function(base, ctx.pc - 1, &begin, &end, &unwind_info)) {
            // a leaf function: only the return address
            ctx.pc = rd64(ctx.gpr[RSP]);
            ctx.gpr[RSP] += 8;
            continue;
        }
        Frame *frame = &frames[frame_count++];
        frame->ctx = ctx;
        frame->base = base;
        frame->begin = begin;
        frame->unwind_info = unwind_info;
        frame->establisher = establisher(&ctx, unwind_info);
        frame->func_info = handler_func_info(base, unwind_info);
        frame->format = 0;
        frame->state = -1;
        int matched = 0;
        if (frame->func_info && is_fh3(frame->func_info)) {
            frame->format = 3;
            frame->state = fh3_state(base, frame->func_info, ctx.pc);
            matched = fh3_match(base, frame->func_info, frame->state, throw_base, throw_info, &clause, &catchable);
        } else if (frame->func_info && fh4_read_info(base, module_size(base), frame->func_info, &frame->info4)) {
            frame->format = 4;
            // a catch block works on the frame of the function it belongs to, which its own frame keeps
            if (frame->info4.header & FH4_IS_CATCH)
                frame->establisher = rd64(frame->establisher + frame->info4.frame_offset);
            frame->state = fh4_state(base, &frame->info4, begin, ctx.pc);
            matched = fh4_match(base, &frame->info4, begin, frame->state, throw_base, throw_info, &clause, &catchable);
        }
        if (matched) {
            found = frame_count - 1;
            break;
        }
        if (!vunwind(base, begin, unwind_info, &ctx))
            break;
    }
    if (found < 0) {
        log_type(rethrow ? "uncaught rethrow of" : "uncaught exception", throw_base, throw_info);
        return;
    }

    Frame *catching = &frames[found];
    static int caught_logged;
    if (caught_logged < 64) {
        caught_logged++;
        log_type("caught", throw_base, throw_info);
        rt_log("[eh]   by 0x%llx, %d frames up\n", (unsigned long long)catching->begin, found);
    }
    // the frames above the catching function, for a throw from inside its catch block
    Ctx above = catching->ctx;
    int have_above = vunwind(catching->base, catching->begin, catching->unwind_info, &above);
    uint64_t entry_rsp = above.gpr[RSP] - 8;   // the catching function's rsp at entry (its return address)

    build_catch_object(c, throw_base, &clause, catchable, catching->establisher, thrown_object);
    // destructors of the frames being left, innermost first, then this frame's down to its try block
    for (int i = 0; i <= found; i++) {
        int down_to = i == found ? clause.try_low : -1;
        if (frames[i].format == 3)
            fh3_unwind(c, frames[i].base, frames[i].func_info, frames[i].state, down_to, frames[i].establisher);
        else if (frames[i].format == 4)
            fh4_unwind(c, frames[i].base, &frames[i].info4, frames[i].state, down_to, frames[i].establisher);
    }

    // the catch block
    if (t_active_count < MAX_ACTIVE_CATCHES) {
        Active *active = &t_active[t_active_count++];
        active->object = thrown_object;
        active->throw_info = throw_info;
        active->above = above;
        active->have_above = have_above;
    }
    uint64_t args[2] = { 0, catching->establisher };
    uint64_t continuation = guest_call(c, clause.funclet, 2, args);
    // __CxxFrameHandler4: the catch block returned which of its continuations, not the address
    if (clause.continuation_count && continuation < (uint64_t)clause.continuation_count)
        continuation = clause.continuation[continuation];
    if (t_active_count)
        t_active_count--;
    uint32_t destructor = rd32(throw_info + THROW_INFO_DESTRUCTOR);
    if (destructor) {
        uint64_t destructor_args[1] = { thrown_object };
        guest_call(c, throw_base + destructor, 1, destructor_args);
    }

    // back into the catching function's native frame, at the continuation
    int site = t_site_count - 1;
    while (site >= 0 && t_sites[site].rsp != entry_rsp)
        site--;
    if (site < 0) {
        rt_log("[eh] catching function 0x%llx has no native frame (rsp 0x%llx)\n", (unsigned long long)catching->begin,
               (unsigned long long)entry_rsp);
        abort();
    }
    t_site_count = site + 1;
    t_resume_ctx = catching->ctx;
    t_resume_at = continuation;
    _longjmp(t_sites[site].host, 1);
}
