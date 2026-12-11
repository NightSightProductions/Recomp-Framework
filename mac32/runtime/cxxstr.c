// libstdc++ (GCC 4.2, copy-on-write) std::string / std::wstring shims for the 32-bit guest.
// Layout: the object is one pointer to the character data; a 12-byte header precedes the data:
//   { uint32 length; uint32 capacity; int32 refcount; }   refcount <0 = leaked, 0 = unshared, >0 = shared.
// Strings are allocated and freed only here (gmalloc/gfree), so the game's inline code and these shims agree.
#include "rt.h"
#include "tables.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RET(v) (c->eax = (uint32_t)(v))
#define NPOS 0xFFFFFFFFu
#define REPSZ 12u
// the header's fields, as offsets back from the data pointer
#define REP_LENGTH (-12)
#define REP_CAPACITY (-8)
#define REP_REFCOUNT (-4)
#define HP(a) ((uint8_t *)(M + (a)))

static uint32_t empty_data(int width) {   // data pointer of the shared empty rep (header placeholder + 12)
    static uint32_t empty_by_width[2];
    int slot = (width == 1) ? 0 : 1;
    if (!empty_by_width[slot])
        empty_by_width[slot] = rt_import_addr(width == 1 ? "__ZNSs4_Rep20_S_empty_rep_storageE"
                                     : "__ZNSbIwSt11char_traitsIwESaIwEE4_Rep20_S_empty_rep_storageE") +
               REPSZ;
    return empty_by_width[slot];
}
static inline int is_empty(int width, uint32_t data) {
    return data == empty_data(width);
}
static inline uint32_t s_len(uint32_t data) {
    return rd32(data + REP_LENGTH);
}
static inline uint32_t s_cap(uint32_t data) {
    return rd32(data + REP_CAPACITY);
}
static inline int32_t s_ref(uint32_t data) {
    return (int32_t)rd32(data + REP_REFCOUNT);
}
static inline uint32_t char_at(int width, uint32_t a, uint32_t i) {
    return width == 1 ? rd8(a + i) : rd32(a + 4 * i);
}
static inline void put_char(int width, uint32_t a, uint32_t i, uint32_t value) {
    if (width == 1)
        wr8(a + i, (uint8_t)value);
    else
        wr32(a + 4 * i, value);
}

static void s_die(const char *message) {
    fprintf(stderr, "[rt] std::string: %s\n", message);
    abort();
}

static uint32_t s_create(int width, uint32_t cap, uint32_t oldcap) {
    uint32_t max = ((0xFFFFFFFFu - REPSZ) / width - 1) / 4;
    if (cap > max)
        s_die("length_error");
    if (cap > oldcap && cap < 2 * oldcap)
        cap = 2 * oldcap;
    uint32_t rep = gmalloc(REPSZ + (cap + 1) * width);
    if (!rep)
        s_die("out of memory");
    wr32(rep, 0);   // the header: length, capacity, refcount
    wr32(rep + 4, cap);
    wr32(rep + 8, 0);
    return rep + REPSZ;
}
static void s_set_len(int width, uint32_t data, uint32_t length) {   // length + "sharable" + terminator
    if (is_empty(width, data))
        return;
    wr32(data + REP_LENGTH, length);
    wr32(data + REP_REFCOUNT, 0);
    memset(HP(data + length * width), 0, width);
}
static void s_dispose(int width, uint32_t data) {
    if (is_empty(width, data))
        return;
    int32_t old_refcount = s_ref(data);
    wr32(data + REP_REFCOUNT, (uint32_t)(old_refcount - 1));
    if (old_refcount <= 0)
        gfree(data - REPSZ);
}
static uint32_t s_grab(int width, uint32_t data) {   // copy-construct: share unless leaked
    if (is_empty(width, data))
        return data;
    if (s_ref(data) < 0) {
        uint32_t length = s_len(data);
        uint32_t new_data = s_create(width, length, 0);
        memcpy(HP(new_data), HP(data), (size_t)length * width);
        s_set_len(width, new_data, length);
        return new_data;
    }
    wr32(data + REP_REFCOUNT, rd32(data + REP_REFCOUNT) + 1);
    return data;
}
static void s_mutate(int width, uint32_t self, uint32_t pos, uint32_t len1, uint32_t len2) {
    uint32_t data = rd32(self);
    uint32_t old_length = s_len(data);
    uint32_t new_length = old_length + len2 - len1;
    uint32_t tail_length = old_length - pos - len1;
    if (new_length > s_cap(data) || (!is_empty(width, data) && s_ref(data) > 0)) {
        uint32_t new_data = s_create(width, new_length, s_cap(data));
        if (pos)
            memcpy(HP(new_data), HP(data), (size_t)pos * width);
        if (tail_length)
            memcpy(HP(new_data + (pos + len2) * width), HP(data + (pos + len1) * width), (size_t)tail_length * width);
        s_dispose(width, data);
        wr32(self, new_data);
        data = new_data;
    } else if (tail_length && len1 != len2) {
        memmove(HP(data + (pos + len2) * width), HP(data + (pos + len1) * width), (size_t)tail_length * width);
    }
    s_set_len(width, data, new_length);
}
static void s_reserve(int width, uint32_t self, uint32_t requested) {
    uint32_t data = rd32(self);
    if (requested != s_cap(data) || (!is_empty(width, data) && s_ref(data) > 0)) {
        uint32_t len = s_len(data);
        if (requested < len)
            requested = len;
        uint32_t new_data = s_create(width, requested, s_cap(data));
        memcpy(HP(new_data), HP(data), (size_t)len * width);
        s_dispose(width, data);
        wr32(self, new_data);
        s_set_len(width, new_data, len);
    }
}
static void s_leak_hard(int width, uint32_t self) {
    uint32_t data = rd32(self);
    if (is_empty(width, data))
        return;
    if (s_ref(data) > 0) {
        s_mutate(width, self, 0, 0, 0);
        data = rd32(self);
    }
    wr32(data + REP_REFCOUNT, (uint32_t)-1);
}
static uint32_t s_strlen(int width, uint32_t source) {
    uint32_t length = 0;
    while (char_at(width, source, length))
        length++;
    return length;
}

