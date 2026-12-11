// The Universal C Runtime (ucrtbase.dll, imported through the api-ms-win-crt-* API sets) for games that link the
// CRT dynamically (MSVC 2015 and later, /MD). A game that links it statically carries its own translated copy and
// never calls these.
//
// Windows' C library differs from macOS' in ways the game can see, and those are kept: long is 32 bits, wchar_t is
// 16 bits (UTF-16), struct tm / struct _stat / _finddata have Windows' layouts, rand() is Microsoft's generator,
// printf takes Microsoft's size prefixes (%I64d, %ls, %S...) and its varargs come from the guest stack, and paths are
// Windows paths, mapped to the Mac the same way kernel32's are (rt_host_path).
//
// Not modelled: locales other than "C" (narrow text is passed through, as UTF-8 where it meets UTF-16), text-mode
// CR/LF translation of FILE streams, and the invalid-parameter handler (a bad parameter is logged).
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <wctype.h>
#include <malloc/malloc.h>
#include "rt.h"
#include "handles.h"
#include "ucrt.h"

#define API(set, name) void I_api_ms_win_crt_##set##_l1_1_0_dll_##name(CPU *c)
#define UCRT(name) void I_ucrtbase_dll_##name(CPU *c)

// Microsoft's errno values match the POSIX ones up to ERANGE (34); a few above it differ.
int ucrt_errno_from_host(int host_errno) {
    switch (host_errno) {
    case EDEADLK:
        return 36;
    case ENAMETOOLONG:
        return 38;
    case ENOLCK:
        return 39;
    case ENOSYS:
        return 40;
    case ENOTEMPTY:
        return 41;
    case EILSEQ:
        return 42;
    default:
        return host_errno <= 34 ? host_errno : 22;   // EINVAL
    }
}
static __thread int t_errno;
static __thread uint32_t t_doserrno;
void ucrt_set_errno(int error) {
    t_errno = error;
}
#define SET_ERRNO() (t_errno = ucrt_errno_from_host(errno))

// ---------------- startup and exit ----------------
// _initterm(first, last): call each non-NULL function pointer in [first, last)
API(runtime, _initterm) {
    uint64_t entry = A0;
    uint64_t end = A1;
    for (; entry < end; entry += 8) {
        uint64_t function = rd64(entry);
        if (function)
            guest_call(c, function, 0, NULL);
    }
}
// _initterm_e: the same, stopping at the first one that returns nonzero (which is returned)
API(runtime, _initterm_e) {
    uint64_t entry = A0;
    uint64_t end = A1;
    for (; entry < end; entry += 8) {
        uint64_t function = rd64(entry);
        if (!function)
            continue;
        uint32_t result = (uint32_t)guest_call(c, function, 0, NULL);
        if (result) {
            RET(result);
            return;
        }
    }
    RET(0);
}
// atexit and onexit tables: one process-wide list, run newest first by exit/_cexit
static pthread_mutex_t exit_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t *exit_functions;
static size_t exit_count;
static size_t exit_capacity;
static void add_exit(uint64_t function) {
    pthread_mutex_lock(&exit_mu);
    if (exit_count == exit_capacity) {
        exit_capacity = exit_capacity ? exit_capacity * 2 : 32;
        exit_functions = realloc(exit_functions, exit_capacity * 8);
    }
    exit_functions[exit_count++] = function;
    pthread_mutex_unlock(&exit_mu);
}
static void run_exit_fns(CPU *c) {
    for (;;) {
        pthread_mutex_lock(&exit_mu);
        uint64_t function = exit_count ? exit_functions[--exit_count] : 0;
        pthread_mutex_unlock(&exit_mu);
        if (!function)
            break;
        guest_call(c, function, 0, NULL);
    }
}
// _initialize_onexit_table(table): { first, last, end } pointers; the functions are kept here instead
#define ONEXIT_FIRST 0
#define ONEXIT_LAST 8
#define ONEXIT_END 16
API(runtime, _initialize_onexit_table) {
    if (A0) {
        wr64(A0 + ONEXIT_FIRST, 0);
        wr64(A0 + ONEXIT_LAST, 0);
        wr64(A0 + ONEXIT_END, 0);
    }
    RET(0);
}
API(runtime, _register_onexit_function) {
    add_exit(A1);
    RET(0);
}
API(runtime, _crt_atexit) {
    add_exit(A0);
    RET(0);
}
API(runtime, _register_thread_local_exe_atexit_callback) {
}
API(runtime, _cexit) {
    run_exit_fns(c);
}
API(runtime, _c_exit) {
}
API(runtime, exit) {
    run_exit_fns(c);
    rt_log("[ucrt] exit(%d)\n", (int)A0);
    fflush(NULL);
    exit((int)A0);
}
API(runtime, _exit) {
    rt_log("[ucrt] _exit(%d)\n", (int)A0);
    _exit((int)A0);
}
API(runtime, abort) {
    rt_log("[ucrt] abort()\n");
    rt_backtrace(c);
    abort();
}
API(runtime, terminate) {
    rt_log("[ucrt] terminate()\n");
    rt_backtrace(c);
    abort();
}
API(runtime, _configure_narrow_argv) {
    RET(0);
}
API(runtime, _initialize_narrow_environment) {
    RET(0);
}
API(runtime, _set_app_type) {
}
API(runtime, _seh_filter_exe) {   // EXCEPTION_CONTINUE_SEARCH
    RET(0);
}
// _get_narrow_winmain_command_line: the command line after the program name, as WinMain receives it
API(runtime, _get_narrow_winmain_command_line) {
    uint64_t saved_rax = c->rax;
    I_kernel32_dll_GetCommandLineA(c);
    const char *cursor = PTR(c->rax);
    c->rax = saved_rax;
    if (*cursor == '"') {
        cursor++;
        while (*cursor && *cursor != '"')
            cursor++;
        if (*cursor)
            cursor++;
    } else {
        while (*cursor && *cursor != ' ' && *cursor != '\t')
            cursor++;
    }
    while (*cursor == ' ' || *cursor == '\t')
        cursor++;
    RET(G(cursor));
}
API(runtime, _errno) {
    RET(G(&t_errno));
}
API(runtime, __doserrno) {
    RET(G(&t_doserrno));
}
API(runtime, strerror) {
    RET(G(strerror((int)A0)));
}
API(runtime, _getpid) {
    RET((uint32_t)getpid());
}
// _controlfp_s(*current, new, mask): the x87/SSE control word the CRT reports by default (all exceptions masked,
// round to nearest, 53-bit precision); changes are accepted and ignored
API(runtime, _controlfp_s) {
    if (A0)
        wr32(A0, 0x0009001F);
    RET(0);
}
static void bad_parameter(CPU *c, const char *what) {
    static int logged;
    if (logged++ < 8) {
        rt_log("[ucrt] %s\n", what);
        rt_backtrace(c);
    }
}
API(runtime, _invalid_parameter_noinfo) {
    bad_parameter(c, "invalid parameter");
}
API(runtime, _invalid_parameter_noinfo_noreturn) {
    bad_parameter(c, "invalid parameter (fatal)");
    abort();
}
API(runtime, _invoke_watson) {
    bad_parameter(c, "_invoke_watson");
    abort();
}
API(runtime, _set_invalid_parameter_handler) {
    static uint64_t handler;
    uint64_t old = handler;
    handler = A0;
    RET(old);
}
// _wassert(message, file, line), UTF-16 strings
API(runtime, _wassert) {
    char *message = A0 ? w16_to_utf8(PTR(A0)) : NULL;
    char *file = A1 ? w16_to_utf8(PTR(A1)) : NULL;
    rt_log("[ucrt] assertion failed: %s, %s line %u\n", message ? message : "?", file ? file : "?", (uint32_t)A2);
    rt_backtrace(c);
    abort();
}

