// libstdc++ / C++ ABI shims for the guest (i386 Itanium ABI layouts, 32-bit pointers).
#include "rt.h"
#include "tables.h"
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>

#define RET(v) (c->eax = (uint32_t)(v))

// ---------- static-init guards, atexit, pure virtual ----------
static pthread_mutex_t guard_lock = PTHREAD_MUTEX_INITIALIZER;
void I____cxa_guard_acquire(CPU *c) {
    pthread_mutex_lock(&guard_lock);
    if (rd8(ARG(0))) {
        pthread_mutex_unlock(&guard_lock);
        RET(0);
        return;
    }
    RET(1);   // caller runs the initializer, then calls release (lock held meanwhile)
}
void I____cxa_guard_release(CPU *c) {
    wr8(ARG(0), 1);
    pthread_mutex_unlock(&guard_lock);
}
void I____cxa_guard_abort(CPU *c) {
    pthread_mutex_unlock(&guard_lock);
}
void I____cxa_atexit(CPU *c) {   // static destructors are not run at exit
    RET(0);
}
void I____cxa_pure_virtual(CPU *c) {
    fprintf(stderr, "[rt] pure virtual call\n");
    abort();
}

extern char *__cxa_demangle(const char *, char *, size_t *, int *);
void I____cxa_demangle(CPU *c) {   // (mangled, buf, len*, status*) -> malloc'd guest string
    int status = 0;
    char *demangled = __cxa_demangle((const char *)G2H(ARG(0)), NULL, NULL, &status);
    if (ARG(3))
        wr32(ARG(3), (uint32_t)status);
    if (!demangled) {
        RET(0);
        return;
    }
    {   // reproduce GCC 4.2 (libiberty) formatting: nested template closers are written "> >"
        size_t length = strlen(demangled);
        size_t out_length = 0;
        char *spaced = malloc(2 * length + 1);
        for (size_t i = 0; i < length; i++) {
            spaced[out_length++] = demangled[i];
            if (demangled[i] == '>' && demangled[i + 1] == '>')
                spaced[out_length++] = ' ';
        }
        spaced[out_length] = 0;
        free(demangled);
        demangled = spaced;
    }
    // RT32_TRACE_DEMANGLE=1: log each name the game demangles
    if (getenv("RT32_TRACE_DEMANGLE"))
        fprintf(stderr, "[demangle] %s\n", demangled);
    uint32_t size = (uint32_t)strlen(demangled) + 1;
    uint32_t guest_buf;
    if (ARG(1) && ARG(2) && rd32(ARG(2)) >= size)
        guest_buf = ARG(1);
    else {
        if (ARG(1))
            gfree(ARG(1));
        guest_buf = gmalloc(size);
    }
    memcpy(M + guest_buf, demangled, size);
    if (ARG(2))
        wr32(ARG(2), size);
    free(demangled);
    RET(guest_buf);
}

static void die(const char *what, CPU *c) {
    fprintf(stderr, "[rt] C++ %s: %s\n", what, ARG(0) ? (char *)G2H(ARG(0)) : "");
    abort();
}
void I___ZSt17__throw_bad_allocv(CPU *c) {
    die("bad_alloc", c);
}
void I___ZSt19__throw_logic_errorPKc(CPU *c) {
    die("logic_error", c);
}
void I___ZSt20__throw_length_errorPKc(CPU *c) {
    die("length_error", c);
}
void I___ZSt20__throw_out_of_rangePKc(CPU *c) {
    die("out_of_range", c);
}

// ---------- std::list node base: {next, prev} ----------
#define LIST_NEXT(n) rd32((n))
#define LIST_PREV(n) rd32((n) + 4)
#define SET_LIST_NEXT(n, v) wr32((n), (v))
#define SET_LIST_PREV(n, v) wr32((n) + 4, (v))
static int trace_list = -1;
// RT32_TRACE_LIST=1: log the std::list operations the runtime does for the game
#define TRACE_LIST(...)                                                                                                \
    do {                                                                                                               \
        if (trace_list < 0)                                                                                            \
            trace_list = getenv("RT32_TRACE_LIST") != NULL;                                                            \
        if (trace_list)                                                                                                \
            fprintf(stderr, __VA_ARGS__);                                                                              \
    } while (0)
