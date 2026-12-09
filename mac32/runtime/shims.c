#include "host/time.h"
// libc shims: guest (i386 cdecl, 32-bit pointers) -> host arm64 libc.
// Each shim reads its arguments with ARG(slot) (slot 0 = first argument;
// a double occupies two slots) and returns in C.eax / C.edx / x87 ST(0).
#include "rt.h"
#include "tables.h"
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <errno.h>
#include <locale.h>
#include <time.h>
#include <runetype.h>

void rt_set_data_import(const char *name, uint32_t guest_addr);

#define S(n) ((char *)G2H(n))   // guest string -> host char*
#define RET(v) (C.eax = (uint32_t)(v))
#define RETF(v) FPUSH((double)(v))

// ---------- guest FILE handles ----------
// A guest FILE* is a 16-byte guest block; word 0 = index into host table.
#define GFILE_INDEX 0
#define GFILE_MARK 4   // GFILE_OPEN or GFILE_CLOSED
#define GFILE_SIZE 16
#define GFILE_OPEN 0x46494C45u   // 'FILE'
#define GFILE_CLOSED 0x434C5344u   // 'CLSD'
#define NFILES 4096   // guest FILE table; UE3 keeps many package files open while streaming
static FILE *host_files[NFILES];
static uint32_t gfile_new(FILE *host_file) {
    if (!host_file)
        return 0;
    {
        static int warned;
        static int highest_used;
        int used = 0;
        for (int i = 0; i < NFILES; i++)
            used += host_files[i] != NULL;
        if (used >= NFILES - 1 && !warned++)
            fprintf(stderr, "[file] guest FILE table full (%d)\n", NFILES);
        if (used > highest_used && (used % 32 == 0)) {
            highest_used = used;
            fprintf(stderr, "[file] open guest FILEs high-water: %d\n", used);
        }
    }
    for (int i = 0; i < NFILES; i++)
        if (!host_files[i]) {
            host_files[i] = host_file;
            uint32_t g = gmalloc(GFILE_SIZE);
            wr32(g + GFILE_INDEX, (uint32_t)i);
            wr32(g + GFILE_MARK, GFILE_OPEN);
            return g;
        }
    return 0;
}
// A closed guest FILE keeps its memory (like libc's FILE pool) with a "closed" mark; any later use
// sees a dead stream (reads/writes fail) instead of crashing. Unknown pointers are logged.
static FILE *dead_stream(void) {
    static FILE *dead;
    if (!dead)
        dead = fopen("/dev/null", "r");
    return dead;
}
static FILE *host_stream(uint32_t guest_file) {
    if (guest_file && rd32(guest_file + GFILE_MARK) == GFILE_OPEN)
        return host_files[rd32(guest_file + GFILE_INDEX)];
    static int warned;
    if (warned++ < 20)
        fprintf(stderr, "[rt] stdio on %s guest FILE* 0x%x (caller %s) - treated as a closed stream\n",
                guest_file && rd32(guest_file + GFILE_MARK) == GFILE_CLOSED ? "closed" : "unknown", guest_file,
                rt_cur ? rt_func_name(rd32(rt_cur->esp)) : "?");
    return dead_stream();
}
static void gfile_free(uint32_t guest_file) {
    host_files[rd32(guest_file + GFILE_INDEX)] = NULL;
    wr32(guest_file + GFILE_MARK, GFILE_CLOSED); /* memory kept: may be touched after close */
}

static uint32_t g_errno;
static uint32_t g_stdin;
static uint32_t g_stdout;
static uint32_t g_stderr;
static uint32_t g_tm;
static uint32_t g_lconv;
static void sync_errno(void) {
    wr32(g_errno, (uint32_t)errno);
}

