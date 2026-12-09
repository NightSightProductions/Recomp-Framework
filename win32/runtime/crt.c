#include "com32.h"
// Universal CRT / VC runtime for 32-bit guests (api-ms-win-crt-*, vcruntime140, msvcp140): startup tables,
// heap, strings, stdio on host files, printf/scanf over guest va_lists, and the x87 / SSE2 math entry points.
#include "rt32.h"
#include <ctype.h>
#include <strings.h>
#include <time.h>
#include <errno.h>
#include <unistd.h>

char rt_cmdline[1024] = "game.exe";   // the game project sets the real one

// ---------------- startup ----------------
static uint32_t atexit_fns[1024];
static int atexit_count;
static pthread_mutex_t atexit_mu = PTHREAD_MUTEX_INITIALIZER;
static void add_atexit(uint32_t function) {
    pthread_mutex_lock(&atexit_mu);
    if (atexit_count < 1024)
        atexit_fns[atexit_count++] = function;
    pthread_mutex_unlock(&atexit_mu);
}
static void run_atexit(void) {
    CPU *c = rt_cpu();
    while (atexit_count > 0) {
        uint32_t function = atexit_fns[--atexit_count];
        if (function && c)
            guest_call(c, function, 0, NULL);
    }
}
CSHIM(crt__initterm) {
    for (uint32_t entry = ARG(0); entry < ARG(1); entry += 4) {
        uint32_t function = rd32(entry);
        if (function)
            guest_call(c, function, 0, NULL);
    }
    return 0;
}
CSHIM(crt__initterm_e) {
    for (uint32_t entry = ARG(0); entry < ARG(1); entry += 4) {
        uint32_t function = rd32(entry);
        if (function) {
            uint32_t result = guest_call(c, function, 0, NULL);
            if (result)
                return result;
        }
    }
    return 0;
}
CSHIM(crt__initialize_onexit_table) {
    if (ARG(0))
        memset(G2H(ARG(0)), 0, 12);
    return 0;
}
CSHIM(crt__register_onexit_function) {
    add_atexit(ARG(1));
    return 0;
}
CSHIM(crt__crt_atexit) {
    add_atexit(ARG(0));
    return 0;
}
CSHIM(crt__register_thread_local_exe_atexit_callback) {
    return 0;
}
CSHIM(crt__initialize_narrow_environment) {
    return 0;
}
CSHIM(crt__configure_narrow_argv) {
    return 0;
}
CSHIM(crt__get_narrow_winmain_command_line) {
    static uint32_t arguments;
    if (!arguments) {
        const char *cursor = rt_cmdline;
        if (*cursor == '"') {
            cursor++;
            while (*cursor && *cursor != '"')
                cursor++;
            if (*cursor)
                cursor++;
        } else
            while (*cursor && *cursor != ' ')
                cursor++;
        while (*cursor == ' ')
            cursor++;
        arguments = gstrdup(cursor);
    }
    return arguments;
}
CSHIM(crt__set_app_type) {
    return 0;
}
CSHIM(crt__set_fmode) {
    return 0;
}
CSHIM(crt___p__commode) {
    static uint32_t storage;
    if (!storage)
        storage = gcalloc(1, 4);
    return storage;
}
CSHIM(crt__set_new_mode) {
    return 0;
}
CSHIM(crt__configthreadlocale) {
    return 1;
}
CSHIM(crt___setusermatherr) {
    return 0;
}
CSHIM(crt__controlfp_s) {
    // (unsigned *current, unsigned new, unsigned mask): the game only sets precision/rounding; report the default
    uint32_t current = 0x0009001Fu;
    uint32_t new_control = ARG(1);
    uint32_t mask = ARG(2);
    if (mask & 0x300) {   // _MCW_RC: rounding -> x87 and SSE control
        uint32_t rounding = (new_control >> 8) & 3;   // _RC_NEAR 0, _RC_DOWN 0x100, _RC_UP 0x200, _RC_CHOP 0x300
        c->fcw = (uint16_t)((c->fcw & ~0xC00u) | (rounding << 10));
        c->mxcsr = (c->mxcsr & ~0x6000u) | (rounding << 13);
    }
    if (ARG(0))
        wr32(ARG(0), current);
    return 0;
}
CSHIM(crt__seh_filter_exe) {
    return 0;
}
CSHIM(crt__except_handler4_common) {   // ExceptionContinueSearch: no SEH is ever raised
    return 1;
}
CSHIM(crt___current_exception) {
    static uint32_t storage;
    if (!storage)
        storage = gcalloc(1, 8);
    return storage;
}
CSHIM(crt___current_exception_context) {
    static uint32_t storage;
    if (!storage)
        storage = gcalloc(1, 8);
    return storage;
}
CSHIM(crt_terminate) {
    rt_fatal("terminate() called by the game");
}
CSHIM(crt__purecall) {
    rt_fatal("pure virtual function call");
}
CSHIM(crt__Xlength_error_std__YAXPBD_Z) {
    rt_fatal("std::length_error: %s", STR(0) ? STR(0) : "?");
}
CSHIM(crt__cexit) {
    rt_log("[crt] _cexit from 0x%x", rd32(c->esp));
    run_atexit();
    return 0;
}
CSHIM(crt__c_exit) {
    return 0;
}
CSHIM(crt_exit) {
    rt_log("[crt] exit(%d) from 0x%x", (int)ARG(0), rd32(c->esp));
    run_atexit();
    com_callsites_dump();
    fflush(NULL);
    _exit((int)ARG(0));
}
CSHIM(crt__exit) {
    rt_log("[crt] _exit(%d) from 0x%x", (int)ARG(0), rd32(c->esp));
    com_callsites_dump();
    fflush(NULL);
    _exit((int)ARG(0));
}
CSHIM(crt__errno) {
    uint32_t teb = c->fsbase;
    return teb + 0xF00;   // a per-thread int inside the TEB page
}