void I___ZNSt15_List_node_base4hookEPS_(CPU *c) {   // this->hook(pos): insert this before pos
    uint32_t self = ARG(0);
    uint32_t pos = ARG(1);
    TRACE_LIST("[list] hook node %08x before %08x (from %s)\n", self, pos, rt_func_name(rd32(c->esp)));
    SET_LIST_NEXT(self, pos);
    SET_LIST_PREV(self, LIST_PREV(pos));
    SET_LIST_NEXT(LIST_PREV(pos), self);
    SET_LIST_PREV(pos, self);
}
void I___ZNSt15_List_node_base6unhookEv(CPU *c) {
    uint32_t self = ARG(0);
    uint32_t next = LIST_NEXT(self);
    uint32_t prev = LIST_PREV(self);
    TRACE_LIST("[list] unhook node %08x (n=%08x p=%08x) (from %s)\n", self, next, prev, rt_func_name(rd32(c->esp)));
    SET_LIST_NEXT(prev, next);
    SET_LIST_PREV(next, prev);
}
void I___ZNSt15_List_node_base8transferEPS_S0_(CPU *c) {   // this->transfer(first, last): move [first,last) before this
    uint32_t self = ARG(0);
    uint32_t first = ARG(1);
    uint32_t last = ARG(2);
    if (self == last)
        return;
    SET_LIST_NEXT(LIST_PREV(last), self);
    SET_LIST_NEXT(LIST_PREV(first), last);
    SET_LIST_NEXT(LIST_PREV(self), first);
    uint32_t tmp = LIST_PREV(self);
    SET_LIST_PREV(self, LIST_PREV(last));
    SET_LIST_PREV(last, LIST_PREV(first));
    SET_LIST_PREV(first, tmp);
}

// ---------- red-black tree (std::_Rb_tree_node_base: color, parent, left, right) ----------
enum { RED = 0, BLACK = 1 };
#define RB_COLOR(n) rd32(n)
#define RB_PARENT(n) rd32((n) + 4)
#define RB_LEFT(n) rd32((n) + 8)
#define RB_RIGHT(n) rd32((n) + 12)
#define SET_RB_COLOR(n, v) wr32((n), (v))
#define SET_RB_PARENT(n, v) wr32((n) + 4, (v))
#define SET_RB_LEFT(n, v) wr32((n) + 8, (v))
#define SET_RB_RIGHT(n, v) wr32((n) + 12, (v))

static uint32_t rb_inc(uint32_t x) {
    if (RB_RIGHT(x)) {
        x = RB_RIGHT(x);
        while (RB_LEFT(x))
            x = RB_LEFT(x);
        return x;
    }
    uint32_t y = RB_PARENT(x);
    while (x == RB_RIGHT(y)) {
        x = y;
        y = RB_PARENT(y);
    }
    if (RB_RIGHT(x) != y)
        x = y;
    return x;
}
static uint32_t rb_dec(uint32_t x) {
    if (RB_COLOR(x) == RED && RB_PARENT(RB_PARENT(x)) == x)
        return RB_RIGHT(x);   // header -> rightmost
    if (RB_LEFT(x)) {
        uint32_t y = RB_LEFT(x);
        while (RB_RIGHT(y))
            y = RB_RIGHT(y);
        return y;
    }
    uint32_t y = RB_PARENT(x);
    while (x == RB_LEFT(y)) {
        x = y;
        y = RB_PARENT(y);
    }
    return y;
}
void I___ZSt18_Rb_tree_incrementPSt18_Rb_tree_node_base(CPU *c) {
    RET(rb_inc(ARG(0)));
}
void I___ZSt18_Rb_tree_incrementPKSt18_Rb_tree_node_base(CPU *c) {
    RET(rb_inc(ARG(0)));
}
void I___ZSt18_Rb_tree_decrementPSt18_Rb_tree_node_base(CPU *c) {
    RET(rb_dec(ARG(0)));
}
void I___ZSt18_Rb_tree_decrementPKSt18_Rb_tree_node_base(CPU *c) {
    RET(rb_dec(ARG(0)));
}

