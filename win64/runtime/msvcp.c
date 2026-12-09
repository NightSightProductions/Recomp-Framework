// msvcp140.dll: the parts of Microsoft's C++ standard library that games import when they link it dynamically.
// Much of <iostream> is inline in the game, which reads and writes the objects directly, so the objects keep
// Microsoft's x64 layouts:
//   basic_streambuf<char> (0x68): vftable, _Gfirst, _Pfirst, _IGfirst, _IPfirst, _Gnext, _Pnext, _IGnext, _IPnext,
//     _Gcount, _Pcount (int), _IGcount, _IPcount, _Plocale. The get/put pointers are reached through the _IG*/_IP*
//     indirections, which point back into the object.
//   ios_base (0x48): vftable, _Stdstr, _Mystate, _Except, _Fmtfl, _Prec, _Wide, _Arr, _Calls, _Ploc;
//   basic_ios<char> (0x60): ios_base, _Mystrbuf, _Tiestr, _Fillch;
//   basic_ostream<char>: a vbptr, with basic_ios as its virtual base (found through vbtable[1]).
// Locales are the "C" locale; a locale object is an opaque block the game only passes around.
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include "rt.h"
#include "host/time.h"
#include "ucrt.h"

#define CP(name) void I_msvcp140_dll_##name(CPU *c)
// symbols: I_msvcp140_dll_ + the decorated name with every character outside [A-Za-z0-9_] as '_'

// ---------------- basic_streambuf ----------------
enum {
    SB_VFT = 0,
    SB_GFIRST = 8,
    SB_PFIRST = 16,
    SB_IGFIRST = 24,
    SB_IPFIRST = 32,
    SB_GNEXT = 40,
    SB_PNEXT = 48,
    SB_IGNEXT = 56,
    SB_IPNEXT = 64,
    SB_GCOUNT = 72,
    SB_PCOUNT = 76,
    SB_IGCOUNT = 80,
    SB_IPCOUNT = 88,
    SB_PLOCALE = 96,
    SB_SIZE = 0x68
};
// vftable slots of basic_streambuf
enum {
    V_DTOR,
    V_LOCK,
    V_UNLOCK,
    V_OVERFLOW,
    V_PBACKFAIL,
    V_SHOWMANYC,
    V_UNDERFLOW,
    V_UFLOW,
    V_XSGETN,
    V_XSPUTN,
    V_SEEKOFF,
    V_SEEKPOS,
    V_SETBUF,
    V_SYNC,
    V_IMBUE,
    NV
};
#define EOF_ (-1)
static uint64_t gnext(uint64_t streambuf) {
    return rd64(rd64(streambuf + SB_IGNEXT));
}
static uint64_t gfirst(uint64_t streambuf) {
    return rd64(rd64(streambuf + SB_IGFIRST));
}
static int32_t gcount(uint64_t streambuf) {
    return (int32_t)rd32(rd64(streambuf + SB_IGCOUNT));
}
static uint64_t pnext(uint64_t streambuf) {
    return rd64(rd64(streambuf + SB_IPNEXT));
}
static uint64_t pfirst(uint64_t streambuf) {
    return rd64(rd64(streambuf + SB_IPFIRST));
}
static int32_t pcount(uint64_t streambuf) {
    return (int32_t)rd32(rd64(streambuf + SB_IPCOUNT));
}
static uint64_t vcall(CPU *c, uint64_t object, int slot, int arg_count, uint64_t a1, uint64_t a2) {
    uint64_t args[3] = { object, a1, a2 };
    return guest_call(c, rd64(rd64(object) + 8ull * slot), arg_count + 1, args);
}
static uint64_t new_locale(void) {
    return G(calloc(1, 64));
}