// ---------------- heap ----------------
CSHIM(crt_malloc) {
    return gmalloc(ARG(0));
}
CSHIM(crt_calloc) {
    return gcalloc(ARG(0), ARG(1));
}
CSHIM(crt_realloc) {
    return grealloc(ARG(0), ARG(1));
}
CSHIM(crt_free) {
    gfree(ARG(0));
    return 0;
}

// ---------------- memory / strings ----------------
CSHIM(crt_memcpy) {
    WATCH_BULK(ARG(0), ARG(2), "memcpy");
    if (ARG(2))
        memmove(G2H(ARG(0)), G2H(ARG(1)), ARG(2));
    return ARG(0);
}
CSHIM(crt_memmove) {
    WATCH_BULK(ARG(0), ARG(2), "memmove");
    if (ARG(2))
        memmove(G2H(ARG(0)), G2H(ARG(1)), ARG(2));
    return ARG(0);
}
CSHIM(crt_memset) {
    WATCH_BULK(ARG(0), ARG(2), "memset");
    if (ARG(2))
        memset(G2H(ARG(0)), (int)ARG(1), ARG(2));
    return ARG(0);
}
CSHIM(crt_memcmp) {
    return ARG(2) ? (uint32_t)memcmp(G2H(ARG(0)), G2H(ARG(1)), ARG(2)) : 0;
}
CSHIM(crt_memchr) {
    void *found = ARG(2) ? memchr(G2H(ARG(0)), (int)ARG(1), ARG(2)) : NULL;
    return hg(found);
}
CSHIM(crt_strchr) {
    return hg(strchr(STR(0), (int)ARG(1)));
}
CSHIM(crt_strrchr) {
    return hg(strrchr(STR(0), (int)ARG(1)));
}
CSHIM(crt_strstr) {
    return hg(strstr(STR(0), STR(1)));
}
CSHIM(crt_wcsstr) {
    const uint16_t *haystack = WSTR(0);
    const uint16_t *needle = WSTR(1);
    size_t needle_length = w_len(needle);
    if (!needle_length)
        return ARG(0);
    for (; *haystack; haystack++)
        if (!memcmp(haystack, needle, needle_length * 2))
            return hg(haystack);
    return 0;
}
CSHIM(crt_strncpy) {
    strncpy(G2H(ARG(0)), STR(1), ARG(2));
    return ARG(0);
}
CSHIM(crt_strncat) {
    strncat(G2H(ARG(0)), STR(1), ARG(2));
    return ARG(0);
}
CSHIM(crt_strncmp) {
    return (uint32_t)strncmp(STR(0), STR(1), ARG(2));
}
CSHIM(crt__stricmp) {
    return (uint32_t)strcasecmp(STR(0), STR(1));
}
CSHIM(crt__strnicmp) {
    return (uint32_t)strncasecmp(STR(0), STR(1), ARG(2));
}
CSHIM(crt__strupr) {
    for (char *cursor = G2H(ARG(0)); *cursor; cursor++)
        *cursor = (char)toupper((unsigned char)*cursor);
    return ARG(0);
}
CSHIM(crt_tolower) {
    return (uint32_t)tolower((int)ARG(0));
}
CSHIM(crt_toupper) {
    return (uint32_t)toupper((int)ARG(0));
}
CSHIM(crt_isdigit) {
    return (uint32_t)(ARG(0) < 256 && isdigit((int)ARG(0)));
}
CSHIM(crt_isupper) {
    return (uint32_t)(ARG(0) < 256 && isupper((int)ARG(0)));
}
static _Thread_local uint32_t strtok_next;
CSHIM(crt_strtok) {
    uint32_t string = ARG(0) ? ARG(0) : strtok_next;
    const char *delimiters = STR(1);
    if (!string)
        return 0;
    char *token = G2H(string);
    token += strspn(token, delimiters);
    if (!*token) {
        strtok_next = 0;
        return 0;
    }
    char *token_end = token + strcspn(token, delimiters);
    if (*token_end) {
        *token_end = 0;
        strtok_next = H2G(token_end + 1);
    } else
        strtok_next = 0;
    return H2G(token);
}
CSHIM(crt_atoi) {
    return (uint32_t)atoi(STR(0));
}
CSHIM(crt_strtol) {
    char *end;
    long value = strtol(STR(0), &end, (int)ARG(2));
    if (ARG(1))
        wr32(ARG(1), H2G(end));
    if (value > INT32_MAX)
        value = INT32_MAX;
    if (value < INT32_MIN)
        value = INT32_MIN;
    return (uint32_t)(int32_t)value;
}
RAWSHIM(crt_atof) {
    FPUSH(c, atof(STR(0)));
}
CSHIM(crt_mbstowcs) {
    const char *source = STR(1);
    size_t length = strlen(source);
    if (!ARG(0))
        return (uint32_t)length;
    uint32_t k = 0;
    for (; k < ARG(2) && k <= length; k++)
        wr16(ARG(0) + 2 * k, (uint8_t)source[k]);
    return k > length ? (uint32_t)length : k;
}
static _Thread_local uint32_t rand_state = 1;
CSHIM(crt_rand) {
    rand_state = rand_state * 214013u + 2531011u;
    return (rand_state >> 16) & 0x7FFF;
}
// qsort: the comparator must only ever see pointers into the guest's array (host qsort may sort through a
// temporary host buffer), so sort in place in guest memory: quicksort with insertion sort for short ranges.
static int q_cmp(CPU *c, uint32_t cmp, uint32_t first, uint32_t second) {
    uint32_t args[2] = { first, second };
    return (int32_t)guest_call(c, cmp, 2, args);
}
static void q_swap(uint32_t first, uint32_t second, uint32_t size) {
    if (first == second)
        return;
    uint8_t *first_bytes = G2H(first);
    uint8_t *second_bytes = G2H(second);
    uint8_t byte;
    for (uint32_t i = 0; i < size; i++) {
        byte = first_bytes[i];
        first_bytes[i] = second_bytes[i];
        second_bytes[i] = byte;
    }
}
static void q_sort(CPU *c, uint32_t base, uint32_t count, uint32_t size, uint32_t cmp) {
    while (count > 8) {
        uint32_t mid = base + (count / 2) * size;
        uint32_t last = base + (count - 1) * size;
        // median of three to the front, then Hoare-style partition around it
        if (q_cmp(c, cmp, mid, base) < 0)
            q_swap(mid, base, size);
        if (q_cmp(c, cmp, last, base) < 0)
            q_swap(last, base, size);
        if (q_cmp(c, cmp, last, mid) < 0)
            q_swap(last, mid, size);
        q_swap(base, mid, size);   // pivot at base
        uint32_t i = 1;
        uint32_t j = count - 1;
        for (;;) {
            while (i <= j && q_cmp(c, cmp, base + i * size, base) < 0)
                i++;
            while (j >= i && q_cmp(c, cmp, base + j * size, base) > 0)
                j--;
            if (i >= j)
                break;
            q_swap(base + i * size, base + j * size, size);
            i++;
            j--;
        }
        q_swap(base, base + j * size, size);
        // recurse into the smaller half, loop on the larger
        if (j < count - j - 1) {
            q_sort(c, base, j, size, cmp);
            base += (j + 1) * size;
            count -= j + 1;
        } else {
            q_sort(c, base + (j + 1) * size, count - j - 1, size, cmp);
            count = j;
        }
    }
    for (uint32_t i = 1; i < count; i++)
        for (uint32_t k = i; k > 0 && q_cmp(c, cmp, base + (k - 1) * size, base + k * size) > 0; k--)
            q_swap(base + (k - 1) * size, base + k * size, size);
}
CSHIM(crt_qsort) {
    if (ARG(1) > 1 && ARG(2))
        q_sort(c, ARG(0), ARG(1), ARG(2), ARG(3));
    return 0;
}