static void rot_left(uint32_t x, uint32_t root_slot) {
    uint32_t y = RB_RIGHT(x);
    SET_RB_RIGHT(x, RB_LEFT(y));
    if (RB_LEFT(y))
        SET_RB_PARENT(RB_LEFT(y), x);
    SET_RB_PARENT(y, RB_PARENT(x));
    if (x == rd32(root_slot))
        wr32(root_slot, y);
    else if (x == RB_LEFT(RB_PARENT(x)))
        SET_RB_LEFT(RB_PARENT(x), y);
    else
        SET_RB_RIGHT(RB_PARENT(x), y);
    SET_RB_LEFT(y, x);
    SET_RB_PARENT(x, y);
}
static void rot_right(uint32_t x, uint32_t root_slot) {
    uint32_t y = RB_LEFT(x);
    SET_RB_LEFT(x, RB_RIGHT(y));
    if (RB_RIGHT(y))
        SET_RB_PARENT(RB_RIGHT(y), x);
    SET_RB_PARENT(y, RB_PARENT(x));
    if (x == rd32(root_slot))
        wr32(root_slot, y);
    else if (x == RB_RIGHT(RB_PARENT(x)))
        SET_RB_RIGHT(RB_PARENT(x), y);
    else
        SET_RB_LEFT(RB_PARENT(x), y);
    SET_RB_RIGHT(y, x);
    SET_RB_PARENT(x, y);
}

// (bool insert_left, node *x, node *p, node &header)
void I___ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_(CPU *c) {
    int left = ARG(0) & 0xFF;
    uint32_t x = ARG(1);
    uint32_t parent = ARG(2);
    uint32_t header = ARG(3);
    uint32_t root_slot = header + 4;   // header.parent is the root
    SET_RB_PARENT(x, parent);
    SET_RB_LEFT(x, 0);
    SET_RB_RIGHT(x, 0);
    SET_RB_COLOR(x, RED);
    if (left) {
        SET_RB_LEFT(parent, x);
        if (parent == header) {
            SET_RB_PARENT(header, x);
            SET_RB_RIGHT(header, x);
        } else if (parent == RB_LEFT(header))
            SET_RB_LEFT(header, x);
    } else {
        SET_RB_RIGHT(parent, x);
        if (parent == RB_RIGHT(header))
            SET_RB_RIGHT(header, x);
    }
    while (x != rd32(root_slot) && RB_COLOR(RB_PARENT(x)) == RED) {
        uint32_t x_grandparent = RB_PARENT(RB_PARENT(x));
        if (RB_PARENT(x) == RB_LEFT(x_grandparent)) {
            uint32_t y = RB_RIGHT(x_grandparent);
            if (y && RB_COLOR(y) == RED) {
                SET_RB_COLOR(RB_PARENT(x), BLACK);
                SET_RB_COLOR(y, BLACK);
                SET_RB_COLOR(x_grandparent, RED);
                x = x_grandparent;
            } else {
                if (x == RB_RIGHT(RB_PARENT(x))) {
                    x = RB_PARENT(x);
                    rot_left(x, root_slot);
                }
                SET_RB_COLOR(RB_PARENT(x), BLACK);
                SET_RB_COLOR(x_grandparent, RED);
                rot_right(x_grandparent, root_slot);
            }
        } else {
            uint32_t y = RB_LEFT(x_grandparent);
            if (y && RB_COLOR(y) == RED) {
                SET_RB_COLOR(RB_PARENT(x), BLACK);
                SET_RB_COLOR(y, BLACK);
                SET_RB_COLOR(x_grandparent, RED);
                x = x_grandparent;
            } else {
                if (x == RB_LEFT(RB_PARENT(x))) {
                    x = RB_PARENT(x);
                    rot_right(x, root_slot);
                }
                SET_RB_COLOR(RB_PARENT(x), BLACK);
                SET_RB_COLOR(x_grandparent, RED);
                rot_left(x_grandparent, root_slot);
            }
        }
    }
    SET_RB_COLOR(rd32(root_slot), BLACK);
}