// a guest wchar_t (32-bit) string -> UTF-8, for %ls / %S (BioShock Infinite)
static void w2u8(uint32_t text, char *out, size_t cap) {
    size_t used = 0;
    for (;; text += 4) {
        uint32_t ch = rd32(text);
        if (!ch)
            break;
        char utf8[4];
        int length;
        if (ch < 0x80) {
            utf8[0] = (char)ch;
            length = 1;
        } else if (ch < 0x800) {
            utf8[0] = (char)(0xC0 | (ch >> 6));
            utf8[1] = (char)(0x80 | (ch & 63));
            length = 2;
        } else if (ch < 0x10000) {
            utf8[0] = (char)(0xE0 | (ch >> 12));
            utf8[1] = (char)(0x80 | ((ch >> 6) & 63));
            utf8[2] = (char)(0x80 | (ch & 63));
            length = 3;
        } else {
            utf8[0] = (char)(0xF0 | (ch >> 18));
            utf8[1] = (char)(0x80 | ((ch >> 12) & 63));
            utf8[2] = (char)(0x80 | ((ch >> 6) & 63));
            utf8[3] = (char)(0x80 | (ch & 63));
            length = 4;
        }
        if (used + length + 1 > cap)
            break;
        memcpy(out + used, utf8, length);
        used += length;
    }
    out[used] = 0;
}
// ---------- printf-family formatting with guest varargs ----------
// va = guest address of the first variadic argument.
static int gformat(char *out, size_t cap, const char *fmt, uint32_t va) {
    size_t length = 0;
    char spec[64];
    char piece[4096];
    while (*fmt) {
        if (*fmt != '%') {
            if (length + 1 < cap)
                out[length] = *fmt;
            length++;
            fmt++;
            continue;
        }
        const char *spec_start = fmt++;
        if (*fmt == '%') {
            if (length + 1 < cap)
                out[length] = '%';
            length++;
            fmt++;
            continue;
        }
        int spec_len = 0;
        spec[spec_len++] = '%';
        int star_vals[2];
        int star_count = 0;
        while (strchr("-+ #0", *fmt))
            spec[spec_len++] = *fmt++;
        if (*fmt == '*') {
            star_vals[star_count++] = (int32_t)rd32(va);
            va += 4;
            spec[spec_len++] = '*';
            fmt++;
        } else
            while (isdigit((unsigned char)*fmt))
                spec[spec_len++] = *fmt++;
        if (*fmt == '.') {
            spec[spec_len++] = *fmt++;
            if (*fmt == '*') {
                star_vals[star_count++] = (int32_t)rd32(va);
                va += 4;
                spec[spec_len++] = '*';
                fmt++;
            } else
                while (isdigit((unsigned char)*fmt))
                    spec[spec_len++] = *fmt++;
        }
        int long_count = 0;
        int long_double = 0;
        for (;;) {
            if (*fmt == 'l') {
                long_count++;
                fmt++;
            } else if (*fmt == 'h' || *fmt == 'z' || *fmt == 't' || *fmt == 'j')
                fmt++;
            else if (*fmt == 'q') {
                long_count = 2;
                fmt++;
            } else if (*fmt == 'L') {
                long_double = 1;
                fmt++;
            } else
                break;
        }
        char conversion = *fmt++;
        int written = 0;
#define EMIT(...)                                                                                                      \
    do {                                                                                                               \
        if (star_count == 0)                                                                                           \
            written = snprintf(piece, sizeof piece, spec, __VA_ARGS__);                                                \
        else if (star_count == 1)                                                                                      \
            written = snprintf(piece, sizeof piece, spec, star_vals[0], __VA_ARGS__);                                  \
        else                                                                                                           \
            written = snprintf(piece, sizeof piece, spec, star_vals[0], star_vals[1], __VA_ARGS__);                    \
    } while (0)
        switch (conversion) {
        case 'd':
        case 'i':
            if (long_count >= 2) {
                spec[spec_len++] = 'l';
                spec[spec_len++] = 'l';
                spec[spec_len++] = conversion;
                spec[spec_len] = 0;
                EMIT((long long)rd64(va));
                va += 8;
            } else {
                spec[spec_len++] = conversion;
                spec[spec_len] = 0;
                EMIT((int32_t)rd32(va));
                va += 4;
            }
            break;
        case 'u':
        case 'x':
        case 'X':
        case 'o':
        case 'c':
            if (long_count >= 2) {
                spec[spec_len++] = 'l';
                spec[spec_len++] = 'l';
                spec[spec_len++] = conversion;
                spec[spec_len] = 0;
                EMIT((unsigned long long)rd64(va));
                va += 8;
            } else {
                spec[spec_len++] = conversion;
                spec[spec_len] = 0;
                EMIT(rd32(va));
                va += 4;
            }
            break;
        case 'e':
        case 'E':
        case 'f':
        case 'F':
        case 'g':
        case 'G':
        case 'a':
        case 'A':
            if (long_double) {
                fprintf(stderr, "[rt] long double printf unsupported\n");
                abort();
            }
            spec[spec_len++] = conversion;
            spec[spec_len] = 0;
            EMIT(rdd(va));
            va += 8;
            break;
        case 's':
        case 'S':
            spec[spec_len++] = 's';
            spec[spec_len] = 0;
            {   // %ls / %S take a wide string; plain %s takes a narrow one
                uint32_t text = rd32(va);
                va += 4;
                if (conversion == 'S' || long_count == 1) {
                    char utf8[4096];
                    if (text)
                        w2u8(text, utf8, sizeof utf8);
                    else
                        strcpy(utf8, "(null)");
                    EMIT(utf8);
                } else
                    EMIT(text ? S(text) : "(null)");
            }
            break;
        case 'p':
            strcpy(spec + spec_len, "#x");
            EMIT(rd32(va));
            va += 4;
            break;
        default:
            fprintf(stderr, "[rt] printf conversion %%%c unsupported (fmt=%s)\n", conversion, spec_start);
            abort();
        }
        for (int i = 0; i < written && i < (int)sizeof piece - 1; i++) {
            if (length + 1 < cap)
                out[length] = piece[i];
            length++;
        }
    }
    if (cap)
        out[length < cap ? length : cap - 1] = 0;
    return (int)length;
}