// The base class's own virtual functions, for the vftable the constructor installs (a derived class replaces it)
static void sb_v_dtor(CPU *c) {
    RET(A0);
}
static void sb_v_nop(CPU *c) {
}
static void sb_v_eof(CPU *c) {
    RET((uint32_t)EOF_);
}
static void sb_v_zero(CPU *c) {
    RET(0);
}
// seekoff / seekpos: fpos -1, "can't seek". fpos is { _Myoff, _Fpos, _Mystate }, returned through the hidden
// pointer that follows this.
static void sb_v_seek(CPU *c) {
    uint64_t result = A1;
    wr64(result, (uint64_t)-1);
    wr64(result + 8, 0);
    wr64(result + 16, 0);
    RET(result);
}
static void sb_v_setbuf(CPU *c) {
    RET(A0);
}
static uint64_t sb_vftable(void) {
    static uint64_t vftable[NV];
    static gfn functions[NV];
    if (!vftable[0]) {
        functions[V_DTOR] = sb_v_dtor;
        functions[V_LOCK] = sb_v_nop;
        functions[V_UNLOCK] = sb_v_nop;
        functions[V_OVERFLOW] = sb_v_eof;
        functions[V_PBACKFAIL] = sb_v_eof;
        functions[V_SHOWMANYC] = sb_v_zero;
        functions[V_UNDERFLOW] = sb_v_eof;
        functions[V_UFLOW] = sb_v_eof;
        functions[V_XSGETN] = sb_v_zero;
        functions[V_XSPUTN] = sb_v_zero;
        functions[V_SEEKOFF] = sb_v_seek;
        functions[V_SEEKPOS] = sb_v_seek;
        functions[V_SETBUF] = sb_v_setbuf;
        functions[V_SYNC] = sb_v_zero;
        functions[V_IMBUE] = sb_v_nop;
        for (int i = NV - 1; i >= 0; i--)
            vftable[i] = rt_host_fn(functions[i], "std::basic_streambuf (vftable)");
    }
    return G(vftable);
}
// basic_streambuf(): the pointers reached through themselves, all empty
CP(__0__basic_streambuf_DU__char_traits_D_std___std__IEAA_XZ) {
    uint64_t streambuf = A0;
    memset(PTR(streambuf), 0, SB_SIZE);
    wr64(streambuf + SB_VFT, sb_vftable());
    wr64(streambuf + SB_IGFIRST, streambuf + SB_GFIRST);
    wr64(streambuf + SB_IPFIRST, streambuf + SB_PFIRST);
    wr64(streambuf + SB_IGNEXT, streambuf + SB_GNEXT);
    wr64(streambuf + SB_IPNEXT, streambuf + SB_PNEXT);
    wr64(streambuf + SB_IGCOUNT, streambuf + SB_GCOUNT);
    wr64(streambuf + SB_IPCOUNT, streambuf + SB_PCOUNT);
    wr64(streambuf + SB_PLOCALE, new_locale());
    RET(streambuf);
}
// _Init(): the get and put pointers reached through the object's own fields, all empty
static void sb_init_own_pointers(uint64_t streambuf) {
    wr64(streambuf + SB_GFIRST, 0);
    wr64(streambuf + SB_PFIRST, 0);
    wr64(streambuf + SB_GNEXT, 0);
    wr64(streambuf + SB_PNEXT, 0);
    wr32(streambuf + SB_GCOUNT, 0);
    wr32(streambuf + SB_PCOUNT, 0);
    wr64(streambuf + SB_IGFIRST, streambuf + SB_GFIRST);
    wr64(streambuf + SB_IPFIRST, streambuf + SB_PFIRST);
    wr64(streambuf + SB_IGNEXT, streambuf + SB_GNEXT);
    wr64(streambuf + SB_IPNEXT, streambuf + SB_PNEXT);
    wr64(streambuf + SB_IGCOUNT, streambuf + SB_GCOUNT);
    wr64(streambuf + SB_IPCOUNT, streambuf + SB_PCOUNT);
}
CP(__Init___basic_streambuf_DU__char_traits_D_std___std__IEAAXXZ) {
    sb_init_own_pointers(A0);
}
// _Init(&gfirst, &gnext, &gcount, &pfirst, &pnext, &pcount): the pointers kept somewhere else (a filebuf points
// them at its own fields), emptied
CP(__Init___basic_streambuf_DU__char_traits_D_std___std__IEAAXPEAPEAD0PEAH001_Z) {
    uint64_t streambuf = A0;
    wr64(streambuf + SB_IGFIRST, A1);
    wr64(streambuf + SB_IGNEXT, A2);
    wr64(streambuf + SB_IGCOUNT, A3);
    wr64(streambuf + SB_IPFIRST, AN(4));
    wr64(streambuf + SB_IPNEXT, AN(5));
    wr64(streambuf + SB_IPCOUNT, AN(6));
    wr64(A1, 0);
    wr64(A2, 0);
    wr32(A3, 0);
    wr64(AN(4), 0);
    wr64(AN(5), 0);
    wr32(AN(6), 0);
}
// Copies other's get and put areas into streambuf, whose pointers are reached through its own fields.
static void sb_copy_areas(uint64_t streambuf, uint64_t other) {
    int32_t get_count = gcount(other);
    int32_t put_count = pcount(other);
    wr64(rd64(streambuf + SB_IGFIRST), gfirst(other));
    wr64(rd64(streambuf + SB_IGNEXT), gnext(other));
    wr32(rd64(streambuf + SB_IGCOUNT), (uint32_t)get_count);
    wr64(rd64(streambuf + SB_IPFIRST), pfirst(other));
    wr64(rd64(streambuf + SB_IPNEXT), pnext(other));
    wr32(rd64(streambuf + SB_IPCOUNT), (uint32_t)put_count);
}
// basic_streambuf(const basic_streambuf &other): the same areas, a locale of its own
CP(__0__basic_streambuf_DU__char_traits_D_std___std__IEAA_AEBV01__Z) {
    uint64_t streambuf = A0;
    uint64_t other = A1;
    wr64(streambuf + SB_VFT, sb_vftable());
    sb_init_own_pointers(streambuf);
    sb_copy_areas(streambuf, other);
    wr64(streambuf + SB_PLOCALE, new_locale());
    RET(streambuf);
}
// operator=(const basic_streambuf &other): the same areas (the locale here is the same for every stream)
CP(__4__basic_streambuf_DU__char_traits_D_std___std__IEAAAEAV01_AEBV01__Z) {
    uint64_t streambuf = A0;
    uint64_t other = A1;
    if (streambuf != other)
        sb_copy_areas(streambuf, other);
    RET(streambuf);
}
CP(__1__basic_streambuf_DU__char_traits_D_std___std__UEAA_XZ) {
    free(PTR(rd64(A0 + SB_PLOCALE)));
    wr64(A0 + SB_PLOCALE, 0);
}
CP(_eback___basic_streambuf_DU__char_traits_D_std___std__IEBAPEADXZ) {
    RET(gfirst(A0));
}
CP(_gptr___basic_streambuf_DU__char_traits_D_std___std__IEBAPEADXZ) {
    RET(gnext(A0));
}
CP(_egptr___basic_streambuf_DU__char_traits_D_std___std__IEBAPEADXZ) {
    RET(gnext(A0) + (int64_t)gcount(A0));
}
CP(_pbase___basic_streambuf_DU__char_traits_D_std___std__IEBAPEADXZ) {
    RET(pfirst(A0));
}
CP(_pptr___basic_streambuf_DU__char_traits_D_std___std__IEBAPEADXZ) {
    RET(pnext(A0));
}
CP(_epptr___basic_streambuf_DU__char_traits_D_std___std__IEBAPEADXZ) {
    RET(pnext(A0) + (int64_t)pcount(A0));
}
// setg(first, next, last)
CP(_setg___basic_streambuf_DU__char_traits_D_std___std__IEAAXPEAD00_Z) {
    wr64(rd64(A0 + SB_IGFIRST), A1);
    wr64(rd64(A0 + SB_IGNEXT), A2);
    wr32(rd64(A0 + SB_IGCOUNT), (uint32_t)(A3 - A2));
}
// setp(first, last) and setp(first, next, last)
CP(_setp___basic_streambuf_DU__char_traits_D_std___std__IEAAXPEAD0_Z) {
    wr64(rd64(A0 + SB_IPFIRST), A1);
    wr64(rd64(A0 + SB_IPNEXT), A1);
    wr32(rd64(A0 + SB_IPCOUNT), (uint32_t)(A2 - A1));
}
CP(_setp___basic_streambuf_DU__char_traits_D_std___std__IEAAXPEAD00_Z) {
    wr64(rd64(A0 + SB_IPFIRST), A1);
    wr64(rd64(A0 + SB_IPNEXT), A2);
    wr32(rd64(A0 + SB_IPCOUNT), (uint32_t)(A3 - A2));
}
CP(_gbump___basic_streambuf_DU__char_traits_D_std___std__IEAAXH_Z) {
    int32_t count = (int32_t)A1;
    wr32(rd64(A0 + SB_IGCOUNT), (uint32_t)(gcount(A0) - count));
    wr64(rd64(A0 + SB_IGNEXT), gnext(A0) + (int64_t)count);
}
// _Gninc(): the current get position, then one past it
CP(__Gninc___basic_streambuf_DU__char_traits_D_std___std__IEAAPEADXZ) {
    uint64_t position = gnext(A0);
    wr32(rd64(A0 + SB_IGCOUNT), (uint32_t)(gcount(A0) - 1));
    wr64(rd64(A0 + SB_IGNEXT), position + 1);
    RET(position);
}
CP(_pbump___basic_streambuf_DU__char_traits_D_std___std__IEAAXH_Z) {
    int32_t count = (int32_t)A1;
    wr32(rd64(A0 + SB_IPCOUNT), (uint32_t)(pcount(A0) - count));
    wr64(rd64(A0 + SB_IPNEXT), pnext(A0) + (int64_t)count);
}
// _Pninc(): the current put position, then one past it
CP(__Pninc___basic_streambuf_DU__char_traits_D_std___std__IEAAPEADXZ) {
    uint64_t position = pnext(A0);
    wr32(rd64(A0 + SB_IPCOUNT), (uint32_t)(pcount(A0) - 1));
    wr64(rd64(A0 + SB_IPNEXT), position + 1);
    RET(position);
}
CP(__Lock___basic_streambuf_DU__char_traits_D_std___std__UEAAXXZ) {
}
CP(__Unlock___basic_streambuf_DU__char_traits_D_std___std__UEAAXXZ) {
}
CP(_sync___basic_streambuf_DU__char_traits_D_std___std__MEAAHXZ) {
    RET(0);
}
CP(_showmanyc___basic_streambuf_DU__char_traits_D_std___std__MEAA_JXZ) {
    RET(0);
}
CP(_setbuf___basic_streambuf_DU__char_traits_D_std___std__MEAAPEAV12_PEAD_J_Z) {
    RET(A0);
}
CP(_imbue___basic_streambuf_DU__char_traits_D_std___std__MEAAXAEBVlocale_2__Z) {
}
// The base class's underflow, pbackfail, seekoff and seekpos, called by a derived class's own: nothing to read, no
// putting back, no seeking.
CP(_underflow___basic_streambuf_DU__char_traits_D_std___std__MEAAHXZ) {
    sb_v_eof(c);
}
CP(_pbackfail___basic_streambuf_DU__char_traits_D_std___std__MEAAHH_Z) {
    sb_v_eof(c);
}
CP(_seekoff___basic_streambuf_DU__char_traits_D_std___std__MEAA_AV__fpos_U_Mbstatet___2__JHH_Z) {
    sb_v_seek(c);
}
CP(_seekpos___basic_streambuf_DU__char_traits_D_std___std__MEAA_AV__fpos_U_Mbstatet___2_V32_H_Z) {
    sb_v_seek(c);
}
// uflow(): underflow(), then take the character
CP(_uflow___basic_streambuf_DU__char_traits_D_std___std__MEAAHXZ) {
    uint64_t streambuf = A0;   // A0 is rcx, which a call into the guest changes
    uint32_t result = (uint32_t)vcall(c, streambuf, V_UNDERFLOW, 0, 0, 0);
    if ((int32_t)result == EOF_) {
        RET(result);
        return;
    }
    uint64_t next = gnext(streambuf);
    wr32(rd64(streambuf + SB_IGCOUNT), (uint32_t)(gcount(streambuf) - 1));
    wr64(rd64(streambuf + SB_IGNEXT), next + 1);
    RET(rd8(next));
}
// xsgetn(dst, count): from the get area, then a character at a time through uflow
CP(_xsgetn___basic_streambuf_DU__char_traits_D_std___std__MEAA_JPEAD_J_Z) {
    uint64_t streambuf = A0;
    uint64_t destination = A1;
    int64_t want = (int64_t)A2;
    int64_t got = 0;
    while (got < want) {
        int32_t available = gcount(streambuf);
        if (available > 0) {
            int64_t chunk = want - got < available ? want - got : available;
            memcpy(PTR(destination + got), PTR(gnext(streambuf)), (size_t)chunk);
            wr32(rd64(streambuf + SB_IGCOUNT), (uint32_t)(available - (int32_t)chunk));
            wr64(rd64(streambuf + SB_IGNEXT), gnext(streambuf) + chunk);
            got += chunk;
        } else {
            uint32_t ch = (uint32_t)vcall(c, streambuf, V_UFLOW, 0, 0, 0);
            if ((int32_t)ch == EOF_)
                break;
            wr8(destination + got++, (uint8_t)ch);
        }
    }
    RET((uint64_t)got);
}
// xsputn(src, count): into the put area, then a character at a time through overflow
static int64_t xsputn(CPU *c, uint64_t streambuf, uint64_t source, int64_t want) {
    int64_t put = 0;
    while (put < want) {
        int32_t available = pcount(streambuf);
        if (available > 0) {
            int64_t chunk = want - put < available ? want - put : available;
            memcpy(PTR(pnext(streambuf)), PTR(source + put), (size_t)chunk);
            wr32(rd64(streambuf + SB_IPCOUNT), (uint32_t)(available - (int32_t)chunk));
            wr64(rd64(streambuf + SB_IPNEXT), pnext(streambuf) + chunk);
            put += chunk;
        } else {
            uint32_t result = (uint32_t)vcall(c, streambuf, V_OVERFLOW, 1, rd8(source + put), 0);
            if ((int32_t)result == EOF_)
                break;
            put++;
        }
    }
    return put;
}
CP(_xsputn___basic_streambuf_DU__char_traits_D_std___std__MEAA_JPEBD_J_Z) {
    RET((uint64_t)xsputn(c, A0, A1, (int64_t)A2));
}
CP(_sputn___basic_streambuf_DU__char_traits_D_std___std__QEAA_JPEBD_J_Z) {
    RET(vcall(c, A0, V_XSPUTN, 2, A1, A2));
}
CP(_sputc___basic_streambuf_DU__char_traits_D_std___std__QEAAHD_Z) {
    uint8_t ch = (uint8_t)A1;
    if (pcount(A0) > 0) {
        uint64_t position = pnext(A0);
        wr8(position, ch);
        wr32(rd64(A0 + SB_IPCOUNT), (uint32_t)(pcount(A0) - 1));
        wr64(rd64(A0 + SB_IPNEXT), position + 1);
        RET(ch);
        return;
    }
    RET(vcall(c, A0, V_OVERFLOW, 1, ch, 0));
}