// (node *z, node &header) -> node to free
void I___ZSt28_Rb_tree_rebalance_for_erasePSt18_Rb_tree_node_baseRS_(CPU *c) {
    uint32_t z = ARG(0);
    uint32_t header = ARG(1);
    uint32_t root_slot = header + 4;
    uint32_t leftmost_slot = header + 8;
    uint32_t rightmost_slot = header + 12;
    uint32_t y = z;
    uint32_t x = 0;
    uint32_t x_parent = 0;
    if (!RB_LEFT(y))
        x = RB_RIGHT(y);
    else if (!RB_RIGHT(y))
        x = RB_LEFT(y);
    else {
        y = RB_RIGHT(y);
        while (RB_LEFT(y))
            y = RB_LEFT(y);
        x = RB_RIGHT(y);
    }
    if (y != z) {   // relink y in place of z
        SET_RB_PARENT(RB_LEFT(z), y);
        SET_RB_LEFT(y, RB_LEFT(z));
        if (y != RB_RIGHT(z)) {
            x_parent = RB_PARENT(y);
            if (x)
                SET_RB_PARENT(x, RB_PARENT(y));
            SET_RB_LEFT(RB_PARENT(y), x);
            SET_RB_RIGHT(y, RB_RIGHT(z));
            SET_RB_PARENT(RB_RIGHT(z), y);
        } else
            x_parent = y;
        if (rd32(root_slot) == z)
            wr32(root_slot, y);
        else if (RB_LEFT(RB_PARENT(z)) == z)
            SET_RB_LEFT(RB_PARENT(z), y);
        else
            SET_RB_RIGHT(RB_PARENT(z), y);
        SET_RB_PARENT(y, RB_PARENT(z));
        uint32_t color = RB_COLOR(y);
        SET_RB_COLOR(y, RB_COLOR(z));
        SET_RB_COLOR(z, color);
        y = z;
    } else {
        x_parent = RB_PARENT(y);
        if (x)
            SET_RB_PARENT(x, RB_PARENT(y));
        if (rd32(root_slot) == z)
            wr32(root_slot, x);
        else if (RB_LEFT(RB_PARENT(z)) == z)
            SET_RB_LEFT(RB_PARENT(z), x);
        else
            SET_RB_RIGHT(RB_PARENT(z), x);
        if (rd32(leftmost_slot) == z) {
            if (!RB_RIGHT(z))
                wr32(leftmost_slot, RB_PARENT(z));
            else {
                uint32_t leftmost = x;
                while (RB_LEFT(leftmost))
                    leftmost = RB_LEFT(leftmost);
                wr32(leftmost_slot, leftmost);
            }
        }
        if (rd32(rightmost_slot) == z) {
            if (!RB_LEFT(z))
                wr32(rightmost_slot, RB_PARENT(z));
            else {
                uint32_t rightmost = x;
                while (RB_RIGHT(rightmost))
                    rightmost = RB_RIGHT(rightmost);
                wr32(rightmost_slot, rightmost);
            }
        }
    }
    if (RB_COLOR(y) != RED) {
        while (x != rd32(root_slot) && (!x || RB_COLOR(x) == BLACK)) {
            if (x == RB_LEFT(x_parent)) {
                uint32_t w = RB_RIGHT(x_parent);
                if (RB_COLOR(w) == RED) {
                    SET_RB_COLOR(w, BLACK);
                    SET_RB_COLOR(x_parent, RED);
                    rot_left(x_parent, root_slot);
                    w = RB_RIGHT(x_parent);
                }
                if ((!RB_LEFT(w) || RB_COLOR(RB_LEFT(w)) == BLACK) &&
                    (!RB_RIGHT(w) || RB_COLOR(RB_RIGHT(w)) == BLACK)) {
                    SET_RB_COLOR(w, RED);
                    x = x_parent;
                    x_parent = RB_PARENT(x_parent);
                } else {
                    if (!RB_RIGHT(w) || RB_COLOR(RB_RIGHT(w)) == BLACK) {
                        SET_RB_COLOR(RB_LEFT(w), BLACK);
                        SET_RB_COLOR(w, RED);
                        rot_right(w, root_slot);
                        w = RB_RIGHT(x_parent);
                    }
                    SET_RB_COLOR(w, RB_COLOR(x_parent));
                    SET_RB_COLOR(x_parent, BLACK);
                    if (RB_RIGHT(w))
                        SET_RB_COLOR(RB_RIGHT(w), BLACK);
                    rot_left(x_parent, root_slot);
                    break;
                }
            } else {
                uint32_t w = RB_LEFT(x_parent);
                if (RB_COLOR(w) == RED) {
                    SET_RB_COLOR(w, BLACK);
                    SET_RB_COLOR(x_parent, RED);
                    rot_right(x_parent, root_slot);
                    w = RB_LEFT(x_parent);
                }
                if ((!RB_RIGHT(w) || RB_COLOR(RB_RIGHT(w)) == BLACK) &&
                    (!RB_LEFT(w) || RB_COLOR(RB_LEFT(w)) == BLACK)) {
                    SET_RB_COLOR(w, RED);
                    x = x_parent;
                    x_parent = RB_PARENT(x_parent);
                } else {
                    if (!RB_LEFT(w) || RB_COLOR(RB_LEFT(w)) == BLACK) {
                        SET_RB_COLOR(RB_RIGHT(w), BLACK);
                        SET_RB_COLOR(w, RED);
                        rot_left(w, root_slot);
                        w = RB_LEFT(x_parent);
                    }
                    SET_RB_COLOR(w, RB_COLOR(x_parent));
                    SET_RB_COLOR(x_parent, BLACK);
                    if (RB_LEFT(w))
                        SET_RB_COLOR(RB_LEFT(w), BLACK);
                    rot_right(x_parent, root_slot);
                    break;
                }
            }
        }
        if (x)
            SET_RB_COLOR(x, BLACK);
    }
    RET(y);
}

