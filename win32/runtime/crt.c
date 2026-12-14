#include "com32.h"
// Universal CRT / VC runtime for 32-bit guests (api-ms-win-crt-*, vcruntime140, msvcp140): startup tables,
// heap, strings, stdio on host files, printf/scanf over guest va_lists, and the x87 / SSE2 math entry points.
#include "rt32.h"
#include <ctype.h>
#include <strings.h>
#include <time.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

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
// A DLL's CRT runs its onexit table when it detaches. _register_onexit_function put those functions on the process's
// atexit list instead, which runs them at exit, so there is nothing left in the table to run here.
CSHIM(crt__execute_onexit_table) {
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
    // character by character: a memcmp of the needle's length would read past the haystack's terminator, and a
    // string that ends at the end of a mapping faults there
    for (; *haystack; haystack++) {
        size_t k = 0;
        while (k < needle_length && haystack[k] == needle[k])
            k++;
        if (k == needle_length)
            return hg(haystack);
    }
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
int rt_may_modify(const char *host, const char *what);   // imports.c
CSHIM(crt_rename) {
    char from[1024];
    char to[1024];
    rt_host_path(STR(0), from, sizeof from);
    rt_host_path(STR(1), to, sizeof to);
    if (!rt_may_modify(from, "rename from") || !rt_may_modify(to, "rename to"))
        return 0xFFFFFFFFu;
    return (uint32_t)rename(from, to);
}
CSHIM(crt_remove) {
    char path[1024];
    rt_host_path(STR(0), path, sizeof path);
    if (!rt_may_modify(path, "delete"))
        return 0xFFFFFFFFu;
    return (uint32_t)remove(path);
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

// ---------------- MSVCR110 (Visual C++ 2012) startup: Blacklight: Retribution ----------------
CSHIM(crt___set_app_type) {
    return 0;
}
CSHIM(crt___crtGetShowWindowMode) {
    return 10;   // SW_SHOWDEFAULT
}
CSHIM(crt___crtSetUnhandledExceptionFilter) {
    return 0;
}
CSHIM(crt__XcptFilter) {
    return 0;   // EXCEPTION_CONTINUE_SEARCH
}
CSHIM(crt__amsg_exit) {
    rt_fatal("CRT runtime error R60%02d (_amsg_exit)", (int)ARG(0));
}
CSHIM(crt___crtTerminateProcess) {
    rt_fatal("__crtTerminateProcess(%u)", ARG(0));
}
CSHIM(crt___crtUnhandledException) {
    rt_fatal("unhandled exception (record 0x%x)", ARG(0));
}
CSHIM(crt__crt_debugger_hook) {
    return 0;
}
CSHIM(crt__invoke_watson) {
    rt_fatal("CRT invalid parameter (_invoke_watson)");
}
CSHIM(crt__terminate__YAXXZ) {
    rt_fatal("terminate() called by the game");
}
CSHIM(crt__set_invalid_parameter_handler) {
    return 0;   // previous handler: none
}
CSHIM(crt__set_purecall_handler) {
    return 0;
}
CSHIM(crt__set_abort_behavior) {
    return 0;
}
CSHIM(crt__calloc_crt) {
    return gcalloc(ARG(0), ARG(1));
}
CSHIM(crt__onexit) {
    add_atexit(ARG(0));
    return ARG(0);
}
CSHIM(crt___dllonexit) {
    add_atexit(ARG(0));
    return ARG(0);   // (func, pbegin, pend): one shared table here
}
static pthread_mutex_t crt_locks[64];
static pthread_once_t crt_locks_once = PTHREAD_ONCE_INIT;
static void crt_locks_init(void) {
    pthread_mutexattr_t attributes;
    pthread_mutexattr_init(&attributes);
    pthread_mutexattr_settype(&attributes, PTHREAD_MUTEX_RECURSIVE);
    for (int i = 0; i < 64; i++)
        pthread_mutex_init(&crt_locks[i], &attributes);
}
CSHIM(crt__lock) {
    pthread_once(&crt_locks_once, crt_locks_init);
    pthread_mutex_lock(&crt_locks[ARG(0) & 63]);
    return 0;
}
CSHIM(crt__unlock) {
    pthread_once(&crt_locks_once, crt_locks_init);
    pthread_mutex_unlock(&crt_locks[ARG(0) & 63]);
    return 0;
}
CSHIM(crt___getmainargs) {   // (int *argc, char ***argv, char ***envp, int expand, _startupinfo *): split rt_cmdline
    static uint32_t argv, envp;
    static int argc;
    if (!argv) {
        char line[1024];
        snprintf(line, sizeof line, "%s", rt_cmdline);
        uint32_t arguments[64];
        char *cursor = line;
        while (*cursor && argc < 63) {
            while (*cursor == ' ')
                cursor++;
            if (!*cursor)
                break;
            char *start = cursor;
            if (*cursor == '"') {
                start = ++cursor;
                while (*cursor && *cursor != '"')
                    cursor++;
            } else
                while (*cursor && *cursor != ' ')
                    cursor++;
            if (*cursor)
                *cursor++ = 0;
            arguments[argc++] = gstrdup(start);
        }
        argv = gcalloc(argc + 1, 4);
        for (int i = 0; i < argc; i++)
            wr32(argv + 4 * i, arguments[i]);
        envp = gcalloc(1, 4);
    }
    if (ARG(0))
        wr32(ARG(0), argc);
    if (ARG(1))
        wr32(ARG(1), argv);
    if (ARG(2))
        wr32(ARG(2), envp);
    return 0;
}
static uint32_t iob;   // FILE[3]: stdin, stdout, stderr (__iob_func, _iob)
// data exports (_acmdln, _commode, _fmode): their IAT slots must hold a variable's address, not a function's
void rt_bind_crt_data(void) {
    for (int i = 0; i < ngimports; i++) {
        const char *bang = strchr(gimports[i].name, '!');
        if (!bang)
            continue;
        const char *name = bang + 1;
        if (strncasecmp(gimports[i].name, "msvcr", 5))
            continue;
        uint32_t var = 0;
        if (!strcmp(name, "_acmdln")) {
            var = gcalloc(1, 4);
            wr32(var, gstrdup(rt_cmdline));
        } else if (!strcmp(name, "_commode") || !strcmp(name, "_fmode") || !strcmp(name, "_adjust_fdiv"))
            var = gcalloc(1, 4);
        else if (!strcmp(name, "_iob")) {
            if (!iob)
                iob = gcalloc(3, 32);
            var = iob;   // MSVCR90: FILE _iob[3]
        }
        if (var)
            wr32(gimports[i].slot, var);
    }
}

// ---------------- batch 2 (Blacklight: Retribution): MSVCR110/MSVCP110 ----------------
// run a shim on its own frame
static uint32_t crt_call(CPU *c, void (*shim)(CPU *), int count, const uint32_t *args) {
    uint32_t saved_esp = c->esp;
    c->esp = saved_esp - 4u * (uint32_t)(count + 1);
    wr32(c->esp, rd32(saved_esp));
    for (int i = 0; i < count; i++)
        wr32(c->esp + 4 + 4u * (uint32_t)i, args[i]);
    shim(c);
    c->esp = saved_esp;
    return c->eax;
}
// stdin/stdout/stderr: MSVCR110's __iob_func returns FILE[3], 32 bytes each, that the game indexes itself
CSHIM(crt___iob_func) {
    if (!iob)
        iob = gcalloc(3, 32);
    return iob;
}
static FILE *host_file(uint32_t guest_file) {
    if (iob && guest_file >= iob && guest_file < iob + 96)
        return (guest_file - iob) / 32 == 0 ? stdin : (guest_file - iob) / 32 == 1 ? stdout : stderr;
    return fget(guest_file);
}
// printf family (cdecl varargs: the va_list is the stack right after the fixed arguments)
#define VA_AT(i) (c->esp + 4 + 4 * (i))
static uint32_t put_legacy(uint32_t buf, uint32_t count, const char *text) {   // _vsnprintf: -1 when it doesn't fit
    size_t length = strlen(text);
    if (length < count) {
        memcpy(G2H(buf), text, length + 1);
        return (uint32_t)length;
    }
    if (count)
        memcpy(G2H(buf), text, count);
    return length == count ? (uint32_t)length : 0xFFFFFFFFu;
}
// the _s forms: truncate or fail
static uint32_t put_secure(uint32_t buf, uint32_t size, uint32_t count, const char *text) {
    size_t length = strlen(text), limit = count == 0xFFFFFFFFu ? size - 1 : (count < size - 1 ? count : size - 1);
    size_t copied = length < limit ? length : limit;
    if (buf && size) {
        memcpy(G2H(buf), text, copied);
        wr8(buf + (uint32_t)copied, 0);
    }
    return length > limit ? 0xFFFFFFFFu : (uint32_t)length;
}
CSHIM(crt_sprintf) {
    char *text = gfmt(STR(1), VA_AT(2), 0);
    size_t length = strlen(text);
    memcpy(G2H(ARG(0)), text, length + 1);
    free(text);
    return (uint32_t)length;
}
CSHIM(crt_sprintf_s) {
    char *text = gfmt(STR(2), VA_AT(3), 0);
    uint32_t result = put_secure(ARG(0), ARG(1), 0xFFFFFFFFu, text);
    free(text);
    return result;
}
CSHIM(crt__vsnprintf) {
    char *text = gfmt(STR(2), ARG(3), 0);
    uint32_t result = put_legacy(ARG(0), ARG(1), text);
    free(text);
    return result;
}
CSHIM(crt__vsnprintf_s) {
    char *text = gfmt(STR(3), ARG(4), 0);
    uint32_t result = put_secure(ARG(0), ARG(1), ARG(2), text);
    free(text);
    return result;
}
CSHIM(crt_printf) {
    char *text = gfmt(STR(0), VA_AT(1), 0);
    fputs(text, stdout);
    size_t length = strlen(text);
    free(text);
    return (uint32_t)length;
}
CSHIM(crt_fprintf) {
    FILE *file = host_file(ARG(0));
    char *text = gfmt(STR(1), VA_AT(2), 0);
    size_t length = strlen(text);
    if (file)
        fputs(text, file);
    free(text);
    return (uint32_t)length;
}
// wide printf: format in UTF-8, then back to UTF-16
static char *format_wide(uint32_t wide_format, uint32_t arguments) {
    size_t format_length = w_len(G2H(wide_format));
    char *format_utf8 = malloc(format_length * 4 + 1);
    w_to_utf8(G2H(wide_format), format_utf8, format_length * 4 + 1);
    char *text = gfmt(format_utf8, arguments, 1);
    free(format_utf8);
    return text;
}
static uint32_t put_w(uint32_t buf, uint32_t size, uint32_t count, const char *text_utf8, int legacy) {
    size_t utf8_length = strlen(text_utf8);
    uint16_t *wide = malloc((utf8_length + 2) * 2);
    utf8_to_w(text_utf8, wide, utf8_length + 2);
    size_t length = w_len(wide);
    uint32_t result;
    if (legacy) {   // _vsnwprintf(buf, count, ...)
        if (length < size) {
            memcpy(G2H(buf), wide, (length + 1) * 2);
            result = (uint32_t)length;
        } else {
            if (size)
                memcpy(G2H(buf), wide, size * 2);
            result = length == size ? (uint32_t)length : 0xFFFFFFFFu;
        }
    } else {
        size_t limit = count == 0xFFFFFFFFu ? size - 1 : (count < size - 1 ? count : size - 1);
        size_t copied = length < limit ? length : limit;
        if (buf && size) {
            memcpy(G2H(buf), wide, copied * 2);
            wr16(buf + 2 * (uint32_t)copied, 0);
        }
        result = length > limit ? 0xFFFFFFFFu : (uint32_t)length;
    }
    free(wide);
    return result;
}
CSHIM(crt__vsnwprintf) {
    char *text = format_wide(ARG(2), ARG(3));
    uint32_t result = put_w(ARG(0), ARG(1), 0, text, 1);
    free(text);
    return result;
}
CSHIM(crt__vsnwprintf_s) {
    char *text = format_wide(ARG(3), ARG(4));
    uint32_t result = put_w(ARG(0), ARG(1), ARG(2), text, 0);
    free(text);
    return result;
}
CSHIM(crt_swprintf_s) {
    char *text = format_wide(ARG(2), VA_AT(3));
    uint32_t result = put_w(ARG(0), ARG(1), 0xFFFFFFFFu, text, 0);
    free(text);
    return result;
}
CSHIM(crt_wprintf) {
    char *text = format_wide(ARG(0), VA_AT(1));
    fputs(text, stdout);
    free(text);
    return 0;
}
// scanf: the stack arguments after the format are the pointer array gscan expects.
// ⚠ the _s forms take a buffer size after each %s/%c/%[ pointer; gscan does not skip those yet
CSHIM(crt_sscanf) {
    return (uint32_t)gscan(STR(0), STR(1), VA_AT(2), 0);
}
CSHIM(crt_sscanf_s) {
    return (uint32_t)gscan(STR(0), STR(1), VA_AT(2), 0);
}
CSHIM(crt_swscanf_s) {
    size_t input_length = w_len(WSTR(0)), format_length = w_len(WSTR(1));
    char *input = malloc(input_length * 4 + 1), *format = malloc(format_length * 4 + 1);
    w_to_utf8(WSTR(0), input, input_length * 4 + 1);
    w_to_utf8(WSTR(1), format, format_length * 4 + 1);
    int result = gscan(input, format, VA_AT(2), 1);
    free(input);
    free(format);
    return (uint32_t)result;
}
// stdio on FILE handles
CSHIM(crt_fputs) {
    FILE *file = host_file(ARG(1));
    return file ? (uint32_t)fputs(STR(0), file) : 0xFFFFFFFFu;
}
CSHIM(crt_fputc) {
    FILE *file = host_file(ARG(1));
    return file ? (uint32_t)fputc((int)ARG(0), file) : 0xFFFFFFFFu;
}
CSHIM(crt_fwrite) {
    FILE *file = host_file(ARG(3));
    return file ? (uint32_t)fwrite(G2H(ARG(0)), ARG(1), ARG(2), file) : 0;
}
CSHIM(crt_fflush) {
    FILE *file = ARG(0) ? host_file(ARG(0)) : NULL;
    return (uint32_t)fflush(file);
}
CSHIM(crt_fgets) {
    FILE *file = host_file(ARG(2));
    return file && fgets(G2H(ARG(0)), (int)ARG(1), file) ? ARG(0) : 0;
}
CSHIM(crt_rewind) {
    FILE *file = host_file(ARG(0));
    if (file)
        rewind(file);
    return 0;
}
CSHIM(crt__wfopen_s) {   // (FILE **pf, const wchar_t *path, const wchar_t *mode)
    void I_crt_fopen(CPU *);
    char path[1024], mode[16];
    w_to_utf8(WSTR(1), path, sizeof path);
    w_to_utf8(WSTR(2), mode, sizeof mode);
    uint32_t arguments[2] = { gstrdup(path), gstrdup(mode) };
    uint32_t file = crt_call(c, I_crt_fopen, 2, arguments);
    gfree(arguments[0]);
    gfree(arguments[1]);
    if (ARG(0))
        wr32(ARG(0), file);
    return file ? 0 : 2;   // ENOENT
}
// low-level file descriptors: host fds, flags translated
static int host_open_flags(uint32_t windows_flags) {
    int flags = (windows_flags & 3) == 1 ? O_WRONLY : (windows_flags & 3) == 2 ? O_RDWR : O_RDONLY;
    if (windows_flags & 0x8)
        flags |= O_APPEND;
    if (windows_flags & 0x100)
        flags |= O_CREAT;
    if (windows_flags & 0x200)
        flags |= O_TRUNC;
    if (windows_flags & 0x400)
        flags |= O_EXCL;
    return flags;
}
CSHIM(crt__open) {
    char host_path[1024];
    rt_host_path(STR(0), host_path, sizeof host_path);
    return (uint32_t)open(host_path, host_open_flags(ARG(1)), 0644);
}
CSHIM(crt__close) {
    return (uint32_t)close((int)ARG(0));
}
CSHIM(crt__read) {
    return (uint32_t)read((int)ARG(0), G2H(ARG(1)), ARG(2));
}
CSHIM(crt__write) {
    return (uint32_t)write((int)ARG(0), G2H(ARG(1)), ARG(2));
}
CSHIM(crt__lseek) {
    return (uint32_t)lseek((int)ARG(0), (off_t)(int32_t)ARG(1), (int)ARG(2));
}
// stat structures (32-bit MSVC): _stat64i32 = 48 bytes (32-bit size), _stat64 = 56 bytes (64-bit size)
static void put_stat(uint32_t guest_stat, const struct stat *host_stat, int size64) {
    memset(G2H(guest_stat), 0, size64 ? 56 : 48);
    uint16_t mode =
        (S_ISDIR(host_stat->st_mode) ? 0x4000 : 0x8000) | 0x100 | 0x80 | (S_ISDIR(host_stat->st_mode) ? 0x40 : 0);
    wr16(guest_stat + 6, mode);
    wr16(guest_stat + 8, 1);
    if (size64) {
        wr64(guest_stat + 24, (uint64_t)host_stat->st_size);
        wr64(guest_stat + 32, (uint64_t)host_stat->st_atime);
        wr64(guest_stat + 40, (uint64_t)host_stat->st_mtime);
        wr64(guest_stat + 48, (uint64_t)host_stat->st_ctime);
    } else {
        wr32(guest_stat + 20, (uint32_t)host_stat->st_size);
        wr64(guest_stat + 24, (uint64_t)host_stat->st_atime);
        wr64(guest_stat + 32, (uint64_t)host_stat->st_mtime);
        wr64(guest_stat + 40, (uint64_t)host_stat->st_ctime);
    }
}
static uint32_t do_stat(const char *windows_path, uint32_t guest_stat, int size64) {
    char host_path[1024];
    struct stat host_stat;
    rt_host_path(windows_path, host_path, sizeof host_path);
    if (stat(host_path, &host_stat))
        return 0xFFFFFFFFu;
    put_stat(guest_stat, &host_stat, size64);
    return 0;
}
static uint32_t do_wstat(const uint16_t *wide_path, uint32_t guest_stat, int size64) {
    char path[1024];
    w_to_utf8(wide_path, path, sizeof path);
    return do_stat(path, guest_stat, size64);
}
CSHIM(crt__stat64i32) {
    return do_stat(STR(0), ARG(1), 0);
}
CSHIM(crt__wstat64i32) {
    return do_wstat(WSTR(0), ARG(1), 0);
}
CSHIM(crt__wstat64) {
    return do_wstat(WSTR(0), ARG(1), 1);
}
CSHIM(crt__fstat64i32) {
    struct stat host_stat;
    if (fstat((int)ARG(0), &host_stat))
        return 0xFFFFFFFFu;
    put_stat(ARG(1), &host_stat, 0);
    return 0;
}
// the folder functions, through the same path mapping as the ANSI ones
// The folders above the game's own and its save folder exist on a PC (C:\Users\Player, above
// C:\Users\Player\Documents), though nothing on the Mac stands for them: making one fails as for any folder that
// exists, so a game that makes a path one folder at a time goes on to the folders it owns
int rt_is_folder_above_mapped(const char *windows_path) {
    const char *mapped[2] = { rt_game.docs_dir, rt_game.win_dir };
    size_t length = strlen(windows_path);
    while (length && (windows_path[length - 1] == '\\' || windows_path[length - 1] == '/'))
        length--;
    for (int i = 0; i < 2; i++)
        if (length < strlen(mapped[i]) && !strncasecmp(mapped[i], windows_path, length) && mapped[i][length] == '\\')
            return 1;
    return 0;
}
// the Microsoft C runtime's errno values
#define CRT_ENOENT 2
#define CRT_EACCES 13
#define CRT_EEXIST 17
static void set_crt_errno(CPU *c, uint32_t value) {
    wr32(c->fsbase + 0xF00, value);   // where _errno puts it
}
// Changing to a folder above the mapped ones succeeds and leaves the host's folder as it is: games test whether a
// folder exists this way (Clickteam's INI object, before making each folder of its path)
CSHIM(crt__wchdir) {
    char path[1024];
    char host[2048];
    w_to_utf8(WSTR(0), path, sizeof path);
    if (rt_is_folder_above_mapped(path))
        return 0;
    if (!chdir(rt_host_path(path, host, sizeof host)))
        return 0;
    set_crt_errno(c, CRT_ENOENT);
    return 0xFFFFFFFFu;
}
CSHIM(crt__wmkdir) {
    char path[1024];
    char host[2048];
    w_to_utf8(WSTR(0), path, sizeof path);
    if (rt_is_folder_above_mapped(path)) {
        set_crt_errno(c, CRT_EEXIST);
        return 0xFFFFFFFFu;
    }
    if (!mkdir(rt_host_path(path, host, sizeof host), 0755))
        return 0;
    if (errno == EEXIST)
        set_crt_errno(c, CRT_EEXIST);
    else if (errno == ENOENT)
        set_crt_errno(c, CRT_ENOENT);
    else
        set_crt_errno(c, CRT_EACCES);
    return 0xFFFFFFFFu;
}
CSHIM(crt__wutime64) {
    return 0;
}
// strings
CSHIM(crt_strcpy_s) {
    const char *source = STR(2);
    size_t length = strlen(source);
    if (length >= ARG(1)) {
        if (ARG(1))
            wr8(ARG(0), 0);
        return 34;
    }
    memcpy(G2H(ARG(0)), source, length + 1);
    return 0;
}
CSHIM(crt_strcat_s) {
    char *destination = G2H(ARG(0));
    size_t destination_length = strlen(destination), source_length = strlen(STR(2));
    if (destination_length + source_length >= ARG(1))
        return 34;
    memcpy(destination + destination_length, STR(2), source_length + 1);
    return 0;
}
CSHIM(crt_strncpy_s) {   // (dst, size, src, count); count _TRUNCATE (-1) truncates
    const char *source = STR(2);
    size_t length = strnlen(source, ARG(3) == 0xFFFFFFFFu ? ARG(1) : ARG(3));
    if (length >= ARG(1)) {
        if (ARG(3) != 0xFFFFFFFFu) {
            if (ARG(1))
                wr8(ARG(0), 0);
            return 34;
        }
        length = ARG(1) - 1;
    }
    memcpy(G2H(ARG(0)), source, length);
    wr8(ARG(0) + (uint32_t)length, 0);
    return ARG(3) == 0xFFFFFFFFu && strlen(source) > length ? 80 : 0;
}
static size_t wide_length_bounded(const uint16_t *string, size_t limit) {
    size_t length = 0;
    while (length < limit && string[length])
        length++;
    return length;
}
CSHIM(crt_wcscpy_s) {
    const uint16_t *source = WSTR(2);
    size_t length = w_len(source);
    if (length >= ARG(1)) {
        if (ARG(1))
            wr16(ARG(0), 0);
        return 34;
    }
    memcpy(G2H(ARG(0)), source, (length + 1) * 2);
    return 0;
}
CSHIM(crt_wcscat_s) {
    uint16_t *destination = G2H(ARG(0));
    size_t destination_length = w_len(destination), source_length = w_len(WSTR(2));
    if (destination_length + source_length >= ARG(1))
        return 34;
    memcpy(destination + destination_length, WSTR(2), (source_length + 1) * 2);
    return 0;
}
CSHIM(crt_wcsncpy_s) {
    const uint16_t *source = WSTR(2);
    size_t length = wide_length_bounded(source, ARG(3) == 0xFFFFFFFFu ? ARG(1) : ARG(3));
    if (length >= ARG(1)) {
        if (ARG(3) != 0xFFFFFFFFu) {
            if (ARG(1))
                wr16(ARG(0), 0);
            return 34;
        }
        length = ARG(1) - 1;
    }
    memcpy(G2H(ARG(0)), source, length * 2);
    wr16(ARG(0) + 2 * (uint32_t)length, 0);
    return 0;
}
CSHIM(crt_wcsncat_s) {   // (dst, size, src, count)
    uint16_t *destination = G2H(ARG(0));
    size_t destination_length = w_len(destination);
    size_t source_length = wide_length_bounded(WSTR(2), ARG(3) == 0xFFFFFFFFu ? ARG(1) : ARG(3));
    if (destination_length + source_length >= ARG(1)) {
        if (ARG(3) != 0xFFFFFFFFu)
            return 34;
        source_length = ARG(1) - 1 - destination_length;
    }
    memcpy(destination + destination_length, WSTR(2), source_length * 2);
    destination[destination_length + source_length] = 0;
    return 0;
}
CSHIM(crt_strtok_s) {   // (str, delim, context)
    char *token = ARG(0) ? (char *)G2H(ARG(0)) : (rd32(ARG(2)) ? (char *)G2H(rd32(ARG(2))) : NULL);
    if (!token)
        return 0;
    const char *delimiters = STR(1);
    token += strspn(token, delimiters);
    if (!*token) {
        wr32(ARG(2), 0);
        return 0;
    }
    char *end = token + strcspn(token, delimiters);
    if (*end) {
        *end = 0;
        wr32(ARG(2), hg(end + 1));
    } else
        wr32(ARG(2), hg(end));
    return hg(token);
}
CSHIM(crt__strdup) {
    return ARG(0) ? gstrdup(STR(0)) : 0;
}
CSHIM(crt_strcspn) {
    return (uint32_t)strcspn(STR(0), STR(1));
}
CSHIM(crt_strspn) {
    return (uint32_t)strspn(STR(0), STR(1));
}
CSHIM(crt_strerror) {
    static uint32_t messages[160];
    uint32_t number = ARG(0) < 160 ? ARG(0) : 0;
    if (!messages[number])
        messages[number] = gstrdup(strerror((int)number));
    return messages[number];
}
CSHIM(crt___sys_nerr) {
    static uint32_t error_count;
    if (!error_count) {
        error_count = gcalloc(1, 4);
        wr32(error_count, 43);
    }
    return error_count;
}
CSHIM(crt__itoa_s) {   // (value, buf, size, radix)
    char reversed[40];
    int32_t value = (int32_t)ARG(0);
    uint32_t radix = ARG(3), magnitude = (radix == 10 && value < 0) ? (uint32_t)-value : (uint32_t)value;
    int length = 0;
    do {
        uint32_t digit = magnitude % radix;
        reversed[length++] = (char)(digit < 10 ? '0' + digit : 'a' + digit - 10);
        magnitude /= radix;
    } while (magnitude && length < 38);
    if (radix == 10 && value < 0)
        reversed[length++] = '-';
    if ((uint32_t)length >= ARG(2))
        return 34;
    for (int i = 0; i < length; i++)
        wr8(ARG(1) + (uint32_t)i, (uint8_t)reversed[length - 1 - i]);
    wr8(ARG(1) + (uint32_t)length, 0);
    return 0;
}
// The game sees an empty environment. For debugging the DLLs translated as modules, a few variables are handed over
// from the Mac's: RT_GUEST_WINEDEBUG=<spec> gives Wine's DLLs WINEDEBUG=<spec> (and VKD3D_SHADER_DEBUG / VKD3D_DEBUG
// from RT_GUEST_VKD3D_DEBUG), RT_GUEST_DXMT_LOG_LEVEL gives DXMT its DXMT_LOG_LEVEL, and RT_GUEST_ENV="NAME=value;..."
// sets any others (e.g. DXMT's frame capture: MTL_CAPTURE_ENABLED, DXMT_CAPTURE_EXECUTABLE, DXMT_CAPTURE_FRAME). They
// read them through getenv or GetEnvironmentVariable (kernel32.c). Returns the guest variable's value, or NULL when it
// isn't set.
static const struct {
    const char *name, *host_setting;
} passed_variables[] = {
    { "WINEDEBUG", "RT_GUEST_WINEDEBUG" },
    { "VKD3D_SHADER_DEBUG", "RT_GUEST_VKD3D_DEBUG" },
    { "VKD3D_DEBUG", "RT_GUEST_VKD3D_DEBUG" },
    { "DXMT_LOG_LEVEL", "RT_GUEST_DXMT_LOG_LEVEL" },
};
// RT_GUEST_ENV's NAME=value pairs, split once
#define MAX_LISTED_VARIABLES 32
static char *listed_names[MAX_LISTED_VARIABLES], *listed_values[MAX_LISTED_VARIABLES];
static int listed_count;
static pthread_once_t listed_once = PTHREAD_ONCE_INIT;
static void split_listed_variables(void) {
    const char *list = getenv("RT_GUEST_ENV");
    if (!list)
        return;
    char *copy = strdup(list);
    for (char *save = NULL, *pair = strtok_r(copy, ";", &save); pair && listed_count < MAX_LISTED_VARIABLES;
         pair = strtok_r(NULL, ";", &save)) {
        char *equals = strchr(pair, '=');
        if (!equals)
            continue;
        *equals = 0;
        listed_names[listed_count] = pair;
        listed_values[listed_count] = equals + 1;
        listed_count++;
    }
}
const char *rt_guest_environment(const char *name) {
    for (size_t k = 0; k < sizeof passed_variables / sizeof passed_variables[0]; k++)
        if (!strcmp(name, passed_variables[k].name))
            return getenv(passed_variables[k].host_setting);
    pthread_once(&listed_once, split_listed_variables);
    for (int k = 0; k < listed_count; k++)
        if (!strcmp(name, listed_names[k]))
            return listed_values[k];
    return NULL;
}
CSHIM(crt_getenv) {
    static uint32_t copies[sizeof passed_variables / sizeof passed_variables[0]];
    for (size_t k = 0; k < sizeof passed_variables / sizeof passed_variables[0]; k++) {
        if (strcmp(STR(0), passed_variables[k].name))
            continue;
        const char *value = rt_guest_environment(STR(0));
        if (!value)
            return 0;
        if (!copies[k]) {
            copies[k] = gmalloc((uint32_t)strlen(value) + 1);
            memcpy(G2H(copies[k]), value, strlen(value) + 1);
        }
        return copies[k];
    }
    return 0;
}
CSHIM(crt_getenv_s) {
    if (ARG(0))
        wr32(ARG(0), 0);
    if (ARG(1) && ARG(2))
        wr8(ARG(1), 0);
    return 0;
}
// wide strings
CSHIM(crt_wcschr) {
    const uint16_t *string = WSTR(0);
    for (;; string++) {
        if (*string == (uint16_t)ARG(1))
            return hg(string);
        if (!*string)
            return 0;
    }
}
CSHIM(crt_wcsrchr) {
    const uint16_t *string = WSTR(0), *last = NULL;
    for (;; string++) {
        if (*string == (uint16_t)ARG(1))
            last = string;
        if (!*string)
            return hg(last);
    }
}
CSHIM(crt_wcsncmp) {
    const uint16_t *first = WSTR(0), *second = WSTR(1);
    for (uint32_t i = 0; i < ARG(2); i++) {
        if (first[i] != second[i])
            return first[i] < second[i] ? 0xFFFFFFFFu : 1;
        if (!first[i])
            break;
    }
    return 0;
}
static uint16_t wide_lower(uint16_t character) {
    return character < 128 ? (uint16_t)tolower(character) : character;
}
static int32_t wide_compare_ignoring_case(const uint16_t *first, const uint16_t *second, size_t count) {
    for (size_t i = 0; i < count; i++) {
        uint16_t first_lower = wide_lower(first[i]), second_lower = wide_lower(second[i]);
        if (first_lower != second_lower)
            return first_lower < second_lower ? -1 : 1;
        if (!first_lower)
            break;
    }
    return 0;
}
CSHIM(crt__wcsicmp) {
    return (uint32_t)wide_compare_ignoring_case(WSTR(0), WSTR(1), (size_t)-1);
}
CSHIM(crt__wcsnicmp) {
    return (uint32_t)wide_compare_ignoring_case(WSTR(0), WSTR(1), ARG(2));
}
CSHIM(crt__wcsicoll) {
    return (uint32_t)wide_compare_ignoring_case(WSTR(0), WSTR(1), (size_t)-1);
}
CSHIM(crt_wcscoll) {
    const uint16_t *first = WSTR(0), *second = WSTR(1);
    while (*first && *first == *second) {
        first++;
        second++;
    }
    return *first == *second ? 0 : *first < *second ? 0xFFFFFFFFu : 1;
}
// character classes (the C locale)
#define CTYPE(name)                                                                                                    \
    CSHIM(crt_##name) {                                                                                                \
        return (uint32_t)(ARG(0) < 256 && name((int)ARG(0)));                                                          \
    }
// clang-format off
CTYPE(isalpha)
CTYPE(isalnum)
CTYPE(isspace)
CTYPE(isxdigit)
CTYPE(isprint)
CTYPE(isgraph)
CTYPE(islower)
// clang-format on
CSHIM(crt_iswpunct) {
    return (uint32_t)(ARG(0) < 128 && ispunct((int)ARG(0)));
}
CSHIM(crt__ismbblead) {
    return 0;   // single-byte code page
}
// numbers
RAWSHIM(crt_strtod) {
    char *end;
    double value = strtod(STR(0), &end);
    if (ARG(1))
        wr32(ARG(1), hg(end));
    FPUSH(c, value);
}
CSHIM(crt_strtoul) {
    char *end;
    unsigned long value = strtoul(STR(0), &end, (int)ARG(2));
    if (ARG(1))
        wr32(ARG(1), hg(end));
    return (uint32_t)value;
}
RAWSHIM(crt__strtoi64) {
    char *end;
    long long value = strtoll(STR(0), &end, (int)ARG(2));
    if (ARG(1))
        wr32(ARG(1), hg(end));
    c->eax = (uint32_t)value;
    c->edx = (uint32_t)((uint64_t)value >> 32);
}
RAWSHIM(crt__strtoui64) {
    char *end;
    unsigned long long value = strtoull(STR(0), &end, (int)ARG(2));
    if (ARG(1))
        wr32(ARG(1), hg(end));
    c->eax = (uint32_t)value;
    c->edx = (uint32_t)(value >> 32);
}
static char *utf8_copy_of_wide(const uint16_t *wide) {
    size_t length = wide ? w_len(wide) : 0;
    char *text = malloc(length * 4 + 1);
    if (wide)
        w_to_utf8(wide, text, length * 4 + 1);
    else
        *text = 0;
    return text;
}
CSHIM(crt__wtoi) {
    char *text = utf8_copy_of_wide(WSTR(0));
    int value = atoi(text);
    free(text);
    return (uint32_t)value;
}
RAWSHIM(crt__wtoi64) {
    char *text = utf8_copy_of_wide(WSTR(0));
    long long value = atoll(text);
    free(text);
    c->eax = (uint32_t)value;
    c->edx = (uint32_t)((uint64_t)value >> 32);
}
RAWSHIM(crt__wtof) {
    char *text = utf8_copy_of_wide(WSTR(0));
    double value = atof(text);
    free(text);
    FPUSH(c, value);
}
// wcsto*: the end pointer is counted in UTF-16 units (ASCII digits only, so bytes = units)
CSHIM(crt_wcstoul) {
    char *text = utf8_copy_of_wide(WSTR(0)), *end;
    unsigned long value = strtoul(text, &end, (int)ARG(2));
    if (ARG(1))
        wr32(ARG(1), ARG(0) + 2 * (uint32_t)(end - text));
    free(text);
    return (uint32_t)value;
}
RAWSHIM(crt_wcstod) {
    char *text = utf8_copy_of_wide(WSTR(0)), *end;
    double value = strtod(text, &end);
    if (ARG(1))
        wr32(ARG(1), ARG(0) + 2 * (uint32_t)(end - text));
    free(text);
    FPUSH(c, value);
}
RAWSHIM(crt__wcstoui64) {
    char *text = utf8_copy_of_wide(WSTR(0)), *end;
    unsigned long long value = strtoull(text, &end, (int)ARG(2));
    if (ARG(1))
        wr32(ARG(1), ARG(0) + 2 * (uint32_t)(end - text));
    free(text);
    c->eax = (uint32_t)value;
    c->edx = (uint32_t)(value >> 32);
}
CSHIM(crt_srand) {
    rand_state = ARG(0);
    return 0;
}
// math
RAWSHIM(crt_frexp) {
    int exponent;
    double mantissa = frexp(ARGD(0), &exponent);
    if (ARG(2))
        wr32(ARG(2), (uint32_t)exponent);
    FPUSH(c, mantissa);
}
RAWSHIM(crt_modf) {
    double integer_part;
    double fraction = modf(ARGD(0), &integer_part);
    if (ARG(2)) {
        uint64_t bits;
        memcpy(&bits, &integer_part, 8);
        wr64(ARG(2), bits);
    }
    FPUSH(c, fraction);
}
CSHIM(crt__fpclass) {   // _FPCLASS_* bits
    double value = ARGD(0);
    int neg = signbit(value) != 0;
    switch (fpclassify(value)) {
    case FP_NAN:
        return 2;
    case FP_INFINITE:
        return neg ? 4 : 0x200;
    case FP_ZERO:
        return neg ? 0x20 : 0x40;
    case FP_SUBNORMAL:
        return neg ? 0x10 : 0x80;
    default:
        return neg ? 8 : 0x100;
    }
}
// clang-format off
CI1(asin, asin(x))
CI2(atan2, atan2(x, y))
// clang-format on
// _libm_sse2_*_precise: same xmm0/xmm1 convention as __libm_sse2_*
#define SSE2P(name, expr)                                                                                              \
    RAWSHIM(crt__libm_sse2_##name##_precise) {                                                                         \
        double x = c->xmm[0].d[0];                                                                                     \
        double y = c->xmm[1].d[0];                                                                                     \
        (void)y;                                                                                                       \
        c->xmm[0].d[0] = (expr);                                                                                       \
    }
// clang-format off
SSE2P(sin, sin(x))
SSE2P(cos, cos(x))
SSE2P(tan, tan(x))
SSE2P(sqrt, sqrt(x))
SSE2P(pow, pow(x, y))
SSE2P(acos, acos(x))
SSE2P(asin, asin(x))
SSE2P(atan, atan(x))
SSE2P(exp, exp(x))
SSE2P(log, log(x))
// clang-format on
// aligned heap: over-allocate, keep the real block just below the aligned pointer
CSHIM(crt__aligned_malloc) {
    uint32_t alignment = ARG(1) < 4 ? 4 : ARG(1), block = gmalloc(ARG(0) + alignment + 4);
    if (!block)
        return 0;
    uint32_t aligned = (block + 4 + alignment - 1) & ~(alignment - 1);
    wr32(aligned - 4, block);
    return aligned;
}
CSHIM(crt__aligned_free) {
    if (ARG(0))
        gfree(rd32(ARG(0) - 4));
    return 0;
}
CSHIM(crt_abort) {
    rt_fatal("abort() called by the game (from 0x%x)", rd32(c->esp));
}
// threads: _beginthreadex has CreateThread's arguments in the same order
CSHIM(crt__beginthreadex) {
    void I_kernel32_CreateThread(CPU *);
    uint32_t arguments[6] = { ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5) };
    return crt_call(c, I_kernel32_CreateThread, 6, arguments);
}
void rt_thread_exit_now(uint32_t code);   // kernel32.c: marks the thread's handle finished
CSHIM(crt__endthreadex) {
    rt_thread_exit_now(ARG(0));
    return 0;
}
// time
static void put_tm(uint32_t guest_tm, const struct tm *host_tm) {
    int fields[9] = { host_tm->tm_sec,  host_tm->tm_min,  host_tm->tm_hour, host_tm->tm_mday, host_tm->tm_mon,
                      host_tm->tm_year, host_tm->tm_wday, host_tm->tm_yday, host_tm->tm_isdst };
    for (int i = 0; i < 9; i++)
        wr32(guest_tm + 4 * (uint32_t)i, (uint32_t)fields[i]);
}
CSHIM(crt__gmtime64) {
    time_t seconds = (time_t)(int64_t)rd64(ARG(0));
    struct tm host_tm;
    gmtime_r(&seconds, &host_tm);
    uint32_t result = tm_buf();
    put_tm(result, &host_tm);
    return result;
}
CSHIM(crt__gmtime64_s) {
    time_t seconds = (time_t)(int64_t)rd64(ARG(1));
    struct tm host_tm;
    gmtime_r(&seconds, &host_tm);
    put_tm(ARG(0), &host_tm);
    return 0;
}
CSHIM(crt__ftime64) {   // struct __timeb64 { __time64_t time; unsigned short millitm; short timezone, dstflag; }
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    wr64(ARG(0), (uint64_t)now.tv_sec);
    wr16(ARG(0) + 8, (uint16_t)(now.tv_nsec / 1000000));
    wr16(ARG(0) + 10, 0);
    wr16(ARG(0) + 12, 0);
    return 0;
}
static uint32_t wtime_fmt(uint32_t buf, uint32_t size, const char *fmt) {
    time_t now = time(NULL);
    struct tm local_tm;
    localtime_r(&now, &local_tm);
    char text[16];
    strftime(text, sizeof text, fmt, &local_tm);
    if (size < 9)
        return 34;
    uint16_t wide[16];
    utf8_to_w(text, wide, 16);
    memcpy(G2H(buf), wide, 18);
    return 0;
}
CSHIM(crt__wstrtime_s) {
    return wtime_fmt(ARG(0), ARG(1), "%H:%M:%S");
}
CSHIM(crt__wstrdate_s) {
    return wtime_fmt(ARG(0), ARG(1), "%m/%d/%y");
}
// C++ exceptions and SEH: nothing is ever caught; a throw ends the game with the exception's type name
CSHIM(crt___CxxFrameHandler3) {
    return 1;   // ExceptionContinueSearch
}
CSHIM(crt__except_handler3) {
    return 1;
}
void guest_backtrace(CPU *c);   // rt32.c
// ---- C++ exceptions (MSVC x86 FuncInfo model) ----
// A throw walks the SEH chain (fs:[0]): {next, handler, state}, with ebp = registration + 12. A C++ frame's handler
// is a stub "mov eax, offset FuncInfo; jmp __CxxFrameHandler3". FuncInfo: {magic, maxState, unwind map {toState,
// action}[], nTryBlocks, try map {tryLow, tryHigh, catchHigh, nCatches, handlers {adjectives, type, dispCatchObj,
// handler}[]}[]}. For the first try block covering the frame's state with a handler matching one of the thrown
// object's catchable types: store the object in the frame, run the destructors (unwind funclets) of the states
// being left, call the catch funclet (ebp = the frame; it returns the continuation address), restore esp from
// [ebp-0x10] and longjmp to the generated wrapper of that function (RtEh, cpu32.h). Frames passed over get their
// destructors run. Not handled: rethrow (throw;), copy constructors for by-value catches, SEH __except filters.
__thread RtEh *rt_eh_top;
static uint32_t eh_funcinfo(uint32_t handler) {
    if (!handler || handler >= 0xFF000000u)
        return 0;
    const uint8_t *code = G2H(handler);
    for (int i = 0; i < 40; i++)
        if (code[i] == 0xB8 && code[i + 5] == 0xE9) {
            uint32_t func_info;
            memcpy(&func_info, code + i + 1, 4);
            if (func_info && (rd32(func_info) & 0xFFFFFFF0u) == 0x19930520u)
                return func_info;
        }
    return 0;
}
// a funclet: runs on the current stack with the frame's ebp
static uint32_t eh_call(CPU *c, uint32_t funclet, uint32_t ebp) {
    uint32_t saved_ebp = c->ebp;
    c->ebp = ebp;
    uint32_t result = guest_call(c, funclet, 0, NULL);
    c->ebp = saved_ebp;
    return result;
}
static void eh_unwind(CPU *c, uint32_t func_info, uint32_t registration, int32_t target) {
    uint32_t state_count = rd32(func_info + 4), unwind_map = rd32(func_info + 8);
    int32_t state = (int32_t)rd32(registration + 8);
    for (int guard = 0; state != target && state >= 0 && (uint32_t)state < state_count && unwind_map && guard < 4096;
         guard++) {
        uint32_t action = rd32(unwind_map + 8 * (uint32_t)state + 4);
        state = (int32_t)rd32(unwind_map + 8 * (uint32_t)state);
        wr32(registration + 8, (uint32_t)state);
        if (action)
            eh_call(c, action, registration + 12);
    }
    wr32(registration + 8, (uint32_t)state);
}
CSHIM(crt__CxxThrowException) {   // (object, ThrowInfo *{attributes, unwind fn, forward compat, CatchableTypeArray *})
    if (!(rt_game.features & RT_F_CXX_EH)) {   // off: as the translator's weak stub for an unimplemented import
        static const char *import_name;
        if (!import_name) {
            import_name = "MSVCR!_CxxThrowException";   // the "dll!name" the stub would pass
            for (int i = 0; i < ngimports; i++) {
                const char *bang = strchr(gimports[i].name, '!');
                if (bang && !strcmp(bang + 1, "_CxxThrowException")) {
                    import_name = gimports[i].name;
                    break;
                }
            }
        }
        unimpl_import(c, import_name);
        return c->eax;
    }
    uint32_t object = ARG(0), throw_info = ARG(1), from = rd32(c->esp);
    const char *type = "?";
    uint32_t catchable_types = throw_info ? rd32(throw_info + 12) : 0;
    uint32_t type_count = catchable_types ? rd32(catchable_types) : 0;
    if (type_count) {
        uint32_t catchable_type = rd32(catchable_types + 4);
        uint32_t type_descriptor = catchable_type ? rd32(catchable_type + 4) : 0;
        if (type_descriptor)
            type = G2H(type_descriptor + 8);
    }
    char message[1024] = "";   // a thrown string (wchar_t * / char *, e.g. Unreal's appThrowf)
    if (object && (!strcmp(type, ".PA_W") || !strcmp(type, ".PB_W"))) {
        uint32_t string = rd32(object);
        size_t length = 0;
        if (string)
            for (const uint16_t *character = G2H(string); *character && length + 1 < sizeof message; character++)
                message[length++] = *character < 0x80 ? (char)*character : '?';
        message[length] = 0;
    } else if (object && (!strcmp(type, ".PAD") || !strcmp(type, ".PBD"))) {
        uint32_t string = rd32(object);
        if (string)
            snprintf(message, sizeof message, "%s", (char *)G2H(string));
    }
    static int trace = -1;
    if (trace < 0)
        trace = getenv("RT_TRACE_EH") != NULL;
    if (!throw_info) {
        guest_backtrace(c);
        rt_fatal("C++ rethrow (throw;) from 0x%x: not supported", from);
    }
    for (uint32_t registration = rd32(c->fsbase); registration && registration != 0xFFFFFFFFu;
         registration = rd32(registration)) {
        uint32_t func_info = eh_funcinfo(rd32(registration + 4));
        if (!func_info)
            continue;   // an SEH frame (__try): its filter would not take a C++ exception
        int32_t state = (int32_t)rd32(registration + 8);
        uint32_t try_count = rd32(func_info + 12), try_map = rd32(func_info + 16), ebp = registration + 12;
        for (uint32_t try_index = 0; try_index < try_count && try_map; try_index++) {
            uint32_t try_block = try_map + 20 * try_index;
            if (state < (int32_t)rd32(try_block) || state > (int32_t)rd32(try_block + 4))
                continue;
            uint32_t catch_count = rd32(try_block + 12), handlers = rd32(try_block + 16);
            for (uint32_t j = 0; j < catch_count; j++) {
                uint32_t handler = handlers + 16 * j;
                uint32_t adjectives = rd32(handler);
                uint32_t handler_type = rd32(handler + 4);
                uint32_t catch_object_offset = rd32(handler + 8);
                uint32_t catch_funclet = rd32(handler + 12);
                uint32_t match = 0;
                int catches_all = !handler_type || !*(const char *)G2H(handler_type + 8);
                for (uint32_t type_index = 0; !catches_all && type_index < type_count; type_index++) {
                    uint32_t catchable_type = rd32(catchable_types + 4 + 4 * type_index);
                    uint32_t type_descriptor = catchable_type ? rd32(catchable_type + 4) : 0;
                    if (type_descriptor &&
                        (type_descriptor == handler_type || !strcmp(G2H(type_descriptor + 8), G2H(handler_type + 8)))) {
                        match = catchable_type;
                        break;
                    }
                }
                if (!catches_all && !match)
                    continue;
                // CatchableType: {properties, type, this displacement {mdisp, pdisp, vdisp}, size, copy ctor}
                if (match && catch_object_offset) {
                    uint32_t source = object + rd32(match + 8);
                    if (adjectives & 8)
                        wr32(ebp + catch_object_offset, source);   // caught by reference
                    else
                        memmove(G2H(ebp + catch_object_offset), G2H(source), rd32(match + 20));   // by value (bitwise)
                }
                if (trace)
                    rt_log("[eh] %s%s%s thrown at 0x%x: caught by the frame at ebp 0x%x (state %d, handler 0x%x)", type,
                           message[0] ? ": " : "", message, from, ebp, state, catch_funclet);
                eh_unwind(c, func_info, registration, (int32_t)rd32(try_block));
                // the catch block's own state range starts after tryHigh
                wr32(registration + 8, rd32(try_block + 4) + 1);
                wr32(c->fsbase, registration);   // inner frames are gone
                uint32_t continuation = eh_call(c, catch_funclet, ebp);
                RtEh *frame = rt_eh_top;
                while (frame && frame->esp <= registration)
                    frame = frame->prev;   // the innermost wrapper whose call holds this registration
                if (!frame)
                    rt_fatal("C++ exception (%s) caught at ebp 0x%x, but no host frame for it (thrown from 0x%x)", type,
                             ebp, from);
                c->ebp = ebp;
                c->esp = rd32(ebp - 0x10);
                rt_eh_top = frame;
                frame->cont = continuation;
                _longjmp(frame->jb, 1);
            }
        }
        // not caught here: this frame's objects are destroyed on the way out
        eh_unwind(c, func_info, registration, -1);
    }
    if (message[0])
        fprintf(stderr, "[crt] thrown message: %s\n", message);
    guest_backtrace(c);
    rt_fatal("C++ exception thrown (%s) from 0x%x: no handler", type, from);
}
CSHIM(crt__setjmp3) {
    return 0;   // ⚠ longjmp back into it is not supported
}
CSHIM(crt_longjmp) {
    rt_fatal("longjmp from 0x%x (not supported)", rd32(c->esp));
}
CSHIM(crt___1type_info__UAE_XZ) {
    return 0;
}
// MSVCP110 error helpers
CSHIM(crt___Xbad_alloc_std__YAXXZ) {
    rt_fatal("std::bad_alloc");
}
CSHIM(crt___Xlength_error_std__YAXPBD_Z) {
    rt_fatal("std::length_error: %s", STR(0) ? STR(0) : "?");
}
CSHIM(crt___Xout_of_range_std__YAXPBD_Z) {
    rt_fatal("std::out_of_range: %s", STR(0) ? STR(0) : "?");
}
CSHIM(crt___Syserror_map_std__YAPBDH_Z) {
    static uint32_t message;
    if (!message)
        message = gstrdup("unknown error");
    return message;
}
CSHIM(crt___Winerror_map_std__YAPBDH_Z) {
    static uint32_t message;
    if (!message)
        message = gstrdup("unknown error");
    return message;
}

// ---------------- batch 7 (Blacklight: Retribution's DLLs): MSVCR90 / MSVCR100 ----------------
CSHIM(crt__malloc_crt) {
    return gmalloc(ARG(0));
}
CSHIM(crt__encode_pointer) {
    return ARG(0);
}
CSHIM(crt__decode_pointer) {
    return ARG(0);
}
CSHIM(crt__encoded_null) {
    return 0;
}
CSHIM(crt___CppXcptFilter) {
    return 0;
}
CSHIM(crt___clean_type_info_names_internal) {
    return 0;
}
CSHIM(crt_strcmp) {
    return (uint32_t)strcmp(STR(0), STR(1));
}
CSHIM(crt_signal) {
    return 0;   // SIG_DFL
}
CSHIM(crt_raise) {
    rt_log("[crt] raise(%d) from 0x%x", (int)ARG(0), rd32(c->esp));
    return 0;
}
CSHIM(crt_perror) {
    rt_log("[crt] perror: %s", STR(0) ? STR(0) : "");
    return 0;
}
CSHIM(crt__getch) {
    return 0;
}
CSHIM(crt__chmod) {
    return 0;
}
CSHIM(crt__setmode) {
    return 0x4000;   // previous mode: _O_TEXT
}
static uint32_t file_handle(FILE *file) {   // a host FILE* -> the guest's FILE value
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
CSHIM(crt__fdopen) {
    char mode[16];
    snprintf(mode, sizeof mode, "%s", STR(1));
    for (char *cursor = mode; *cursor; cursor++)
        if (*cursor == 't')
            *cursor = 'b';
    return file_handle(fdopen((int)ARG(0), mode));
}
CSHIM(crt__fileno) {
    FILE *file = host_file(ARG(0));
    return file ? (uint32_t)fileno(file) : 0xFFFFFFFFu;
}
CSHIM(crt_feof) {
    FILE *file = host_file(ARG(0));
    return file ? (uint32_t)feof(file) : 0;
}
CSHIM(crt_ferror) {
    FILE *file = host_file(ARG(0));
    return file ? (uint32_t)ferror(file) : 0;
}
CSHIM(crt__wfopen) {
    void I_crt_fopen(CPU *);
    char path[1024], mode[16];
    w_to_utf8(WSTR(0), path, sizeof path);
    w_to_utf8(WSTR(1), mode, sizeof mode);
    uint32_t arguments[2] = { gstrdup(path), gstrdup(mode) };
    uint32_t file = crt_call(c, I_crt_fopen, 2, arguments);
    gfree(arguments[0]);
    gfree(arguments[1]);
    return file;
}
CSHIM(crt_vfprintf) {
    FILE *file = host_file(ARG(0));
    char *text = gfmt(STR(1), ARG(2), 0);
    size_t length = strlen(text);
    if (file)
        fputs(text, file);
    free(text);
    return (uint32_t)length;
}
// data exports (bound by rt_bind_crt_data*): the rest of what the DLL CRTs reach as variables
void rt_bind_crt_data_tab(const GImport *imports, int count) {
    for (int i = 0; i < count && imports[i].name; i++) {
        const char *bang = strchr(imports[i].name, '!');
        if (!bang || strncasecmp(imports[i].name, "msvcr", 5))
            continue;
        const char *name = bang + 1;
        uint32_t var = 0;
        if (!strcmp(name, "_acmdln")) {
            var = gcalloc(1, 4);
            wr32(var, gstrdup(rt_cmdline));
        } else if (!strcmp(name, "_commode") || !strcmp(name, "_fmode") || !strcmp(name, "_adjust_fdiv"))
            var = gcalloc(1, 4);
        else if (!strcmp(name, "_iob")) {
            if (!iob)
                iob = gcalloc(3, 32);
            var = iob;   // MSVCR90: FILE _iob[3]
        }
        if (var)
            wr32(imports[i].slot, var);
    }
}

// localeconv() -> struct lconv * ("C" locale). MSVCR110 layout: ten char * (decimal_point, thousands_sep, grouping,
// int_curr_symbol, currency_symbol, mon_decimal_point, mon_thousands_sep, mon_grouping, positive_sign, negative_sign),
// eight chars (int_frac_digits .. n_sign_posn, CHAR_MAX = 127), then ten wchar_t * (_W_decimal_point ..).
CSHIM(crt_localeconv) {
    static uint32_t conventions;
    if (!conventions) {
        conventions = gcalloc(1, 128);
        uint32_t dot = gstrdup("."), empty = gstrdup("");
        uint32_t wdot = gcalloc(2, 2), wempty = gcalloc(1, 2);
        wr16(wdot, '.');
        for (int i = 0; i < 10; i++)
            wr32(conventions + 4u * (uint32_t)i, i == 0 ? dot : empty);
        for (int i = 0; i < 8; i++)
            wr8(conventions + 40 + (uint32_t)i, 127);
        for (int i = 0; i < 10; i++)
            wr32(conventions + 48 + 4u * (uint32_t)i, i == 0 ? wdot : wempty);
    }
    return conventions;
}

// ---------------- batch 3 (BLR Classic, Visual C++ 2008): MSVCR90 ----------------
// What the 2008 runtime adds to the earlier batches: its startup (__p__fmode), the std::exception family MSVCP90
// builds on, the locale queries MSVCP90's facets make, and a few older file and string functions.
CSHIM(crt___p__fmode) {
    static uint32_t fmode;
    if (!fmode)
        fmode = gcalloc(1, 4);
    return fmode;
}
CSHIM(crt__set_SSE2_enable) {
    return 1;
}
CSHIM(crt__invalid_parameter_noinfo) {
    return 0;
}
CSHIM(crt___uncaught_exception) {
    return 0;
}
CSHIM(crt__flushall) {
    fflush(NULL);
    return 0;
}
// operator new / delete
CSHIM(crt___2_YAPAXI_Z) {
    return gmalloc(ARG(0) ? ARG(0) : 1);
}
CSHIM(crt___3_YAXPAX_Z) {
    gfree(ARG(0));
    return 0;
}
CSHIM(crt____V_YAXPAX_Z) {
    gfree(ARG(0));
    return 0;
}
CSHIM(crt___set_new_handler__YAP6AHI_ZP6AHI_Z_Z) {
    return 0;
}
CSHIM(crt__realloc_crt) {
    return grealloc(ARG(0), ARG(1));
}
// std::exception {vtable, const char *what, int owns}; bad_cast derives from it with its own vtable
static uint32_t exception_vtable, bad_cast_vtable;
static void exc_free(uint32_t self) {
    if (rd32(self + 8) && rd32(self + 4))
        gfree(rd32(self + 4));
    wr32(self + 4, 0);
    wr32(self + 8, 0);
}
static void exc_set(uint32_t self, uint32_t vtable, uint32_t what, int copy) {
    wr32(self, vtable);
    if (copy && what) {
        wr32(self + 4, gstrdup((const char *)G2H(what)));
        wr32(self + 8, 1);
    } else {
        wr32(self + 4, what);
        wr32(self + 8, 0);
    }
}
static void exc_what(CPU *c) {   // virtual const char *what() const (thiscall)
    static uint32_t unknown;
    if (!unknown)
        unknown = gstrdup("Unknown exception");
    uint32_t what = rd32(c->ecx + 4);
    c->eax = what ? what : unknown;
    c->esp += 4;
}
static void exc_vdtor(CPU *c) {   // virtual void *`scalar deleting destructor'(unsigned flags) (thiscall)
    uint32_t self = c->ecx, flags = rd32(c->esp + 4);
    exc_free(self);
    if (flags & 1)
        gfree(self);
    c->eax = self;
    c->esp += 8;
}
static uint32_t vtable_of(uint32_t *vtable) {
    if (!*vtable) {
        *vtable = gcalloc(2, 4);
        wr32(*vtable, rt_host_fn(exc_vdtor, "std::exception::~exception"));
        wr32(*vtable + 4, rt_host_fn(exc_what, "std::exception::what"));
    }
    return *vtable;
}
SHIM(crt___0exception_std__QAE_XZ, 0) {
    exc_set(c->ecx, vtable_of(&exception_vtable), 0, 0);
    return c->ecx;
}
SHIM(crt___0exception_std__QAE_ABQBD_Z, 1) {
    exc_set(c->ecx, vtable_of(&exception_vtable), rd32(ARG(0)), 1);
    return c->ecx;
}
SHIM(crt___0exception_std__QAE_ABQBDH_Z, 2) {
    exc_set(c->ecx, vtable_of(&exception_vtable), rd32(ARG(0)), 0);
    return c->ecx;
}
SHIM(crt___0exception_std__QAE_ABV01__Z, 1) {
    exc_set(c->ecx, vtable_of(&exception_vtable), rd32(ARG(0) + 4), rd32(ARG(0) + 8) != 0);
    return c->ecx;
}
SHIM(crt___1exception_std__UAE_XZ, 0) {
    exc_free(c->ecx);
    return 0;
}
SHIM(crt__what_exception_std__UBEPBDXZ, 0) {
    static uint32_t unknown;
    if (!unknown)
        unknown = gstrdup("Unknown exception");
    uint32_t what = rd32(c->ecx + 4);
    return what ? what : unknown;
}
SHIM(crt___0bad_cast_std__QAE_PBD_Z, 1) {
    exc_set(c->ecx, vtable_of(&bad_cast_vtable), ARG(0), 1);
    return c->ecx;
}
SHIM(crt___0bad_cast_std__QAE_ABV01__Z, 1) {
    exc_set(c->ecx, vtable_of(&bad_cast_vtable), rd32(ARG(0) + 4), rd32(ARG(0) + 8) != 0);
    return c->ecx;
}
SHIM(crt___1bad_cast_std__UAE_XZ, 0) {
    exc_free(c->ecx);
    return 0;
}
SHIM(crt___type_info_dtor_internal_method_type_info__QAEXXZ, 0) {
    return 0;
}
// __RTDynamicCast(object, vfptr offset, source type, target type, is a reference): MSVC RTTI. The complete object
// locator before the vtable gives the complete object and its class hierarchy; the target is the base whose type
// descriptor matches (by pointer, else by decorated name)
CSHIM(crt___RTDynamicCast) {
    uint32_t object = ARG(0), target = ARG(3);
    if (!object)
        return 0;
    uint32_t locator = rd32(rd32(object) - 4);
    if (!locator)
        return 0;
    uint32_t complete = object - rd32(locator + 4);
    uint32_t hierarchy = rd32(locator + 16), base_count = rd32(hierarchy + 8), base_array = rd32(hierarchy + 12);
    const char *target_name = (const char *)G2H(target + 8);
    for (uint32_t i = 0; i < base_count; i++) {
        uint32_t base = rd32(base_array + 4 * i), type_descriptor = rd32(base);
        if (type_descriptor != target && strcmp((const char *)G2H(type_descriptor + 8), target_name))
            continue;
        int32_t mdisp = (int32_t)rd32(base + 8), pdisp = (int32_t)rd32(base + 12), vdisp = (int32_t)rd32(base + 16);
        uint32_t result = complete + (uint32_t)mdisp;
        if (pdisp >= 0)
            result = complete + (uint32_t)pdisp + rd32(rd32(complete + (uint32_t)pdisp) + (uint32_t)vdisp) +
                     (uint32_t)mdisp;
        return result;
    }
    return 0;
}
// locale: the "C" locale, code page 1252
CSHIM(crt____lc_codepage_func) {
    return 1252;
}
CSHIM(crt____lc_collate_cp_func) {
    return 1252;
}
CSHIM(crt____lc_handle_func) {
    static uint32_t locale_handles;
    if (!locale_handles)
        locale_handles = gcalloc(6, 4);
    return locale_handles;
}
CSHIM(crt____mb_cur_max_func) {
    return 1;
}
CSHIM(crt____mb_cur_max_l_func) {
    return 1;
}
// classification table for 0..255 (_UPPER 1, _LOWER 2, _DIGIT 4, _SPACE 8, _PUNCT 16, _CONTROL 32, _BLANK 64, _HEX 128,
// alpha 0x100)
CSHIM(crt___pctype_func) {
    static uint32_t table;
    if (!table) {
        table = gcalloc(257, 2);
        for (int ch = 0; ch < 256; ch++) {
            uint16_t flags = 0;
            if (ch < 128) {
                if (isupper(ch))
                    flags |= 0x101;
                if (islower(ch))
                    flags |= 0x102;
                if (isdigit(ch))
                    flags |= 4;
                if (isspace(ch))
                    flags |= 8;
                if (ispunct(ch))
                    flags |= 16;
                if (iscntrl(ch))
                    flags |= 32;
                if (ch == ' ' || ch == '\t')
                    flags |= 64;
                if (isxdigit(ch))
                    flags |= 128;
            }
            wr16(table + 2u * (uint32_t)ch, flags);
        }
    }
    return table;
}
CSHIM(crt__create_locale) {
    uint32_t locale = gcalloc(1, 8);
    wr32(locale, gcalloc(1, 0x100));
    wr32(locale + 4, gcalloc(1, 0x200));
    return locale;
}
CSHIM(crt__free_locale) {
    return 0;
}
CSHIM(crt_setlocale) {
    static uint32_t c_locale_name;
    if (!c_locale_name)
        c_locale_name = gstrdup("C");
    return c_locale_name;
}
static uint32_t map_case(uint32_t flags, uint32_t ch) {
    return (flags & 0x100) ? (uint32_t)tolower((int)ch) : (flags & 0x200) ? (uint32_t)toupper((int)ch) : ch;
}
// __crtLCMapStringA(locale, lcid, flags, src, length, dst, destination size, code page, error)
CSHIM(crt___crtLCMapStringA) {
    uint32_t flags = ARG(2), src = ARG(3), dst = ARG(5), destination_size = ARG(6);
    int32_t length = (int32_t)ARG(4);
    if (length < 0)
        length = (int32_t)strlen((const char *)G2H(src)) + 1;
    if (!destination_size)
        return (uint32_t)length;
    int32_t count = length < (int32_t)destination_size ? length : (int32_t)destination_size;
    for (int32_t i = 0; i < count; i++)
        wr8(dst + (uint32_t)i, (uint8_t)map_case(flags, rd8(src + (uint32_t)i)));
    return (uint32_t)count;
}
// __crtLCMapStringW(locale name or lcid, flags, src, length, dst, destination size)
CSHIM(crt___crtLCMapStringW) {
    uint32_t flags = ARG(1), src = ARG(2), dst = ARG(4), destination_size = ARG(5);
    int32_t length = (int32_t)ARG(3);
    if (length < 0)
        length = (int32_t)w_len(G2H(src)) + 1;
    if (!destination_size)
        return (uint32_t)length;
    int32_t count = length < (int32_t)destination_size ? length : (int32_t)destination_size;
    for (int32_t i = 0; i < count; i++) {
        uint16_t ch = rd16(src + 2u * (uint32_t)i);
        wr16(dst + 2u * (uint32_t)i, ch < 128 ? (uint16_t)map_case(flags, ch) : ch);
    }
    return (uint32_t)count;
}
static uint32_t compare_string_result(int difference) {
    return difference < 0 ? 1 : difference > 0 ? 3 : 2;   // CSTR_LESS_THAN / EQUAL / GREATER_THAN
}
// __crtCompareStringA(locale, lcid, flags, left, left length, right, right length, code page)
CSHIM(crt___crtCompareStringA) {
    int32_t left_length = (int32_t)ARG(4), right_length = (int32_t)ARG(6);
    const char *left = STR(3), *right = STR(5);
    if (left_length < 0)
        left_length = (int32_t)strlen(left);
    if (right_length < 0)
        right_length = (int32_t)strlen(right);
    int difference = (ARG(2) & 1)
                         ? strncasecmp(left, right, (size_t)(left_length < right_length ? left_length : right_length))
                         : memcmp(left, right, (size_t)(left_length < right_length ? left_length : right_length));
    return compare_string_result(difference ? difference : left_length - right_length);
}
// __crtCompareStringW(locale name or lcid, flags, left, left length, right, right length)
CSHIM(crt___crtCompareStringW) {
    int32_t left_length = (int32_t)ARG(3), right_length = (int32_t)ARG(5);
    const uint16_t *left = WSTR(2), *right = WSTR(4);
    if (left_length < 0)
        left_length = (int32_t)w_len(left);
    if (right_length < 0)
        right_length = (int32_t)w_len(right);
    for (int32_t i = 0; i < left_length && i < right_length; i++)
        if (left[i] != right[i])
            return compare_string_result(left[i] < right[i] ? -1 : 1);
    return compare_string_result(left_length - right_length);
}
// __crtGetStringTypeW(locale, info type, src, length, out types, code page, lcid): CT_CTYPE1 flags
CSHIM(crt___crtGetStringTypeW) {
    uint32_t src = ARG(2), out = ARG(4);
    int32_t length = (int32_t)ARG(3);
    if (length < 0)
        length = (int32_t)w_len(G2H(src)) + 1;
    for (int32_t i = 0; i < length; i++) {
        uint16_t ch = rd16(src + 2u * (uint32_t)i), flags = 0;
        if (ch < 128) {
            if (isupper(ch))
                flags |= 0x101;
            if (islower(ch))
                flags |= 0x102;
            if (isdigit(ch))
                flags |= 4;
            if (isspace(ch))
                flags |= 8;
            if (ispunct(ch))
                flags |= 16;
            if (iscntrl(ch))
                flags |= 32;
            if (ch == ' ' || ch == '\t')
                flags |= 64;
            if (isxdigit(ch))
                flags |= 128;
        } else
            flags = 0x100;
        wr16(out + 2u * (uint32_t)i, flags);
    }
    return 1;
}
// time names for std::time_get/put: ":Sun:Sunday:...", and a zeroed __lc_time_data
CSHIM(crt__Getdays) {
    return gstrdup(":Sun:Sunday:Mon:Monday:Tue:Tuesday:Wed:Wednesday:Thu:Thursday:Fri:Friday:Sat:Saturday");
}
CSHIM(crt__Getmonths) {
    return gstrdup(":Jan:January:Feb:February:Mar:March:Apr:April:May:May:Jun:June:Jul:July:Aug:August:Sep:September:"
                   "Oct:October:Nov:November:Dec:December");
}
CSHIM(crt__Gettnames) {
    return gcalloc(1, 0x200);
}
CSHIM(crt__Strftime) {   // (buf, size, format, struct tm *, time names)
    struct tm host_tm;
    memset(&host_tm, 0, sizeof host_tm);
    uint32_t guest_tm = ARG(3);
    host_tm.tm_sec = (int)rd32(guest_tm);
    host_tm.tm_min = (int)rd32(guest_tm + 4);
    host_tm.tm_hour = (int)rd32(guest_tm + 8);
    host_tm.tm_mday = (int)rd32(guest_tm + 12);
    host_tm.tm_mon = (int)rd32(guest_tm + 16);
    host_tm.tm_year = (int)rd32(guest_tm + 20);
    host_tm.tm_wday = (int)rd32(guest_tm + 24);
    host_tm.tm_yday = (int)rd32(guest_tm + 28);
    return (uint32_t)strftime(G2H(ARG(0)), ARG(1), STR(2), &host_tm);
}
// files
CSHIM(crt__getcwd) {   // (buf, size): the game's current directory
    void I_kernel32_GetCurrentDirectoryA(CPU *);
    uint32_t buf = ARG(0), size = ARG(1);
    if (!buf) {
        size = size ? size : 1024;
        buf = gmalloc(size);
    }
    uint32_t arguments[2] = { size, buf };
    uint32_t len = crt_call(c, I_kernel32_GetCurrentDirectoryA, 2, arguments);
    return len && len < size ? buf : 0;
}
CSHIM(crt__mkdir) {
    char host_path[1024];
    return (uint32_t)mkdir(rt_host_path(STR(0), host_path, sizeof host_path), 0755);
}
CSHIM(crt__stat64) {
    return do_stat(STR(0), ARG(1), 1);
}
CSHIM(crt__fstat64) {
    struct stat host_stat;
    if (fstat((int)ARG(0), &host_stat))
        return 0xFFFFFFFFu;
    put_stat(ARG(1), &host_stat, 1);
    return 0;
}
CSHIM(crt__lseeki64) {
    off_t offset = lseek((int)ARG(0), (off_t)(int64_t)(ARG(1) | (uint64_t)ARG(2) << 32), (int)ARG(3));
    c->edx = (uint32_t)((uint64_t)offset >> 32);
    return (uint32_t)offset;
}
CSHIM(crt_fopen_s) {   // (FILE **pf, path, mode) -> errno
    void I_crt_fopen(CPU *);
    uint32_t arguments[2] = { ARG(1), ARG(2) };
    uint32_t file = crt_call(c, I_crt_fopen, 2, arguments);
    if (ARG(0))
        wr32(ARG(0), file);
    return file ? 0 : 2;
}
CSHIM(crt__wfsopen) {
    void I_crt__wfopen(CPU *);
    uint32_t arguments[2] = { ARG(0), ARG(1) };
    return crt_call(c, I_crt__wfopen, 2, arguments);
}
CSHIM(crt_fgetc) {
    FILE *file = host_file(ARG(0));
    return file ? (uint32_t)fgetc(file) : 0xFFFFFFFFu;
}
CSHIM(crt_ungetc) {
    FILE *file = host_file(ARG(1));
    return file ? (uint32_t)ungetc((int)ARG(0), file) : 0xFFFFFFFFu;
}
CSHIM(crt_fgetwc) {
    FILE *file = host_file(ARG(0));
    if (!file)
        return 0xFFFF;
    int low = fgetc(file);
    if (low == EOF)
        return 0xFFFF;
    int high = fgetc(file);
    return high == EOF ? 0xFFFF : (uint32_t)(low | high << 8);
}
CSHIM(crt_fputwc) {
    FILE *file = host_file(ARG(1));
    if (!file)
        return 0xFFFF;
    fputc((int)(ARG(0) & 0xFF), file);
    fputc((int)(ARG(0) >> 8 & 0xFF), file);
    return ARG(0) & 0xFFFF;
}
CSHIM(crt_ungetwc) {
    FILE *file = host_file(ARG(1));
    if (!file)
        return 0xFFFF;
    fseeko(file, -2, SEEK_CUR);
    return ARG(0) & 0xFFFF;
}
CSHIM(crt_setvbuf) {
    return 0;
}
CSHIM(crt_fgetpos) {
    FILE *file = host_file(ARG(0));
    if (!file)
        return 0xFFFFFFFFu;
    wr64(ARG(1), (uint64_t)ftello(file));
    return 0;
}
CSHIM(crt_fsetpos) {
    FILE *file = host_file(ARG(0));
    if (!file)
        return 0xFFFFFFFFu;
    return (uint32_t)fseeko(file, (off_t)rd64(ARG(1)), SEEK_SET);
}
// strings and numbers
CSHIM(crt_strlen) {
    return (uint32_t)strlen(STR(0));
}
CSHIM(crt_wcslen) {
    return (uint32_t)w_len(WSTR(0));
}
CSHIM(crt_wcsnlen) {
    uint32_t length = 0;
    const uint16_t *string = WSTR(0);
    while (length < ARG(1) && string[length])
        length++;
    return length;
}
CSHIM(crt_atol) {
    return (uint32_t)atol(STR(0));
}
CSHIM(crt_towlower) {
    uint32_t ch = ARG(0) & 0xFFFF;
    return ch < 128 ? (uint32_t)tolower((int)ch) : ch;
}
CSHIM(crt_towupper) {
    uint32_t ch = ARG(0) & 0xFFFF;
    return ch < 128 ? (uint32_t)toupper((int)ch) : ch;
}
CSHIM(crt__itoa) {   // (value, buf, radix)
    char text[40];
    int32_t value = (int32_t)ARG(0);
    uint32_t radix = ARG(2);
    if (radix == 10)
        snprintf(text, sizeof text, "%d", value);
    else {
        uint32_t magnitude = (uint32_t)value;
        char digits[40];
        int count = 0;
        do {
            digits[count++] = "0123456789abcdefghijklmnopqrstuvwxyz"[magnitude % radix];
            magnitude /= radix;
        } while (magnitude && count < 39);
        for (int i = 0; i < count; i++)
            text[i] = digits[count - 1 - i];
        text[count] = 0;
    }
    memcpy(G2H(ARG(1)), text, strlen(text) + 1);
    return ARG(1);
}
CSHIM(crt__ui64toa_s) {   // (value lo, hi, buf, size, radix)
    uint64_t value = ARG(0) | (uint64_t)ARG(1) << 32;
    uint32_t radix = ARG(4);
    char digits[72];
    int count = 0;
    do {
        digits[count++] = "0123456789abcdefghijklmnopqrstuvwxyz"[value % radix];
        value /= radix;
    } while (value && count < 70);
    if ((uint32_t)count + 1 > ARG(3))
        return 34;
    for (int i = 0; i < count; i++)
        wr8(ARG(2) + (uint32_t)i, (uint8_t)digits[count - 1 - i]);
    wr8(ARG(2) + (uint32_t)count, 0);
    return 0;
}
CSHIM(crt_memcpy_s) {
    if (ARG(3) > ARG(1))
        return 34;
    if (ARG(3))
        memmove(G2H(ARG(0)), G2H(ARG(2)), ARG(3));
    return 0;
}
CSHIM(crt_memmove_s) {
    if (ARG(3) > ARG(1))
        return 34;
    if (ARG(3))
        memmove(G2H(ARG(0)), G2H(ARG(2)), ARG(3));
    return 0;
}
CSHIM(crt_mbstowcs_s) {   // (size_t *converted, wchar_t *dst, size_t dst size, const char *src, size_t count)
    const char *source = STR(3);
    size_t length = strlen(source), count = ARG(4) < length ? ARG(4) : length;
    if (ARG(1)) {
        if (count + 1 > ARG(2))
            count = ARG(2) ? ARG(2) - 1 : 0;
        for (size_t i = 0; i < count; i++)
            wr16(ARG(1) + 2 * (uint32_t)i, (uint8_t)source[i]);
        if (ARG(2))
            wr16(ARG(1) + 2 * (uint32_t)count, 0);
    }
    if (ARG(0))
        wr32(ARG(0), (uint32_t)count + 1);
    return 0;
}
CSHIM(crt_rand_s) {
    if (ARG(0))
        wr32(ARG(0), arc4random());
    return 0;
}
CSHIM(crt_vsprintf_s) {
    char *text = gfmt(STR(2), ARG(3), 0);
    uint32_t result = put_secure(ARG(0), ARG(1), 0xFFFFFFFFu, text);
    free(text);
    return result;
}
CSHIM(crt_vswprintf_s) {
    char *text = format_wide(ARG(2), ARG(3));
    uint32_t result = put_w(ARG(0), ARG(1), 0xFFFFFFFFu, text, 0);
    free(text);
    return result;
}
CSHIM(crt__vswprintf_c_l) {
    char *text = format_wide(ARG(2), ARG(4));
    uint32_t result = put_w(ARG(0), ARG(1), 0xFFFFFFFFu, text, 0);
    free(text);
    return result;
}
// math: cdecl doubles in, result in st0
RAWSHIM(crt_atan2) {
    FPUSH(c, atan2(ARGD(0), ARGD(2)));
}
RAWSHIM(crt_pow) {
    FPUSH(c, pow(ARGD(0), ARGD(2)));
}
RAWSHIM(crt_exp) {
    FPUSH(c, exp(ARGD(0)));
}
RAWSHIM(crt_log) {
    FPUSH(c, log(ARGD(0)));
}
RAWSHIM(crt_sqrt) {
    FPUSH(c, sqrt(ARGD(0)));
}
RAWSHIM(crt_tan) {
    FPUSH(c, tan(ARGD(0)));
}
// clang-format off
CI1(tan, tan(x))
// clang-format on

// ---------------- wide strings and _ftol (Clickteam Fusion's runtime) ----------------
// _ftol: st0 truncated to a 64-bit integer in edx:eax, popped
RAWSHIM(crt__ftol) {
    double value = ST(0);
    FPOP(c);
    int64_t integer = (value != value || value >= 9223372036854775808.0 || value < -9223372036854775808.0)
                          ? INT64_MIN
                          : (int64_t)value;
    c->eax = (uint32_t)integer;
    c->edx = (uint32_t)((uint64_t)integer >> 32);
}
// wide-character strings
static uint32_t wide_length(uint32_t string) {
    uint32_t length = 0;
    while (rd16(string + 2 * length))
        length++;
    return length;
}
CSHIM(crt_wcscpy) {
    uint32_t length = wide_length(ARG(1));
    memmove(G2H(ARG(0)), G2H(ARG(1)), 2 * (length + 1));
    return ARG(0);
}
CSHIM(crt_wcscat) {
    uint32_t end = ARG(0) + 2 * wide_length(ARG(0));
    uint32_t length = wide_length(ARG(1));
    memmove(G2H(end), G2H(ARG(1)), 2 * (length + 1));
    return ARG(0);
}
// (destination, source, count): at most count characters appended, always terminated
CSHIM(crt_wcsncat) {
    uint32_t end = ARG(0) + 2 * wide_length(ARG(0));
    uint32_t length = wide_length(ARG(1));
    if (length > ARG(2))
        length = ARG(2);
    memmove(G2H(end), G2H(ARG(1)), 2 * length);
    wr16(end + 2 * length, 0);
    return ARG(0);
}
// (value, buffer, radix)
CSHIM(crt__itow) {
    char text[40];
    int32_t value = (int32_t)ARG(0);
    uint32_t radix = ARG(2);
    if (radix == 10)
        snprintf(text, sizeof text, "%d", value);
    else {
        uint32_t magnitude = (uint32_t)value;
        char digits[40];
        int count = 0;
        do {
            uint32_t digit = magnitude % radix;
            digits[count++] = (char)(digit < 10 ? '0' + digit : 'a' + digit - 10);
            magnitude /= radix;
        } while (magnitude && count < 39);
        for (int i = 0; i < count; i++)
            text[i] = digits[count - 1 - i];
        text[count] = 0;
    }
    utf8_to_w(text, (uint16_t *)G2H(ARG(1)), 40);
    return ARG(1);
}

// ---------------- UCRT stdio streams and multibyte conversion (the C locale) ----------------
// __acrt_iob_func(index): the UCRT's stdin, stdout and stderr, as pointers into the same FILE[3] __iob_func gives
// (host_file maps them to the host's streams)
CSHIM(crt___acrt_iob_func) {
    if (!iob)
        iob = gcalloc(3, 32);
    return ARG(0) < 3 ? iob + 32 * ARG(0) : 0;
}
// In the C locale a byte is the character of the same value, and a wide character above 0xFF has no byte.
#define CRT_EILSEQ 42
#define MB_INCOMPLETE 0xFFFFFFFEu   // (size_t)-2: n was 0
#define MB_INVALID 0xFFFFFFFFu   // (size_t)-1
// mbrtowc(wchar_t *wide, const char *bytes, size_t n, mbstate_t *state)
CSHIM(crt_mbrtowc) {
    uint32_t wide = ARG(0), bytes = ARG(1), n = ARG(2);
    if (!bytes)
        return 0;
    if (!n)
        return MB_INCOMPLETE;
    uint8_t byte = rd8(bytes);
    if (wide)
        wr16(wide, byte);
    return byte ? 1 : 0;
}
// wcrtomb(char *bytes, wchar_t wide, mbstate_t *state)
CSHIM(crt_wcrtomb) {
    uint32_t bytes = ARG(0);
    uint16_t wide = (uint16_t)ARG(1);
    if (!bytes)
        return 1;
    if (wide > 0xFF) {
        set_crt_errno(c, CRT_EILSEQ);
        return MB_INVALID;
    }
    wr8(bytes, (uint8_t)wide);
    return 1;
}
// Windows' character classes (ctype.h), which wctype returns and iswctype tests
#define CT_UPPER 0x1
#define CT_LOWER 0x2
#define CT_DIGIT 0x4
#define CT_SPACE 0x8
#define CT_PUNCT 0x10
#define CT_CONTROL 0x20
#define CT_BLANK 0x40
#define CT_HEX 0x80
#define CT_ALPHA (0x100 | CT_UPPER | CT_LOWER)
// wctype(const char *name)
CSHIM(crt_wctype) {
    static const struct { const char *name; uint16_t mask; } classes[] = {
        { "alnum", CT_ALPHA | CT_DIGIT }, { "alpha", CT_ALPHA }, { "blank", CT_BLANK }, { "cntrl", CT_CONTROL },
        { "digit", CT_DIGIT }, { "graph", CT_PUNCT | CT_ALPHA | CT_DIGIT }, { "lower", CT_LOWER },
        { "print", CT_BLANK | CT_PUNCT | CT_ALPHA | CT_DIGIT }, { "punct", CT_PUNCT }, { "space", CT_SPACE },
        { "upper", CT_UPPER }, { "xdigit", CT_HEX },
    };
    const char *name = ARG(0) ? (const char *)G2H(ARG(0)) : "";
    for (size_t i = 0; i < sizeof classes / sizeof classes[0]; i++)
        if (!strcmp(name, classes[i].name))
            return classes[i].mask;
    return 0;
}
// iswctype(wint_t character, wctype_t mask): the character's classes in the C locale (ASCII), masked
CSHIM(crt_iswctype) {
    uint32_t character = ARG(0) & 0xFFFF, mask = ARG(1) & 0xFFFF;
    if (character > 0x7F)
        return 0;
    uint32_t classes = 0;
    if (isupper((int)character)) classes |= CT_UPPER | 0x100;
    if (islower((int)character)) classes |= CT_LOWER | 0x100;
    if (isdigit((int)character)) classes |= CT_DIGIT;
    if (isspace((int)character)) classes |= CT_SPACE;
    if (ispunct((int)character)) classes |= CT_PUNCT;
    if (iscntrl((int)character)) classes |= CT_CONTROL;
    if (character == ' ' || character == '\t') classes |= CT_BLANK;
    if (isxdigit((int)character)) classes |= CT_HEX;
    return classes & mask;
}

// ---------------- batch 4 (BioShock Remastered, Visual C++ 2015, and Wine's msvcp140.dll) ----------------
// vcruntime: std::exception's string ({ const char *what; bool do_free; }), and the C++ runtime's queries
CSHIM(crt___std_exception_copy) {   // (from, to)
    uint32_t from = ARG(0), to = ARG(1);
    uint32_t what = rd32(from);
    int owned = rd8(from + 4) && what;
    wr32(to, owned ? gstrdup(G2H(what)) : what);
    wr8(to + 4, (uint8_t)owned);
    return 0;
}
CSHIM(crt___std_exception_destroy) {   // (data)
    if (rd8(ARG(0) + 4))
        gfree(rd32(ARG(0)));
    wr32(ARG(0), 0);
    wr8(ARG(0) + 4, 0);
    return 0;
}
CSHIM(crt___std_terminate) {
    rt_fatal("std::terminate() called by the game (from 0x%x)", rd32(c->esp));
}
CSHIM(crt__invalid_parameter_noinfo_noreturn) {
    rt_fatal("_invalid_parameter_noinfo_noreturn() called by the game (from 0x%x)", rd32(c->esp));
}
CSHIM(crt___std_type_info_destroy_list) {   // the names type_info::name() made, freed at exit: kept
    return 0;
}
CSHIM(crt___processing_throw) {   // int *: how many exceptions are being thrown right now (none tracked)
    static uint32_t count;
    if (!count)
        count = gcalloc(1, 4);
    return count;
}
CSHIM(crt__set_se_translator) {   // the previous translator: none (structured exceptions aren't translated)
    return 0;
}
CSHIM(crt__seh_filter_dll) {   // EXCEPTION_CONTINUE_SEARCH
    return 0;
}
CSHIM(crt__crt_at_quick_exit) {
    return 0;
}
CSHIM(crt__callnewh) {   // no new handler installed: operator new reports the failure
    return 0;
}
CSHIM(crt__heapchk) {   // _HEAPOK
    return (uint32_t)-2;
}
// heap
CSHIM(crt__aligned_realloc) {   // (block, size, alignment): a new aligned block with the old contents
    uint32_t block = ARG(0), size = ARG(1);
    uint32_t alignment = ARG(2) < 4 ? 4 : ARG(2);
    if (!block) {
        uint32_t args[2] = { size, alignment };
        return crt_call(c, I_crt__aligned_malloc, 2, args);
    }
    if (!size) {
        gfree(rd32(block - 4));
        return 0;
    }
    uint32_t base = rd32(block - 4);
    uint32_t old_size = gmsize(base) - (block - base);
    uint32_t args[2] = { size, alignment };
    uint32_t moved = crt_call(c, I_crt__aligned_malloc, 2, args);
    if (!moved)
        return 0;
    memcpy(G2H(moved), G2H(block), old_size < size ? old_size : size);
    gfree(base);
    return moved;
}
CSHIM(crt__recalloc) {   // (block, count, size): realloc, with the new bytes zeroed
    uint32_t size = ARG(1) * ARG(2);
    uint32_t old_size = ARG(0) ? gmsize(ARG(0)) : 0;
    uint32_t block = grealloc(ARG(0), size);
    if (block && size > old_size)
        memset(G2H(block + old_size), 0, size - old_size);
    return block;
}
// stdio: the _nolock forms are the locked ones (the host's stdio locks for itself); _lock_file does nothing
CSHIM(crt__fclose_nolock) {
    uint32_t args[1] = { ARG(0) };
    return crt_call(c, I_crt_fclose, 1, args);
}
CSHIM(crt__fread_nolock) {
    uint32_t args[4] = { ARG(0), ARG(1), ARG(2), ARG(3) };
    return crt_call(c, I_crt_fread, 4, args);
}
CSHIM(crt__fwrite_nolock) {
    uint32_t args[4] = { ARG(0), ARG(1), ARG(2), ARG(3) };
    return crt_call(c, I_crt_fwrite, 4, args);
}
CSHIM(crt__lock_file) {
    return 0;
}
CSHIM(crt__unlock_file) {
    return 0;
}
CSHIM(crt_clearerr) {
    FILE *file = host_file(ARG(0));
    if (file)
        clearerr(file);
    return 0;
}
// (FILE *, char ***base, char ***pointer, int **count): the stream's buffer as the CRT keeps it. The host FILE's
// buffer isn't the guest's to read, so each points at a cell saying "empty"
CSHIM(crt__get_stream_buffer_pointers) {
    static uint32_t cells;
    if (!cells)
        cells = gcalloc(3, 4);
    for (int i = 0; i < 3; i++)
        if (ARG(1 + i))
            wr32(ARG(1 + i), cells + 4 * (uint32_t)i);
    return 0;
}
CSHIM(crt_tmpfile) {
    return 0;
}
// __stdio_common_vfprintf(u64 options, FILE *, const char *format, locale, va_list)
CSHIM(crt___stdio_common_vfprintf) {
    FILE *file = host_file(ARG(2));
    char *text = gfmt(STR(3), ARG(5), 0);
    size_t length = strlen(text);
    if (file)
        fputs(text, file);
    free(text);
    return (uint32_t)length;
}
// __stdio_common_vfwprintf(u64 options, FILE *, const wchar_t *format, locale, va_list): written as UTF-8
CSHIM(crt___stdio_common_vfwprintf) {
    FILE *file = host_file(ARG(2));
    char *text = format_wide(ARG(3), ARG(5));
    uint16_t *wide = malloc((strlen(text) + 2) * 2);
    utf8_to_w(text, wide, strlen(text) + 2);
    uint32_t length = (uint32_t)w_len(wide);
    if (file)
        fputs(text, file);
    free(wide);
    free(text);
    return length;
}
// __stdio_common_vsprintf_s(u64 options, char *buffer, size_t size, const char *format, locale, va_list): -1 and an
// empty string when it doesn't fit
CSHIM(crt___stdio_common_vsprintf_s) {
    char *text = gfmt(STR(4), ARG(6), 0);
    uint32_t buffer = ARG(2), size = ARG(3);
    size_t length = strlen(text);
    uint32_t result;
    if (length < size) {
        memcpy(G2H(buffer), text, length + 1);
        result = (uint32_t)length;
    } else {
        if (buffer && size)
            wr8(buffer, 0);
        result = 0xFFFFFFFFu;
    }
    free(text);
    return result;
}
// ntdll's _vsnprintf(buffer, count, format, va_list), which Wine's msvcp140 imports: msvcrt's
CSHIM(ntdll__vsnprintf) {
    char *text = gfmt(STR(2), ARG(3), 0);
    uint32_t result = put_legacy(ARG(0), ARG(1), text);
    free(text);
    return result;
}
// files and folders, through the game's path mapping
CSHIM(crt__access) {   // (path, mode): 0 if it exists (everything mapped is readable and writable)
    char path[1024];
    struct stat st;
    if (stat(rt_host_path(STR(0), path, sizeof path), &st)) {
        set_crt_errno(c, CRT_ENOENT);
        return (uint32_t)-1;
    }
    return 0;
}
CSHIM(crt__unlink) {
    void I_kernel32_DeleteFileA(CPU *);
    uint32_t args[1] = { ARG(0) };
    if (crt_call(c, I_kernel32_DeleteFileA, 1, args))
        return 0;
    set_crt_errno(c, CRT_ENOENT);
    return (uint32_t)-1;
}
CSHIM(crt__rmdir) {
    void I_kernel32_RemoveDirectoryA(CPU *);
    uint32_t args[1] = { ARG(0) };
    if (crt_call(c, I_kernel32_RemoveDirectoryA, 1, args))
        return 0;
    set_crt_errno(c, CRT_ENOENT);
    return (uint32_t)-1;
}
// (fd, struct _stat32 *): dev, ino (16), mode (16), nlink (16), uid (16), gid (16), rdev, size, atime, mtime, ctime
CSHIM(crt__fstat32) {
    struct stat host_stat;
    if (fstat((int)ARG(0), &host_stat))
        return 0xFFFFFFFFu;
    uint32_t guest = ARG(1);
    memset(G2H(guest), 0, 36);
    uint16_t mode = (S_ISDIR(host_stat.st_mode) ? 0x4000 : 0x8000) | 0x100 | 0x80 | (S_ISDIR(host_stat.st_mode) ? 0x40 : 0);
    wr16(guest + 6, mode);
    wr16(guest + 8, 1);
    wr32(guest + 20, (uint32_t)host_stat.st_size);
    wr32(guest + 24, (uint32_t)host_stat.st_atime);
    wr32(guest + 28, (uint32_t)host_stat.st_mtime);
    wr32(guest + 32, (uint32_t)host_stat.st_birthtime);
    return 0;
}
// (pattern, struct _finddata32_t *): the first match, through FindFirstFileA; attrib, three times, size, name[260]
CSHIM(crt__findfirst32) {
    void I_kernel32_FindFirstFileA(CPU *);
    uint32_t find_data = gcalloc(1, 320);
    uint32_t args[2] = { ARG(0), find_data };
    uint32_t handle = crt_call(c, I_kernel32_FindFirstFileA, 2, args);
    if (handle == 0xFFFFFFFFu) {
        gfree(find_data);
        set_crt_errno(c, CRT_ENOENT);
        return 0xFFFFFFFFu;
    }
    uint32_t out = ARG(1);
    memset(G2H(out), 0, 280);
    wr32(out, rd32(find_data));   // attributes
    for (int i = 0; i < 3; i++) {   // FILETIME (100 ns since 1601) to seconds since 1970
        uint64_t ticks = rd64(find_data + 4 + 8 * (uint32_t)i);
        wr32(out + 4 + 4 * (uint32_t)i, ticks ? (uint32_t)(ticks / 10000000ull - 11644473600ull) : 0);
    }
    wr32(out + 16, rd32(find_data + 32));   // size, low part
    memcpy(G2H(out + 20), G2H(find_data + 44), 260);
    gfree(find_data);
    return handle;
}
// time: the 32-bit forms of the 64-bit ones
CSHIM(crt__time32) {
    uint32_t now = (uint32_t)time(NULL);
    if (ARG(0))
        wr32(ARG(0), now);
    return now;
}
CSHIM(crt__gmtime32) {
    time_t seconds = (time_t)(int32_t)rd32(ARG(0));
    struct tm host_tm;
    if (!gmtime_r(&seconds, &host_tm))
        return 0;
    uint32_t result = tm_buf();
    put_tm(result, &host_tm);
    return result;
}
static void get_tm(uint32_t guest_tm, struct tm *host_tm) {
    memset(host_tm, 0, sizeof *host_tm);
    int *fields[9] = { &host_tm->tm_sec,  &host_tm->tm_min,  &host_tm->tm_hour, &host_tm->tm_mday, &host_tm->tm_mon,
                       &host_tm->tm_year, &host_tm->tm_wday, &host_tm->tm_yday, &host_tm->tm_isdst };
    for (int k = 0; k < 9; k++)
        *fields[k] = (int)rd32(guest_tm + 4 * (uint32_t)k);
}
CSHIM(crt__mktime32) {
    struct tm local;
    get_tm(ARG(0), &local);
    time_t result = mktime(&local);
    put_tm(ARG(0), &local);
    return (uint32_t)result;
}
CSHIM(crt__localtime64_s) {   // (struct tm *, const __time64_t *): errno
    time_t seconds = (time_t)(int64_t)rd64(ARG(1));
    struct tm local;
    if (!localtime_r(&seconds, &local))
        return 22;   // EINVAL
    put_tm(ARG(0), &local);
    return 0;
}
RAWSHIM(crt__difftime64) {   // (time64 end, time64 start): seconds, a double in st0
    FPUSH(c, (double)((int64_t)rd64(c->esp + 4) - (int64_t)rd64(c->esp + 12)));
}
// (buffer, size, format, struct tm *): the host's strftime with the C locale's names, which match Windows' "C" locale
CSHIM(crt_strftime) {
    struct tm host_tm;
    get_tm(ARG(3), &host_tm);
    char text[512];
    size_t length = strftime(text, sizeof text, STR(2), &host_tm);
    if (!length || length >= ARG(1))
        return 0;
    memcpy(G2H(ARG(0)), text, length + 1);
    return (uint32_t)length;
}
static uint32_t put_time_text(uint32_t buffer, const char *format, int wide) {   // _strdate/_strtime: 8 characters
    time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    char text[16];
    strftime(text, sizeof text, format, &local);
    for (int i = 0; i < 9; i++) {
        if (wide)
            wr16(buffer + 2 * (uint32_t)i, (uint8_t)text[i]);
        else
            wr8(buffer + (uint32_t)i, (uint8_t)text[i]);
    }
    return buffer;
}
CSHIM(crt__strdate) { return put_time_text(ARG(0), "%m/%d/%y", 0); }
CSHIM(crt__strtime) { return put_time_text(ARG(0), "%H:%M:%S", 0); }
CSHIM(crt__wstrdate) { return put_time_text(ARG(0), "%m/%d/%y", 1); }
CSHIM(crt__wstrtime) { return put_time_text(ARG(0), "%H:%M:%S", 1); }
// strings (narrow, multibyte in the C locale = bytes, and wide = 16-bit)
CSHIM(crt_strnlen) {
    return (uint32_t)strnlen(STR(0), ARG(1));
}
CSHIM(crt_strpbrk) {
    const char *found = strpbrk(STR(0), STR(1));
    return found ? ARG(0) + (uint32_t)(found - STR(0)) : 0;
}
CSHIM(crt__strlwr) {
    for (char *p = (char *)STR(0); *p; p++)
        *p = (char)tolower((unsigned char)*p);
    return ARG(0);
}
CSHIM(crt__mbschr) {
    const char *found = strchr(STR(0), (int)(ARG(1) & 0xFF));
    return found ? ARG(0) + (uint32_t)(found - STR(0)) : 0;
}
CSHIM(crt__mbsrchr) {
    const char *found = strrchr(STR(0), (int)(ARG(1) & 0xFF));
    return found ? ARG(0) + (uint32_t)(found - STR(0)) : 0;
}
CSHIM(crt__mbspbrk) {
    const char *found = strpbrk(STR(0), STR(1));
    return found ? ARG(0) + (uint32_t)(found - STR(0)) : 0;
}
CSHIM(crt__mbsncmp) {
    return (uint32_t)strncmp(STR(0), STR(1), ARG(2));
}
CSHIM(crt__mbsnbcpy) {   // (destination, source, count): strncpy
    strncpy((char *)G2H(ARG(0)), STR(1), ARG(2));
    return ARG(0);
}
static uint16_t wide_at(uint32_t string, uint32_t index) {
    return rd16(string + 2 * index);
}
CSHIM(crt_wcscmp) {
    for (uint32_t i = 0;; i++) {
        uint16_t a = wide_at(ARG(0), i), b = wide_at(ARG(1), i);
        if (a != b)
            return a < b ? (uint32_t)-1 : 1;
        if (!a)
            return 0;
    }
}
CSHIM(crt_wcsncpy) {   // (destination, source, count): pads with zeros, as strncpy
    uint32_t i = 0;
    for (; i < ARG(2) && wide_at(ARG(1), i); i++)
        wr16(ARG(0) + 2 * i, wide_at(ARG(1), i));
    for (; i < ARG(2); i++)
        wr16(ARG(0) + 2 * i, 0);
    return ARG(0);
}
CSHIM(crt_wcspbrk) {
    for (uint32_t i = 0; wide_at(ARG(0), i); i++)
        for (uint32_t j = 0; wide_at(ARG(1), j); j++)
            if (wide_at(ARG(0), i) == wide_at(ARG(1), j))
                return ARG(0) + 2 * i;
    return 0;
}
CSHIM(crt__wcsupr) {
    for (uint32_t i = 0; wide_at(ARG(0), i); i++) {
        uint16_t ch = wide_at(ARG(0), i);
        if (ch >= 'a' && ch <= 'z')
            wr16(ARG(0) + 2 * i, (uint16_t)(ch - 32));
    }
    return ARG(0);
}
// (string, delimiters, context *): the next token; the string continues at *context
CSHIM(crt_wcstok) {
    uint32_t string = ARG(0) ? ARG(0) : rd32(ARG(2));
    if (!string)
        return 0;
    #define IS_DELIMITER(ch) ({ int found_ = 0; for (uint32_t j_ = 0; wide_at(ARG(1), j_); j_++) if (wide_at(ARG(1), j_) == (ch)) found_ = 1; found_; })
    while (wide_at(string, 0) && IS_DELIMITER(wide_at(string, 0)))
        string += 2;
    if (!wide_at(string, 0)) {
        wr32(ARG(2), 0);
        return 0;
    }
    uint32_t end = string;
    while (wide_at(end, 0) && !IS_DELIMITER(wide_at(end, 0)))
        end += 2;
    if (wide_at(end, 0)) {
        wr16(end, 0);
        wr32(ARG(2), end + 2);
    } else {
        wr32(ARG(2), end);
    }
    #undef IS_DELIMITER
    return string;
}
CSHIM(crt_iswspace) {
    uint32_t ch = ARG(0) & 0xFFFF;
    return ch == ' ' || (ch >= 0x09 && ch <= 0x0D) || ch == 0xA0 || ch == 0x3000;
}
// (destination, source, count): the C locale, one byte per character up to 0xFF; -1 for any other
CSHIM(crt_wcstombs) {
    uint32_t i = 0;
    for (;; i++) {
        uint16_t ch = wide_at(ARG(1), i);
        if (ch > 0xFF)
            return (uint32_t)-1;
        if (ARG(0)) {
            if (i >= ARG(2))
                return i;
            wr8(ARG(0) + i, (uint8_t)ch);
        }
        if (!ch)
            return i;
    }
}
// conversions with 64-bit results in edx:eax
RAWSHIM(crt_atoll) {
    int64_t value = strtoll(STR(0), NULL, 10);
    c->eax = (uint32_t)value;
    c->edx = (uint32_t)((uint64_t)value >> 32);
}
static void strto64(CPU *c, int is_signed) {   // (string, end **, base)
    char *end;
    const char *start = STR(0);
    uint64_t value = is_signed ? (uint64_t)strtoll(start, &end, (int)ARG(2)) : strtoull(start, &end, (int)ARG(2));
    if (ARG(1))
        wr32(ARG(1), ARG(0) + (uint32_t)(end - start));
    c->eax = (uint32_t)value;
    c->edx = (uint32_t)(value >> 32);
}
RAWSHIM(crt_strtoll) { strto64(c, 1); }
RAWSHIM(crt_strtoull) { strto64(c, 0); }
// math: doubles in pairs of stack slots, floats in one, results in st0
RAWSHIM(crt_fmax) { FPUSH(c, fmax(ARGD(0), ARGD(2))); }
RAWSHIM(crt_fmin) { FPUSH(c, fmin(ARGD(0), ARGD(2))); }
RAWSHIM(crt_fmaxf) { FPUSH(c, fmaxf(ARGF(0), ARGF(1))); }
RAWSHIM(crt_fminf) { FPUSH(c, fminf(ARGF(0), ARGF(1))); }
RAWSHIM(crt__copysign) { FPUSH(c, copysign(ARGD(0), ARGD(2))); }
RAWSHIM(crt__hypot) { FPUSH(c, hypot(ARGD(0), ARGD(2))); }
RAWSHIM(crt__hypotf) { FPUSH(c, hypotf(ARGF(0), ARGF(1))); }
RAWSHIM(crt_cosh) { FPUSH(c, cosh(ARGD(0))); }
RAWSHIM(crt_sinh) { FPUSH(c, sinh(ARGD(0))); }
RAWSHIM(crt_log2f) { FPUSH(c, log2f(ARGF(0))); }
// (flags, operation, argument, result, control word, ...): the x87 math error hook; the result stands
RAWSHIM(crt__except1) { FPUSH(c, ARGD(4)); }
// ucrtbase extras Wine's msvcp140 imports: the C locale's day and month names (Wine's own exports) and its name
static uint32_t wide_names(const char *names) {   // ":Sun:Sunday:Mon:Monday..." as a guest wide string
    size_t length = strlen(names);
    uint32_t text = gmalloc((uint32_t)(length + 1) * 2);
    for (size_t i = 0; i <= length; i++)
        wr16(text + 2 * (uint32_t)i, (uint8_t)names[i]);
    return text;
}
CSHIM(crt__W_Getdays) {
    return wide_names(":Sun:Sunday:Mon:Monday:Tue:Tuesday:Wed:Wednesday:Thu:Thursday:Fri:Friday:Sat:Saturday");
}
CSHIM(crt__W_Getmonths) {
    return wide_names(":Jan:January:Feb:February:Mar:March:Apr:April:May:May:Jun:June:Jul:July:Aug:August"
                      ":Sep:September:Oct:October:Nov:November:Dec:December");
}
// ___lc_locale_name_func(): wchar_t **, the names of the six locale categories; NULL each, the C locale
CSHIM(crt____lc_locale_name_func) {
    static uint32_t names;
    if (!names)
        names = gcalloc(6, 4);
    return names;
}
// what MinGW's libstdc++ (in DXMT's 32-bit DLLs) imports from the UCRT and ntdll
CSHIM(ntdll_strncpy) {
    uint32_t args[3] = { ARG(0), ARG(1), ARG(2) };
    return crt_call(c, I_crt_strncpy, 3, args);
}
CSHIM(crt__assert) {   // (message, file, line)
    rt_fatal("assertion failed: %s (%s:%u)", STR(0), STR(1), ARG(2));
}
CSHIM(crt__get_osfhandle) {   // descriptors have no Windows handle here: EBADF
    set_crt_errno(c, 9);
    return 0xFFFFFFFFu;
}
RAWSHIM(crt__ftelli64) {
    FILE *file = fget(ARG(0));
    int64_t position = file ? (int64_t)ftello(file) : -1;
    c->eax = (uint32_t)position;
    c->edx = (uint32_t)((uint64_t)position >> 32);
}
CSHIM(crt_getc) {
    uint32_t args[1] = { ARG(0) };
    return crt_call(c, I_crt_fgetc, 1, args);
}
CSHIM(crt_putc) {
    uint32_t args[2] = { ARG(0), ARG(1) };
    return crt_call(c, I_crt_fputc, 2, args);
}
CSHIM(crt_getwc) {   // a byte, as the C locale's text streams read one
    uint32_t args[1] = { ARG(0) };
    uint32_t ch = crt_call(c, I_crt_fgetc, 1, args);
    return ch == 0xFFFFFFFFu ? 0xFFFFu : ch;   // WEOF
}
CSHIM(crt_putwc) {
    uint32_t args[2] = { ARG(0) & 0xFF, ARG(1) };
    uint32_t ch = crt_call(c, I_crt_fputc, 2, args);
    return ch == 0xFFFFFFFFu ? 0xFFFFu : (ARG(0) & 0xFFFF);
}
// collation in the C locale: byte order, and the transformed string is the string
CSHIM(crt_strcoll) {
    return (uint32_t)strcmp(STR(0), STR(1));
}
CSHIM(crt_strxfrm) {   // (destination, source, size): the length it needs
    size_t length = strlen(STR(1));
    if (ARG(0) && length < ARG(2))
        memcpy(G2H(ARG(0)), STR(1), length + 1);
    return (uint32_t)length;
}
CSHIM(crt_wcsxfrm) {
    uint32_t length = 0;
    while (rd16(ARG(1) + 2 * length))
        length++;
    if (ARG(0) && length < ARG(2))
        memcpy(G2H(ARG(0)), G2H(ARG(1)), 2 * (length + 1));
    return length;
}
// (wide destination, const char **source, count, state): the C locale, a byte per character
CSHIM(crt_mbsrtowcs) {
    uint32_t source = rd32(ARG(1));
    if (!source)
        return 0;
    uint32_t k = 0;
    for (;; k++) {
        uint8_t byte = rd8(source + k);
        if (ARG(0)) {
            if (k >= ARG(2)) {
                wr32(ARG(1), source + k);
                return k;
            }
            wr16(ARG(0) + 2 * k, byte);
        }
        if (!byte) {
            if (ARG(0))
                wr32(ARG(1), 0);
            return k;
        }
    }
}
// (wide buffer, size, wide format, struct tm *): strftime on the UTF-8 form
CSHIM(crt_wcsftime) {
    size_t format_length = w_len(G2H(ARG(2)));
    char *format = malloc(format_length * 4 + 1);
    w_to_utf8(G2H(ARG(2)), format, format_length * 4 + 1);
    struct tm host_tm;
    get_tm(ARG(3), &host_tm);
    char text[512];
    size_t length = strftime(text, sizeof text, format, &host_tm);
    free(format);
    if (!length)
        return 0;
    uint16_t wide[512];
    utf8_to_w(text, wide, 512);
    uint32_t wide_length = (uint32_t)w_len(wide);
    if (wide_length >= ARG(1))
        return 0;
    memcpy(G2H(ARG(0)), wide, 2 * (wide_length + 1));
    return wide_length;
}
CSHIM(crt__putenv) {   // the guest's environment stays empty (getenv finds nothing): accepted, kept nowhere
    return 0;
}
