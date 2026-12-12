// Native replacement switch for the win32 target (see rt32.h: natives, CALL_ORIG).
#include <stdlib.h>
#include <string.h>
#include "rt32.h"

// RT_NATIVE_OFF=all or a comma list of guest addresses (hex): those replacements are switched off and the
// translated guest code (F_<addr>__orig) runs instead. For A/B testing a native against the original.
int rt_native_enabled(uint32_t address) {
    const char *switched_off = getenv("RT_NATIVE_OFF");
    if (!switched_off || !*switched_off)
        return 1;
    if (!strcmp(switched_off, "all")) {
        rt_log("[native] 0x%x: using the translated code", address);
        return 0;
    }
    for (const char *cursor = switched_off; *cursor;) {
        char *end;
        unsigned long listed = strtoul(cursor, &end, 16);
        if (end == cursor)
            break;
        if (listed == address) {
            rt_log("[native] 0x%x: using the translated code", address);
            return 0;
        }
        cursor = *end ? end + 1 : end;   // past the comma
    }
    return 1;
}

// ---- MSVC CRT math (Visual C++ 2008 era): natives for a game's statically linked math functions ----
// The CRT's x87 paths branch on flags its helpers return across a call (call _load_CW; je ...), which translated
// code doesn't keep, and its SSE2 paths (__xxx_pentium4) are hand-written: as natives they are exact and fast.
// The cdecl entries take doubles on the stack and return in st0; the _CIxxx entries (the compiler's inline calls)
// take st0 (pow: st1 = x, st0 = y) and leave the result in st0. Map a game's addresses in its native.txt.
#include <math.h>
#define ST0 (c->st[c->top & 7])
#define ST1 (c->st[(c->top + 1) & 7])
// one math function of x: N_crt_<name> takes x as a double on the stack, N_crt_CI<name> in st0
#define CRT_MATH_FUNCTION(name, expression)                                                                            \
    void N_crt_##name(CPU *c) {                                                                                        \
        double x = ARGD(0);                                                                                            \
        FPUSH(c, expression);                                                                                          \
    }                                                                                                                  \
    void N_crt_CI##name(CPU *c) {                                                                                      \
        double x = ST0;                                                                                                \
        ST0 = expression;                                                                                              \
    }
CRT_MATH_FUNCTION(sin, sin(x))
CRT_MATH_FUNCTION(cos, cos(x))
CRT_MATH_FUNCTION(tan, tan(x))
CRT_MATH_FUNCTION(asin, asin(x))
CRT_MATH_FUNCTION(acos, acos(x))
CRT_MATH_FUNCTION(atan, atan(x))
CRT_MATH_FUNCTION(exp, exp(x))
CRT_MATH_FUNCTION(log, log(x))
CRT_MATH_FUNCTION(log10, log10(x))
CRT_MATH_FUNCTION(sqrt, sqrt(x))

void N_crt_floor(CPU *c) {
    FPUSH(c, floor(ARGD(0)));
}
void N_crt_ceil(CPU *c) {
    FPUSH(c, ceil(ARGD(0)));
}
void N_crt_pow(CPU *c) {
    FPUSH(c, pow(ARGD(0), ARGD(2)));
}
// _CIpow: x in st1, y in st0; pops one and leaves x^y in st0
void N_crt_CIpow(CPU *c) {
    double y = ST0;
    double x = ST1;
    c->top = (c->top + 1) & 7;
    ST0 = pow(x, y);
}