// ---------------- ios_base / basic_ios ----------------
enum {
    IB_VFT = 0,
    IB_STDSTR = 8,
    IB_STATE = 0x10,
    IB_EXCEPT = 0x14,
    IB_FLAGS = 0x18,
    IB_PREC = 0x20,
    IB_WIDE = 0x28,
    IB_ARR = 0x30,
    IB_CALLS = 0x38,
    IB_PLOC = 0x40,
    IOS_STRBUF = 0x48,
    IOS_TIE = 0x50,
    IOS_FILL = 0x58,
    IOS_SIZE = 0x60
};
enum {
    F_UPPER = 4,
    F_SHOWBASE = 8,
    F_SHOWPOINT = 0x10,
    F_SHOWPOS = 0x20,
    F_LEFT = 0x40,
    F_INTERNAL = 0x100,
    F_OCT = 0x400,
    F_HEX = 0x800,
    F_SCI = 0x1000,
    F_FIXED = 0x2000,
    F_UNITBUF = 2,
    F_SKIPWS = 1,
    F_DEC = 0x200,
    F_BOOLALPHA = 0x4000
};
enum { GOOD = 0, EOFBIT = 1, FAILBIT = 2, BADBIT = 4, HARDFAIL = 0x10 };
#define STATE_BITS (EOFBIT | FAILBIT | BADBIT | HARDFAIL)
static void ios_vdtor(CPU *c) {
    RET(A0);
}
static uint64_t ios_vftable(void) {
    static uint64_t vftable[1];
    if (!vftable[0])
        vftable[0] = rt_host_fn(ios_vdtor, "std::basic_ios (vftable)");
    return G(vftable);
}
static void ios_clear(uint64_t ios, uint32_t state) {
    if (!rd64(ios + IOS_STRBUF))
        state |= BADBIT;
    wr32(ios + IB_STATE, state & STATE_BITS);
}
// basic_ios(): an ios with no stream buffer yet (init comes from the stream's constructor)
CP(__0__basic_ios_DU__char_traits_D_std___std__IEAA_XZ) {
    memset(PTR(A0), 0, IOS_SIZE);
    wr64(A0 + IB_VFT, ios_vftable());
    RET(A0);
}
static void ios_init(uint64_t ios, uint64_t streambuf);
// basic_ios(strbuf): an ios over strbuf
CP(__0__basic_ios_DU__char_traits_D_std___std__QEAA_PEAV__basic_streambuf_DU__char_traits_D_std___1__Z) {
    uint64_t ios = A0;
    uint64_t stream_buffer = A1;
    memset(PTR(ios), 0, IOS_SIZE);
    wr64(ios + IB_VFT, ios_vftable());
    ios_init(ios, stream_buffer);
    RET(ios);
}
CP(__1__basic_ios_DU__char_traits_D_std___std__UEAA_XZ) {
    free(PTR(rd64(A0 + IB_PLOC)));
    wr64(A0 + IB_PLOC, 0);
}
// basic_ios::init(strbuf, isstd), done by basic_ostream's constructor
static void ios_init(uint64_t ios, uint64_t streambuf) {
    wr64(ios + IB_STDSTR, 0);
    wr32(ios + IB_EXCEPT, 0);
    wr32(ios + IB_FLAGS, F_SKIPWS | F_DEC);
    wr64(ios + IB_PREC, 6);
    wr64(ios + IB_WIDE, 0);
    wr64(ios + IB_ARR, 0);
    wr64(ios + IB_CALLS, 0);
    if (!rd64(ios + IB_PLOC))
        wr64(ios + IB_PLOC, new_locale());
    wr64(ios + IOS_STRBUF, streambuf);
    wr64(ios + IOS_TIE, 0);
    wr8(ios + IOS_FILL, ' ');
    ios_clear(ios, GOOD);
}
// basic_ios::init(strbuf, isstd): called directly by streams whose constructors MSVC inlined
CP(_init___basic_ios_DU__char_traits_D_std___std__IEAAXPEAV__basic_streambuf_DU__char_traits_D_std___2__N_Z) {
    uint64_t ios = A0;
    uint64_t stream_buffer = A1;
    ios_init(ios, stream_buffer);
}
// basic_ios::clear(state, reraise): the stream's state set to state (bad as well without a stream buffer). Streams
// here never throw, so the exceptions mask isn't checked.
CP(_clear___basic_ios_DU__char_traits_D_std___std__QEAAXH_N_Z) {
    uint64_t ios = A0;
    uint32_t state = (uint32_t)A1;
    ios_clear(ios, state);
}
CP(_fill___basic_ios_DU__char_traits_D_std___std__QEBADXZ) {
    RET(rd8(A0 + IOS_FILL));
}
CP(_rdbuf___basic_ios_DU__char_traits_D_std___std__QEBAPEAV__basic_streambuf_DU__char_traits_D_std___2_XZ) {
    RET(rd64(A0 + IOS_STRBUF));
}
// rdbuf(strbuf): the stream reads and writes strbuf from now on, its state cleared; returns the old one
CP(_rdbuf___basic_ios_DU__char_traits_D_std___std__QEAAPEAV__basic_streambuf_DU__char_traits_D_std___2_PEAV32__Z) {
    uint64_t ios = A0;
    uint64_t old_stream_buffer = rd64(ios + IOS_STRBUF);
    wr64(ios + IOS_STRBUF, A1);
    ios_clear(ios, GOOD);
    RET(old_stream_buffer);
}
// widen(ch): in the "C" locale a char stays as it is
CP(_widen___basic_ios_DU__char_traits_D_std___std__QEBADD_Z) {
    RET((uint8_t)A1);
}
// copyfmt(other): other's formatting (flags, precision, width, fill, tied stream, locale), then its exceptions mask
CP(_copyfmt___basic_ios_DU__char_traits_D_std___std__QEAAAEAV12_AEBV12__Z) {
    uint64_t ios = A0;
    uint64_t other = A1;
    if (ios != other) {
        wr32(ios + IB_FLAGS, rd32(other + IB_FLAGS));
        wr64(ios + IB_PREC, rd64(other + IB_PREC));
        wr64(ios + IB_WIDE, rd64(other + IB_WIDE));
        wr64(ios + IOS_TIE, rd64(other + IOS_TIE));
        wr8(ios + IOS_FILL, rd8(other + IOS_FILL));
        wr32(ios + IB_EXCEPT, rd32(other + IB_EXCEPT));
    }
    RET(ios);
}
CP(_tie___basic_ios_DU__char_traits_D_std___std__QEBAPEAV__basic_ostream_DU__char_traits_D_std___2_XZ) {
    RET(rd64(A0 + IOS_TIE));
}
CP(_setstate___basic_ios_DU__char_traits_D_std___std__QEAAXH_N_Z) {
    ios_clear(A0, rd32(A0 + IB_STATE) | (uint32_t)A1);
}
CP(_width_ios_base_std__QEAA_J_J_Z) {
    uint64_t old = rd64(A0 + IB_WIDE);
    wr64(A0 + IB_WIDE, A1);
    RET(old);
}
CP(_width_ios_base_std__QEBA_JXZ) {
    RET(rd64(A0 + IB_WIDE));
}
CP(_flags_ios_base_std__QEBAHXZ) {
    RET(rd32(A0 + IB_FLAGS));
}
CP(_good_ios_base_std__QEBA_NXZ) {
    RET(rd32(A0 + IB_STATE) == 0);
}
// setprecision(n): _Smanip<streamsize> { void (*fn)(ios_base &, streamsize), n }, returned through a hidden pointer
static void set_prec(CPU *c) {
    wr64(A0 + IB_PREC, A1);
}
CP(_setprecision_std__YA_AU___Smanip__J_1__J_Z) {
    wr64(A0, rt_host_fn(set_prec, "std::setprecision"));
    wr64(A0 + 8, A1);
    RET(A0);
}
// setw(n): the same, for the field width
static void set_width(CPU *c) {
    wr64(A0 + IB_WIDE, A1);
}
CP(_setw_std__YA_AU___Smanip__J_1__J_Z) {
    wr64(A0, rt_host_fn(set_width, "std::setw"));
    wr64(A0 + 8, A1);
    RET(A0);
}

// ---------------- basic_ostream ----------------
static uint64_t os_ios(uint64_t ostream) {
    return ostream + (int64_t)(int32_t)rd32(rd64(ostream) + 4);
}
static void os_vdtor(CPU *c) {
    RET(A0);
}
// basic_ostream(strbuf, isstd) [, most-derived flag]: as most-derived it sets its vbptr and constructs basic_ios
// right after it; otherwise the derived class already has. Then init.
CP(__0__basic_ostream_DU__char_traits_D_std___std__QEAA_PEAV__basic_streambuf_DU__char_traits_D_std___1__N_Z) {
    uint64_t ostream = A0;
    uint64_t streambuf = A1;
    if ((uint32_t)A3) {
        static int32_t vbtable[2] = { 0, 8 };
        static uint64_t vftable[1];
        if (!vftable[0])
            vftable[0] = rt_host_fn(os_vdtor, "std::basic_ostream (vftable)");
        wr64(ostream, G(vbtable));
        memset(PTR(ostream + 8), 0, IOS_SIZE);
        wr64(ostream + 8, G(vftable));
    }
    ios_init(os_ios(ostream), streambuf);
    RET(ostream);
}
CP(__1__basic_ostream_DU__char_traits_D_std___std__UEAA_XZ) {
}
static void os_flush(CPU *c, uint64_t ostream) {
    uint64_t ios = os_ios(ostream);
    uint64_t streambuf = rd64(ios + IOS_STRBUF);
    if (streambuf && (int32_t)(uint32_t)vcall(c, streambuf, V_SYNC, 0, 0, 0) == -1)
        ios_clear(ios, rd32(ios + IB_STATE) | BADBIT);
}
// ---------------- basic_istream ----------------
// basic_istream<char>: vbptr, _Chcount, then the virtual base basic_ios at +16
enum { IS_CHCOUNT = 8, IS_IOS = 16 };
static uint64_t is_ios(uint64_t istream) {
    return istream + (int64_t)(int32_t)rd32(rd64(istream) + 4);
}
static void is_vdtor(CPU *c) {
    RET(A0);
}
// sgetc(): the current character, left in place
static int sb_sgetc(CPU *c, uint64_t streambuf) {
    if (gcount(streambuf) > 0)
        return rd8(gnext(streambuf));
    return (int32_t)(uint32_t)vcall(c, streambuf, V_UNDERFLOW, 0, 0, 0);
}
// sbumpc(): the current character, taken
static int sb_sbumpc(CPU *c, uint64_t streambuf) {
    if (gcount(streambuf) > 0) {
        int ch = rd8(gnext(streambuf));
        wr64(rd64(streambuf + SB_IGNEXT), gnext(streambuf) + 1);
        wr32(rd64(streambuf + SB_IGCOUNT), (uint32_t)(gcount(streambuf) - 1));
        return ch;
    }
    return (int32_t)(uint32_t)vcall(c, streambuf, V_UFLOW, 0, 0, 0);
}
// snextc(): takes the current character and returns the one after it
static int sb_snextc(CPU *c, uint64_t streambuf) {
    return sb_sbumpc(c, streambuf) == EOF_ ? EOF_ : sb_sgetc(c, streambuf);
}
CP(_sgetc___basic_streambuf_DU__char_traits_D_std___std__QEAAHXZ) {
    RET((uint32_t)sb_sgetc(c, A0));
}
CP(_sbumpc___basic_streambuf_DU__char_traits_D_std___std__QEAAHXZ) {
    RET((uint32_t)sb_sbumpc(c, A0));
}
CP(_snextc___basic_streambuf_DU__char_traits_D_std___std__QEAAHXZ) {
    RET((uint32_t)sb_snextc(c, A0));
}
CP(__0__basic_istream_DU__char_traits_D_std___std__QEAA_PEAV__basic_streambuf_DU__char_traits_D_std___1__N_Z) {
    uint64_t istream = A0;
    uint64_t streambuf = A1;
    if ((uint32_t)A3) {
        static int32_t vbtable[2] = { 0, IS_IOS };
        static uint64_t vftable[1];
        if (!vftable[0])
            vftable[0] = rt_host_fn(is_vdtor, "std::basic_istream (vftable)");
        wr64(istream, G(vbtable));
        memset(PTR(istream + IS_IOS), 0, IOS_SIZE);
        wr64(istream + IS_IOS, G(vftable));
    }
    wr64(istream + IS_CHCOUNT, 0);
    ios_init(is_ios(istream), streambuf);
    RET(istream);
}
CP(__1__basic_istream_DU__char_traits_D_std___std__UEAA_XZ) {
}
// basic_iostream(strbuf) [, most-derived flag]: an istream part (vbptr, _Chcount) at +0 and an ostream part (vbptr)
// at +0x10, sharing one basic_ios. Every caller seen (std::stringstream's constructor) passes 0 for the flag, having
// set both vbptrs and made the basic_ios itself; so what's left is the count and init. A basic_iostream that is
// itself the most-derived object would need its own layout, which nothing seen uses.
CP(__0__basic_iostream_DU__char_traits_D_std___std__QEAA_PEAV__basic_streambuf_DU__char_traits_D_std___1__Z) {
    uint64_t stream = A0;
    uint64_t stream_buffer = A1;
    uint32_t is_most_derived = (uint32_t)A2;
    if (is_most_derived)
        rt_log("[msvcp] basic_iostream made as an object of its own: not supported\n");
    wr64(stream + IS_CHCOUNT, 0);
    ios_init(is_ios(stream), stream_buffer);
    RET(stream);
}
CP(__1__basic_iostream_DU__char_traits_D_std___std__UEAA_XZ) {
}
// _Ipfx(noskip): the sentry: false unless good; flushes the tied stream; skips whitespace when skipws is set
static int is_ipfx(CPU *c, uint64_t istream, int noskip) {
    uint64_t ios = is_ios(istream);
    uint64_t streambuf = rd64(ios + IOS_STRBUF);
    if (rd32(ios + IB_STATE)) {
        ios_clear(ios, rd32(ios + IB_STATE) | FAILBIT);
        return 0;
    }
    uint64_t tie = rd64(ios + IOS_TIE);
    if (tie)
        os_flush(c, tie);
    if (!noskip && (rd32(ios + IB_FLAGS) & F_SKIPWS)) {
        int ch = sb_sgetc(c, streambuf);
        while (ch != EOF_ && (ch == ' ' || (ch >= 9 && ch <= 13)))
            ch = sb_snextc(c, streambuf);
        if (ch == EOF_) {
            ios_clear(ios, rd32(ios + IB_STATE) | EOFBIT | FAILBIT);
            return 0;
        }
    }
    return 1;
}
CP(__Ipfx___basic_istream_DU__char_traits_D_std___std__QEAA_N_N_Z) {
    RET(is_ipfx(c, A0, (int)(A1 & 0xff)));
}
// operator>>(double &)
CP(__5__basic_istream_DU__char_traits_D_std___std__QEAAAEAV01_AEAN_Z) {
    uint64_t istream = A0;
    uint64_t ios = is_ios(istream);
    uint64_t streambuf = rd64(ios + IOS_STRBUF);
    uint64_t destination = A1;   // A1 is rdx, which a call into the guest changes
    if (is_ipfx(c, istream, 0)) {
        // every character a number strtod reads can hold: decimal, hexadecimal, an exponent, "infinity", "nan"
        char digits[128];
        int length = 0;
        int ch = sb_sgetc(c, streambuf);
        while (ch != EOF_ && length < 127 && strchr("0123456789+-.eExXabcdefABCDEFinftyINFTYpP", ch)) {
            digits[length++] = (char)ch;
            ch = sb_snextc(c, streambuf);
        }
        digits[length] = 0;
        char *end;
        double value = strtod(digits, &end);
        uint32_t state = rd32(ios + IB_STATE) | (ch == EOF_ ? EOFBIT : 0);
        if (!length || end == digits) {
            state |= FAILBIT;
        } else {
            memcpy(PTR(destination), &value, 8);
        }
        ios_clear(ios, state);
    }
    RET(istream);
}

