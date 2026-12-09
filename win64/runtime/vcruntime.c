// vcruntime140.dll: the compiler's support library for games that link the C runtime dynamically (see ucrt.c).
// Memory and string primitives, setjmp/longjmp (the translator turns each call to setjmp into a site of its own,
// runtime/setjmp.c), RTTI (dynamic_cast and type_info), std::exception's string handling, and C++ exceptions,
// dispatched to the guest's catch blocks (runtime/cxxeh.c); one nothing catches ends the game with its type logged.
#include <string.h>
#include "rt.h"
#include "ucrt.h"

void rt_cxx_throw(CPU *c, uint64_t object, uint64_t throw_info);

#define VC(name) void I_vcruntime140_dll_##name(CPU *c)

// __std_exception_data
#define EXCEPTION_DATA_WHAT 0
#define EXCEPTION_DATA_DO_FREE 8

// type_info (a TypeDescriptor): vftable, undecorated-name cache, then the decorated name (".?AVfoo@@")
#define TYPE_INFO_NAME 16
#define FNV1A_OFFSET_BASIS 0xcbf29ce484222325ull
#define FNV1A_PRIME 0x100000001b3ull

// Microsoft x64 RTTI, image-relative offsets
// CompleteObjectLocator, found at vftable[-1]
#define LOCATOR_OFFSET 4   // of this vftable in the complete object
#define LOCATOR_CONSTRUCTOR_DISPLACEMENT 8   // cdOffset
#define LOCATOR_TYPE 12   // rva of the complete object's TypeDescriptor
#define LOCATOR_HIERARCHY 16   // rva of its ClassHierarchyDescriptor
#define LOCATOR_SELF 20   // the locator's own rva, which gives the image base
// ClassHierarchyDescriptor
#define HIERARCHY_BASE_COUNT 8
#define HIERARCHY_BASE_ARRAY 12   // rva of the BaseClassDescriptor rvas
// BaseClassDescriptor
#define BASE_CLASS_TYPE 0
#define BASE_CLASS_PMD 8   // where the base is in the complete object
// PMD
#define PMD_MEMBER_DISPLACEMENT 0
#define PMD_VBTABLE_POINTER 4
#define PMD_VBTABLE_DISPLACEMENT 8

// ThrowInfo, CatchableTypeArray and CatchableType (see cxxeh.c)
#define THROW_INFO_CATCHABLE_TYPES 12
#define CATCHABLE_TYPES_COUNT 0
#define CATCHABLE_TYPES_FIRST 4
#define CATCHABLE_TYPE 4

VC(memcpy) {
    memcpy(PTR(A0), PTR(A1), A2);
    RET(A0);
}
VC(memmove) {
    memmove(PTR(A0), PTR(A1), A2);
    RET(A0);
}
VC(memset) {
    memset(PTR(A0), (int)A1, A2);
    RET(A0);
}
VC(memcmp) {
    RET((uint32_t)memcmp(PTR(A0), PTR(A1), A2));
}
VC(memchr) {
    RET(G(memchr(PTR(A0), (int)A1, A2)));
}
VC(strchr) {
    RET(G(strchr(PTR(A0), (int)A1)));
}
VC(strrchr) {
    RET(G(strrchr(PTR(A0), (int)A1)));
}
VC(strstr) {
    RET(G(strstr(PTR(A0), PTR(A1))));
}
VC(wcschr) {
    const uint16_t *cursor = PTR(A0);
    uint16_t ch = (uint16_t)A1;
    for (;; cursor++) {
        if (*cursor == ch) {
            RET(G(cursor));
            return;
        }
        if (!*cursor)
            break;
    }
    RET(0);
}
VC(wcsrchr) {
    const uint16_t *cursor = PTR(A0);
    const uint16_t *last = NULL;
    uint16_t ch = (uint16_t)A1;
    for (;; cursor++) {
        if (*cursor == ch)
            last = cursor;
        if (!*cursor)
            break;
    }
    RET(G(last));
}
VC(wcsstr) {
    const uint16_t *haystack = PTR(A0);
    const uint16_t *needle = PTR(A1);
    if (!*needle) {
        RET(A0);
        return;
    }
    for (; *haystack; haystack++) {
        size_t k = 0;
        while (needle[k] && haystack[k] == needle[k])
            k++;
        if (!needle[k]) {
            RET(G(haystack));
            return;
        }
    }
    RET(0);
}