// replace(pos, n1, s, n2): the source is copied first, so it may alias the string itself
static uint32_t s_replace_ptr(int width, uint32_t self, uint32_t pos, uint32_t n1, uint32_t source, uint32_t n2) {
    uint32_t size = s_len(rd32(self));
    if (pos > size)
        s_die("out_of_range");
    if (n1 > size - pos)
        n1 = size - pos;
    uint8_t *tmp = NULL;
    if (n2) {
        tmp = malloc((size_t)n2 * width);
        memcpy(tmp, HP(source), (size_t)n2 * width);
    }
    s_mutate(width, self, pos, n1, n2);
    if (n2) {
        memcpy(HP(rd32(self) + pos * width), tmp, (size_t)n2 * width);
        free(tmp);
    }
    return self;
}
static uint32_t s_replace_fill(int width, uint32_t self, uint32_t pos, uint32_t n1, uint32_t n2, uint32_t chr) {
    uint32_t size = s_len(rd32(self));
    if (pos > size)
        s_die("out_of_range");
    if (n1 > size - pos)
        n1 = size - pos;
    s_mutate(width, self, pos, n1, n2);
    uint32_t data = rd32(self);
    for (uint32_t i = 0; i < n2; i++)
        put_char(width, data, pos + i, chr);
    return self;
}
static void s_construct_copy(int width, uint32_t self, uint32_t source, uint32_t count) {
    if (count == 0) {
        wr32(self, empty_data(width));
        return;
    }
    uint32_t new_data = s_create(width, count, 0);
    memcpy(HP(new_data), HP(source), (size_t)count * width);
    s_set_len(width, new_data, count);
    wr32(self, new_data);
}
static uint32_t s_find(int width, uint32_t self, uint32_t source, uint32_t pos, uint32_t count) {
    uint32_t data = rd32(self);
    uint32_t size = s_len(data);
    if (count == 0)
        return pos <= size ? pos : NPOS;
    if (count <= size) {
        for (; pos <= size - count; ++pos) {
            if (char_at(width, data, pos) == char_at(width, source, 0)) {
                uint32_t matched = 1;
                while (matched < count && char_at(width, data, pos + matched) == char_at(width, source, matched))
                    matched++;
                if (matched == count)
                    return pos;
            }
        }
    }
    return NPOS;
}
static int s_compare(int width, uint32_t data, uint32_t size, uint32_t source, uint32_t other_size) {
    uint32_t len = size < other_size ? size : other_size;
    for (uint32_t i = 0; i < len; i++) {
        uint32_t mine = char_at(width, data, i);
        uint32_t theirs = char_at(width, source, i);
        if (mine != theirs)
            return width == 1 ? ((int)mine - (int)theirs) : ((int32_t)mine > (int32_t)theirs ? 1 : -1);
    }
    return (int)(size - other_size);
}