// ---------------- heap ----------------
API(heap, malloc) {
    void *block = malloc(A0 ? A0 : 1);
    if (!block)
        t_errno = ENOMEM;
    RET(G(block));
}
API(heap, calloc) {
    void *block = calloc(A0 ? A0 : 1, A1 ? A1 : 1);
    if (!block)
        t_errno = ENOMEM;
    RET(G(block));
}
API(heap, realloc) {
    if (A0 && !A1) {   // realloc(p, 0) frees, as Microsoft's does
        free(PTR(A0));
        RET(0);
        return;
    }
    void *block = realloc(PTR(A0), A1);
    if (!block)
        t_errno = ENOMEM;
    RET(G(block));
}
API(heap, free) {
    free(PTR(A0));
}
API(heap, _msize) {
    RET(A0 ? malloc_size(PTR(A0)) : (uint64_t)-1);
}
// _aligned_malloc(size, alignment): alignment is a power of two; freed only with _aligned_free
API(heap, _aligned_malloc) {
    size_t alignment = A1 < 16 ? 16 : A1;
    void *block = NULL;
    if (posix_memalign(&block, alignment, A0 ? A0 : 1)) {
        t_errno = ENOMEM;
        block = NULL;
    }
    RET(G(block));
}
API(heap, _aligned_free) {
    free(PTR(A0));
}
API(heap, _aligned_realloc) {
    size_t alignment = A2 < 16 ? 16 : A2;
    size_t size = A1;
    if (!A0) {
        void *block = NULL;
        if (posix_memalign(&block, alignment, size ? size : 1))
            block = NULL;
        RET(G(block));
        return;
    }
    if (!size) {
        free(PTR(A0));
        RET(0);
        return;
    }
    void *block = NULL;
    if (posix_memalign(&block, alignment, size)) {
        t_errno = ENOMEM;
        RET(0);
        return;
    }
    size_t old_size = malloc_size(PTR(A0));
    memcpy(block, PTR(A0), old_size < size ? old_size : size);
    free(PTR(A0));
    RET(G(block));
}
API(heap, _set_new_mode) {
    static int new_mode;
    int old = new_mode;
    new_mode = (int)A0;
    RET(old);
}
API(heap, _callnewh) {
    RET(0);
}

// ---------------- narrow strings and ctype ("C" locale) ----------------
static int in_byte(uint64_t argument) {
    int character = (int)argument;
    return character >= -1 && character <= 255;
}
#define CTYPE(fn)                                                                                                      \
    API(string, fn) {                                                                                                  \
        RET(in_byte(A0) && (int)A0 >= 0 ? (fn((int)A0) ? 1 : 0) : 0);                                                  \
    }
// clang-format off
CTYPE(isdigit)
CTYPE(isalpha)
CTYPE(isspace)
CTYPE(isalnum)
CTYPE(islower)
CTYPE(isupper)
CTYPE(isxdigit)
CTYPE(isprint)
CTYPE(ispunct)
CTYPE(iscntrl)
CTYPE(isgraph)
// clang-format on
API(string, toupper) {
    int character = (int)A0;
    RET((uint32_t)(character >= 'a' && character <= 'z' ? character - 32 : character));
}
API(string, tolower) {
    int character = (int)A0;
    RET((uint32_t)(character >= 'A' && character <= 'Z' ? character + 32 : character));
}
API(string, strcmp) {
    RET((uint32_t)strcmp(PTR(A0), PTR(A1)));
}
API(string, strncmp) {
    RET((uint32_t)strncmp(PTR(A0), PTR(A1), A2));
}
API(string, _stricmp) {
    RET((uint32_t)strcasecmp(PTR(A0), PTR(A1)));
}
API(string, _strnicmp) {
    RET((uint32_t)strncasecmp(PTR(A0), PTR(A1), A2));
}
API(string, strcpy) {
    RET(G(strcpy(PTR(A0), PTR(A1))));
}
API(string, strcat) {
    RET(G(strcat(PTR(A0), PTR(A1))));
}
API(string, strncpy) {
    RET(G(strncpy(PTR(A0), PTR(A1), A2)));
}
API(string, strncat) {
    RET(G(strncat(PTR(A0), PTR(A1), A2)));
}
API(string, strpbrk) {
    RET(G(strpbrk(PTR(A0), PTR(A1))));
}
API(string, strspn) {
    RET(strspn(PTR(A0), PTR(A1)));
}
API(string, strcspn) {
    RET(strcspn(PTR(A0), PTR(A1)));
}
API(string, strlen) {
    RET(strlen(PTR(A0)));
}
API(string, strnlen) {
    RET(strnlen(PTR(A0), A1));
}
API(string, _strdup) {
    RET(A0 ? G(strdup(PTR(A0))) : 0);
}
API(string, strtok_s) {   // strtok_s(str, delim, *context)
    char *context = A0 ? PTR(A0) : PTR(rd64(A2));
    char *token = strtok_r(context, PTR(A1), &context);
    wr64(A2, G(context));
    RET(G(token));
}
API(string, _strupr) {
    for (char *cursor = PTR(A0); *cursor; cursor++)
        *cursor = (char)toupper((unsigned char)*cursor);
    RET(A0);
}
API(string, _strlwr) {
    for (char *cursor = PTR(A0); *cursor; cursor++)
        *cursor = (char)tolower((unsigned char)*cursor);
    RET(A0);
}