// ---------------- time ----------------
RAWSHIM(crt__time64) {
    int64_t now = (int64_t)time(NULL);
    if (ARG(0))
        wr64(ARG(0), (uint64_t)now);
    c->eax = (uint32_t)now;
    c->edx = (uint32_t)((uint64_t)now >> 32);
}
static uint32_t tm_buf(void) {   // per-thread struct tm (9 ints) in the TEB page
    return rt_cpu()->fsbase + 0xF40;
}
CSHIM(crt__localtime64) {
    time_t time_value = (time_t)(int64_t)rd64(ARG(0));
    struct tm local;
    if (!localtime_r(&time_value, &local))
        return 0;
    uint32_t tm = tm_buf();
    int fields[9] = { local.tm_sec,  local.tm_min,  local.tm_hour, local.tm_mday, local.tm_mon,
                 local.tm_year, local.tm_wday, local.tm_yday, local.tm_isdst };
    for (int k = 0; k < 9; k++)
        wr32(tm + 4 * k, (uint32_t)fields[k]);
    return tm;
}
// the guest struct tm: nine ints in the same order as the host's first nine fields
#define TM_SEC 0
#define TM_MIN 4
#define TM_HOUR 8
#define TM_MDAY 12
#define TM_MON 16
#define TM_YEAR 20
#define TM_ISDST 32
RAWSHIM(crt__mktime64) {
    uint32_t tm = ARG(0);
    struct tm local = { 0 };
    local.tm_sec = (int)rd32(tm + TM_SEC);
    local.tm_min = (int)rd32(tm + TM_MIN);
    local.tm_hour = (int)rd32(tm + TM_HOUR);
    local.tm_mday = (int)rd32(tm + TM_MDAY);
    local.tm_mon = (int)rd32(tm + TM_MON);
    local.tm_year = (int)rd32(tm + TM_YEAR);
    local.tm_isdst = (int)rd32(tm + TM_ISDST);
    int64_t result = (int64_t)mktime(&local);
    c->eax = (uint32_t)result;
    c->edx = (uint32_t)((uint64_t)result >> 32);
}