// ================= std::string (char) =================
void I___ZNSs12_M_leak_hardEv(CPU *c) {
    s_leak_hard(1, ARG(0));
}
void I___ZNSs4_Rep10_M_destroyERKSaIcE(CPU *c) {
    gfree(ARG(0));
}
void I___ZNSs9_M_mutateEmmm(CPU *c) {
    s_mutate(1, ARG(0), ARG(1), ARG(2), ARG(3));
}
void I___ZNSs7reserveEm(CPU *c) {
    s_reserve(1, ARG(0), ARG(1));
}
void I___ZNSs5eraseEmm(CPU *c) {
    uint32_t self = ARG(0);
    uint32_t pos = ARG(1);
    uint32_t count = ARG(2);
    uint32_t size = s_len(rd32(self));
    if (pos > size)
        s_die("out_of_range");
    if (count > size - pos)
        count = size - pos;
    s_mutate(1, self, pos, count, 0);
    RET(self);
}
void I___ZNSs6appendEPKcm(CPU *c) {
    uint32_t self = ARG(0);
    RET(s_replace_ptr(1, self, s_len(rd32(self)), 0, ARG(1), ARG(2)));
}
void I___ZNSs6appendERKSs(CPU *c) {
    uint32_t self = ARG(0);
    uint32_t other = rd32(ARG(1));
    RET(s_replace_ptr(1, self, s_len(rd32(self)), 0, other, s_len(other)));
}
void I___ZNSs6assignEPKcm(CPU *c) {
    uint32_t self = ARG(0);
    RET(s_replace_ptr(1, self, 0, s_len(rd32(self)), ARG(1), ARG(2)));
}
void I___ZNSs6assignERKSs(CPU *c) {
    uint32_t self = ARG(0);
    uint32_t source_data = rd32(ARG(1));
    uint32_t data = rd32(self);
    if (source_data != data) {
        uint32_t shared = s_grab(1, source_data);
        s_dispose(1, data);
        wr32(self, shared);
    }
    RET(self);
}
void I___ZNSs7replaceEmmPKcm(CPU *c) {
    RET(s_replace_ptr(1, ARG(0), ARG(1), ARG(2), ARG(3), ARG(4)));
}
void I___ZNSs7replaceEmmmc(CPU *c) {
    RET(s_replace_fill(1, ARG(0), ARG(1), ARG(2), ARG(3), (uint8_t)ARG(4)));
}
void I___ZNSs9push_backEc(CPU *c) {
    uint32_t self = ARG(0);
    uint32_t size = s_len(rd32(self));
    s_mutate(1, self, size, 0, 1);
    put_char(1, rd32(self), size, (uint8_t)ARG(1));
}
void I___ZNSsC1EPKcRKSaIcE(CPU *c) {
    uint32_t self = ARG(0);
    uint32_t source = ARG(1);
    if (!source)
        s_die("basic_string::_S_construct NULL not valid");
    s_construct_copy(1, self, source, s_strlen(1, source));
    RET(self);
}
void I___ZNSsC1ERKSs(CPU *c) {
    uint32_t self = ARG(0);
    wr32(self, s_grab(1, rd32(ARG(1))));
    RET(self);
}
void I___ZNSsC1EmcRKSaIcE(CPU *c) {
    uint32_t self = ARG(0);
    uint32_t count = ARG(1);
    if (count == 0)
        wr32(self, empty_data(1));
    else {
        uint32_t new_data = s_create(1, count, 0);
        memset(HP(new_data), (uint8_t)ARG(2), count);
        s_set_len(1, new_data, count);
        wr32(self, new_data);
    }
    RET(self);
}
void I___ZNSsD1Ev(CPU *c) {
    s_dispose(1, rd32(ARG(0)));
}
void I___ZNSsD2Ev(CPU *c) {
    s_dispose(1, rd32(ARG(0)));
}
void I___ZNKSs4findEPKcmm(CPU *c) {
    RET(s_find(1, ARG(0), ARG(1), ARG(2), ARG(3)));
}
void I___ZNKSs4findEcm(CPU *c) {
    uint32_t data = rd32(ARG(0));
    uint32_t size = s_len(data);
    uint32_t pos = ARG(2);
    uint32_t found = NPOS;
    uint8_t wanted = (uint8_t)ARG(1);
    for (uint32_t i = pos; pos < size && i < size; i++)
        if (rd8(data + i) == wanted) {
            found = i;
            break;
        }
    RET(found);
}
void I___ZNKSs5rfindEcm(CPU *c) {
    uint32_t data = rd32(ARG(0));
    uint32_t size = s_len(data);
    uint32_t pos = ARG(2);
    uint32_t found = NPOS;
    uint8_t wanted = (uint8_t)ARG(1);
    if (size) {
        if (--size > pos)
            size = pos;
        for (++size; size-- > 0;)
            if (rd8(data + size) == wanted) {
                found = size;
                break;
            }
    }
    RET(found);
}
void I___ZNKSs6substrEmm(CPU *c) {   // returns std::string by hidden pointer; callee pops it
    uint32_t result = ARG(0);
    uint32_t self = ARG(1);
    uint32_t pos = ARG(2);
    uint32_t count = ARG(3);
    uint32_t data = rd32(self);
    uint32_t size = s_len(data);
    if (pos > size)
        s_die("out_of_range (substr)");
    if (count > size - pos)
        count = size - pos;
    s_construct_copy(1, result, data + pos, count);
    RET(result);
    c->esp += 4;
}
void I___ZNKSs7compareEPKc(CPU *c) {
    uint32_t data = rd32(ARG(0));
    uint32_t source = ARG(1);
    RET(s_compare(1, data, s_len(data), source, s_strlen(1, source)));
}
void I___ZNKSs7compareERKSs(CPU *c) {
    uint32_t data = rd32(ARG(0));
    uint32_t other = rd32(ARG(1));
    RET(s_compare(1, data, s_len(data), other, s_len(other)));
}