CP(_flush___basic_ostream_DU__char_traits_D_std___std__QEAAAEAV12_XZ) {
    uint64_t ostream = A0;   // A0 is rcx, which a call into the guest changes
    os_flush(c, ostream);
    RET(ostream);
}
CP(__Osfx___basic_ostream_DU__char_traits_D_std___std__QEAAXXZ) {
    uint64_t ios = os_ios(A0);
    if (!rd32(ios + IB_STATE) && (rd32(ios + IB_FLAGS) & F_UNITBUF))
        os_flush(c, A0);
}
// put(ch): one character, unformatted. A stream that isn't good, or a buffer that won't take it, becomes bad.
CP(_put___basic_ostream_DU__char_traits_D_std___std__QEAAAEAV12_D_Z) {
    uint64_t ostream = A0;
    uint8_t character = (uint8_t)A1;
    uint64_t ios = os_ios(ostream);
    uint64_t stream_buffer = rd64(ios + IOS_STRBUF);
    uint32_t state = rd32(ios + IB_STATE);
    if (state || !stream_buffer) {
        ios_clear(ios, state | BADBIT);
        RET(ostream);
        return;
    }
    uint64_t tie = rd64(ios + IOS_TIE);
    if (tie && tie != ostream)
        os_flush(c, tie);
    uint64_t one_character = G(&character);
    if ((int64_t)vcall(c, stream_buffer, V_XSPUTN, 2, one_character, 1) != 1)
        ios_clear(ios, rd32(ios + IB_STATE) | BADBIT);
    RET(ostream);
}
// a formatted field: padded to width() with fill(), left / internal / right, then width(0)
static void os_put_field(CPU *c, uint64_t ostream, const char *text, size_t length) {
    uint64_t ios = os_ios(ostream);
    uint64_t streambuf = rd64(ios + IOS_STRBUF);
    if (rd32(ios + IB_STATE) || !streambuf) {
        ios_clear(ios, rd32(ios + IB_STATE) | FAILBIT);
        return;
    }
    int64_t width = (int64_t)rd64(ios + IB_WIDE);
    int64_t pad = width > (int64_t)length ? width - (int64_t)length : 0;
    uint32_t flags = rd32(ios + IB_FLAGS);
    uint8_t fill = rd8(ios + IOS_FILL);
    char *out = malloc(length + (size_t)pad + 1);
    // internal: a sign or 0x prefix stays before the padding
    size_t filled = 0;
    size_t prefix = 0;
    if (pad && (flags & F_INTERNAL) && length && (text[0] == '+' || text[0] == '-'))
        prefix = 1;
    if (pad && (flags & F_INTERNAL) && length > 1 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
        prefix = 2;
    if (!(flags & F_LEFT)) {
        memcpy(out, text, prefix);
        filled = prefix;
        if (!(flags & F_INTERNAL)) {
            filled = 0;
            prefix = 0;
        }
        memset(out + filled, fill, (size_t)pad);
        filled += (size_t)pad;
    }
    memcpy(out + filled, text + prefix, length - prefix);
    filled += length - prefix;
    if (flags & F_LEFT) {
        memset(out + filled, fill, (size_t)pad);
        filled += (size_t)pad;
    }
    int64_t put = (int64_t)vcall(c, streambuf, V_XSPUTN, 2, G(out), filled);
    free(out);
    wr64(ios + IB_WIDE, 0);
    if (put != (int64_t)filled)
        ios_clear(ios, rd32(ios + IB_STATE) | BADBIT);
}
// a floating-point number, formatted as the stream's flags and precision say
static void os_put_floating(CPU *c, uint64_t ostream, double value) {
    uint64_t ios = os_ios(ostream);
    uint32_t flags = rd32(ios + IB_FLAGS);
    int64_t precision = (int64_t)rd64(ios + IB_PREC);
    char spec[16];
    char *spec_end = spec;
    *spec_end++ = '%';
    if (flags & F_SHOWPOS)
        *spec_end++ = '+';
    if (flags & F_SHOWPOINT)
        *spec_end++ = '#';
    *spec_end++ = '.';
    *spec_end++ = '*';
    // the conversion: fixed f, scientific e, both (hexfloat) a, neither g
    uint32_t float_field = flags & (F_SCI | F_FIXED);
    char conversion = float_field == F_FIXED             ? 'f'
                      : float_field == F_SCI             ? 'e'
                      : float_field == (F_SCI | F_FIXED) ? 'a'
                                                         : 'g';
    if (flags & F_UPPER)
        conversion = (char)(conversion - 32);
    *spec_end++ = conversion;
    *spec_end = 0;
    if (conversion == 'g' || conversion == 'G') {
        if (precision <= 0)
            precision = precision < 0 ? 6 : 1;
    }
    char text[512];
    int length = snprintf(text, sizeof text, spec, (int)(precision > 300 ? 300 : precision), value);
    os_put_field(c, ostream, text, (size_t)(length < (int)sizeof text ? length : (int)sizeof text - 1));
}
// operator<<(double)
CP(__6__basic_ostream_DU__char_traits_D_std___std__QEAAAEAV01_N_Z) {
    uint64_t ostream = A0;   // A0 is rcx, which a call into the guest changes
    os_put_floating(c, ostream, AD(1));
    RET(ostream);
}
// operator<<(float): as a double
CP(__6__basic_ostream_DU__char_traits_D_std___std__QEAAAEAV01_M_Z) {
    uint64_t ostream = A0;   // A0 is rcx, which a call into the guest changes
    os_put_floating(c, ostream, c->xmm[1].f[0]);
    RET(ostream);
}
// An integer, formatted as the stream's flags say. Hex and octal show the bits of the value's own width (unsigned:
// -1 as an int is ffffffff); decimal shows a signed type's sign, with + as well under showpos.
static void os_put_integer(CPU *c, uint64_t ostream, int64_t signed_value, uint64_t unsigned_value, int is_signed) {
    uint64_t ios = os_ios(ostream);
    uint32_t flags = rd32(ios + IB_FLAGS);
    char text[64];
    int length;
    if (flags & (F_OCT | F_HEX)) {
        // hex (upper or lower case) or octal, with or without the base prefix
        const char *format = (flags & F_HEX) ? ((flags & F_UPPER) ? ((flags & F_SHOWBASE) ? "%#llX" : "%llX")
                                                                  : ((flags & F_SHOWBASE) ? "%#llx" : "%llx"))
                                             : ((flags & F_SHOWBASE) ? "%#llo" : "%llo");
        length = snprintf(text, sizeof text, format, (unsigned long long)unsigned_value);
    } else if (is_signed) {
        length = snprintf(text, sizeof text, (flags & F_SHOWPOS) ? "%+lld" : "%lld", (long long)signed_value);
    } else {
        length = snprintf(text, sizeof text, "%llu", (unsigned long long)unsigned_value);
    }
    os_put_field(c, ostream, text, (size_t)length);
}
// operator<<(long long)
CP(__6__basic_ostream_DU__char_traits_D_std___std__QEAAAEAV01__J_Z) {
    uint64_t ostream = A0;   // A0 is rcx, which a call into the guest changes
    os_put_integer(c, ostream, (int64_t)A1, A1, 1);
    RET(ostream);
}
// operator<<(unsigned long long)
CP(__6__basic_ostream_DU__char_traits_D_std___std__QEAAAEAV01__K_Z) {
    uint64_t ostream = A0;   // A0 is rcx, which a call into the guest changes
    os_put_integer(c, ostream, 0, A1, 0);
    RET(ostream);
}
// operator<<(int) and operator<<(long): both 32 bits on Windows
CP(__6__basic_ostream_DU__char_traits_D_std___std__QEAAAEAV01_H_Z) {
    uint64_t ostream = A0;   // A0 is rcx, which a call into the guest changes
    os_put_integer(c, ostream, (int32_t)A1, (uint32_t)A1, 1);
    RET(ostream);
}
CP(__6__basic_ostream_DU__char_traits_D_std___std__QEAAAEAV01_J_Z) {
    uint64_t ostream = A0;   // A0 is rcx, which a call into the guest changes
    os_put_integer(c, ostream, (int32_t)A1, (uint32_t)A1, 1);
    RET(ostream);
}
// operator<<(unsigned int) and operator<<(unsigned long)
CP(__6__basic_ostream_DU__char_traits_D_std___std__QEAAAEAV01_I_Z) {
    uint64_t ostream = A0;   // A0 is rcx, which a call into the guest changes
    os_put_integer(c, ostream, 0, (uint32_t)A1, 0);
    RET(ostream);
}
CP(__6__basic_ostream_DU__char_traits_D_std___std__QEAAAEAV01_K_Z) {
    uint64_t ostream = A0;   // A0 is rcx, which a call into the guest changes
    os_put_integer(c, ostream, 0, (uint32_t)A1, 0);
    RET(ostream);
}
// operator<<(short) and operator<<(unsigned short)
CP(__6__basic_ostream_DU__char_traits_D_std___std__QEAAAEAV01_F_Z) {
    uint64_t ostream = A0;   // A0 is rcx, which a call into the guest changes
    os_put_integer(c, ostream, (int16_t)A1, (uint16_t)A1, 1);
    RET(ostream);
}
CP(__6__basic_ostream_DU__char_traits_D_std___std__QEAAAEAV01_G_Z) {
    uint64_t ostream = A0;   // A0 is rcx, which a call into the guest changes
    os_put_integer(c, ostream, 0, (uint16_t)A1, 0);
    RET(ostream);
}
// operator<<(bool): "true" / "false" under boolalpha, otherwise 1 / 0
CP(__6__basic_ostream_DU__char_traits_D_std___std__QEAAAEAV01__N_Z) {
    uint64_t ostream = A0;
    int value = (uint8_t)A1 != 0;
    if (rd32(os_ios(ostream) + IB_FLAGS) & F_BOOLALPHA) {
        const char *name = value ? "true" : "false";
        os_put_field(c, ostream, name, strlen(name));
    } else {
        os_put_integer(c, ostream, value, (uint64_t)value, 1);
    }
    RET(ostream);
}
// operator<<(const void *): as Microsoft's %p prints it, 16 upper-case hex digits
CP(__6__basic_ostream_DU__char_traits_D_std___std__QEAAAEAV01_PEBX_Z) {
    uint64_t ostream = A0;   // A0 is rcx, which a call into the guest changes
    char digits[24];
    int length = snprintf(digits, sizeof digits, "%016llX", (unsigned long long)A1);
    os_put_field(c, ostream, digits, (size_t)length);
    RET(ostream);
}
// operator<<(ostream &(*manipulator)(ostream &)), for std::endl and the like: whatever the manipulator returns
CP(__6__basic_ostream_DU__char_traits_D_std___std__QEAAAEAV01_P6AAEAV01_AEAV01__Z_Z) {
    uint64_t ostream = A0;
    uint64_t manipulator = A1;
    RET(guest_call(c, manipulator, 1, &ostream));
}
// operator<<(ios_base &(*manipulator)(ios_base &)), for std::hex and the like: applied to the stream's ios_base
CP(__6__basic_ostream_DU__char_traits_D_std___std__QEAAAEAV01_P6AAEAVios_base_1_AEAV21__Z_Z) {
    uint64_t ostream = A0;
    uint64_t manipulator = A1;
    uint64_t ios = os_ios(ostream);
    guest_call(c, manipulator, 1, &ios);
    RET(ostream);
}
// write(text, count): unformatted. A stream that isn't good, or a buffer that takes less, becomes bad.
CP(_write___basic_ostream_DU__char_traits_D_std___std__QEAAAEAV12_PEBD_J_Z) {
    uint64_t ostream = A0;
    uint64_t text = A1;
    int64_t count = (int64_t)A2;
    uint64_t ios = os_ios(ostream);
    uint64_t stream_buffer = rd64(ios + IOS_STRBUF);
    uint32_t state = rd32(ios + IB_STATE);
    if (state || !stream_buffer) {
        ios_clear(ios, state | BADBIT);
        RET(ostream);
        return;
    }
    uint64_t tie = rd64(ios + IOS_TIE);
    if (tie && tie != ostream)
        os_flush(c, tie);
    if ((int64_t)vcall(c, stream_buffer, V_XSPUTN, 2, text, (uint64_t)count) != count)
        ios_clear(ios, rd32(ios + IB_STATE) | BADBIT);
    RET(ostream);
}
// tellp(): the buffer's put position (pubseekoff(0, cur, out)), or -1 once the stream has failed; an fpos returned
// through the hidden pointer
enum { SEEK_DIR_CUR = 1, OPEN_MODE_OUT = 2 };
CP(_tellp___basic_ostream_DU__char_traits_D_std___std__QEAA_AV__fpos_U_Mbstatet___2_XZ) {
    uint64_t ostream = A0;
    uint64_t result = A1;
    uint64_t ios = os_ios(ostream);
    uint64_t stream_buffer = rd64(ios + IOS_STRBUF);
    if ((rd32(ios + IB_STATE) & (FAILBIT | BADBIT)) || !stream_buffer) {
        wr64(result, (uint64_t)-1);
        wr64(result + 8, 0);
        wr64(result + 16, 0);
        RET(result);
        return;
    }
    uint64_t seekoff = rd64(rd64(stream_buffer) + 8ull * V_SEEKOFF);
    uint64_t arguments[5] = { stream_buffer, result, 0, SEEK_DIR_CUR, OPEN_MODE_OUT };
    guest_call(c, seekoff, 5, arguments);
    RET(result);
}

// ---------------- threads, time, errors ----------------
CP(_Thrd_id) {
    RET(rt_thread_id());
}
// _Thrd_sleep(const xtime *until): { int64 sec, long nsec }, an absolute UTC time
CP(_Thrd_sleep) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    int64_t nanoseconds = ((int64_t)rd64(A0) - now.tv_sec) * 1000000000ll + ((int32_t)rd32(A0 + 8) - now.tv_nsec);
    if (nanoseconds > 0) {
        struct timespec duration = { nanoseconds / 1000000000ll, nanoseconds % 1000000000ll };
        nanosleep(&duration, NULL);
    }
}
CP(_Thrd_yield) {
    sched_yield();
}
// the same clock as QueryPerformanceCounter/Frequency (kernel32.c)
CP(_Query_perf_frequency) {
    RET(1000000000ull);
}
CP(_Query_perf_counter) {
    RET(host_uptime_ns());
}
// _Xtime_get_ticks(): 100 ns units since 1970
CP(_Xtime_get_ticks) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    RET((uint64_t)now.tv_sec * 10000000ull + (uint64_t)now.tv_nsec / 100);
}
CP(__Random_device_std__YAIXZ) {
    RET(arc4random());
}
static pthread_mutex_t shared_ptr_mutex = PTHREAD_MUTEX_INITIALIZER;
CP(_Lock_shared_ptr_spin_lock) {
    pthread_mutex_lock(&shared_ptr_mutex);
}
CP(_Unlock_shared_ptr_spin_lock) {
    pthread_mutex_unlock(&shared_ptr_mutex);
}
// ---------------- <mutex>, <condition_variable>, <thread> ----------------
// std::mutex keeps _Mtx_internal_imp_t in place (80 bytes); ours is { +0 type, +8 host lock (created on first use),
// +16 owner thread id, +20 recursion count }. The host lock is recursive; plain mutexes just never relock.
// std::condition_variable's _Cnd_internal_imp_t (72 bytes): { +0 host condition variable }. _Mtx_t / _Cnd_t are
// pointers to these (_Mtx_init / _Cnd_init allocate one).
enum { MTX_TYPE = 0, MTX_HOST = 8, MTX_OWNER = 16, MTX_COUNT = 20, MTX_OURS = 24, MTX_SIZE = 80 };
enum { CND_HOST = 0, CND_SIZE = 72 };
// Results
enum { THRD_SUCCESS = 0, THRD_BUSY = 1, THRD_TIMEDOUT = 2, THRD_ERROR = 4 };
typedef struct {
    pthread_mutex_t mutex;
} HostMtx;
static pthread_mutex_t *mtx_host(uint64_t mtx) {
    uint64_t host = __atomic_load_n((uint64_t *)PTR(mtx + MTX_HOST), __ATOMIC_ACQUIRE);
    if (host)
        return PTR(host);
    HostMtx *created = malloc(sizeof *created);
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&created->mutex, &attr);
    pthread_mutexattr_destroy(&attr);
    // another thread may have created the lock meanwhile: then theirs is the one to use
    uint64_t expected = 0;
    if (!__atomic_compare_exchange_n((uint64_t *)PTR(mtx + MTX_HOST), &expected, G(created), 0, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE)) {
        pthread_mutex_destroy(&created->mutex);
        free(created);
        return PTR(expected);
    }
    return &created->mutex;
}
CP(_Mtx_init_in_situ) {
    memset(PTR(A0), 0, MTX_OURS);
    wr32(A0 + MTX_TYPE, (uint32_t)A1);
}
CP(_Mtx_destroy_in_situ) {
    uint64_t host = rd64(A0 + MTX_HOST);
    if (host) {
        pthread_mutex_destroy(PTR(host));
        free(PTR(host));
        wr64(A0 + MTX_HOST, 0);
    }
}
CP(_Mtx_init) {
    uint64_t mtx = G(calloc(1, MTX_SIZE));
    wr32(mtx + MTX_TYPE, (uint32_t)A1);
    wr64(A0, mtx);
    RET(THRD_SUCCESS);
}
CP(_Mtx_destroy) {
    if (A0) {
        uint64_t host = rd64(A0 + MTX_HOST);
        if (host) {
            pthread_mutex_destroy(PTR(host));
            free(PTR(host));
        }
        free(PTR(A0));
    }
}
static void mtx_locked(uint64_t mtx) {
    wr32(mtx + MTX_OWNER, rt_thread_id());
    wr32(mtx + MTX_COUNT, rd32(mtx + MTX_COUNT) + 1);
}
static void mtx_unlocking(uint64_t mtx) {
    uint32_t count = rd32(mtx + MTX_COUNT) - 1;
    wr32(mtx + MTX_COUNT, count);
    if (!count)
        wr32(mtx + MTX_OWNER, 0);
}
CP(_Mtx_lock) {
    pthread_mutex_lock(mtx_host(A0));
    mtx_locked(A0);
    RET(THRD_SUCCESS);
}
CP(_Mtx_trylock) {
    if (pthread_mutex_trylock(mtx_host(A0))) {
        RET(THRD_BUSY);
        return;
    }
    mtx_locked(A0);
    RET(THRD_SUCCESS);
}
CP(_Mtx_unlock) {
    mtx_unlocking(A0);
    pthread_mutex_unlock(mtx_host(A0));
    RET(THRD_SUCCESS);
}
CP(_Mtx_current_owns) {
    RET(rd32(A0 + MTX_COUNT) && rd32(A0 + MTX_OWNER) == rt_thread_id());
}
static pthread_cond_t *cnd_host(uint64_t cnd) {
    uint64_t host = __atomic_load_n((uint64_t *)PTR(cnd + CND_HOST), __ATOMIC_ACQUIRE);
    if (host)
        return PTR(host);
    pthread_cond_t *created = malloc(sizeof *created);
    pthread_cond_init(created, NULL);
    // another thread may have created the condition variable meanwhile: then theirs is the one to use
    uint64_t expected = 0;
    if (!__atomic_compare_exchange_n((uint64_t *)PTR(cnd + CND_HOST), &expected, G(created), 0, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE)) {
        pthread_cond_destroy(created);
        free(created);
        return PTR(expected);
    }
    return created;
}
CP(_Cnd_init_in_situ) {
    wr64(A0 + CND_HOST, 0);
}
CP(_Cnd_destroy_in_situ) {
    uint64_t host = rd64(A0 + CND_HOST);
    if (host) {
        pthread_cond_destroy(PTR(host));
        free(PTR(host));
        wr64(A0 + CND_HOST, 0);
    }
}
CP(_Cnd_init) {
    wr64(A0, G(calloc(1, CND_SIZE)));
    RET(THRD_SUCCESS);
}
CP(_Cnd_destroy) {
    if (A0) {
        uint64_t host = rd64(A0 + CND_HOST);
        if (host) {
            pthread_cond_destroy(PTR(host));
            free(PTR(host));
        }
        free(PTR(A0));
    }
}
// waiting releases the mutex fully (a recursive one included) and restores its owner and count afterwards
static int cnd_wait(uint64_t cnd, uint64_t mtx, const struct timespec *until) {
    uint32_t owner = rd32(mtx + MTX_OWNER);
    uint32_t count = rd32(mtx + MTX_COUNT);
    pthread_mutex_t *host_mutex = mtx_host(mtx);
    for (uint32_t i = 1; i < count; i++)
        pthread_mutex_unlock(host_mutex);
    wr32(mtx + MTX_OWNER, 0);
    wr32(mtx + MTX_COUNT, 0);
    int result =
        until ? pthread_cond_timedwait(cnd_host(cnd), host_mutex, until) : pthread_cond_wait(cnd_host(cnd), host_mutex);
    for (uint32_t i = 1; i < count; i++)
        pthread_mutex_lock(host_mutex);
    wr32(mtx + MTX_OWNER, owner);
    wr32(mtx + MTX_COUNT, count);
    return result == ETIMEDOUT ? THRD_TIMEDOUT : THRD_SUCCESS;
}
CP(_Cnd_wait) {
    RET(cnd_wait(A0, A1, NULL));
}
// _Cnd_timedwait(cnd, mtx, const xtime *until): { int64 sec, long nsec }, absolute UTC
CP(_Cnd_timedwait) {
    struct timespec until = { (time_t)rd64(A2), (long)(int32_t)rd32(A2 + 8) };
    RET(cnd_wait(A0, A1, &until));
}
CP(_Cnd_signal) {
    pthread_cond_signal(cnd_host(A0));
    RET(THRD_SUCCESS);
}
CP(_Cnd_broadcast) {
    pthread_cond_broadcast(cnd_host(A0));
    RET(THRD_SUCCESS);
}
// notify_all_at_thread_exit: notified now (the waiters recheck their predicate)
CP(_Cnd_do_broadcast_at_thread_exit) {
    pthread_cond_broadcast(cnd_host(A0));
}
// _Thrd_start(_Thrd_t *out { handle, id }, unsigned (*fn)(void *), void *arg)
uint64_t rt_create_thread(uint64_t stack, uint64_t start, uint64_t param, uint32_t flags, uint32_t *thread_id);
CP(_Thrd_start) {
    uint32_t thread_id = 0;
    uint64_t handle = rt_create_thread(0, A1, A2, 0, &thread_id);
    if (!handle) {
        RET(THRD_ERROR);
        return;
    }
    wr64(A0, handle);
    wr32(A0 + 8, thread_id);
    RET(THRD_SUCCESS);
}
// _Thrd_join(_Thrd_t (passed by reference: 16 bytes), int *result)
void I_kernel32_dll_WaitForSingleObject(CPU *);
void I_kernel32_dll_GetExitCodeThread(CPU *);
void I_kernel32_dll_CloseHandle(CPU *);
CP(_Thrd_join) {
    uint64_t handle = rd64(A0);
    uint64_t result = A1;
    uint64_t saved_rsp = c->rsp;
    c->rcx = handle;
    c->rdx = 0xFFFFFFFFull;   // INFINITE
    I_kernel32_dll_WaitForSingleObject(c);
    uint32_t code = 0;
    uint64_t code_address = G(&code);
    c->rcx = handle;
    c->rdx = code_address;
    I_kernel32_dll_GetExitCodeThread(c);
    c->rcx = handle;
    I_kernel32_dll_CloseHandle(c);
    c->rsp = saved_rsp;
    if (result)
        wr32(result, code);
    RET(THRD_SUCCESS);
}
CP(_Thrd_detach) {
    c->rcx = rd64(A0);
    I_kernel32_dll_CloseHandle(c);
    RET(THRD_SUCCESS);
}
// std::_Lockit: one recursive lock per kind (+0 the kind)
enum { LOCKIT_KINDS = 8 };
static pthread_mutex_t lockit[LOCKIT_KINDS];
static pthread_once_t lockit_once = PTHREAD_ONCE_INIT;
static void lockit_init(void) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    for (int i = 0; i < LOCKIT_KINDS; i++)
        pthread_mutex_init(&lockit[i], &attr);
}
CP(__0_Lockit_std__QEAA_H_Z) {
    pthread_once(&lockit_once, lockit_init);
    wr32(A0, (uint32_t)A1);
    pthread_mutex_lock(&lockit[A1 & (LOCKIT_KINDS - 1)]);
    RET(A0);
}
CP(__1_Lockit_std__QEAA_XZ) {
    pthread_mutex_unlock(&lockit[rd32(A0) & (LOCKIT_KINDS - 1)]);
}
CP(_uncaught_exception_std__YA_NXZ) {
    RET(0);
}
static void cxx_error(CPU *c, const char *what, uint64_t message) {
    rt_log("[msvcp] std::%s%s%s\n", what, message ? ": " : "", message ? (const char *)PTR(message) : "");
    rt_backtrace(c);
    abort();
}
CP(__Xout_of_range_std__YAXPEBD_Z) {
    cxx_error(c, "out_of_range", A0);
}
CP(__Xlength_error_std__YAXPEBD_Z) {
    cxx_error(c, "length_error", A0);
}
CP(__Xbad_alloc_std__YAXXZ) {
    cxx_error(c, "bad_alloc", 0);
}
CP(__Xbad_function_call_std__YAXXZ) {
    cxx_error(c, "bad_function_call", 0);
}
CP(__Throw_C_error_std__YAXH_Z) {
    rt_log("[msvcp] std::_Throw_C_error(%d)\n", (int)A0);
    cxx_error(c, "system_error", 0);
}
CP(__Throw_Cpp_error_std__YAXH_Z) {
    rt_log("[msvcp] std::_Throw_Cpp_error(%d)\n", (int)A0);
    cxx_error(c, "system_error", 0);
}
CP(__Xinvalid_argument_std__YAXPEBD_Z) {
    cxx_error(c, "invalid_argument", A0);
}
CP(__Xruntime_error_std__YAXPEBD_Z) {
    cxx_error(c, "runtime_error", A0);
}
CP(__Xoverflow_error_std__YAXPEBD_Z) {
    cxx_error(c, "overflow_error", A0);
}
// _Syserror_map(error code): the message std::system_error's what() starts with. Microsoft's numbers aren't the
// host's, so it's the number itself.
CP(__Syserror_map_std__YAPEBDH_Z) {
    static __thread char message[32];
    snprintf(message, sizeof message, "error %d", (int)A0);
    RET(G(message));
}