// ---------------- stdio ----------------
#define NFILES 256
static FILE *files[NFILES];
#define FILE_G(i) (0x7FFE0000u + 0x40u * (uint32_t)(i))   // FILE* values the guest sees (never dereferenced)
static FILE *fget(uint32_t guest_file) {
    if (guest_file < 0x7FFE0000u)
        return NULL;
    uint32_t index = (guest_file - 0x7FFE0000u) / 0x40;
    return index < NFILES ? files[index] : NULL;
}
CSHIM(crt_fopen) {
    char path[1024];
    rt_host_path(STR(0), path, sizeof path);
    char mode[16];
    snprintf(mode, sizeof mode, "%s", STR(1));
    for (char *cursor = mode; *cursor; cursor++)
        if (*cursor == 't')
            *cursor = 'b';
    FILE *file = fopen(path, mode);
    // RT_TRACE_FILES=1: log each file the game opens with fopen, and whether it opened
    if (getenv("RT_TRACE_FILES"))
        rt_log("[file] fopen %s (%s) -> %s", path, mode, file ? "ok" : "fail");
    if (!file)
        return 0;
    for (int i = 1; i < NFILES; i++)
        if (!files[i]) {
            files[i] = file;
            return FILE_G(i);
        }
    fclose(file);
    return 0;
}
CSHIM(crt_fclose) {
    FILE *file = fget(ARG(0));
    if (!file)
        return (uint32_t)-1;
    files[(ARG(0) - 0x7FFE0000u) / 0x40] = NULL;
    return (uint32_t)fclose(file);
}
CSHIM(crt_fread) {
    WATCH_BULK(ARG(0), ARG(1) * ARG(2), "fread");
    FILE *file = fget(ARG(3));
    return file ? (uint32_t)fread(G2H(ARG(0)), ARG(1), ARG(2), file) : 0;
}
CSHIM(crt_fseek) {
    FILE *file = fget(ARG(0));
    return file ? (uint32_t)fseeko(file, (int32_t)ARG(1), (int)ARG(2)) : (uint32_t)-1;
}
CSHIM(crt__fseeki64) {
    FILE *file = fget(ARG(0));
    return file ? (uint32_t)fseeko(file, (off_t)(int64_t)ARG64(1), (int)ARG(3)) : (uint32_t)-1;
}
CSHIM(crt_ftell) {
    FILE *file = fget(ARG(0));
    return file ? (uint32_t)ftello(file) : (uint32_t)-1;
}
CSHIM(crt_rename) {
    char from[1024];
    char to[1024];
    return (uint32_t)rename(rt_host_path(STR(0), from, sizeof from), rt_host_path(STR(1), to, sizeof to));
}
CSHIM(crt_remove) {
    char path[1024];
    return (uint32_t)remove(rt_host_path(STR(0), path, sizeof path));
}

// ---------------- printf / scanf over guest va_lists ----------------
typedef struct {
    char *buf;
    size_t capacity;
    size_t length;
} Out;
static void out_put(Out *out, const char *text, size_t size) {
    if (out->length + size + 1 > out->capacity) {
        out->capacity = (out->length + size + 1) * 2;
        out->buf = realloc(out->buf, out->capacity);
    }
    memcpy(out->buf + out->length, text, size);
    out->length += size;
    out->buf[out->length] = 0;
}
// The next 4-byte argument of the guest's va_list.
static uint32_t next_argument(uint32_t *arguments) {
    uint32_t value = rd32(*arguments);
    *arguments += 4;
    return value;
}

// One conversion specification of the guest's format, on its way to the host's snprintf.
typedef struct {
    char host[64];   // "%[flags][width][.precision]" as read; the host's conversion is added to it
    int length;
    int is_64;   // I64, ll or j: a 64-bit integer
    int is_long;   // l or w: a wide character or string
    int is_short;   // h: a short integer, or a narrow character or string
} GuestConversion;