// longjmp(buf, value): back to the matching setjmp site; __intrinsic_setjmp itself never runs as a call
VC(longjmp) {
    rt_longjmp(c, A0, (uint32_t)A1);
}
VC(__intrinsic_setjmp) {
    rt_log("[vcruntime] setjmp called outside a translated setjmp site\n");
    RET(0);
}

VC(_purecall) {
    rt_log("[vcruntime] pure virtual function call\n");
    rt_backtrace(c);
    abort();
}
VC(__std_terminate) {
    rt_log("[vcruntime] std::terminate\n");
    rt_backtrace(c);
    abort();
}

// std::exception keeps its message in __std_exception_data { const char *what; bool do_free; }
VC(__std_exception_copy) {   // (from, to)
    const char *what = PTR(rd64(A0 + EXCEPTION_DATA_WHAT));
    int do_free = rd8(A0 + EXCEPTION_DATA_DO_FREE);
    if (do_free && what) {
        wr64(A1 + EXCEPTION_DATA_WHAT, G(strdup(what)));
        wr8(A1 + EXCEPTION_DATA_DO_FREE, 1);
    } else {
        wr64(A1 + EXCEPTION_DATA_WHAT, G(what));
        wr8(A1 + EXCEPTION_DATA_DO_FREE, 0);
    }
}
VC(__std_exception_destroy) {
    if (rd8(A0 + EXCEPTION_DATA_DO_FREE))
        free(PTR(rd64(A0 + EXCEPTION_DATA_WHAT)));
    wr64(A0 + EXCEPTION_DATA_WHAT, 0);
    wr8(A0 + EXCEPTION_DATA_DO_FREE, 0);
}

static const char *ti_name(uint64_t type_info) {
    return PTR(type_info + TYPE_INFO_NAME);
}
VC(__std_type_info_compare) {
    if (A0 == A1) {
        RET(0);
        return;
    }
    RET((uint32_t)strcmp(ti_name(A0) + 1, ti_name(A1) + 1));
}
VC(__std_type_info_name) {
    RET(G(ti_name(A0)));
}
VC(__std_type_info_hash) {   // FNV-1a over the decorated name, as the CRT does
    uint64_t hash = FNV1A_OFFSET_BASIS;
    for (const unsigned char *name = (const unsigned char *)ti_name(A0) + 1; *name; name++) {
        hash ^= *name;
        hash *= FNV1A_PRIME;
    }
    RET(hash);
}