void I____sprintf_chk(CPU *c) {   // (char *s, int flag, size_t slen, fmt, ...)
    int n = gformat(S(ARG(0)), ARG(2), S(ARG(3)), C.esp + 4 + 16);
    MC(ARG(0), (uint32_t)n + 1);
    RET(n);
}
void I__vsnprintf(CPU *c) {   // (char *s, size_t n, fmt, va_list)
    int n = gformat(S(ARG(0)), ARG(1), S(ARG(2)), ARG(3));
    MC(ARG(0), (uint32_t)(n + 1 < (int)ARG(1) ? n + 1 : ARG(1)));
    RET(n);
}
void I__fprintf(CPU *c) {
    static char buf[1 << 16];
    int n = gformat(buf, sizeof buf, S(ARG(1)), C.esp + 4 + 8);
    RET(fputs(buf, host_stream(ARG(0))) < 0 ? -1 : n);
}
void I__fscanf(CPU *c) {   // only the single-number form Lua uses: "%f"/"%lf"/"%g"
    const char *format = S(ARG(1));
    if (!strcmp(format, "%f") || !strcmp(format, "%g")) {
        float value;
        int count = fscanf(host_stream(ARG(0)), "%f", &value);
        if (count == 1)
            wrf(ARG(2), value);
        RET(count);
    } else if (!strcmp(format, "%lf")) {
        double value;
        int count = fscanf(host_stream(ARG(0)), "%lf", &value);
        if (count == 1)
            wrd(ARG(2), value);
        RET(count);
    } else {
        fprintf(stderr, "[rt] fscanf fmt %s unsupported\n", format);
        abort();
    }
}