// ---------------- locale, facets, time_get ----------------
// Enough of Microsoft's locale machinery for inline use_facet<time_get> and std::get_time. A locale is { pad,
// _Locimp * } (16 bytes); the _Locimp is itself a facet: vftable { dtor, _Incref, _Decref }, _Myrefs +8, _Facetvec
// +0x10, _Facetcount +0x18, _Catmask +0x20, _Xparent +0x24. Ours holds no facets, so use_facet falls through to
// the facet's _Getcat, which makes one.
enum { FACET_VFT = 0, FACET_REFS = 8, FACET_SIZE = 16, LOCIMP_CATMASK = 0x20, LOCIMP_SIZE = 0x60 };
enum { LOCALE_LOCIMP = 8 };
#define LC_ALL_MASK 0x3f     // every category
#define LC_TIME_CATEGORY 5   // what _Getcat answers for time_get
static void facet_dtor(CPU *c) {
    RET(A0);
}
static void facet_incref(CPU *c) {
}
static void facet_decref(CPU *c) {   // never freed
    RET(0);
}
static uint64_t facet_vft(void) {
    static uint64_t vftable[3];
    if (!vftable[0]) {
        vftable[0] = rt_host_fn(facet_dtor, "std::locale::facet (dtor)");
        vftable[1] = rt_host_fn(facet_incref, "std::locale::facet::_Incref");
        vftable[2] = rt_host_fn(facet_decref, "std::locale::facet::_Decref");
    }
    return G(vftable);
}
static uint64_t new_facet(size_t size) {
    uint64_t facet = G(calloc(1, size < FACET_SIZE ? FACET_SIZE : size));
    wr64(facet + FACET_VFT, facet_vft());
    wr32(facet + FACET_REFS, 1);
    return facet;
}
static uint64_t the_locimp(void) {
    static uint64_t locimp;
    if (!locimp) {
        locimp = new_facet(LOCIMP_SIZE);
        wr32(locimp + LOCIMP_CATMASK, LC_ALL_MASK);
    }
    return locimp;
}
CP(_getloc_ios_base_std__QEBA_AVlocale_2_XZ) {
    wr64(A1, 0);
    wr64(A1 + LOCALE_LOCIMP, the_locimp());
    RET(A1);
}
CP(__Getgloballocale_locale_std__CAPEAV_Locimp_12_XZ) {
    RET(the_locimp());
}
// locale::id::operator size_t: an id per id object (kept here: the object may sit in read-only memory)
enum { LOCALE_ID_MAX = 64, LOCALE_ID_FIRST = 40 };
CP(__Bid_locale_std__QEAA_KXZ) {
    static uint64_t keys[LOCALE_ID_MAX];
    static int id_count;
    static pthread_mutex_t ids_mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&ids_mutex);
    int i = 0;
    while (i < id_count && keys[i] != A0)
        i++;
    if (i == id_count && id_count < LOCALE_ID_MAX)
        keys[id_count++] = A0;
    pthread_mutex_unlock(&ids_mutex);
    RET(LOCALE_ID_FIRST + i);
}
CP(__7ios_base_std__QEBA_NXZ) {   // operator!
    RET((rd32(A0 + IB_STATE) & (FAILBIT | BADBIT)) != 0);
}
// locale::getloc for a stream buffer: the one locale there is, through the hidden pointer
CP(_getloc___basic_streambuf_DU__char_traits_D_std___std__QEBA_AVlocale_2_XZ) {
    uint64_t result = A1;
    wr64(result, 0);
    wr64(result + LOCALE_LOCIMP, the_locimp());
    RET(result);
}