// ---------- RTTI / __dynamic_cast (Itanium ABI, i386) ----------
// type_info: {vptr, name}; __si: +base; __vmi: +flags, count, {base, offset_flags}[]
enum { TI_CLASS, TI_SI, TI_VMI, TI_OTHER };
static int ti_kind(uint32_t ti) {
    static uint32_t class_vtable;
    static uint32_t si_vtable;
    static uint32_t vmi_vtable;
    if (!class_vtable) {
        class_vtable = rt_import_addr("__ZTVN10__cxxabiv117__class_type_infoE") + 8;
        si_vtable = rt_import_addr("__ZTVN10__cxxabiv120__si_class_type_infoE") + 8;
        vmi_vtable = rt_import_addr("__ZTVN10__cxxabiv121__vmi_class_type_infoE") + 8;
    }
    uint32_t vtable = rd32(ti);
    return vtable == class_vtable ? TI_CLASS : vtable == si_vtable ? TI_SI : vtable == vmi_vtable ? TI_VMI : TI_OTHER;
}
// std::type_info and its subclasses (i386 Itanium ABI)
#define TI_NAME 4
#define SI_BASE 8   // __si_class_type_info
#define VMI_COUNT 12   // __vmi_class_type_info: flags +8, base count +12, then { base, offset_flags } pairs
#define VMI_BASES 16
#define VMI_BASE_OFFSET_FLAGS 20
#define VMI_BASE_SIZE 8
#define BASE_VIRTUAL 1   // __virtual_mask
#define BASE_PUBLIC 2   // __public_mask
#define BASE_OFFSET_SHIFT 8
// before a vtable's address point: vbase offset -12 (classes with virtual bases), offset to top -8, typeinfo -4
#define VT_VBASE_OFFSET (-12)
#define VT_OFFSET_TO_TOP (-8)
#define VT_TYPEINFO (-4)
static int ti_eq(uint32_t a, uint32_t b) {
    if (a == b)
        return 1;
    return a && b && !strcmp((char *)G2H(rd32(a + TI_NAME)), (char *)G2H(rd32(b + TI_NAME)));
}
// find a public subobject of type dst inside the (sub)object of type `ti` at guest address obj
static uint32_t find_base(uint32_t ti, uint32_t obj, uint32_t dst, int *found) {
    if (ti_eq(ti, dst)) {
        (*found)++;
        return obj;
    }
    int kind = ti_kind(ti);
    if (kind == TI_SI)
        return find_base(rd32(ti + SI_BASE), obj, dst, found);
    if (kind != TI_VMI)
        return 0;
    uint32_t count = rd32(ti + VMI_COUNT);
    uint32_t result = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t base = rd32(ti + VMI_BASES + VMI_BASE_SIZE * i);
        int32_t offset_flags = (int32_t)rd32(ti + VMI_BASE_OFFSET_FLAGS + VMI_BASE_SIZE * i);
        if (!(offset_flags & BASE_PUBLIC))
            continue;
        int32_t offset = offset_flags >> BASE_OFFSET_SHIFT;
        uint32_t sub = (offset_flags & BASE_VIRTUAL) ? obj + (uint32_t)(int32_t)rd32(rd32(obj) + (uint32_t)offset)
                                                     : obj + (uint32_t)offset;
        uint32_t match = find_base(base, sub, dst, found);
        if (match && !result)
            result = match;
    }
    return result;
}
// (const void *src, const __class_type_info *src_type, const __class_type_info *dst_type, ptrdiff_t hint)
void I____dynamic_cast(CPU *c) {
    uint32_t src = ARG(0);
    uint32_t dst_type = ARG(2);
    if (!src) {
        RET(0);
        return;
    }
    uint32_t vtable = rd32(src);
    int32_t to_top = (int32_t)rd32(vtable + VT_OFFSET_TO_TOP);
    uint32_t whole_type = rd32(vtable + VT_TYPEINFO);
    uint32_t whole = src + (uint32_t)to_top;
    int found = 0;
    uint32_t result = find_base(whole_type, whole, dst_type, &found);
    RET(found >= 1 ? result : 0);
}