// ---------- string / memory ----------
void I__strlen(CPU *c) {
    RET(strlen(S(ARG(0))));
}
void I__strcmp(CPU *c) {
    RET(strcmp(S(ARG(0)), S(ARG(1))));
}
void I__memcmp(CPU *c) {
    RET(memcmp(S(ARG(0)), S(ARG(1)), ARG(2)));
}
void I__memcpy(CPU *c) {
    MC(ARG(0), ARG(2));
    memmove(S(ARG(0)), S(ARG(1)), ARG(2));
    RET(ARG(0));
}
void I__memset(CPU *c) {
    MC(ARG(0), ARG(2));
    memset(S(ARG(0)), (int)ARG(1), ARG(2));
    RET(ARG(0));
}
void I__strcpy(CPU *c) {
    MC(ARG(0), (uint32_t)strlen(S(ARG(1))) + 1);
    strcpy(S(ARG(0)), S(ARG(1)));
    RET(ARG(0));
}
void I__strcat(CPU *c) {
    MC(ARG(0) + (uint32_t)strlen(S(ARG(0))), (uint32_t)strlen(S(ARG(1))) + 1);
    strcat(S(ARG(0)), S(ARG(1)));
    RET(ARG(0));
}
void I__strncpy(CPU *c) {
    MC(ARG(0), ARG(2));
    strncpy(S(ARG(0)), S(ARG(1)), ARG(2));
    RET(ARG(0));
}
void I____strncpy_chk(CPU *c) {
    MC(ARG(0), ARG(2));
    strncpy(S(ARG(0)), S(ARG(1)), ARG(2));
    RET(ARG(0));
}
void I__strncat(CPU *c) {
    MC(ARG(0) + (uint32_t)strlen(S(ARG(0))), ARG(2) + 1);
    strncat(S(ARG(0)), S(ARG(1)), ARG(2));
    RET(ARG(0));
}
void I__strcspn(CPU *c) {
    RET(strcspn(S(ARG(0)), S(ARG(1))));
}
#define RETP(base, hp) RET((hp) ? H2G(hp) : 0)
void I__strchr(CPU *c) {
    RETP(0, strchr(S(ARG(0)), (int)ARG(1)));
}
void I__strrchr(CPU *c) {
    RETP(0, strrchr(S(ARG(0)), (int)ARG(1)));
}
void I__strstr(CPU *c) {
    RETP(0, strstr(S(ARG(0)), S(ARG(1))));
}
void I__strpbrk(CPU *c) {
    RETP(0, strpbrk(S(ARG(0)), S(ARG(1))));
}
void I__memchr(CPU *c) {
    RETP(0, memchr(S(ARG(0)), (int)ARG(1), ARG(2)));
}
void I__strtoul(CPU *c) {
    char *end;
    unsigned long value = strtoul(S(ARG(0)), &end, (int)ARG(2));
    if (ARG(1))
        wr32(ARG(1), H2G(end));
    RET(value > 0xFFFFFFFFul ? 0xFFFFFFFFu : value);
}
void I__strtod_UNIX2003(CPU *c) {
    char *end;
    double value = strtod(S(ARG(0)), &end);
    if (ARG(1))
        wr32(ARG(1), H2G(end));
    RETF(value);
}
void I____maskrune(CPU *c) {
    RET(__maskrune((int)ARG(0), ARG(1)));
}
void I____tolower(CPU *c) {
    RET(__tolower((int)ARG(0)));
}
void I____toupper(CPU *c) {
    RET(__toupper((int)ARG(0)));
}
void I____error(CPU *c) {
    RET(g_errno);
}
void I__strerror_UNIX2003(CPU *c) {
    static uint32_t message;
    if (message)
        gfree(message);
    message = gstrdup(strerror((int)ARG(0)));
    RET(message);
}

// ---------- heap ----------
// Debug aid: report who asked for an absurd allocation (≥ 1 GiB) before the heap allocator aborts.
// an ebp frame: the caller's ebp, the return address, then the arguments
#define FRAME_SAVED_EBP 0
#define FRAME_RETURN 4
#define FRAME_ARG0 8
#define FRAME_ARG1 12
static void big_check(CPU *c, uint32_t size, const char *what) {
    if (size < 0x40000000u)
        return;
    fprintf(stderr, "[rt] huge %s(%u = 0x%x) from %s (0x%x), caller %s\n  stack:", what, size, size,
            rt_func_name(c->fn), c->fn, rt_func_name(rd32(c->esp)));
    for (uint32_t frame = c->ebp, k = 0; frame > 0x1000 && k < 10; frame = rd32(frame + FRAME_SAVED_EBP), k++)
        fprintf(stderr, "\n    %s", rt_func_name(rd32(frame + FRAME_RETURN)));
    fprintf(stderr, "\n");
    // assumes the caller's frame is still the current one
    uint32_t first_arg = rd32(c->ebp + FRAME_ARG0);
    uint32_t second_arg = rd32(c->ebp + FRAME_ARG1);
    fprintf(stderr, "  frame args: 0x%x 0x%x\n  arg2 words:", first_arg, second_arg);
    for (int i = 0; second_arg > 0x1000 && i < 20; i++)
        fprintf(stderr, " %08x", rd32(second_arg + 4 * i));
    fprintf(stderr, "\n");
    // a guess: the first argument of the caller's caller is the object the size came from
    uint32_t caller_frame = rd32(c->ebp + FRAME_SAVED_EBP);
    uint32_t adapter = caller_frame > 0x1000 ? rd32(caller_frame + FRAME_ARG0) : 0;
    fprintf(stderr, "  adapter 0x%x words:", adapter);
    for (int i = 0; adapter > 0x1000 && i < 16; i++)
        fprintf(stderr, " %08x", rd32(adapter + 4 * i));
    fprintf(stderr, "\n");
}
void I__malloc(CPU *c) {
    big_check(c, ARG(0), "malloc");
    RET(gmalloc(ARG(0)));
}
void I__calloc(CPU *c) {
    uint32_t size = ARG(0) * ARG(1);
    big_check(c, size, "calloc");
    uint32_t block = gmalloc(size);
    memset(M + block, 0, size);
    RET(block);
}
void I__realloc(CPU *c) {
    big_check(c, ARG(1), "realloc");
    RET(grealloc(ARG(0), ARG(1)));
}
void I__free(CPU *c) {
    gfree(ARG(0));
}