// codecvt<char, char, _Mbstatet>: char to char, which converts nothing ("noconv"). A filebuf asks for it, sees
// always_noconv() and then reads and writes bytes as they are. Its vftable, after the facet's three: do_always_noconv,
// do_max_length, do_encoding, do_in, do_out, do_unshift, do_length.
enum { CODECVT_OK = 0, CODECVT_NOCONV = 3 };
#define LC_CTYPE_CATEGORY 2   // what _Getcat answers for codecvt
static void codecvt_always_noconv(CPU *c) {
    RET(1);
}
static void codecvt_one(CPU *c) {   // do_max_length, do_encoding: a char is one byte
    RET(1);
}
// do_in / do_out(state, from, from_end, &from_next, to, to_end, &to_next): nothing done, both "next"s at the start
static void codecvt_convert(CPU *c) {
    uint64_t from = A2;
    uint64_t from_next = AN(4);
    uint64_t to = AN(5);
    uint64_t to_next = AN(7);
    wr64(from_next, from);
    wr64(to_next, to);
    RET(CODECVT_NOCONV);
}
// do_unshift(state, to, to_end, &to_next): no shift state to end
static void codecvt_unshift(CPU *c) {
    uint64_t to = A2;
    uint64_t to_next = AN(4);
    wr64(to_next, to);
    RET(CODECVT_NOCONV);
}
// do_length(state, from, from_end, max): as many bytes as there are, up to max
static void codecvt_length(CPU *c) {
    uint64_t available = A3 - A2;
    uint64_t max = AN(4);
    RET(available < max ? available : max);
}
static uint64_t codecvt_vft(void) {
    static uint64_t vftable[10];
    if (!vftable[0]) {
        uint64_t facet_functions = facet_vft();
        vftable[0] = rd64(facet_functions);
        vftable[1] = rd64(facet_functions + 8);
        vftable[2] = rd64(facet_functions + 16);
        vftable[3] = rt_host_fn(codecvt_always_noconv, "std::codecvt::do_always_noconv");
        vftable[4] = rt_host_fn(codecvt_one, "std::codecvt::do_max_length");
        vftable[5] = rt_host_fn(codecvt_one, "std::codecvt::do_encoding");
        vftable[6] = rt_host_fn(codecvt_convert, "std::codecvt::do_in");
        vftable[7] = rt_host_fn(codecvt_convert, "std::codecvt::do_out");
        vftable[8] = rt_host_fn(codecvt_unshift, "std::codecvt::do_unshift");
        vftable[9] = rt_host_fn(codecvt_length, "std::codecvt::do_length");
    }
    return G(vftable);
}
// codecvt<char, char, _Mbstatet>::_Getcat(&psave, locale): a new facet for use_facet to keep; LC_CTYPE
CP(__Getcat___codecvt_DDU_Mbstatet___std__SA_KPEAPEBVfacet_locale_2_PEBV42__Z) {
    if (A0 && !rd64(A0)) {
        uint64_t facet = new_facet(0x40);
        wr64(facet + FACET_VFT, codecvt_vft());
        wr64(A0, facet);
    }
    RET(LC_CTYPE_CATEGORY);
}
// The facet's public functions, which call its virtual ones in Microsoft's library: the same answers here.
CP(_always_noconv_codecvt_base_std__QEBA_NXZ) {
    codecvt_always_noconv(c);
}
CP(_in___codecvt_DDU_Mbstatet___std__QEBAHAEAU_Mbstatet__PEBD1AEAPEBDPEAD3AEAPEAD_Z) {
    codecvt_convert(c);
}
CP(_out___codecvt_DDU_Mbstatet___std__QEBAHAEAU_Mbstatet__PEBD1AEAPEBDPEAD3AEAPEAD_Z) {
    codecvt_convert(c);
}
CP(_unshift___codecvt_DDU_Mbstatet___std__QEBAHAEAU_Mbstatet__PEAD1AEAPEAD_Z) {
    codecvt_unshift(c);
}