// ================= std::wstring (wchar_t = 32-bit) =================
void I___ZNKSbIwSt11char_traitsIwESaIwEE4findEPKwmm(CPU *c) {
    RET(s_find(4, ARG(0), ARG(1), ARG(2), ARG(3)));
}
void I___ZNKSbIwSt11char_traitsIwESaIwEE7compareERKS2_(CPU *c) {
    uint32_t data = rd32(ARG(0));
    uint32_t other = rd32(ARG(1));
    RET(s_compare(4, data, s_len(data), other, s_len(other)));
}
void I___ZNSbIwSt11char_traitsIwESaIwEE12_M_leak_hardEv(CPU *c) {
    s_leak_hard(4, ARG(0));
}
void I___ZNSbIwSt11char_traitsIwESaIwEE3endEv(CPU *c) {   // _M_leak(); return data + size
    uint32_t self = ARG(0);
    uint32_t data = rd32(self);
    if (s_ref(data) >= 0) {
        s_leak_hard(4, self);
        data = rd32(self);
    }
    RET(data + 4 * s_len(data));
}
void I___ZNSbIwSt11char_traitsIwESaIwEE4_Rep10_M_destroyERKS1_(CPU *c) {
    gfree(ARG(0));
}
void I___ZNSbIwSt11char_traitsIwESaIwEE6resizeEmw(CPU *c) {
    uint32_t self = ARG(0);
    uint32_t count = ARG(1);
    uint32_t chr = ARG(2);
    uint32_t size = s_len(rd32(self));
    if (size < count)
        s_replace_fill(4, self, size, 0, count - size, chr);
    else if (count < size)
        s_mutate(4, self, count, size - count, 0);
}
void I___ZNSbIwSt11char_traitsIwESaIwEE7replaceEmmPKwm(CPU *c) {
    RET(s_replace_ptr(4, ARG(0), ARG(1), ARG(2), ARG(3), ARG(4)));
}
void I___ZNSbIwSt11char_traitsIwESaIwEE9_M_mutateEmmm(CPU *c) {
    s_mutate(4, ARG(0), ARG(1), ARG(2), ARG(3));
}
void I___ZNSbIwSt11char_traitsIwESaIwEEC1EPKwRKS1_(CPU *c) {
    uint32_t self = ARG(0);
    uint32_t source = ARG(1);
    if (!source)
        s_die("basic_string::_S_construct NULL not valid");
    s_construct_copy(4, self, source, s_strlen(4, source));
    RET(self);
}
void I___ZNSbIwSt11char_traitsIwESaIwEEC1ERKS2_(CPU *c) {
    uint32_t self = ARG(0);
    wr32(self, s_grab(4, rd32(ARG(1))));
    RET(self);
}
void I___ZNSbIwSt11char_traitsIwESaIwEED2Ev(CPU *c) {
    s_dispose(4, rd32(ARG(0)));
}

// ================= misc =================
void I___ZNSt8ios_base4InitC1Ev(CPU *c) {
    RET(ARG(0));
}
void I___ZNSt8ios_base4InitD1Ev(CPU *c) {
    RET(ARG(0));
}