// ---------- setjmp/longjmp, process ----------
void I__longjmp(CPU *c) {
    GJmp *jmp = gjmp_slot(ARG(0));
    jmp->val = ARG(1) ? ARG(1) : 1;
    longjmp(jmp->host, 1);
}
const char *rt_func_name(uint32_t a);
void I____stack_chk_fail(CPU *c) {
    fprintf(stderr, "[rt] guest stack smashing detected in %s (ret 0x%x)\n", rt_func_name(rd32(c->esp)), rd32(c->esp));
    abort();
}
void I__exit(CPU *c) {
    exit((int)ARG(0));
}
void I__system_UNIX2003(CPU *c) {   // never spawn shells from the game
    RET(ARG(0) ? (uint32_t)-1 : 0);
}
void I__getenv(CPU *c) {
    static uint32_t value_copy;
    const char *value = getenv(S(ARG(0)));
    if (value_copy)
        gfree(value_copy);
    value_copy = value ? gstrdup(value) : 0;
    RET(value_copy);
}
void I__setlocale(CPU *c) {
    static uint32_t locale_name;
    if (!locale_name)
        locale_name = gstrdup("C");
    RET(locale_name);
}
void I__localeconv(CPU *c) {
    RET(g_lconv);
}

// ---------- math (float args are 4-byte slots, doubles 8-byte) ----------
#define F1(name, fn)                                                                                                   \
    void I__##name(CPU *c) {                                                                                           \
        RETF(fn(ARGF(0)));                                                                                             \
    }
// clang-format off
F1(floorf, floorf)
F1(ceilf, ceilf)
F1(sinf, sinf)
F1(cosf, cosf)
F1(tanf, tanf)
F1(asinf, asinf)
F1(acosf, acosf)
F1(atanf, atanf)
F1(sinhf, sinhf)
F1(coshf, coshf)
F1(tanhf, tanhf)
F1(expf, expf)
F1(logf, logf)
F1(log10f, log10f)
// clang-format on
void I__pow(CPU *c) {
    RETF(pow(ARGD(0), ARGD(2)));
}
void I__fmod(CPU *c) {
    RETF(fmod(ARGD(0), ARGD(2)));
}
void I__atan2(CPU *c) {
    RETF(atan2(ARGD(0), ARGD(2)));
}
void I__ldexp(CPU *c) {
    RETF(ldexp(ARGD(0), (int)ARG(2)));
}
void I__frexp(CPU *c) {
    int exponent;
    double mantissa = frexp(ARGD(0), &exponent);
    wr32(ARG(2), (uint32_t)exponent);
    RETF(mantissa);
}
void I__modf(CPU *c) {
    double integer_part;
    double fraction = modf(ARGD(0), &integer_part);
    wrd(ARG(2), integer_part);
    RETF(fraction);
}
void I__rand(CPU *c) {
    RET(rand() & 0x7FFFFFFF);
}
void I__srand(CPU *c) {
    srand(ARG(0));
}