// Copies "%[flags][width][.precision]" from the format; a '*' is replaced by its value from the arguments.
static const char *parse_flags_width_precision(const char *format, GuestConversion *conversion, uint32_t *arguments) {
    char *host = conversion->host;
    int length = 0;
    host[length++] = *format++;
    while (*format && strchr("-+ #0", *format) && length < 40)
        host[length++] = *format++;
    if (*format == '*') {
        length += snprintf(host + length, 12, "%d", (int32_t)next_argument(arguments));
        format++;
    } else
        while (isdigit((unsigned char)*format) && length < 40)
            host[length++] = *format++;
    if (*format == '.') {
        host[length++] = *format++;
        if (*format == '*') {
            length += snprintf(host + length, 12, "%d", (int32_t)next_argument(arguments));
            format++;
        } else
            while (isdigit((unsigned char)*format) && length < 50)
                host[length++] = *format++;
    }
    conversion->length = length;
    return format;
}

// The size prefixes: I64 I32 ll l w h L z j t I, any number of them.
static const char *parse_size_prefixes(const char *format, GuestConversion *conversion) {
    for (;;) {
        if (format[0] == 'I' && format[1] == '6' && format[2] == '4') {
            conversion->is_64 = 1;
            format += 3;
        } else if (format[0] == 'I' && format[1] == '3' && format[2] == '2') {
            format += 3;
        } else if (*format == 'l' && format[1] == 'l') {
            conversion->is_64 = 1;
            format += 2;
        } else if (*format == 'l' || *format == 'w') {
            conversion->is_long = 1;
            format++;
        } else if (*format == 'h') {
            conversion->is_short = 1;
            format++;
        } else if (*format == 'L' || *format == 'z' || *format == 'j' || *format == 't' || *format == 'I') {
            if (*format == 'j')
                conversion->is_64 = 1;
            format++;
        } else
            break;
    }
    return format;
}

// Completes the host format with the host's own conversion ("llx", "s", ...).
static void finish_host_format(GuestConversion *conversion, const char *host_conversion) {
    for (const char *ch = host_conversion; *ch; ch++)
        conversion->host[conversion->length++] = *ch;
    conversion->host[conversion->length] = 0;
}

// %d %i %u %o %x %X
static void format_integer(Out *out, GuestConversion *conversion, char kind, uint32_t *arguments) {
    char text[512];
    if (conversion->is_64) {
        uint64_t value = rd64(*arguments);
        *arguments += 8;
        char host_conversion[4] = { 'l', 'l', kind, 0 };
        finish_host_format(conversion, host_conversion);
        snprintf(text, sizeof text, conversion->host, value);
    } else {
        uint32_t value = next_argument(arguments);
        char host_conversion[2] = { kind, 0 };
        finish_host_format(conversion, host_conversion);
        if (kind == 'd' || kind == 'i')
            snprintf(text, sizeof text, conversion->host,
                     conversion->is_short ? (int)(int16_t)value : (int)(int32_t)value);
        else
            snprintf(text, sizeof text, conversion->host, conversion->is_short ? (unsigned)(uint16_t)value : value);
    }
    out_put(out, text, strlen(text));
}

// %e %E %f %F %g %G %a %A: a double, 8 bytes of the arguments
static void format_float(Out *out, GuestConversion *conversion, char kind, uint32_t *arguments) {
    double value = rdd(*arguments);
    *arguments += 8;
    char host_conversion[2] = { kind, 0 };
    finish_host_format(conversion, host_conversion);
    char text[512];
    snprintf(text, sizeof text, conversion->host, value);
    out_put(out, text, strlen(text));
}

// Whether a %c or %s argument is UTF-16: the upper-case conversion is the opposite of the function's kind; the
// lower-case one is the function's kind unless a prefix says otherwise (h in a wide function, l in a narrow one).
static int argument_is_wide(const GuestConversion *conversion, int is_upper_case, int wide) {
    if (is_upper_case)
        return !wide;
    return wide ? !conversion->is_short : conversion->is_long;
}

// %c %C: formatted by the host as a one-character string
static void format_character(Out *out, GuestConversion *conversion, char kind, int wide, uint32_t *arguments) {
    uint32_t value = next_argument(arguments);
    char utf8[8];
    uint16_t units[2] = { (uint16_t)value, 0 };
    if (argument_is_wide(conversion, kind == 'C', wide))
        w_to_utf8(units, utf8, sizeof utf8);
    else {
        utf8[0] = (char)value;
        utf8[1] = 0;
    }
    finish_host_format(conversion, "s");
    char text[512];
    snprintf(text, sizeof text, conversion->host, utf8);
    out_put(out, text, strlen(text));
}

// %s %S
static void format_string(Out *out, GuestConversion *conversion, char kind, int wide, uint32_t *arguments) {
    uint32_t string = next_argument(arguments);
    const char *utf8 = "(null)";
    char *converted = NULL;
    if (string) {
        if (argument_is_wide(conversion, kind == 'S', wide)) {
            size_t units = w_len(G2H(string));
            converted = malloc(units * 4 + 1);
            w_to_utf8(G2H(string), converted, units * 4 + 1);
            utf8 = converted;
        } else
            utf8 = G2H(string);
    }
    finish_host_format(conversion, "s");
    int length = snprintf(NULL, 0, conversion->host, utf8);
    char *text = malloc((size_t)length + 1);
    snprintf(text, (size_t)length + 1, conversion->host, utf8);
    out_put(out, text, (size_t)length);
    free(text);
    free(converted);
}