// ---------- minimal iostream (GCC 4.2 libstdc++, i386 layouts) ----------
// ios_base: vptr 0, precision 4, width 8, flags 12, exceptions 16, state 20, callbacks 24,
//           word_zero 28, local_word[8] 36, word_size 100, word 104, locale 108  (112 bytes)
// basic_ios: tie 112, fill 116, fill_init 117, streambuf 120, ctype 124, num_put 128, num_get 132
// basic_streambuf vtable: 0 D1, 1 D0, 2 imbue, 3 setbuf, 4 seekoff, 5 seekpos, 6 sync, 7 showmanyc,
//                         8 xsgetn, 9 underflow, 10 uflow, 11 pbackfail, 12 xsputn, 13 overflow
// streambuf fields: in_beg 4, in_cur 8, in_end 12, out_beg 16, out_cur 20, out_end 24
#define IOS_PRECISION 4
#define IOS_WIDTH 8
#define IOS_FLAGS 12
#define IOS_EXCEPTIONS 16
#define IOS_STATE 20
#define IOS_LOCAL_WORD 36
#define IOS_WORD_SIZE 100
#define IOS_WORD 104
#define IOS_TIE 112
#define IOS_FILL 116
#define IOS_FILL_INIT 117
#define IOS_STREAMBUF 120
#define IOS_BADBIT 1
#define IOS_DEC 0x0002
#define IOS_SKIPWS 0x1000
#define SB_OUT_BEGIN 16
#define SB_OUT_CUR 20
#define SB_OUT_END 24
#define SB_SYNC 6
#define SB_XSPUTN 12
#define SB_OVERFLOW 13
static uint32_t ios_of(uint32_t os) {
    uint32_t vtable = rd32(os);
    return os + (uint32_t)(int32_t)rd32(vtable + VT_VBASE_OFFSET);
}
static void sb_write(CPU *c, uint32_t sb, const char *text, uint32_t length) {
    if (!sb || !length)
        return;
    uint32_t tmp = gmalloc(length + 1);
    MC(tmp, length + 1);
    memcpy(M + tmp, text, length);
    wr8(tmp + length, 0);
    uint32_t args[3] = { sb, tmp, length };
    guest_call(c, rd32(rd32(sb) + SB_XSPUTN * 4), 3, args);
    gfree(tmp);
}
#define IOS_UNITBUF 0x2000u   // libstdc++ ios_base::unitbuf (1 << 13)
static void os_write(CPU *c, uint32_t os, const char *text, uint32_t length) {
    uint32_t ios = ios_of(os);
    uint32_t sb = rd32(ios + IOS_STREAMBUF);
    if (!sb) {
        wr32(ios + IOS_STATE, rd32(ios + IOS_STATE) | IOS_BADBIT);
        return;
    }
    sb_write(c, sb, text, length);
    // ostream::sentry destructor: with unitbuf set, flush (pubsync -> virtual sync) after every insertion
    if (rd32(ios + IOS_FLAGS) & IOS_UNITBUF) {
        uint32_t args[1] = { sb };
        if ((int32_t)guest_call(c, rd32(rd32(sb) + SB_SYNC * 4), 1, args) == -1)
            wr32(ios + IOS_STATE, rd32(ios + IOS_STATE) | IOS_BADBIT);
    }
}
void I___ZNSt8ios_baseC2Ev(CPU *c) {
    uint32_t ios = ARG(0);
    memset(M + ios + IOS_PRECISION, 0, 108);
    wr32(ios + IOS_WORD_SIZE, 8);
    wr32(ios + IOS_WORD, ios + IOS_LOCAL_WORD);
}
void I___ZNSt6localeC1Ev(CPU *c) {
    static uint32_t impl;
    if (!impl) {
        impl = gmalloc(64);
        memset(M + impl, 0, 64);
    }
    wr32(ARG(0), impl);
}
void I___ZNSt9basic_iosIcSt11char_traitsIcEE4initEPSt15basic_streambufIcS1_E(CPU *c) {
    uint32_t ios = ARG(0);
    uint32_t sb = ARG(1);
    wr32(ios + IOS_PRECISION, 6);
    wr32(ios + IOS_WIDTH, 0);
    wr32(ios + IOS_FLAGS, IOS_SKIPWS | IOS_DEC);
    wr32(ios + IOS_EXCEPTIONS, 0);
    wr32(ios + IOS_STATE, sb ? 0 : IOS_BADBIT);
    wr32(ios + IOS_TIE, 0);
    wr8(ios + IOS_FILL, ' ');
    wr8(ios + IOS_FILL_INIT, 1);
    wr32(ios + IOS_STREAMBUF, sb);
}
void I___ZNSt9basic_iosIcSt11char_traitsIcEED2Ev(CPU *c) {
    (void)c;
}
void I___ZNSoD0Ev(CPU *c) {
    (void)c;
}
void I___ZNSoD1Ev(CPU *c) {
    (void)c;
}
void I___ZNSoD2Ev(CPU *c) {
    (void)c;
}
void I___ZTv0_n12_NSoD0Ev(CPU *c) {
    (void)c;
}
void I___ZTv0_n12_NSoD1Ev(CPU *c) {
    (void)c;
}
void I___ZNSt15basic_streambufIcSt11char_traitsIcEED2Ev(CPU *c) {
    (void)c;
}
void I___ZSt16__ostream_insertIcSt11char_traitsIcEERSt13basic_ostreamIT_T0_ES6_PKS3_i(CPU *c) {
    os_write(c, ARG(0), (char *)G2H(ARG(1)), ARG(2));
    RET(ARG(0));
}
void I___ZStlsISt11char_traitsIcEERSt13basic_ostreamIcT_ES5_PKc(CPU *c) {
    const char *text = ARG(1) ? (char *)G2H(ARG(1)) : "(null)";
    os_write(c, ARG(0), text, (uint32_t)strlen(text));
    RET(ARG(0));
}
void I___ZNSolsEi(CPU *c) {
    char text[32];
    int length = snprintf(text, sizeof text, "%d", (int32_t)ARG(1));
    os_write(c, ARG(0), text, length);
    RET(ARG(0));
}
void I___ZNSo9_M_insertIlEERSoT_(CPU *c) {
    char text[32];
    int length = snprintf(text, sizeof text, "%d", (int32_t)ARG(1));
    os_write(c, ARG(0), text, length);
    RET(ARG(0));
}
void I___ZNSo9_M_insertImEERSoT_(CPU *c) {
    char text[32];
    int length = snprintf(text, sizeof text, "%u", ARG(1));
    os_write(c, ARG(0), text, length);
    RET(ARG(0));
}
void I___ZNSo9_M_insertIdEERSoT_(CPU *c) {
    int precision = (int)rd32(ios_of(ARG(0)) + IOS_PRECISION);
    char text[64];
    int length = snprintf(text, sizeof text, "%.*g", precision > 0 ? precision : 6, ARGD(1));
    os_write(c, ARG(0), text, length);
    RET(ARG(0));
}
// basic_streambuf defaults (used when a derived buffer does not override)
void I___ZNSt15basic_streambufIcSt11char_traitsIcEE5imbueERKSt6locale(CPU *c) {
    (void)c;
}
void I___ZNSt15basic_streambufIcSt11char_traitsIcEE6setbufEPci(CPU *c) {
    RET(ARG(0));
}
static void ret_fpos_minus1(CPU *c) {   // pos_type returned through hidden pointer (callee pops it)
    uint32_t result = ARG(0);
    memset(M + result, 0, 16);
    wr64(result, (uint64_t)-1);
    RET(result);
    c->esp += 4;
}
void I___ZNSt15basic_streambufIcSt11char_traitsIcEE7seekoffExSt12_Ios_SeekdirSt13_Ios_Openmode(CPU *c) {
    ret_fpos_minus1(c);
}
void I___ZNSt15basic_streambufIcSt11char_traitsIcEE7seekposESt4fposI11__mbstate_tESt13_Ios_Openmode(CPU *c) {
    ret_fpos_minus1(c);
}
void I___ZNSt15basic_streambufIcSt11char_traitsIcEE9showmanycEv(CPU *c) {
    RET(0);
}
void I___ZNSt15basic_streambufIcSt11char_traitsIcEE6xsgetnEPci(CPU *c) {
    RET(0);
}
void I___ZNSt15basic_streambufIcSt11char_traitsIcEE5uflowEv(CPU *c) {
    RET(-1);
}
void I___ZNSt15basic_streambufIcSt11char_traitsIcEE9pbackfailEi(CPU *c) {
    RET(-1);
}
void I___ZNSt15basic_streambufIcSt11char_traitsIcEE6xsputnEPKci(CPU *c) {   // default: fill put area, else overflow()
    uint32_t sb = ARG(0);
    uint32_t source = ARG(1);
    uint32_t count = ARG(2);
    uint32_t done = 0;
    // RT32_TRACE_SB=1: log std::streambuf::xsputn calls and the text they write
    if (getenv("RT32_TRACE_SB"))
        fprintf(stderr, "[sb] xsputn sb=%08x beg=%08x cur=%08x end=%08x n=%u \"%.*s\"\n", sb, rd32(sb + SB_OUT_BEGIN),
                rd32(sb + SB_OUT_CUR), rd32(sb + SB_OUT_END), count, (int)(count < 40 ? count : 40),
                (char *)G2H(source));
    while (done < count) {
        uint32_t cur = rd32(sb + SB_OUT_CUR);
        uint32_t end = rd32(sb + SB_OUT_END);
        if (cur < end) {
            uint32_t chunk = end - cur;
            if (chunk > count - done)
                chunk = count - done;
            MC(cur, chunk);
            memmove(M + cur, M + source + done, chunk);
            wr32(sb + SB_OUT_CUR, cur + chunk);
            done += chunk;
        } else {
            uint32_t args[2] = { sb, rd8(source + done) };
            if ((int32_t)guest_call(c, rd32(rd32(sb) + SB_OVERFLOW * 4), 2, args) == -1)
                break;
            done++;
        }
    }
    RET(done);
}