// ---------- time (i386: time_t/long are 32-bit) ----------
// the guest struct tm: nine ints, then tm_gmtoff +36 and tm_zone +40
#define TM_INTS_SIZE 36
#define TM_GMTOFF 36
#define TM_ZONE 40
static void tm_to_guest(const struct tm *tm, uint32_t guest_tm) {
    int32_t fields[9] = { tm->tm_sec,  tm->tm_min,  tm->tm_hour, tm->tm_mday, tm->tm_mon,
                          tm->tm_year, tm->tm_wday, tm->tm_yday, tm->tm_isdst };
    memcpy(M + guest_tm, fields, TM_INTS_SIZE);
    wr32(guest_tm + TM_GMTOFF, (uint32_t)tm->tm_gmtoff);
    wr32(guest_tm + TM_ZONE, 0);
}
static void tm_from_guest(uint32_t guest_tm, struct tm *tm) {
    int32_t fields[9];
    memcpy(fields, M + guest_tm, 36);
    memset(tm, 0, sizeof *tm);
    tm->tm_sec = fields[0];
    tm->tm_min = fields[1];
    tm->tm_hour = fields[2];
    tm->tm_mday = fields[3];
    tm->tm_mon = fields[4];
    tm->tm_year = fields[5];
    tm->tm_wday = fields[6];
    tm->tm_yday = fields[7];
    tm->tm_isdst = fields[8];
}
void I__time(CPU *c) {
    time_t now = time(NULL);
    if (ARG(0))
        wr32(ARG(0), (uint32_t)now);
    RET(now);
}
void I__clock_UNIX2003(CPU *c) {
    RET(clock());
}
void I__difftime(CPU *c) {
    RETF(difftime((time_t)(int32_t)ARG(0), (time_t)(int32_t)ARG(1)));
}
void I__localtime(CPU *c) {
    time_t seconds = (int32_t)rd32(ARG(0));
    struct tm *fields = localtime(&seconds);
    if (!fields) {
        RET(0);
        return;
    }
    tm_to_guest(fields, g_tm);
    RET(g_tm);
}
void I__gmtime(CPU *c) {
    time_t seconds = (int32_t)rd32(ARG(0));
    struct tm *fields = gmtime(&seconds);
    if (!fields) {
        RET(0);
        return;
    }
    tm_to_guest(fields, g_tm);
    RET(g_tm);
}
void I__mktime_UNIX2003(CPU *c) {
    struct tm tm;
    tm_from_guest(ARG(0), &tm);
    time_t result = mktime(&tm);
    tm_to_guest(&tm, ARG(0));
    RET((int32_t)result);
}
void I__strftime_UNIX2003(CPU *c) {
    struct tm tm;
    tm_from_guest(ARG(3), &tm);
    RET(strftime(S(ARG(0)), ARG(1), S(ARG(2)), &tm));
}

// ---------- stdio ----------
void I__fopen(CPU *c) {
    FILE *file = fopen(S(ARG(0)), S(ARG(1)));
    sync_errno();
    if (!file && errno != ENOENT)
        fprintf(stderr, "[file] fopen %s failed: %s\n", S(ARG(0)), strerror(errno));
    if (getenv("RT32_TRACE_FILES"))
        fprintf(stderr, "[file] fopen %s -> %d\n", S(ARG(0)), file != NULL);
    RET(gfile_new(file));
}
void I__fdopen(CPU *c) {
    RET(gfile_new(fdopen((int)ARG(0), S(ARG(1)))));
}
void I__tmpfile(CPU *c) {
    RET(gfile_new(tmpfile()));
}
void I__fclose(CPU *c) {
    uint32_t guest_file = ARG(0);
    if (!guest_file || rd32(guest_file + GFILE_MARK) != GFILE_OPEN) {   // double close: fail like libc (EOF)
        host_stream(guest_file);
        RET(-1);
        return;
    }
    int result = fclose(host_files[rd32(guest_file + GFILE_INDEX)]);
    gfile_free(guest_file);
    RET(result);
}
void rt_touch_write(uint32_t g, uint32_t n);
extern volatile uint64_t rt_hitch_io_ticks;
extern volatile uint64_t rt_hitch_io_bytes;
void I__fread(CPU *c) {
    MC(ARG(0), ARG(1) * ARG(2));
    rt_touch_write(ARG(0), ARG(1) * ARG(2));
    uint64_t start = host_uptime_ticks();
    size_t items = fread(S(ARG(0)), ARG(1), ARG(2), host_stream(ARG(3)));
    rt_hitch_io_ticks += host_uptime_ticks() - start;
    rt_hitch_io_bytes += (uint64_t)items * ARG(1);
    RET(items);
}
void I__fwrite_UNIX2003(CPU *c) {
    RET(fwrite(S(ARG(0)), ARG(1), ARG(2), host_stream(ARG(3))));
}
void I__fputs_UNIX2003(CPU *c) {
    RET(fputs(S(ARG(0)), host_stream(ARG(1))));
}
void I__fputc(CPU *c) {
    RET(fputc((int)ARG(0), host_stream(ARG(1))));
}
void I__fflush(CPU *c) {
    RET(fflush(ARG(0) ? host_stream(ARG(0)) : NULL));
}
void I__ferror(CPU *c) {
    RET(ferror(host_stream(ARG(0))));
}
void I__clearerr(CPU *c) {
    clearerr(host_stream(ARG(0)));
}
void I__getc(CPU *c) {
    RET(getc(host_stream(ARG(0))));
}
void I__ungetc(CPU *c) {
    RET(ungetc((int)ARG(0), host_stream(ARG(1))));
}
void I__fgets(CPU *c) {
    char *result = fgets(S(ARG(0)), (int)ARG(1), host_stream(ARG(2)));
    RET(result ? ARG(0) : 0);
}
void I__fseek(CPU *c) {
    RET(fseek(host_stream(ARG(0)), (int32_t)ARG(1), (int)ARG(2)));
}
void I__ftell(CPU *c) {
    RET((uint32_t)ftell(host_stream(ARG(0))));
}
void I__setvbuf(CPU *c) {
    RET(0);
}
void I__remove(CPU *c) {
    RET(remove(S(ARG(0))));
    sync_errno();
}
void I__rename(CPU *c) {
    RET(rename(S(ARG(0)), S(ARG(1))));
    sync_errno();
}
void I__tmpnam(CPU *c) {
    RET(0);
}