// Writes one conversion, taking its argument from the guest's va_list. `kind` is the conversion character, 0 when
// the format ended before it.
static void format_conversion(Out *out, GuestConversion *conversion, char kind, int wide, uint32_t *arguments) {
    switch (kind) {
    case 'd':
    case 'i':
    case 'u':
    case 'o':
    case 'x':
    case 'X':
        format_integer(out, conversion, kind, arguments);
        break;
    case 'p': {
        char text[16];
        snprintf(text, sizeof text, "%08X", next_argument(arguments));
        out_put(out, text, strlen(text));
        break;
    }
    case 'e':
    case 'E':
    case 'f':
    case 'F':
    case 'g':
    case 'G':
    case 'a':
    case 'A':
        format_float(out, conversion, kind, arguments);
        break;
    case 'c':
    case 'C':
        format_character(out, conversion, kind, wide, arguments);
        break;
    case 's':
    case 'S':
        format_string(out, conversion, kind, wide, arguments);
        break;
    case 'n': {   // the number of bytes written so far
        uint32_t target = next_argument(arguments);
        if (target)
            wr32(target, (uint32_t)out->length);
        break;
    }
    default:   // not a conversion: written as it stands
        out_put(out, conversion->host, (size_t)conversion->length);
        if (kind)
            out_put(out, &kind, 1);
        break;
    }
}

// format into a host UTF-8 buffer; wide: the guest's %s/%c are UTF-16 (and %hs/%S narrow)
static char *gfmt(const char *fmt, uint32_t ap, int wide) {
    Out out = { 0 };
    out_put(&out, "", 0);
    for (const char *cursor = fmt; *cursor;) {
        if (*cursor != '%') {   // plain text, up to the next conversion
            const char *next = strchr(cursor, '%');
            size_t length = next ? (size_t)(next - cursor) : strlen(cursor);
            out_put(&out, cursor, length);
            cursor += length;
            continue;
        }
        if (cursor[1] == '%') {
            out_put(&out, "%", 1);
            cursor += 2;
            continue;
        }
        GuestConversion conversion = { .length = 0 };
        cursor = parse_flags_width_precision(cursor, &conversion, &ap);
        cursor = parse_size_prefixes(cursor, &conversion);
        char kind = *cursor ? *cursor++ : 0;
        format_conversion(&out, &conversion, kind, wide, &ap);
    }
    return out.buf;
}
static uint32_t put_narrow(uint32_t buf, uint32_t cap, const char *text, int std_behavior) {
    size_t length = strlen(text);
    if (!buf || !cap)
        return (uint32_t)length;
    size_t copied = length < cap - 1 ? length : cap - 1;
    memcpy(G2H(buf), text, copied);
    wr8(buf + (uint32_t)copied, 0);
    return (length >= cap && !std_behavior) ? 0xFFFFFFFFu : (uint32_t)length;
}
// __stdio_common_vsprintf(u64 options, char *buf, size_t count, const char *fmt, locale, va_list)
CSHIM(crt___stdio_common_vsprintf) {
    char *text = gfmt(STR(4), ARG(6), 0);
    uint32_t result = put_narrow(ARG(2), ARG(3), text, (ARG(0) & 2) != 0);
    free(text);
    return result;
}
// __stdio_common_vsnprintf_s(u64 options, char *buf, size_t size, size_t count, const char *fmt, locale, va_list)
CSHIM(crt___stdio_common_vsnprintf_s) {
    char *text = gfmt(STR(5), ARG(7), 0);
    uint32_t size = ARG(3);
    uint32_t count = ARG(4);
    uint32_t buf = ARG(2);
    size_t length = strlen(text);
    size_t limit = count == 0xFFFFFFFFu ? size - 1 : (count < size - 1 ? count : size - 1);
    size_t copied = length < limit ? length : limit;
    if (buf && size) {
        memcpy(G2H(buf), text, copied);
        wr8(buf + (uint32_t)copied, 0);
    }
    free(text);
    return length > limit ? 0xFFFFFFFFu : (uint32_t)length;
}
// __stdio_common_vswprintf(u64 options, wchar_t *buf, size_t count, const wchar_t *fmt, locale, va_list)
CSHIM(crt___stdio_common_vswprintf) {
    size_t format_length = w_len(WSTR(4));
    char *format_utf8 = malloc(format_length * 4 + 1);
    w_to_utf8(WSTR(4), format_utf8, format_length * 4 + 1);
    char *text = gfmt(format_utf8, ARG(6), 1);
    free(format_utf8);
    size_t text_length = strlen(text);
    uint16_t *wide_text = malloc((text_length + 2) * 2);
    utf8_to_w(text, wide_text, text_length + 2);
    free(text);
    size_t length = w_len(wide_text);
    uint32_t buf = ARG(2);
    uint32_t cap = ARG(3);
    uint32_t result;
    if (!buf || !cap)
        result = (uint32_t)length;
    else {
        size_t copied = length < cap - 1 ? length : cap - 1;
        memcpy(G2H(buf), wide_text, copied * 2);
        wr16(buf + 2 * (uint32_t)copied, 0);
        result = (length >= cap && !(ARG(0) & 2)) ? 0xFFFFFFFFu : (uint32_t)length;
    }
    free(wide_text);
    return result;
}
// (in all __stdio_common_* entry points the u64 options take stack slots 0-1, so the buffer is ARG(2))