// _Locinfo::_Getcvt(): the "C" locale's conversion info, a _Cvtvec { _Page, _Mbcurmax, _Isclocale,
// _Isleadbyte[32] } through the hidden pointer
CP(__Getcvt__Locinfo_std__QEBA_AU_Cvtvec__XZ) {
    uint64_t result = A1;
    const uint32_t cvtvec_size = 44;
    memset(PTR(result), 0, cvtvec_size);
    wr32(result + 4, 1);   // _Mbcurmax: one byte a character
    wr32(result + 8, 1);   // _Isclocale
    RET(result);
}
// _Mbrtowc(&wide, text, count, state, cvtvec): one byte to one wide character, as the "C" locale does; returns the
// bytes used (0 for the terminating zero, -2 for no bytes)
CP(_Mbrtowc) {
    uint64_t wide = A0;
    uint64_t text = A1;
    uint64_t count = A2;
    if (!text) {
        RET(0);
        return;
    }
    if (!count) {
        RET((uint32_t)-2);
        return;
    }
    uint8_t byte = rd8(text);
    if (wide)
        wr16(wide, byte);
    RET(byte ? 1 : 0);
}
// _Locinfo::_W_Getdays() and _W_Getmonths(): the "C" locale's names, as ":short:long" pairs in UTF-16
static uint64_t wide_names(uint16_t **cache, const char *names) {
    if (!*cache)
        *cache = utf8_to_w16(names);   // kept for the process's life, as the caller only reads it
    return G(*cache);
}
CP(__W_Getdays__Locinfo_std__QEBAPEBGXZ) {
    static uint16_t *days;
    RET(wide_names(&days, ":Sun:Sunday:Mon:Monday:Tue:Tuesday:Wed:Wednesday:Thu:Thursday:Fri:Friday:Sat:Saturday"));
}
CP(__W_Getmonths__Locinfo_std__QEBAPEBGXZ) {
    static uint16_t *months;
    RET(wide_names(&months, ":Jan:January:Feb:February:Mar:March:Apr:April:May:May:Jun:June:Jul:July:Aug:August"
                            ":Sep:September:Oct:October:Nov:November:Dec:December"));
}

// time_get<char>::_Getcat(&psave, locale): a new facet for use_facet to keep; LC_TIME
CP(__Getcat___time_get_DV__istreambuf_iterator_DU__char_traits_D_std___std___std__SA_KPEAPEBVfacet_locale_2_PEBV42__Z) {
    if (A0 && !rd64(A0))
        wr64(A0, new_facet(0x40));
    RET(LC_TIME_CATEGORY);
}