// ---------------- dynamic_cast ----------------
static int same_type(uint64_t a, uint64_t b) {
    return a == b || !strcmp(ti_name(a), ti_name(b));
}
// where a PMD puts a base class in obj
static int64_t pmd_offset(uint64_t obj, uint64_t pmd) {
    int32_t member_displacement = (int32_t)rd32(pmd + PMD_MEMBER_DISPLACEMENT);
    int32_t vbtable_pointer = (int32_t)rd32(pmd + PMD_VBTABLE_POINTER);
    int32_t vbtable_displacement = (int32_t)rd32(pmd + PMD_VBTABLE_DISPLACEMENT);
    int64_t offset = member_displacement;
    if (vbtable_pointer >= 0) {
        uint64_t vbtable = rd64(obj + vbtable_pointer);
        offset += vbtable_pointer + (int32_t)rd32(vbtable + vbtable_displacement);
    }
    return offset;
}
// __RTDynamicCast(inptr, VfDelta, SrcType, TargetType, isReference)
VC(__RTDynamicCast) {
    uint64_t in = A0;
    uint64_t target = A3;
    int is_reference = (int)AN(4);
    if (!in) {
        RET(0);
        return;
    }
    uint64_t locator = rd64(rd64(in) - 8);
    uint32_t offset = rd32(locator + LOCATOR_OFFSET);
    uint32_t constructor_displacement = rd32(locator + LOCATOR_CONSTRUCTOR_DISPLACEMENT);
    uint64_t base = locator - rd32(locator + LOCATOR_SELF);
    uint64_t complete = in - offset;
    if (constructor_displacement) {
        static int logged;
        if (!logged++)
            rt_log("[vcruntime] dynamic_cast through a virtual base (cdOffset %u)\n", constructor_displacement);
        complete -= (int32_t)rd32(in - constructor_displacement);
    }
    uint64_t hierarchy = base + rd32(locator + LOCATOR_HIERARCHY);
    uint32_t base_count = rd32(hierarchy + HIERARCHY_BASE_COUNT);
    uint64_t base_array = base + rd32(hierarchy + HIERARCHY_BASE_ARRAY);
    for (uint32_t k = 0; k < base_count; k++) {
        uint64_t base_class = base + rd32(base_array + 4 * k);
        if (same_type(base + rd32(base_class + BASE_CLASS_TYPE), target)) {
            RET(complete + (uint64_t)pmd_offset(complete, base_class + BASE_CLASS_PMD));
            return;
        }
    }
    if (is_reference) {
        rt_log("[vcruntime] dynamic_cast to %s: std::bad_cast\n", ti_name(target));
        rt_backtrace(c);
        abort();
    }
    RET(0);
}
// __RTtypeid(obj): the type_info of the object's most-derived type
VC(__RTtypeid) {
    if (!A0) {
        rt_log("[vcruntime] typeid of a null pointer\n");
        rt_backtrace(c);
        abort();
    }
    uint64_t locator = rd64(rd64(A0) - 8);
    RET(locator - rd32(locator + LOCATOR_SELF) + rd32(locator + LOCATOR_TYPE));
}
// __RTCastToVoid(obj): the complete object
VC(__RTCastToVoid) {
    if (!A0) {
        RET(0);
        return;
    }
    uint64_t locator = rd64(rd64(A0) - 8);
    RET(A0 - rd32(locator + LOCATOR_OFFSET));
}

// ---------------- C++ exceptions ----------------
// _CxxThrowException(object, ThrowInfo *)
VC(_CxxThrowException) {
    const char *name = "?";
    uint64_t throw_info = A1;
    if (throw_info) {
        const GModule *module = rt_module_at(throw_info);
        uint64_t base = module ? module->base : gimage_base;
        uint64_t catchable_types = base + rd32(throw_info + THROW_INFO_CATCHABLE_TYPES);
        if (rd32(catchable_types + CATCHABLE_TYPES_COUNT)) {
            uint64_t first = base + rd32(catchable_types + CATCHABLE_TYPES_FIRST);
            name = ti_name(base + rd32(first + CATCHABLE_TYPE));
        }
    }
    rt_cxx_throw(c, A0, A1);   // returns only when no catch takes it
    rt_log("[vcruntime] C++ exception thrown: %s\n", name);
    // its message, when the object holds one: std::exception keeps a pointer after the vftable, others inline text
    if (A0) {
        const char *candidates[2] = { PTR(A0 + 8), NULL };
        uint64_t pointer = rd64(A0 + 8);
        if (pointer > 0x10000 && pointer >> 47 == 0)   // looks like a user-space address
            candidates[1] = PTR(pointer);
        for (int k = 0; k < 2; k++) {
            const unsigned char *text = (const unsigned char *)candidates[k];
            if (!text)
                continue;
            int printable = 0;
            while (printable < 512 && text[printable] >= 0x20 && text[printable] < 0x7f)
                printable++;
            if (printable >= 4 && (!text[printable] || printable == 512)) {
                rt_log("[vcruntime]   \"%.*s\"\n", printable, text);
                break;
            }
        }
    }
    rt_backtrace(c);
    abort();
}
// The language-specific handlers named in unwind data: only reached by exception dispatch, which never continues
VC(__CxxFrameHandler3) {   // ExceptionContinueSearch
    RET(1);
}
VC(__CxxFrameHandler4) {
    RET(1);
}
VC(__C_specific_handler) {
    RET(1);
}