// scanf: conversions write through guest pointers taken from the va_list (an array of pointers)
static int gscan(const char *in, const char *fmt, uint32_t ap, int wide_args) {
    const char *input = in;
    int assigned = 0;
    for (const char *format = fmt; *format;) {
        if (isspace((unsigned char)*format)) {
            while (isspace((unsigned char)*input))
                input++;
            format++;
            continue;
        }
        if (*format != '%') {
            if (*input != *format)
                break;
            input++;
            format++;
            continue;
        }
        format++;
        if (*format == '%') {
            if (*input != '%')
                break;
            input++;
            format++;
            continue;
        }
        int suppress = 0;
        int width = 0;
        int is_64 = 0;
        int is_short = 0;
        int is_long = 0;
        if (*format == '*') {
            suppress = 1;
            format++;
        }
        while (isdigit((unsigned char)*format))
            width = width * 10 + (*format++ - '0');
        for (;;) {
            if (format[0] == 'I' && format[1] == '6' && format[2] == '4') {
                is_64 = 1;
                format += 3;
            } else if (*format == 'l' && format[1] == 'l') {
                is_64 = 1;
                format += 2;
            } else if (*format == 'l' || *format == 'L') {
                is_long = 1;
                format++;
            } else if (*format == 'h') {
                is_short = 1;
                format++;
            } else
                break;
        }
        char kind = *format++;
        if (kind != 'c' && kind != '[' && kind != 'n')
            while (isspace((unsigned char)*input))
                input++;
        if (!*input && kind != 'n')
            break;
        char field[512];
        size_t field_length = 0;
        size_t max_width = width ? (size_t)width : sizeof field - 1;
        if (kind == 'n') {
            if (!suppress) {
                wr32(rd32(ap), (uint32_t)(input - in));
                ap += 4;
            }
            continue;
        }
        if (kind == 'c') {
            size_t count = width ? (size_t)width : 1;
            if (strlen(input) < count)
                break;
            if (!suppress) {
                uint32_t dst = rd32(ap);
                ap += 4;
                for (size_t i = 0; i < count; i++) {
                    if (wide_args && !is_short)
                        wr16(dst + 2 * (uint32_t)i, (uint8_t)input[i]);
                    else
                        wr8(dst + (uint32_t)i, (uint8_t)input[i]);
                }
                assigned++;
            }
            input += count;
            continue;
        }
        if (kind == 's' || kind == '[') {
            char set[256] = { 0 };
            int negated = 0;
            if (kind == '[') {
                if (*format == '^') {
                    negated = 1;
                    format++;
                }
                if (*format == ']') {
                    set[']'] = 1;
                    format++;
                }
                while (*format && *format != ']') {
                    if (format[1] == '-' && format[2] && format[2] != ']') {
                        for (int ch = (unsigned char)format[0]; ch <= (unsigned char)format[2]; ch++)
                            set[ch] = 1;
                        format += 3;
                    } else
                        set[(unsigned char)*format++] = 1;
                }
                if (*format == ']')
                    format++;
            }
            while (*input && field_length < max_width &&
                   (kind == 's' ? !isspace((unsigned char)*input) : (set[(unsigned char)*input] ^ negated)))
                field[field_length++] = *input++;
            if (!field_length)
                break;
            field[field_length] = 0;
            if (!suppress) {
                uint32_t dst = rd32(ap);
                ap += 4;
                if ((wide_args && !is_short) || is_long) {
                    for (size_t i = 0; i <= field_length; i++)
                        wr16(dst + 2 * (uint32_t)i, (uint8_t)field[i]);
                } else
                    memcpy(G2H(dst), field, field_length + 1);
                assigned++;
            }
            continue;
        }
        // numbers
        while (*input && field_length < max_width && field_length < sizeof field - 1 &&
               (isalnum((unsigned char)*input) || strchr("+-.", *input)))
            field[field_length++] = *input++;
        field[field_length] = 0;
        char *end = field;
        if (kind == 'f' || kind == 'e' || kind == 'g' || kind == 'E' || kind == 'G' || kind == 'a') {
            double value = strtod(field, &end);
            if (end == field)
                break;
            if (!suppress) {
                uint32_t dst = rd32(ap);
                ap += 4;
                if (is_long)
                    wrd(dst, value);
                else
                    wrf(dst, (float)value);
                assigned++;
            }
        } else {
            int base = kind == 'x' || kind == 'X' ? 16 : kind == 'o' ? 8 : kind == 'i' ? 0 : 10;
            long long value = (kind == 'u' || kind == 'x' || kind == 'X' || kind == 'o')
                                  ? (long long)strtoull(field, &end, base)
                                  : strtoll(field, &end, base);
            if (end == field)
                break;
            if (!suppress) {
                uint32_t dst = rd32(ap);
                ap += 4;
                if (is_64)
                    wr64(dst, (uint64_t)value);
                else if (is_short)
                    wr16(dst, (uint16_t)value);
                else
                    wr32(dst, (uint32_t)value);
                assigned++;
            }
        }
        input -= field_length - (size_t)(end - field);   // give back what the number didn't use
    }
    return assigned;
}
// __stdio_common_vsscanf(u64 options, const char *buf, size_t count, const char *fmt, locale, va_list)
CSHIM(crt___stdio_common_vsscanf) {
    return (uint32_t)gscan(STR(2), STR(4), ARG(6), 0);
}
CSHIM(crt___stdio_common_vswscanf) {
    size_t input_length = w_len(WSTR(2));
    size_t format_length = w_len(WSTR(4));
    char *in = malloc(input_length * 4 + 1);
    char *format = malloc(format_length * 4 + 1);
    w_to_utf8(WSTR(2), in, input_length * 4 + 1);
    w_to_utf8(WSTR(4), format, format_length * 4 + 1);
    int result = gscan(in, format, ARG(6), 1);
    free(in);
    free(format);
    return (uint32_t)result;
}