// time_get::get(&result, first, last, ios, &err, tm *, fmt, fmt_end): istreambuf_iterator { streambuf *, _Got, _Val }
// by address; the strftime-style directives get_time uses, read one character of lookahead at a time
#define IN_NOT_READ (-2)   // In.lookahead: the lookahead character hasn't been fetched yet
typedef struct {
    CPU *c;
    uint64_t streambuf;   // NULL once the iterator reached the end
    int lookahead;
} In;
static int in_peek(In *in) {
    if (!in->streambuf)
        return EOF_;
    if (in->lookahead == IN_NOT_READ)
        in->lookahead = sb_sgetc(in->c, in->streambuf);
    return in->lookahead;
}
static void in_next(In *in) {
    if (in->streambuf) {
        sb_sbumpc(in->c, in->streambuf);
        in->lookahead = IN_NOT_READ;
    }
}
static void in_skip_whitespace(In *in) {
    int ch;
    while ((ch = in_peek(in)) != EOF_ && (ch == ' ' || (ch >= 9 && ch <= 13)))
        in_next(in);
}
// an optionally signed number of at most max_digits digits
static int in_number(In *in, int max_digits, int *out) {
    int value = 0;
    int digits = 0;
    int negative = 0;
    int ch = in_peek(in);
    if (ch == '-' || ch == '+') {
        negative = ch == '-';
        in_next(in);
    }
    while (digits < max_digits && (ch = in_peek(in)) >= '0' && ch <= '9') {
        value = value * 10 + (ch - '0');
        digits++;
        in_next(in);
    }
    *out = negative ? -value : value;
    return digits > 0;
}
// a word that is the start (three letters or more, any case) of one of the names: its index
static int in_name(In *in, const char *const *names, int count, int *out) {
    char word[16];
    int length = 0;
    int ch;
    while (length < 15 && (ch = in_peek(in)) != EOF_ && ((ch | 32) >= 'a' && (ch | 32) <= 'z')) {
        word[length++] = (char)(ch | 32);
        in_next(in);
    }
    word[length] = 0;
    for (int i = 0; i < count; i++)
        if (length >= 3 && !strncasecmp(word, names[i], (size_t)length)) {
            *out = i;
            return 1;
        }
    return 0;
}
static const char *const MONTH_NAMES[] = { "january", "february", "march",     "april",   "may",      "june",
                                   "july",    "august",   "september", "october", "november", "december" };
static const char *const DAY_NAMES[] = { "sunday", "monday", "tuesday", "wednesday", "thursday", "friday", "saturday" };
// struct tm, as Microsoft lays it out
enum { TM_SEC = 0, TM_MIN = 4, TM_HOUR = 8, TM_MDAY = 12, TM_MON = 16, TM_YEAR = 20, TM_WDAY = 24, TM_YDAY = 28 };
static int parse_time(In *in, const char *format, const char *format_end, uint64_t tm) {
    int value;
    while (format < format_end) {
        char ch = *format++;
        if (ch == ' ' || (ch >= 9 && ch <= 13)) {
            in_skip_whitespace(in);
            continue;
        }
        if (ch != '%' || format == format_end) {
            if (in_peek(in) != (uint8_t)ch)
                return 0;
            in_next(in);
            continue;
        }
        char directive = *format++;
        if (directive == 'E' || directive == 'O') {
            if (format == format_end)
                return 0;
            directive = *format++;
        }
        switch (directive) {
        case 'Y':
            if (!in_number(in, 4, &value))
                return 0;
            wr32(tm + TM_YEAR, (uint32_t)(value - 1900));
            break;
        case 'y':
            if (!in_number(in, 2, &value))
                return 0;
            wr32(tm + TM_YEAR, (uint32_t)(value < 69 ? value + 100 : value));
            break;
        case 'm':
            if (!in_number(in, 2, &value))
                return 0;
            wr32(tm + TM_MON, (uint32_t)(value - 1));
            break;
        case 'd':
        case 'e':
            in_skip_whitespace(in);
            if (!in_number(in, 2, &value))
                return 0;
            wr32(tm + TM_MDAY, (uint32_t)value);
            break;
        case 'H':
            if (!in_number(in, 2, &value))
                return 0;
            wr32(tm + TM_HOUR, (uint32_t)value);
            break;
        case 'I':
            if (!in_number(in, 2, &value))
                return 0;
            wr32(tm + TM_HOUR, (uint32_t)(value % 12));
            break;
        case 'M':
            if (!in_number(in, 2, &value))
                return 0;
            wr32(tm + TM_MIN, (uint32_t)value);
            break;
        case 'S':
            if (!in_number(in, 2, &value))
                return 0;
            wr32(tm + TM_SEC, (uint32_t)value);
            break;
        case 'j':
            if (!in_number(in, 3, &value))
                return 0;
            wr32(tm + TM_YDAY, (uint32_t)(value - 1));
            break;
        case 'b':
        case 'B':
        case 'h':
            if (!in_name(in, MONTH_NAMES, 12, &value))
                return 0;
            wr32(tm + TM_MON, (uint32_t)value);
            break;
        case 'a':
        case 'A':
            if (!in_name(in, DAY_NAMES, 7, &value))
                return 0;
            wr32(tm + TM_WDAY, (uint32_t)value);
            break;
        case 'p': {
            // "a", "p", "am" or "pm" in any case; pm moves the hour to the afternoon
            int first_letter = in_peek(in) | 32;
            if (first_letter != 'a' && first_letter != 'p')
                return 0;
            in_next(in);
            if ((in_peek(in) | 32) == 'm')
                in_next(in);
            if (first_letter == 'p')
                wr32(tm + TM_HOUR, rd32(tm + TM_HOUR) % 12 + 12);
            break;
        }
        case 'T':
            if (!parse_time(in, "%H:%M:%S", &"%H:%M:%S"[8], tm))
                return 0;
            break;
        case 'R':
            if (!parse_time(in, "%H:%M", &"%H:%M"[5], tm))
                return 0;
            break;
        case 'D':
            if (!parse_time(in, "%m/%d/%y", &"%m/%d/%y"[8], tm))
                return 0;
            break;
        case 'F':
            if (!parse_time(in, "%Y-%m-%d", &"%Y-%m-%d"[8], tm))
                return 0;
            break;
        case 'n':
        case 't':
            in_skip_whitespace(in);
            break;
        case '%':
            if (in_peek(in) != '%')
                return 0;
            in_next(in);
            break;
        default:
            rt_log("[msvcp] get_time: %%%c not supported\n", directive);
            return 0;
        }
    }
    return 1;
}
CP(_get___time_get_DV__istreambuf_iterator_DU__char_traits_D_std___std___std__QEBA_AV__istreambuf_iterator_DU__char_traits_D_std___2_V32_0AEAVios_base_2_AEAHPEAUtm__PEBD4_Z) {
    uint64_t result = A1;
    uint64_t first = A2;
    uint64_t state_address = AN(5);
    uint64_t tm = AN(6);
    uint64_t format = AN(7);
    uint64_t format_end = AN(8);
    In in = { c, rd64(first), IN_NOT_READ };
    int ok = parse_time(&in, PTR(format), PTR(format_end), tm);
    uint32_t state = rd32(state_address);
    if (!ok)
        state |= FAILBIT;
    if (in_peek(&in) == EOF_) {
        state |= EOFBIT;
        in.streambuf = 0;
    }
    wr32(state_address, state);
    wr64(result, in.streambuf);
    wr64(result + 8, 0);
    RET(result);
}

// ---------------- ios_base::xalloc / iword / pword ----------------
// The per-stream arrays a library keeps its own stream state in (OpenVDB tags its streams this way). Kept beside the
// stream: one node per (stream, index), found by a list walk; nodes live as long as the process.
static _Atomic int ios_xalloc_next;
typedef struct IosSlot {
    struct IosSlot *next;
    uint64_t ios;
    int index;
    int32_t word;
    uint64_t pointer;
} IosSlot;
static IosSlot *ios_slots;
static pthread_mutex_t ios_slots_mutex = PTHREAD_MUTEX_INITIALIZER;
static IosSlot *ios_slot(uint64_t ios, int index) {
    pthread_mutex_lock(&ios_slots_mutex);
    IosSlot *slot = ios_slots;
    while (slot && !(slot->ios == ios && slot->index == index))
        slot = slot->next;
    if (!slot) {
        slot = calloc(1, sizeof *slot);
        slot->ios = ios;
        slot->index = index;
        slot->next = ios_slots;
        ios_slots = slot;
    }
    pthread_mutex_unlock(&ios_slots_mutex);
    return slot;
}
CP(_xalloc_ios_base_std__SAHXZ) {
    RET((uint32_t)ios_xalloc_next++);
}
CP(_iword_ios_base_std__QEAAAEAJH_Z) {
    RET(G(&ios_slot(A0, (int)A1)->word));
}
CP(_pword_ios_base_std__QEAAAEAPEAXH_Z) {
    RET(G(&ios_slot(A0, (int)A1)->pointer));
}
CP(_precision_ios_base_std__QEBA_JXZ) {
    RET(rd64(A0 + IB_PREC));
}
CP(_precision_ios_base_std__QEAA_J_J_Z) {
    uint64_t old = rd64(A0 + IB_PREC);
    wr64(A0 + IB_PREC, A1);
    RET(old);
}

// ---------------- data imports ----------------
// Objects the game imports as data: its import slot must hold the object's address, not a function's (rt.c asks
// here before it binds a slot). std::cout and std::cerr are streams over the base stream buffer, which takes nothing:
// what the game prints there is dropped. locale::id objects and std::_Raise_handler are words the game reads.
uint64_t rt_data_import(const char *name) {
    static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    static struct {
        uint8_t ostream[0x68];
        uint8_t streambuf[0x68];
        int made;
    } streams[2];
    static uint64_t words[4];
    if (strncmp(name, "msvcp140.dll!", 13))
        return 0;
    const char *symbol = name + 13;
    int stream = !strcmp(symbol, "?cout@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A")   ? 0
            : !strcmp(symbol, "?cerr@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A") ? 1
            : !strcmp(symbol, "?clog@std@@3V?$basic_ostream@DU?$char_traits@D@std@@@1@A") ? 1
                                                                                     : -1;
    if (stream >= 0) {
        pthread_mutex_lock(&mutex);
        if (!streams[stream].made) {
            CPU cpu;
            memset(&cpu, 0, sizeof cpu);
            cpu.rcx = G(streams[stream].streambuf);
            I_msvcp140_dll___0__basic_streambuf_DU__char_traits_D_std___std__IEAA_XZ(&cpu);
            cpu.rcx = G(streams[stream].ostream);
            cpu.rdx = G(streams[stream].streambuf);
            cpu.r8 = 0;
            cpu.r9 = 1;
            I_msvcp140_dll___0__basic_ostream_DU__char_traits_D_std___std__QEAA_PEAV__basic_streambuf_DU__char_traits_D_std___1__N_Z(
                &cpu);
            streams[stream].made = 1;
        }
        pthread_mutex_unlock(&mutex);
        return G(streams[stream].ostream);
    }
    if (!strcmp(symbol, "?id@?$codecvt@DDU_Mbstatet@@@std@@2V0locale@2@A"))
        return G(&words[0]);
    if (!strcmp(symbol, "?id@?$ctype@D@std@@2V0locale@2@A"))
        return G(&words[1]);
    if (!strcmp(symbol, "?_Raise_handler@std@@3P6AXAEBVexception@stdext@@@ZEA"))
        return G(&words[2]);
    return 0;
}