// The secure _s functions: errno_t results (0, EINVAL 22, ERANGE 34, STRUNCATE 80); count _TRUNCATE ((size_t)-1)
// copies what fits. On an error the destination is emptied, as Microsoft's are.
#define TRUNCATE ((size_t)-1)
#define STRUNCATE 80
// Copies min(length of source, count) units after the first `kept` units of the destination (an append when kept > 0).
static int copy_s(void *destination, size_t destination_size, const void *source, size_t count, size_t unit,
                  size_t kept) {
    if (!destination || !destination_size)
        return 22;
    if (!source) {
        memset(destination, 0, unit);
        return 22;
    }
    size_t copied = 0;
    if (unit == 1) {
        const char *text = source;
        while ((count == TRUNCATE || copied < count) && text[copied])
            copied++;
    } else {
        const uint16_t *text = source;
        while ((count == TRUNCATE || copied < count) && text[copied])
            copied++;
    }
    if (kept + copied + 1 > destination_size) {
        if (count != TRUNCATE) {
            memset(destination, 0, unit);
            return 34;
        }
        copied = destination_size - kept - 1;
        memcpy((char *)destination + kept * unit, source, copied * unit);
        memset((char *)destination + (kept + copied) * unit, 0, unit);
        return STRUNCATE;
    }
    memcpy((char *)destination + kept * unit, source, copied * unit);
    memset((char *)destination + (kept + copied) * unit, 0, unit);
    return 0;
}
// the length of the text already in a destination buffer of `size` units
static size_t dlen_s(const void *destination, size_t size, size_t unit) {
    size_t length = 0;
    if (unit == 1) {
        const char *text = destination;
        while (length < size && text[length])
            length++;
    } else {
        const uint16_t *text = destination;
        while (length < size && text[length])
            length++;
    }
    return length;
}
API(string, strcpy_s) {
    RET(copy_s(PTR(A0), A1, PTR(A2), TRUNCATE - 1, 1, 0));
}
API(string, strncpy_s) {
    RET(copy_s(PTR(A0), A1, PTR(A2), A3, 1, 0));
}
API(string, strcat_s) {
    size_t length = A0 ? dlen_s(PTR(A0), A1, 1) : 0;
    if (A0 && length == A1) {
        *(char *)PTR(A0) = 0;
        RET(22);
        return;
    }
    RET(copy_s(PTR(A0), A1, PTR(A2), TRUNCATE - 1, 1, length));
}
API(string, strncat_s) {
    size_t length = A0 ? dlen_s(PTR(A0), A1, 1) : 0;
    if (A0 && length == A1) {
        *(char *)PTR(A0) = 0;
        RET(22);
        return;
    }
    RET(copy_s(PTR(A0), A1, PTR(A2), A3, 1, length));
}