// ---------------- math ----------------
// __libm_sse2_*: argument(s) and result in xmm0 (xmm1 second), the SSE2 calling convention of MSVC's libm
#define SSE2D(name, expr)                                                                                              \
    RAWSHIM(crt___libm_sse2_##name) {                                                                                  \
        double x = c->xmm[0].d[0];                                                                                     \
        double y = c->xmm[1].d[0];                                                                                     \
        (void)y;                                                                                                       \
        c->xmm[0].d[0] = (expr);                                                                                       \
    }
#define SSE2F(name, expr)                                                                                              \
    RAWSHIM(crt___libm_sse2_##name) {                                                                                  \
        float x = c->xmm[0].f[0];                                                                                      \
        float y = c->xmm[1].f[0];                                                                                      \
        (void)y;                                                                                                       \
        c->xmm[0].f[0] = (expr);                                                                                       \
    }
// clang-format off
SSE2D(sin, sin(x))
SSE2D(cos, cos(x))
SSE2D(pow, pow(x, y))
SSE2D(atan2, atan2(x, y))
SSE2D(log, log(x))
SSE2D(log10, log10(x))
SSE2F(sinf, sinf(x))
SSE2F(cosf, cosf(x))
SSE2F(tanf, tanf(x))
SSE2F(acosf, acosf(x))
SSE2F(asinf, asinf(x))
SSE2F(atanf, atanf(x))
SSE2F(expf, expf(x))
SSE2F(logf, logf(x))
SSE2F(log10f, log10f(x))
SSE2F(powf, powf(x, y))
// clang-format on
// _CI*: x87 intrinsic forms, argument(s) on the x87 stack, result in st0
#define CI1(name, expr)                                                                                                \
    RAWSHIM(crt__CI##name) {                                                                                           \
        double x = ST(0);                                                                                              \
        ST(0) = (expr);                                                                                                \
    }
#define CI2(name, expr)                                                                                                \
    RAWSHIM(crt__CI##name) {                                                                                           \
        double y = ST(0);                                                                                              \
        double x = ST(1);                                                                                              \
        FPOP(c);                                                                                                       \
        ST(0) = (expr);                                                                                                \
    }
// clang-format off
CI1(sin, sin(x))
CI1(cos, cos(x))
CI1(acos, acos(x))
CI1(atan, atan(x))
CI1(sqrt, sqrt(x))
CI1(exp, exp(x))
CI1(log, log(x))
CI2(pow, pow(x, y))
CI2(fmod, fmod(x, y))
// clang-format on
// cdecl doubles on the stack, result in st0
RAWSHIM(crt_sin) {
    FPUSH(c, sin(ARGD(0)));
}
RAWSHIM(crt_cos) {
    FPUSH(c, cos(ARGD(0)));
}
RAWSHIM(crt_floor) {
    FPUSH(c, floor(ARGD(0)));
}
RAWSHIM(crt_ceil) {
    FPUSH(c, ceil(ARGD(0)));
}
RAWSHIM(crt_ldexp) {
    FPUSH(c, ldexp(ARGD(0), (int)ARG(2)));
}
CSHIM(crt__finite) {
    return isfinite(ARGD(0)) ? 1 : 0;
}
CSHIM(crt__isnan) {
    return isnan(ARGD(0)) ? 1 : 0;
}