void rt_shims_init(void) {
    g_errno = gmalloc(4);
    wr32(g_errno, 0);
    g_tm = gmalloc(64);
    g_lconv = gmalloc(64);
    memset(M + g_lconv, 0, 64);
    wr32(g_lconv, gstrdup("."));
    uint32_t guard = gmalloc(4);
    wr32(guard, 0x0BADF00Du);
    rt_set_data_import("___stack_chk_guard", guard);
    g_stdin = gfile_new(stdin);
    g_stdout = gfile_new(stdout);
    g_stderr = gfile_new(stderr);
    uint32_t pointer_slot;
    pointer_slot = gmalloc(4);
    wr32(pointer_slot, g_stdin);
    rt_set_data_import("___stdinp", pointer_slot);
    pointer_slot = gmalloc(4);
    wr32(pointer_slot, g_stdout);
    rt_set_data_import("___stdoutp", pointer_slot);
    pointer_slot = gmalloc(4);
    wr32(pointer_slot, g_stderr);
    rt_set_data_import("___stderrp", pointer_slot);
    // i386 _RuneLocale: runetype[256] at +52, maplower at +1076, mapupper at +2100
#define RUNE_RUNETYPE 52
#define RUNE_MAPLOWER 1076
#define RUNE_MAPUPPER 2100
    uint32_t rune_locale = gmalloc(4096);
    memset(M + rune_locale, 0, 4096);
    memcpy(M + rune_locale, "RuneMagA", 8);
    for (int i = 0; i < 256; i++) {
        wr32(rune_locale + RUNE_RUNETYPE + 4 * i, _DefaultRuneLocale.__runetype[i]);
        wr32(rune_locale + RUNE_MAPLOWER + 4 * i, (uint32_t)_DefaultRuneLocale.__maplower[i]);
        wr32(rune_locale + RUNE_MAPUPPER + 4 * i, (uint32_t)_DefaultRuneLocale.__mapupper[i]);
    }
    rt_set_data_import("__DefaultRuneLocale", rune_locale);
}

// ---------- HLE replacements for engine functions ----------

void H_OPENSSL_ia32_cpuid(CPU *c) {   // report no MMX/SSE: OpenSSL uses integer paths
    c->eax = 0;
    c->edx = 0;
}
void H_OPENSSL_wipe_cpu(CPU *c) {
    c->eax = c->esp + 4;
}
uint32_t gmalloc_usable(uint32_t p);
void I__malloc_size(CPU *c) {
    RET(gmalloc_usable(ARG(0)));
}
void I__malloc_good_size(CPU *c) {
    RET(ARG(0));
}

// helpers shared with libc2.c
int gformat_ext(char *out, size_t cap, const char *fmt, uint32_t va) {
    return gformat(out, cap, fmt, va);
}
uint32_t gfile_wrap(FILE *f) {
    return gfile_new(f);
}
FILE *gfile_host(uint32_t guest_file) {
    return host_stream(guest_file);
}
uint32_t g_errno_addr(void) {
    return g_errno;
}