// ---------------- wide strings (UTF-16 wchar_t) ----------------
static size_t wlen(const uint16_t *text) {
    size_t length = 0;
    while (text[length])
        length++;
    return length;
}
// Microsoft's ctype classes for one UTF-16 unit (the wctype_t bits: _UPPER 1, _LOWER 2, _DIGIT 4, _SPACE 8,
// _PUNCT 0x10, _CONTROL 0x20, _BLANK 0x40, _HEX 0x80, _ALPHA 0x100 plus the letter bits)
static uint32_t wclass(uint32_t ch) {
    if (ch == 0xFFFF)
        return 0;
    uint32_t classes = 0;
    if (iswupper(ch))
        classes |= 1;
    if (iswlower(ch))
        classes |= 2;
    if (ch >= '0' && ch <= '9')
        classes |= 4;
    if (iswspace(ch))
        classes |= 8;
    if (iswpunct(ch))
        classes |= 0x10;
    if (iswcntrl(ch))
        classes |= 0x20;
    if (ch == ' ' || ch == '\t')
        classes |= 0x40;
    if (iswxdigit(ch))
        classes |= 0x80;
    if (iswalpha(ch))
        classes |= 0x100;
    return classes;
}
API(string, iswctype) {
    RET((wclass((uint16_t)A0) & (uint32_t)A1) ? 1 : 0);
}
API(string, iswprint) {
    uint32_t ch = (uint16_t)A0;
    RET(ch != 0xFFFF && iswprint(ch) ? 1 : 0);
}
API(string, iswalpha) {
    RET((wclass((uint16_t)A0) & 0x103) ? 1 : 0);
}
API(string, iswdigit) {
    RET((wclass((uint16_t)A0) & 4) ? 1 : 0);
}
API(string, iswspace) {
    RET((wclass((uint16_t)A0) & 8) ? 1 : 0);
}
API(string, iswalnum) {
    RET((wclass((uint16_t)A0) & 0x107) ? 1 : 0);
}
API(string, iswupper) {
    RET((wclass((uint16_t)A0) & 1) ? 1 : 0);
}
API(string, iswlower) {
    RET((wclass((uint16_t)A0) & 2) ? 1 : 0);
}
// wctype(name): the class mask for a class name ("alpha", "digit"...), 0 for an unknown one
API(string, wctype) {
    static const struct {
        const char *name;
        uint32_t mask;
    } classes[] = { { "alnum", 0x107 }, { "alpha", 0x103 }, { "blank", 0x40 }, { "cntrl", 0x20 },
                    { "digit", 4 },     { "graph", 0x117 }, { "lower", 2 },    { "print", 0x157 },
                    { "punct", 0x10 },  { "space", 8 },     { "upper", 1 },    { "xdigit", 0x80 } };
    const char *name = PTR(A0);
    for (size_t i = 0; name && i < sizeof classes / sizeof *classes; i++) {
        if (!strcmp(name, classes[i].name)) {
            RET(classes[i].mask);
            return;
        }
    }
    RET(0);
}
API(string, towupper) {
    uint32_t ch = (uint16_t)A0;
    RET(ch == 0xFFFF ? ch : (uint16_t)towupper(ch));
}
API(string, towlower) {
    uint32_t ch = (uint16_t)A0;
    RET(ch == 0xFFFF ? ch : (uint16_t)towlower(ch));
}
API(string, wcslen) {
    RET(wlen(PTR(A0)));
}
API(string, wcsnlen) {
    const uint16_t *text = PTR(A0);
    size_t length = 0;
    while (length < A1 && text[length])
        length++;
    RET(length);
}
API(string, wcscmp) {
    const uint16_t *left = PTR(A0);
    const uint16_t *right = PTR(A1);
    while (*left && *left == *right) {
        left++;
        right++;
    }
    RET((uint32_t)(*left < *right ? -1 : *left > *right));
}
API(string, wcsncmp) {
    const uint16_t *left = PTR(A0);
    const uint16_t *right = PTR(A1);
    size_t remaining = A2;
    while (remaining && *left && *left == *right) {
        left++;
        right++;
        remaining--;
    }
    RET((uint32_t)(!remaining ? 0 : *left < *right ? -1 : *left > *right));
}
static uint16_t wfold(uint16_t ch) {
    return ch >= 'A' && ch <= 'Z' ? ch + 32 : ch;
}
API(string, _wcsicmp) {
    const uint16_t *left = PTR(A0);
    const uint16_t *right = PTR(A1);
    while (*left && wfold(*left) == wfold(*right)) {
        left++;
        right++;
    }
    RET((uint32_t)(wfold(*left) - wfold(*right)));
}
API(string, _wcsnicmp) {
    const uint16_t *left = PTR(A0);
    const uint16_t *right = PTR(A1);
    size_t remaining = A2;
    while (remaining && *left && wfold(*left) == wfold(*right)) {
        left++;
        right++;
        remaining--;
    }
    RET((uint32_t)(remaining ? wfold(*left) - wfold(*right) : 0));
}
API(string, wcsncpy) {
    uint16_t *destination = PTR(A0);
    const uint16_t *source = PTR(A1);
    size_t count = A2;
    size_t i = 0;
    for (; i < count && source[i]; i++)
        destination[i] = source[i];
    for (; i < count; i++)
        destination[i] = 0;
    RET(A0);
}
API(string, wcscpy) {
    uint16_t *destination = PTR(A0);
    const uint16_t *source = PTR(A1);
    size_t i = 0;
    do
        destination[i] = source[i];
    while (source[i++]);
    RET(A0);
}
API(string, wcscat) {
    uint16_t *destination = PTR(A0);
    destination += wlen(destination);
    const uint16_t *source = PTR(A1);
    size_t i = 0;
    do
        destination[i] = source[i];
    while (source[i++]);
    RET(A0);
}
API(string, wcscpy_s) {
    RET(copy_s(PTR(A0), A1, PTR(A2), TRUNCATE - 1, 2, 0));
}
API(string, wcsncpy_s) {
    RET(copy_s(PTR(A0), A1, PTR(A2), A3, 2, 0));
}
API(string, wcscat_s) {
    size_t length = A0 ? dlen_s(PTR(A0), A1, 2) : 0;
    if (A0 && length == A1) {
        *(uint16_t *)PTR(A0) = 0;
        RET(22);
        return;
    }
    RET(copy_s(PTR(A0), A1, PTR(A2), TRUNCATE - 1, 2, length));
}
API(string, wcsncat_s) {
    size_t length = A0 ? dlen_s(PTR(A0), A1, 2) : 0;
    if (A0 && length == A1) {
        *(uint16_t *)PTR(A0) = 0;
        RET(22);
        return;
    }
    RET(copy_s(PTR(A0), A1, PTR(A2), A3, 2, length));
}
API(string, _wcsdup) {
    if (!A0) {
        RET(0);
        return;
    }
    size_t size = (wlen(PTR(A0)) + 1) * 2;
    void *copy = malloc(size);
    memcpy(copy, PTR(A0), size);
    RET(G(copy));
}
API(string, _wcsupr) {
    for (uint16_t *cursor = PTR(A0); *cursor; cursor++)
        *cursor = (uint16_t)towupper(*cursor);
    RET(A0);
}
API(string, _wcslwr) {
    for (uint16_t *cursor = PTR(A0); *cursor; cursor++)
        *cursor = (uint16_t)towlower(*cursor);
    RET(A0);
}
API(string, wcschr) {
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
API(string, wcspbrk) {
    for (const uint16_t *cursor = PTR(A0); *cursor; cursor++) {
        for (const uint16_t *accept = PTR(A1); *accept; accept++) {
            if (*cursor == *accept) {
                RET(G(cursor));
                return;
            }
        }
    }
    RET(0);
}

// ---------------- conversions ----------------
// strtol / strtoul are 32-bit (long is 32 bits on Windows): out-of-range values clamp, with ERANGE
static void set_end(uint64_t end_out, const char *start, const char *end) {
    if (end_out)
        wr64(end_out, G(end ? end : start));
}
API(convert, strtol) {
    char *end;
    errno = 0;
    long long value = strtoll(PTR(A0), &end, (int)A2);
    set_end(A1, PTR(A0), end);
    if (value > INT32_MAX) {
        value = INT32_MAX;
        t_errno = 34;
    } else if (value < INT32_MIN) {
        value = INT32_MIN;
        t_errno = 34;
    } else if (errno) {
        SET_ERRNO();
    }
    RET((uint32_t)(int32_t)value);
}
API(convert, strtoul) {
    char *end;
    errno = 0;
    const char *text = PTR(A0);
    unsigned long long value = strtoull(text, &end, (int)A2);
    set_end(A1, text, end);
    while (isspace((unsigned char)*text))
        text++;
    int negative = *text == '-';
    unsigned long long magnitude = negative ? (unsigned long long)-(long long)value : value;
    if (errno == ERANGE || magnitude > UINT32_MAX) {
        value = UINT32_MAX;
        t_errno = 34;
    }
    RET((uint32_t)value);
}
API(convert, strtoll) {
    char *end;
    errno = 0;
    long long value = strtoll(PTR(A0), &end, (int)A2);
    set_end(A1, PTR(A0), end);
    if (errno)
        SET_ERRNO();
    RET(value);
}
API(convert, strtoull) {
    char *end;
    errno = 0;
    unsigned long long value = strtoull(PTR(A0), &end, (int)A2);
    set_end(A1, PTR(A0), end);
    if (errno)
        SET_ERRNO();
    RET(value);
}
API(convert, _strtoi64) {
    I_api_ms_win_crt_convert_l1_1_0_dll_strtoll(c);
}
API(convert, _strtoui64) {
    I_api_ms_win_crt_convert_l1_1_0_dll_strtoull(c);
}
API(convert, _strtoi64_l) {
    I_api_ms_win_crt_convert_l1_1_0_dll_strtoll(c);
}
API(convert, _strtoui64_l) {
    I_api_ms_win_crt_convert_l1_1_0_dll_strtoull(c);
}
API(convert, strtod) {
    char *end;
    errno = 0;
    double value = strtod(PTR(A0), &end);
    set_end(A1, PTR(A0), end);
    if (errno)
        SET_ERRNO();
    RETD(value);
}
API(convert, _strtod_l) {
    I_api_ms_win_crt_convert_l1_1_0_dll_strtod(c);
}
API(convert, strtof) {
    char *end;
    errno = 0;
    float value = strtof(PTR(A0), &end);
    set_end(A1, PTR(A0), end);
    if (errno)
        SET_ERRNO();
    RETF(value);
}
API(convert, atoi) {
    RET((uint32_t)(int32_t)strtol(PTR(A0), NULL, 10));
}
API(convert, atol) {
    RET((uint32_t)(int32_t)strtol(PTR(A0), NULL, 10));
}
API(convert, _atoi64) {
    RET(strtoll(PTR(A0), NULL, 10));
}
API(convert, atof) {
    RETD(strtod(PTR(A0), NULL));
}
API(convert, wcstol) {
    char *text = w16_to_utf8(PTR(A0));
    char *end;
    long long value = strtoll(text, &end, (int)A2);
    if (A1) {
        // the end pointer is in the UTF-8 copy: count the UTF-16 units that make up the bytes strtoll used
        size_t used = (size_t)(end - text);
        const uint16_t *wide = PTR(A0);
        size_t units = 0;
        size_t bytes = 0;
        while (bytes < used && wide[units]) {
            uint16_t unit = wide[units++];
            bytes += unit < 0x80 ? 1 : unit < 0x800 ? 2 : (unit >= 0xD800 && unit < 0xDC00) ? (units++, 4) : 3;
        }
        wr64(A1, A0 + 2 * units);
    }
    free(text);
    if (value > INT32_MAX) {
        value = INT32_MAX;
        t_errno = 34;
    } else if (value < INT32_MIN) {
        value = INT32_MIN;
        t_errno = 34;
    }
    RET((uint32_t)(int32_t)value);
}
API(convert, _wtoi) {
    char *text = w16_to_utf8(PTR(A0));
    int value = (int)strtol(text, NULL, 10);
    free(text);
    RET((uint32_t)value);
}
API(convert, _wtof) {
    char *text = w16_to_utf8(PTR(A0));
    double value = strtod(text, NULL);
    free(text);
    RETD(value);
}
// Multibyte <-> wide in the "C" locale: one byte is one character (0-255)
API(convert, mbstowcs) {   // mbstowcs(dst, src, n): characters converted, without the null
    const unsigned char *source = PTR(A1);
    uint16_t *destination = PTR(A0);
    size_t count = A2;
    size_t i = 0;
    if (!destination) {
        RET(strlen((const char *)source));
        return;
    }
    for (; i < count && source[i]; i++)
        destination[i] = source[i];
    if (i < count)
        destination[i] = 0;
    RET(i);
}
API(convert, wcstombs) {   // wcstombs(dst, src, n): bytes written, -1 for a character outside 0-255
    const uint16_t *source = PTR(A1);
    char *destination = PTR(A0);
    size_t count = A2;
    size_t i = 0;
    for (; (!destination || i < count) && source[i]; i++) {
        if (source[i] > 255) {
            t_errno = 42;
            RET((uint64_t)-1);
            return;
        }
        if (destination)
            destination[i] = (char)source[i];
    }
    if (destination && i < count)
        destination[i] = 0;
    RET(i);
}
// wcstombs_s(*converted, dst, dstsz, src, count): *converted includes the null
API(convert, wcstombs_s) {
    const uint16_t *source = PTR(A3);
    char *destination = PTR(A1);
    size_t destination_size = A2;
    size_t count = AN(4);
    size_t i = 0;
    for (; (count == TRUNCATE || i < count) && source[i]; i++) {
        if (source[i] > 255) {
            if (destination && destination_size)
                destination[0] = 0;
            t_errno = 42;
            RET(42);
            return;
        }
        if (destination) {
            if (i + 1 >= destination_size) {
                if (count == TRUNCATE)
                    break;
                destination[0] = 0;
                if (A0)
                    wr64(A0, 0);
                RET(34);
                return;
            }
            destination[i] = (char)source[i];
        }
    }
    if (destination)
        destination[i] = 0;
    if (A0)
        wr64(A0, i + 1);
    RET(0);
}
API(convert, mbstowcs_s) {   // mbstowcs_s(*converted, dst, dstsz, src, count)
    const unsigned char *source = PTR(A3);
    uint16_t *destination = PTR(A1);
    size_t destination_size = A2;
    size_t count = AN(4);
    size_t i = 0;
    for (; (count == TRUNCATE || i < count) && source[i]; i++) {
        if (destination) {
            if (i + 1 >= destination_size) {
                if (count == TRUNCATE)
                    break;
                destination[0] = 0;
                if (A0)
                    wr64(A0, 0);
                RET(34);
                return;
            }
            destination[i] = source[i];
        }
    }
    if (destination)
        destination[i] = 0;
    if (A0)
        wr64(A0, i + 1);
    RET(0);
}
// the restartable forms: the state is unused in the "C" locale
API(convert, mbrtowc) {   // mbrtowc(*wc, s, n, state)
    const unsigned char *bytes = PTR(A1);
    if (!bytes) {
        RET(0);
        return;
    }
    if (!A2) {
        RET((uint64_t)-2);
        return;
    }
    if (A0)
        *(uint16_t *)PTR(A0) = *bytes;
    RET(*bytes ? 1 : 0);
}
API(convert, mbsrtowcs_s) {   // mbsrtowcs_s(*converted, dst, dstsz, *src, count, state)
    uint64_t source_address = rd64(A3);
    const unsigned char *source = PTR(source_address);
    uint16_t *destination = PTR(A1);
    size_t destination_size = A2;
    size_t count = AN(4);
    size_t i = 0;
    for (; (count == TRUNCATE || i < count) && source[i]; i++) {
        if (destination) {
            if (i + 1 >= destination_size) {
                if (count == TRUNCATE)
                    break;
                destination[0] = 0;
                RET(34);
                return;
            }
            destination[i] = source[i];
        }
    }
    if (destination) {
        destination[i] = 0;
        wr64(A3, source[i] ? source_address + i : 0);
    }
    if (A0)
        wr64(A0, i + 1);
    RET(0);
}
API(convert, wcsrtombs) {   // wcsrtombs(dst, *src, n, state)
    uint64_t source_address = rd64(A1);
    const uint16_t *source = PTR(source_address);
    char *destination = PTR(A0);
    size_t count = A2;
    size_t i = 0;
    for (; (!destination || i < count) && source[i]; i++) {
        if (source[i] > 255) {
            t_errno = 42;
            RET((uint64_t)-1);
            return;
        }
        if (destination)
            destination[i] = (char)source[i];
    }
    if (destination) {
        if (i < count)
            destination[i] = 0;
        wr64(A1, source[i] ? source_address + 2 * i : 0);
    }
    RET(i);
}
API(convert, wcsrtombs_s) {   // wcsrtombs_s(*converted, dst, dstsz, *src, count, state)
    uint64_t source_address = rd64(A3);
    const uint16_t *source = PTR(source_address);
    char *destination = PTR(A1);
    size_t destination_size = A2;
    size_t count = AN(4);
    size_t i = 0;
    for (; (count == TRUNCATE || i < count) && source[i]; i++) {
        if (source[i] > 255) {
            if (destination && destination_size)
                destination[0] = 0;
            t_errno = 42;
            RET(42);
            return;
        }
        if (destination) {
            if (i + 1 >= destination_size) {
                if (count == TRUNCATE)
                    break;
                destination[0] = 0;
                RET(34);
                return;
            }
            destination[i] = (char)source[i];
        }
    }
    if (destination) {
        destination[i] = 0;
        wr64(A3, source[i] ? source_address + 2 * i : 0);
    }
    if (A0)
        wr64(A0, i + 1);
    RET(0);
}

// ---------------- math ----------------
#define MATH1(fn)                                                                                                      \
    API(math, fn) {                                                                                                    \
        RETD(fn(AD(0)));                                                                                               \
    }
#define MATH2(fn)                                                                                                      \
    API(math, fn) {                                                                                                    \
        RETD(fn(AD(0), AD(1)));                                                                                        \
    }
#define MATHF1(fn)                                                                                                     \
    API(math, fn) {                                                                                                    \
        RETF(fn(AF(0)));                                                                                               \
    }
#define MATHF2(fn)                                                                                                     \
    API(math, fn) {                                                                                                    \
        RETF(fn(AF(0), AF(1)));                                                                                        \
    }
// clang-format off
MATH1(sin)
MATH1(cos)
MATH1(tan)
MATH1(asin)
MATH1(acos)
MATH1(atan)
MATH1(sinh)
MATH1(cosh)
MATH1(tanh)
MATH1(exp)
MATH1(exp2)
MATH1(log)
MATH1(log10)
MATH1(log2)
MATH1(sqrt)
MATH1(floor)
MATH1(ceil)
MATH1(round)
MATH1(trunc)
MATH1(fabs)
MATH1(cbrt)
MATH1(log1p)
MATH1(expm1)
MATH2(pow)
MATH2(atan2)
MATH2(fmod)
MATH2(hypot)
MATH2(fmin)
MATH2(fmax)
MATHF1(sinf)
MATHF1(cosf)
MATHF1(tanf)
MATHF1(asinf)
MATHF1(acosf)
MATHF1(atanf)
MATHF1(sinhf)
MATHF1(coshf)
MATHF1(tanhf)
MATHF1(expf)
MATHF1(exp2f)
MATHF1(logf)
MATHF1(log10f)
MATHF1(log2f)
MATHF1(sqrtf)
MATHF1(floorf)
MATHF1(ceilf)
MATHF1(roundf)
MATHF1(truncf)
MATHF1(fabsf)
MATHF2(powf)
MATHF2(atan2f)
MATHF2(fmodf)
MATHF2(hypotf)
MATHF2(fminf)
MATHF2(fmaxf)
// clang-format on
API(math, ldexp) {
    RETD(ldexp(AD(0), (int)A1));
}
API(math, frexp) {
    int exponent;
    double mantissa = frexp(AD(0), &exponent);
    if (A1)
        wr32(A1, (uint32_t)exponent);
    RETD(mantissa);
}
API(math, modf) {
    double integral;
    double fraction = modf(AD(0), &integral);
    if (A1)
        memcpy(PTR(A1), &integral, 8);
    RETD(fraction);
}
API(math, _finite) {
    RET(isfinite(AD(0)) ? 1 : 0);
}
API(math, _isnan) {
    RET(isnan(AD(0)) ? 1 : 0);
}
API(math, lround) {   // long: 32 bits
    RET((uint32_t)(int32_t)lround(AD(0)));
}
API(math, lroundf) {
    RET((uint32_t)(int32_t)lroundf(AF(0)));
}
API(math, llround) {
    RET((uint64_t)llround(AD(0)));
}
API(math, __setusermatherr) {
}
// Microsoft's classes (_dclass, _fdclass): NaN 2, infinite 1, zero 0, subnormal -2, normal -1. The C library's
// FP_ constants have other values (a normal number is FP_NORMAL, 4 on macOS: what Microsoft calls infinite or NaN).
static uint32_t microsoft_class(int fp_class) {
    switch (fp_class) {
    case FP_NAN:
        return 2;
    case FP_INFINITE:
        return 1;
    case FP_ZERO:
        return 0;
    case FP_SUBNORMAL:
        return (uint32_t)-2;
    default:
        return (uint32_t)-1;
    }
}
API(math, _fdclass) {
    RET(microsoft_class(fpclassify(AF(0))));
}
API(math, _dclass) {
    RET(microsoft_class(fpclassify(AD(0))));
}

// ---------------- utility ----------------
static __thread uint32_t t_rand = 1;
API(utility, srand) {
    t_rand = (uint32_t)A0;
}
API(utility, rand) {   // Microsoft's generator
    t_rand = t_rand * 214013u + 2531011u;
    RET((t_rand >> 16) & 0x7FFF);
}
// rand_s(&value): a random number from the system's generator; 0 for success
API(utility, rand_s) {
    uint64_t value = A0;
    if (!value) {
        RET(22);   // EINVAL
        return;
    }
    wr32(value, arc4random());
    RET(0);
}
// qsort / bsearch with the guest's comparison function
static __thread CPU *t_cmp_cpu;
static __thread uint64_t t_cmp_fn;
static int guest_cmp(const void *left, const void *right) {
    uint64_t args[2] = { G(left), G(right) };
    return (int)(uint32_t)guest_call(t_cmp_cpu, t_cmp_fn, 2, args);
}
API(utility, qsort) {
    CPU *saved_cpu = t_cmp_cpu;
    uint64_t saved_function = t_cmp_fn;
    t_cmp_cpu = c;
    t_cmp_fn = A3;
    if (A1 > 1) {
        // mergesort fails for elements smaller than half a pointer: qsort sorts those
        if (mergesort(PTR(A0), A1, A2, guest_cmp) != 0)
            qsort(PTR(A0), A1, A2, guest_cmp);
    }
    t_cmp_cpu = saved_cpu;
    t_cmp_fn = saved_function;
}
API(utility, bsearch) {   // bsearch(key, base, num, width, compare)
    uint64_t key = A0;
    uint64_t base = A1;
    uint64_t count = A2;
    uint64_t width = A3;
    uint64_t compare = AN(4);
    while (count) {
        uint64_t mid = base + (count / 2) * width;
        uint64_t args[2] = { key, mid };
        int result = (int)(uint32_t)guest_call(c, compare, 2, args);
        if (!result) {
            RET(mid);
            return;
        }
        if (result < 0) {
            count /= 2;
        } else {
            base = mid + width;
            count -= count / 2 + 1;
        }
    }
    RET(0);
}
API(utility, abs) {
    int value = (int)A0;
    RET((uint32_t)(value < 0 ? -value : value));
}
API(utility, labs) {
    int value = (int)A0;
    RET((uint32_t)(value < 0 ? -value : value));
}
API(utility, llabs) {
    int64_t value = (int64_t)A0;
    RET((uint64_t)(value < 0 ? -value : value));
}

// ---------------- environment and locale ----------------
API(environment, getenv) {
    RET(A0 ? G(rt_guest_env(PTR(A0))) : 0);
}
static uint64_t c_locale[4];   // an opaque _locale_t: only ever passed back to the *_l functions, which ignore it
API(locale, _create_locale) {
    RET(G(c_locale));
}
API(locale, _free_locale) {
}
API(locale, _configthreadlocale) {   // _DISABLE_PER_THREAD_LOCALE: the one global "C" locale
    RET(2);
}
API(locale, ___mb_cur_max_func) {
    RET(1);
}
API(locale, setlocale) {
    static char locale_name[] = "C";
    RET(G(locale_name));
}
API(locale, localeconv) {
    // struct lconv: decimal_point ".", the rest empty / CHAR_MAX
    static char dot[] = ".";
    static char empty[] = "";
    static uint64_t lconv[12];
    if (!lconv[0]) {
        lconv[0] = G(dot);
        for (int i = 1; i < 6; i++)
            lconv[i] = G(empty);
    }
    RET(G(lconv));
}

// ---------------- time ----------------
// Windows' struct tm is nine ints (no tm_gmtoff / tm_zone)
static void tm_to_guest(uint64_t guest, const struct tm *date) {
    int fields[9] = { date->tm_sec,  date->tm_min,  date->tm_hour, date->tm_mday, date->tm_mon,
                 date->tm_year, date->tm_wday, date->tm_yday, date->tm_isdst };
    memcpy(PTR(guest), fields, sizeof fields);
}
static void tm_from_guest(struct tm *date, uint64_t guest) {
    int fields[9];
    memcpy(fields, PTR(guest), sizeof fields);
    memset(date, 0, sizeof *date);
    date->tm_sec = fields[0];
    date->tm_min = fields[1];
    date->tm_hour = fields[2];
    date->tm_mday = fields[3];
    date->tm_mon = fields[4];
    date->tm_year = fields[5];
    date->tm_wday = fields[6];
    date->tm_yday = fields[7];
    date->tm_isdst = fields[8];
}
static __thread int t_tmbuf[9];
static __thread char t_timestr[32];
API(time, _time64) {
    int64_t now = time(NULL);
    if (A0)
        wr64(A0, (uint64_t)now);
    RET((uint64_t)now);
}
API(time, _time32) {
    int64_t now = time(NULL);
    if (A0)
        wr32(A0, (uint32_t)now);
    RET((uint32_t)now);
}
API(time, _mktime64) {
    struct tm date;
    tm_from_guest(&date, A0);
    time_t result = mktime(&date);
    if (result == (time_t)-1) {
        RET((uint64_t)-1);
        return;
    }
    tm_to_guest(A0, &date);
    RET((uint64_t)result);
}
API(time, _mkgmtime64) {
    struct tm date;
    tm_from_guest(&date, A0);
    time_t result = timegm(&date);
    if (result == (time_t)-1) {
        RET((uint64_t)-1);
        return;
    }
    tm_to_guest(A0, &date);
    RET((uint64_t)result);
}
API(time, _gmtime64) {
    time_t seconds = (time_t)rd64(A0);
    struct tm date;
    if (!gmtime_r(&seconds, &date)) {
        t_errno = 22;
        RET(0);
        return;
    }
    tm_to_guest(G(t_tmbuf), &date);
    RET(G(t_tmbuf));
}
API(time, _gmtime64_s) {
    if (!A0 || !A1) {
        RET(22);
        return;
    }
    time_t seconds = (time_t)rd64(A1);
    struct tm date;
    if (!gmtime_r(&seconds, &date)) {
        memset(PTR(A0), 0xFF, 36);
        RET(22);
        return;
    }
    tm_to_guest(A0, &date);
    RET(0);
}
API(time, _localtime64) {
    time_t seconds = (time_t)rd64(A0);
    struct tm date;
    if (!localtime_r(&seconds, &date)) {
        t_errno = 22;
        RET(0);
        return;
    }
    tm_to_guest(G(t_tmbuf), &date);
    RET(G(t_tmbuf));
}
API(time, _localtime64_s) {
    if (!A0 || !A1) {
        RET(22);
        return;
    }
    time_t seconds = (time_t)rd64(A1);
    struct tm date;
    if (!localtime_r(&seconds, &date)) {
        memset(PTR(A0), 0xFF, 36);
        RET(22);
        return;
    }
    tm_to_guest(A0, &date);
    RET(0);
}
API(time, _difftime64) {
    RETD((double)((int64_t)A0 - (int64_t)A1));
}
API(time, asctime) {
    struct tm date;
    tm_from_guest(&date, A0);
    asctime_r(&date, t_timestr);
    RET(G(t_timestr));
}
API(time, _ctime64) {
    time_t seconds = (time_t)rd64(A0);
    struct tm date;
    if (!localtime_r(&seconds, &date)) {
        RET(0);
        return;
    }
    asctime_r(&date, t_timestr);
    RET(G(t_timestr));
}
// strftime(buf, max, format, tm): Microsoft's '#' flag (no leading zeros) is dropped
API(time, strftime) {
    struct tm date;
    tm_from_guest(&date, A3);
    const char *format = PTR(A2);
    size_t format_length = strlen(format);
    char *host_format = malloc(format_length + 1);
    char *out = host_format;
    for (size_t i = 0; i < format_length; i++) {
        if (format[i] == '#' && i && format[i - 1] == '%')
            continue;
        *out++ = format[i];
    }
    *out = 0;
    size_t written = strftime(PTR(A0), A1, host_format, &date);
    free(host_format);
    RET(written);
}
// clock(): milliseconds since the process started (CLOCKS_PER_SEC is 1000 on Windows), wall time as Windows has it
static struct timespec clock_origin;
__attribute__((constructor)) static void clock_start(void) {
    clock_gettime(CLOCK_MONOTONIC, &clock_origin);
}
API(time, clock) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    RET((uint32_t)((now.tv_sec - clock_origin.tv_sec) * 1000 + (now.tv_nsec - clock_origin.tv_nsec) / 1000000));
}
// _ftime64(struct __timeb64 *): { time 0, millitm 8 (u16), timezone 10 (minutes west), dstflag 12 }
#define TIMEB_TIME 0
#define TIMEB_MILLITM 8
#define TIMEB_TIMEZONE 10
#define TIMEB_DSTFLAG 12
API(time, _ftime64) {
    struct timeval now;
    gettimeofday(&now, NULL);
    time_t seconds = now.tv_sec;
    struct tm local;
    localtime_r(&seconds, &local);
    wr64(A0 + TIMEB_TIME, (uint64_t)now.tv_sec);
    wr16(A0 + TIMEB_MILLITM, (uint16_t)(now.tv_usec / 1000));
    wr16(A0 + TIMEB_TIMEZONE, (uint16_t)(int16_t)(-local.tm_gmtoff / 60 + (local.tm_isdst > 0 ? 60 : 0)));
    wr16(A0 + TIMEB_DSTFLAG, (uint16_t)(local.tm_isdst > 0));
}
