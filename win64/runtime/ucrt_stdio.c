// UCRT stdio and filesystem (api-ms-win-crt-stdio / -filesystem): printf and scanf in Microsoft's dialect,
// FILE streams, low-level file descriptors, _stat, _findfirst and friends. See ucrt.c.
//
// A guest FILE * points at a GFile here (the UCRT's own FILE is opaque to programs, so nothing reads into it).
// stdout and stderr go to the runtime's log. Guest file descriptors are host file descriptors.
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "rt.h"
#include "handles.h"
#include "ucrt.h"

#define API(set, name) void I_api_ms_win_crt_##set##_l1_1_0_dll_##name(CPU *c)
#define TRUNCATE ((size_t)-1)

// ---------------- output buffer (bytes or UTF-16 units) ----------------
typedef struct {
    int wide;
    size_t length;   // in units, without the terminator
    size_t capacity;
    void *data;
} Out;
static void out_room(Out *out, size_t extra) {
    size_t unit_size = out->wide ? 2 : 1;
    if (out->length + extra + 1 > out->capacity) {
        out->capacity = (out->length + extra + 1) * 2 + 64;
        out->data = realloc(out->data, out->capacity * unit_size);
    }
}
static void out_unit(Out *out, uint32_t ch) {
    out_room(out, 1);
    if (out->wide)
        ((uint16_t *)out->data)[out->length++] = (uint16_t)ch;
    else
        ((char *)out->data)[out->length++] = (char)ch;
}
static void out_rep(Out *out, uint32_t ch, int count) {
    while (count-- > 0)
        out_unit(out, ch);
}
// `length` bytes of a narrow (UTF-8) string
static void out_narrow(Out *out, const char *text, size_t length) {
    if (!out->wide) {
        out_room(out, length);
        memcpy((char *)out->data + out->length, text, length);
        out->length += length;
        return;
    }
    char *copy = strndup(text, length);
    uint16_t *wide = utf8_to_w16(copy);
    free(copy);
    for (size_t i = 0; wide[i]; i++)
        out_unit(out, wide[i]);
    free(wide);
}
static void out_wide(Out *out, const uint16_t *units, size_t length) {
    if (out->wide) {
        out_room(out, length);
        memcpy((uint16_t *)out->data + out->length, units, length * 2);
        out->length += length;
        return;
    }
    uint16_t *copy = malloc((length + 1) * 2);
    memcpy(copy, units, length * 2);
    copy[length] = 0;
    char *utf8 = w16_to_utf8(copy);
    free(copy);
    out_narrow(out, utf8, strlen(utf8));
    free(utf8);
}
// Pads the field written since `start` to `width` units, with spaces (left- or right-justified).
static void out_pad(Out *out, size_t start, int width, int left) {
    int have = (int)(out->length - start);
    if (have >= width)
        return;
    int padding = width - have;
    if (left) {
        out_rep(out, ' ', padding);
        return;
    }
    out_room(out, (size_t)padding);
    size_t unit_size = out->wide ? 2 : 1;
    memmove((char *)out->data + (start + padding) * unit_size, (char *)out->data + start * unit_size,
            (size_t)have * unit_size);
    for (int i = 0; i < padding; i++) {
        if (out->wide)
            ((uint16_t *)out->data)[start + i] = ' ';
        else
            ((char *)out->data)[start + i] = ' ';
    }
    out->length += padding;
}

// ---------------- printf ----------------
#define OPT_LEGACY_WIDE 4   // _CRT_INTERNAL_PRINTF_LEGACY_WIDE_SPECIFIERS: in wide functions %s/%c are wide
// ANSI_STRING / UNICODE_STRING (%Z): { u16 Length (bytes) +0, u16 MaximumLength +2, ptr Buffer +8 }
#define COUNTED_STRING_LENGTH 0
#define COUNTED_STRING_BUFFER 8
// The format string being read: bytes, or UTF-16 units in the wide functions.
typedef struct {
    int wide;
    const void *text;
    size_t at;   // the unit to read next
} Format;

// The unit `ahead` units after the one to read next.
static uint32_t format_peek(const Format *format, size_t ahead) {
    if (format->wide)
        return ((const uint16_t *)format->text)[format->at + ahead];
    return ((const uint8_t *)format->text)[format->at + ahead];
}

// One conversion specification, "%[flags][width][.precision][size]conversion".
typedef struct {
    char flags[8];   // the flag characters, as the host's snprintf takes them
    int left;   // '-': the field is left-justified
    int width;   // -1: none given
    int precision;   // -1: none given
    int size;   // bytes of an integer argument: 1 char, 2 short, 4 int/long, 8 long long / pointer-sized
    int size_wide;   // l or w: a wide character or string
    int size_narrow;   // h: a narrow one
    uint32_t conversion;
} Conversion;

// The next argument of the guest's va_list: each takes 8 bytes.
static uint64_t next_argument(uint64_t *arguments) {
    *arguments += 8;
    return rd64(*arguments - 8);
}

static void parse_flags(Format *format, Conversion *conversion) {
    int count = 0;
    for (;;) {
        uint32_t flag = format_peek(format, 0);
        if (flag != '-' && flag != '+' && flag != ' ' && flag != '#' && flag != '0')
            break;
        if (flag == '-')
            conversion->left = 1;
        if (count < 6)
            conversion->flags[count++] = (char)flag;
        format->at++;
    }
    conversion->flags[count] = 0;
}

static int is_digit(uint32_t unit) {
    return unit >= '0' && unit <= '9';
}

// The width and the precision: digits, or '*' to take it from the arguments. A negative width from the arguments
// is a left-justified field; a negative precision from them is no precision.
static void parse_width_and_precision(Format *format, Conversion *conversion, uint64_t *arguments) {
    conversion->width = -1;
    conversion->precision = -1;
    if (format_peek(format, 0) == '*') {
        conversion->width = (int)(uint32_t)next_argument(arguments);
        format->at++;
        if (conversion->width < 0) {
            conversion->left = 1;
            conversion->width = -conversion->width;
        }
    } else {
        while (is_digit(format_peek(format, 0))) {
            int so_far = conversion->width < 0 ? 0 : conversion->width;
            conversion->width = so_far * 10 + (int)(format_peek(format, 0) - '0');
            format->at++;
        }
    }
    if (format_peek(format, 0) != '.')
        return;
    format->at++;
    conversion->precision = 0;
    if (format_peek(format, 0) == '*') {
        conversion->precision = (int)(uint32_t)next_argument(arguments);
        format->at++;
        if (conversion->precision < 0)
            conversion->precision = -1;
        return;
    }
    while (is_digit(format_peek(format, 0))) {
        conversion->precision = conversion->precision * 10 + (int)(format_peek(format, 0) - '0');
        format->at++;
    }
}

// The size prefixes: hh h l ll w L j z t I I32 I64, any number of them (the last one of a kind wins).
static void parse_size(Format *format, Conversion *conversion) {
    conversion->size = 4;
    conversion->size_wide = 0;
    conversion->size_narrow = 0;
    for (;;) {
        uint32_t prefix = format_peek(format, 0);
        if (prefix == 'h') {
            if (format_peek(format, 1) == 'h') {
                conversion->size = 1;
                format->at += 2;
            } else {
                conversion->size = 2;
                conversion->size_narrow = 1;
                format->at++;
            }
        } else if (prefix == 'l') {
            if (format_peek(format, 1) == 'l') {
                conversion->size = 8;
                format->at += 2;
            } else {
                conversion->size = 4;
                conversion->size_wide = 1;
                format->at++;
            }
        } else if (prefix == 'w') {
            conversion->size_wide = 1;
            format->at++;
        } else if (prefix == 'L') {
            conversion->size = 8;
            format->at++;
        } else if (prefix == 'j' || prefix == 'z' || prefix == 't') {
            conversion->size = 8;
            format->at++;
        } else if (prefix == 'I') {
            if (format_peek(format, 1) == '6' && format_peek(format, 2) == '4') {
                conversion->size = 8;
                format->at += 3;
            } else if (format_peek(format, 1) == '3' && format_peek(format, 2) == '2') {
                conversion->size = 4;
                format->at += 3;
            } else {
                conversion->size = 8;
                format->at++;
            }
        } else {
            break;
        }
    }
}

// The conversion as a format for the host's snprintf: its flags, width and precision, then `host_conversion`
// (the conversion character, with the host's size prefix before it).
static void host_format(char *host, size_t host_size, const Conversion *conversion, const char *host_conversion) {
    char width[24] = "";
    char precision[24] = "";
    if (conversion->width >= 0)
        snprintf(width, sizeof width, "%d", conversion->width);
    if (conversion->precision >= 0)
        snprintf(precision, sizeof precision, ".%d", conversion->precision);
    snprintf(host, host_size, "%%%s%s%s%s", conversion->flags, width, precision, host_conversion);
}

// %d %i %u %o %x %X: the argument narrowed to its size, then formatted by the host as a long long.
static void format_integer(Out *out, const Conversion *conversion, uint64_t value) {
    int is_signed = conversion->conversion == 'd' || conversion->conversion == 'i';
    if (conversion->size == 1)
        value = is_signed ? (uint64_t)(int64_t)(int8_t)value : (uint8_t)value;
    else if (conversion->size == 2)
        value = is_signed ? (uint64_t)(int64_t)(int16_t)value : (uint16_t)value;
    else if (conversion->size == 4)
        value = is_signed ? (uint64_t)(int64_t)(int32_t)value : (uint32_t)value;
    char host_conversion[4] = { 'l', 'l', (char)conversion->conversion, 0 };
    char host[48];
    host_format(host, sizeof host, conversion, host_conversion);
    char text[160];
    int length = snprintf(text, sizeof text, host, value);
    out_narrow(out, text, length < (int)sizeof text ? (size_t)length : sizeof text - 1);
}

// %e %E %f %F %g %G %a %A: the argument's bits are a double.
static void format_float(Out *out, const Conversion *conversion, uint64_t bits) {
    double value;
    memcpy(&value, &bits, 8);
    char host_conversion[2] = { (char)conversion->conversion, 0 };
    char host[48];
    host_format(host, sizeof host, conversion, host_conversion);
    int length = snprintf(NULL, 0, host, value);
    char *text = malloc((size_t)length + 1);
    snprintf(text, (size_t)length + 1, host, value);
    out_narrow(out, text, (size_t)length);
    free(text);
}

// %p, Microsoft's: 16 uppercase hex digits, no 0x
static void format_pointer(Out *out, const Conversion *conversion, uint64_t pointer) {
    char text[24];
    snprintf(text, sizeof text, "%016llX", (unsigned long long)pointer);
    size_t field_start = out->length;
    out_narrow(out, text, 16);
    out_pad(out, field_start, conversion->width, conversion->left);
}

// Whether a %c or %s argument (lower case `plain`, upper case `other`) is wide. Without a size prefix, the plain
// one is the function's own kind and the other one the opposite; in the wide functions that needs
// OPT_LEGACY_WIDE, or it is the other way round.
static int argument_is_wide(const Conversion *conversion, int wide, uint64_t options, char plain, char other) {
    if (conversion->size_wide)
        return 1;
    if (conversion->size_narrow)
        return 0;
    if (!wide)
        return conversion->conversion == (uint32_t)other;
    if (options & OPT_LEGACY_WIDE)
        return conversion->conversion == (uint32_t)plain;
    return conversion->conversion == (uint32_t)other;
}

// %c %C
static void format_character(Out *out, const Conversion *conversion, uint64_t options, uint64_t value) {
    int is_wide = argument_is_wide(conversion, out->wide, options, 'c', 'C');
    size_t field_start = out->length;
    if (is_wide) {
        uint16_t unit = (uint16_t)value;
        out_wide(out, &unit, 1);
    } else {
        char byte = (char)value;
        if (out->wide)
            out_unit(out, (uint8_t)byte);
        else
            out_narrow(out, &byte, 1);
    }
    out_pad(out, field_start, conversion->width, conversion->left);
}

// %s %S, at most `precision` characters of it, and %Z: an ANSI_STRING or UNICODE_STRING, which has its length.
static void format_string(Out *out, const Conversion *conversion, uint64_t options, uint64_t string) {
    int is_wide = argument_is_wide(conversion, out->wide, options, 's', 'S');
    int precision = conversion->precision;
    size_t field_start = out->length;
    if (conversion->conversion == 'Z' && string) {
        uint16_t byte_length = rd16(string + COUNTED_STRING_LENGTH);
        uint64_t buffer = rd64(string + COUNTED_STRING_BUFFER);
        if (is_wide)
            out_wide(out, PTR(buffer), byte_length / 2);
        else
            out_narrow(out, PTR(buffer), byte_length);
    } else if (!string) {
        out_narrow(out, "(null)", 6);
    } else if (is_wide) {
        const uint16_t *units = PTR(string);
        size_t length = 0;
        while ((precision < 0 || (int)length < precision) && units[length])
            length++;
        out_wide(out, units, length);
    } else {
        const char *text = PTR(string);
        size_t length = precision < 0 ? strlen(text) : strnlen(text, (size_t)precision);
        out_narrow(out, text, length);
    }
    out_pad(out, field_start, conversion->width, conversion->left);
}

// %n: the number of units written so far, stored through the argument in the conversion's size.
static void store_count(const Out *out, const Conversion *conversion, uint64_t pointer) {
    if (!pointer)
        return;
    if (conversion->size == 8)
        wr64(pointer, out->length);
    else if (conversion->size == 2)
        wr16(pointer, (uint16_t)out->length);
    else if (conversion->size == 1)
        wr8(pointer, (uint8_t)out->length);
    else
        wr32(pointer, (uint32_t)out->length);
}

// Writes one conversion, taking its argument (if it has one) from the guest's va_list.
static void format_conversion(Out *out, const Conversion *conversion, uint64_t options, uint64_t *arguments) {
    switch (conversion->conversion) {
    case 'd':
    case 'i':
    case 'u':
    case 'o':
    case 'x':
    case 'X':
        format_integer(out, conversion, next_argument(arguments));
        break;
    case 'e':
    case 'E':
    case 'f':
    case 'F':
    case 'g':
    case 'G':
    case 'a':
    case 'A':
        format_float(out, conversion, next_argument(arguments));
        break;
    case 'p':
        format_pointer(out, conversion, next_argument(arguments));
        break;
    case 'c':
    case 'C':
        format_character(out, conversion, options, next_argument(arguments));
        break;
    case 's':
    case 'S':
    case 'Z':
        format_string(out, conversion, options, next_argument(arguments));
        break;
    case 'n':
        store_count(out, conversion, next_argument(arguments));
        break;
    case '%':
        out_unit(out, '%');
        break;
    default:   // not a conversion: written as it stands
        out_unit(out, '%');
        out_unit(out, conversion->conversion);
        break;
    }
}

// Formats `format_text` with the guest's va_list at `arguments`, in Microsoft's printf dialect. Returns the text
// (malloc'd, terminated; UTF-16 when `wide`) and its length in units.
void *ucrt_format(int wide, uint64_t options, const void *format_text, uint64_t arguments, size_t *length) {
    Out out = { wide, 0, 0, NULL };
    Format format = { wide, format_text, 0 };
    out_room(&out, 0);
    for (;;) {
        uint32_t unit = format_peek(&format, 0);
        if (!unit)
            break;
        format.at++;
        if (unit != '%') {
            out_unit(&out, unit);
            continue;
        }
        Conversion conversion = { 0 };
        parse_flags(&format, &conversion);
        parse_width_and_precision(&format, &conversion, &arguments);
        parse_size(&format, &conversion);
        conversion.conversion = format_peek(&format, 0);
        if (!conversion.conversion)   // the format ends inside a conversion
            break;
        format.at++;
        format_conversion(&out, &conversion, options, &arguments);
    }
    out_room(&out, 0);
    if (out.wide)
        ((uint16_t *)out.data)[out.length] = 0;
    else
        ((char *)out.data)[out.length] = 0;
    *length = out.length;
    return out.data;
}

// The sprintf family. options bit 1 (_CRT_INTERNAL_PRINTF_STANDARD_SNPRINTF_BEHAVIOR): C99 snprintf (truncate,
// return the full length); otherwise Microsoft's _vsnprintf (-1 when it doesn't fit, no null when it exactly fits).
static int64_t put_sprintf(int wide, uint64_t options, uint64_t buffer, size_t count, const void *source,
                           size_t length) {
    size_t unit_size = wide ? 2 : 1;
    if (!buffer)
        return (int64_t)length;
    if (options & 2) {
        if (count) {
            size_t copied = length < count - 1 ? length : count - 1;
            memcpy(PTR(buffer), source, copied * unit_size);
            memset((char *)PTR(buffer) + copied * unit_size, 0, unit_size);
        }
        return (int64_t)length;
    }
    if (length < count) {
        memcpy(PTR(buffer), source, (length + 1) * unit_size);
        return (int64_t)length;
    }
    memcpy(PTR(buffer), source, count * unit_size);
    if (length == count && !(options & 1))
        return (int64_t)length;
    if (count && (options & 1))
        memset((char *)PTR(buffer) + (count - 1) * unit_size, 0, unit_size);
    return -1;
}
// __stdio_common_vsprintf(options, buffer, count, format, locale, va)
API(stdio, __stdio_common_vsprintf) {
    size_t length;
    void *text = ucrt_format(0, A0, PTR(A3), AN(5), &length);
    RET((uint64_t)put_sprintf(0, A0, A1, A2, text, length));
    free(text);
}
API(stdio, __stdio_common_vswprintf) {
    size_t length;
    void *text = ucrt_format(1, A0, PTR(A3), AN(5), &length);
    RET((uint64_t)put_sprintf(1, A0, A1, A2, text, length));
    free(text);
}
// __stdio_common_vsprintf_s(options, buffer, count, format, locale, va): the whole result or an error
static int64_t put_sprintf_s(int wide, uint64_t buffer, size_t count, const void *source, size_t length) {
    size_t unit_size = wide ? 2 : 1;
    if (!buffer || !count) {
        ucrt_set_errno(22);
        return -1;
    }
    if (length >= count) {
        memset(PTR(buffer), 0, unit_size);
        ucrt_set_errno(34);
        return -1;
    }
    memcpy(PTR(buffer), source, (length + 1) * unit_size);
    return (int64_t)length;
}
API(stdio, __stdio_common_vsprintf_s) {
    size_t length;
    void *text = ucrt_format(0, A0, PTR(A3), AN(5), &length);
    RET((uint64_t)put_sprintf_s(0, A1, A2, text, length));
    free(text);
}
API(stdio, __stdio_common_vswprintf_s) {
    size_t length;
    void *text = ucrt_format(1, A0, PTR(A3), AN(5), &length);
    RET((uint64_t)put_sprintf_s(1, A1, A2, text, length));
    free(text);
}
// __stdio_common_vsnprintf_s(options, buffer, bufcount, maxcount, format, locale, va)
static int64_t put_snprintf_s(int wide, uint64_t buffer, size_t capacity, size_t max_count, const void *source,
                              size_t length) {
    size_t unit_size = wide ? 2 : 1;
    if (!buffer || !capacity) {
        ucrt_set_errno(22);
        return -1;
    }
    size_t limit = max_count == TRUNCATE ? capacity - 1 : (max_count < capacity ? max_count : capacity - 1);
    if (length <= limit) {
        memcpy(PTR(buffer), source, (length + 1) * unit_size);
        return (int64_t)length;
    }
    if (max_count == TRUNCATE || max_count < capacity) {
        memcpy(PTR(buffer), source, limit * unit_size);
        memset((char *)PTR(buffer) + limit * unit_size, 0, unit_size);
        return -1;
    }
    memset(PTR(buffer), 0, unit_size);
    ucrt_set_errno(34);
    return -1;
}
API(stdio, __stdio_common_vsnprintf_s) {
    size_t length;
    void *text = ucrt_format(0, A0, PTR(AN(4)), AN(6), &length);
    RET((uint64_t)put_snprintf_s(0, A1, A2, A3, text, length));
    free(text);
}
API(stdio, __stdio_common_vsnwprintf_s) {
    size_t length;
    void *text = ucrt_format(1, A0, PTR(AN(4)), AN(6), &length);
    RET((uint64_t)put_snprintf_s(1, A1, A2, A3, text, length));
    free(text);
}

// ---------------- FILE streams ----------------
#define GFILE_MAGIC 0x454C4946u   // "FILE"
typedef struct {
    uint64_t placeholder;
    uint32_t magic;
    int fd;
    FILE *host_file;
    int text;   // text mode: fgets drops the CR of a CR LF
    int std;   // 1 stdin, 2 stdout, 3 stderr; 0 for a file the game opened
} GFile;
static GFile g_std[3] = { { 0, GFILE_MAGIC, 0, NULL, 1, 1 },
                          { 0, GFILE_MAGIC, 1, NULL, 1, 2 },
                          { 0, GFILE_MAGIC, 2, NULL, 1, 3 } };
static GFile *gfile_of(uint64_t address) {
    GFile *gfile = PTR(address);
    if (!gfile || gfile->magic != GFILE_MAGIC) {
        ucrt_set_errno(22);
        return NULL;
    }
    if (gfile->std == 1 && !gfile->host_file)
        gfile->host_file = stdin;
    return gfile;
}
// stdout / stderr: into the log, a line at a time
static void std_write(GFile *gfile, const char *text, size_t length) {
    (void)gfile;
    if (length)
        rt_log("%.*s", (int)length, text);
}
API(stdio, __acrt_iob_func) {
    RET(A0 < 3 ? G(&g_std[A0]) : 0);
}
// a Microsoft fopen mode ("rb", "wt", "a+, ccs=UTF-8", "rN"...) as a host one
static void host_mode(const char *mode, char *out, int *text) {
    int length = 0;
    *text = 1;
    for (; *mode && *mode != ','; mode++) {
        if (strchr("rwa+", *mode)) {
            out[length++] = *mode;
        } else if (*mode == 'b') {
            *text = 0;
        } else if (*mode == 'x' && length < 6) {
            out[length++] = 'x';
        }
    }
    out[length++] = 0;
}
static uint64_t open_file(const char *windows_path, const char *mode) {
    char fopen_mode[8];
    int text;
    host_mode(mode, fopen_mode, &text);
    char *host_path = rt_host_path(windows_path);
    if (!host_path) {
        ucrt_set_errno(2);
        return 0;
    }
    FILE *stream = fopen(host_path, fopen_mode);
    free(host_path);
    if (!stream) {
        ucrt_set_errno(ucrt_errno_from_host(errno));
        return 0;
    }
    GFile *gfile = calloc(1, sizeof *gfile);
    gfile->magic = GFILE_MAGIC;
    gfile->host_file = stream;
    gfile->fd = fileno(stream);
    gfile->text = text;
    return G(gfile);
}
API(stdio, fopen) {
    RET(open_file(PTR(A0), PTR(A1)));
}
API(stdio, _fsopen) {
    RET(open_file(PTR(A0), PTR(A1)));
}
API(stdio, fopen_s) {   // fopen_s(*file, name, mode)
    uint64_t file = open_file(PTR(A1), PTR(A2));
    if (A0)
        wr64(A0, file);
    RET(file ? 0 : 2);
}
// msvcp140's std::_Fiopen(name, ios_base mode, protection): how std::filebuf opens a file, mapping the open mode
// to an fopen mode as Microsoft's table does. _Nocreate opens for reading too, so a missing file fails; _Noreplace
// fails if the file is there; ate seeks to the end. Returns the FILE, or 0.
enum {
    IOS_IN = 0x01,
    IOS_OUT = 0x02,
    IOS_ATE = 0x04,
    IOS_APP = 0x08,
    IOS_TRUNC = 0x10,
    IOS_BINARY = 0x20,
    IOS_NOCREATE = 0x40,
    IOS_NOREPLACE = 0x80
};
static const char *fiopen_mode(uint32_t open_mode) {
    switch (open_mode) {
    case IOS_IN:
        return "r";
    case IOS_OUT:
    case IOS_OUT | IOS_TRUNC:
        return "w";
    case IOS_OUT | IOS_APP:
        return "a";
    case IOS_IN | IOS_OUT:
        return "r+";
    case IOS_IN | IOS_OUT | IOS_TRUNC:
        return "w+";
    case IOS_IN | IOS_OUT | IOS_APP:
        return "a+";
    default:
        return NULL;
    }
}
void I_msvcp140_dll___Fiopen_std__YAPEAU_iobuf__PEBDHH_Z(CPU *c) {
    const char *name = PTR(A0);
    uint32_t mode = (uint32_t)A1;
    uint32_t open_mode = mode;
    if (open_mode & IOS_NOCREATE)
        open_mode |= IOS_IN;
    if (open_mode & IOS_APP)
        open_mode |= IOS_OUT;
    open_mode &= ~(uint32_t)(IOS_ATE | IOS_BINARY | IOS_NOCREATE | IOS_NOREPLACE);
    const char *fopen_mode = fiopen_mode(open_mode);
    if (!fopen_mode) {
        RET(0);
        return;
    }
    if (mode & IOS_NOREPLACE) {
        uint64_t existing = open_file(name, "r");
        if (existing) {
            GFile *gfile = PTR(existing);
            fclose(gfile->host_file);
            free(gfile);
            RET(0);
            return;
        }
    }
    char full_mode[8];
    snprintf(full_mode, sizeof full_mode, "%s%s", fopen_mode, (mode & IOS_BINARY) ? "b" : "");
    uint64_t file = open_file(name, full_mode);
    if (file && (mode & IOS_ATE)) {
        GFile *gfile = PTR(file);
        if (fseeko(gfile->host_file, 0, SEEK_END) != 0) {
            fclose(gfile->host_file);
            free(gfile);
            file = 0;
        }
    }
    RET(file);
}
static uint64_t open_wfile(uint64_t name, uint64_t mode) {
    char *name_utf8 = w16_to_utf8(PTR(name));
    char *mode_utf8 = w16_to_utf8(PTR(mode));
    uint64_t file = open_file(name_utf8, mode_utf8);
    free(name_utf8);
    free(mode_utf8);
    return file;
}
API(stdio, _wfopen) {
    RET(open_wfile(A0, A1));
}
API(stdio, _wfsopen) {
    RET(open_wfile(A0, A1));
}
API(stdio, _wfopen_s) {
    uint64_t file = open_wfile(A1, A2);
    if (A0)
        wr64(A0, file);
    RET(file ? 0 : 2);
}
API(stdio, _fdopen) {
    char fopen_mode[8];
    int text;
    host_mode(PTR(A1), fopen_mode, &text);
    FILE *stream = fdopen((int)A0, fopen_mode);
    if (!stream) {
        ucrt_set_errno(ucrt_errno_from_host(errno));
        RET(0);
        return;
    }
    GFile *gfile = calloc(1, sizeof *gfile);
    gfile->magic = GFILE_MAGIC;
    gfile->host_file = stream;
    gfile->fd = (int)A0;
    gfile->text = text;
    RET(G(gfile));
}
API(stdio, fclose) {
    GFile *gfile = gfile_of(A0);
    if (!gfile) {
        RET((uint64_t)-1);
        return;
    }
    if (gfile->std) {
        RET(0);
        return;
    }
    int result = fclose(gfile->host_file);
    gfile->magic = 0;
    free(gfile);
    RET((uint64_t)(int64_t)(result ? -1 : 0));
}
API(stdio, fread) {   // fread(buffer, size, count, file)
    GFile *gfile = gfile_of(A3);
    if (!gfile || !gfile->host_file) {
        RET(0);
        return;
    }
    RET(fread(PTR(A0), A1, A2, gfile->host_file));
}
API(stdio, fwrite) {
    GFile *gfile = gfile_of(A3);
    if (!gfile) {
        RET(0);
        return;
    }
    if (gfile->std > 1) {
        std_write(gfile, PTR(A0), A1 * A2);
        RET(A2);
        return;
    }
    RET(fwrite(PTR(A0), A1, A2, gfile->host_file));
}
API(stdio, fseek) {   // fseek(file, long offset (32 bits), origin)
    GFile *gfile = gfile_of(A0);
    if (!gfile || !gfile->host_file) {
        RET((uint64_t)-1);
        return;
    }
    RET((uint64_t)(int64_t)fseeko(gfile->host_file, (off_t)(int32_t)A1, (int)A2));
}
API(stdio, _fseeki64) {
    GFile *gfile = gfile_of(A0);
    if (!gfile || !gfile->host_file) {
        RET((uint64_t)-1);
        return;
    }
    RET((uint64_t)(int64_t)fseeko(gfile->host_file, (off_t)A1, (int)A2));
}
API(stdio, ftell) {
    GFile *gfile = gfile_of(A0);
    if (!gfile || !gfile->host_file) {
        RET((uint64_t)-1);
        return;
    }
    off_t position = ftello(gfile->host_file);
    RET((uint32_t)(position > INT32_MAX ? -1 : (int32_t)position));
}
API(stdio, _ftelli64) {
    GFile *gfile = gfile_of(A0);
    RET(gfile && gfile->host_file ? (uint64_t)ftello(gfile->host_file) : (uint64_t)-1);
}
// fgets in text mode turns the CR of a CR LF line ending into nothing, as Windows' text streams do
API(stdio, fgets) {
    GFile *gfile = gfile_of(A2);
    if (!gfile || !gfile->host_file || (int)A1 <= 0) {
        RET(0);
        return;
    }
    char *line = fgets(PTR(A0), (int)A1, gfile->host_file);
    if (line && gfile->text) {
        size_t length = strlen(line);
        if (length >= 2 && line[length - 2] == '\r' && line[length - 1] == '\n') {
            line[length - 2] = '\n';
            line[length - 1] = 0;
        }
    }
    RET(G(line));
}
API(stdio, fgetc) {
    GFile *gfile = gfile_of(A0);
    RET((uint32_t)(gfile && gfile->host_file ? fgetc(gfile->host_file) : -1));
}
API(stdio, getc) {
    GFile *gfile = gfile_of(A0);
    RET((uint32_t)(gfile && gfile->host_file ? getc(gfile->host_file) : -1));
}
API(stdio, ungetc) {
    GFile *gfile = gfile_of(A1);
    RET((uint32_t)(gfile && gfile->host_file ? ungetc((int)A0, gfile->host_file) : -1));
}
API(stdio, fputc) {
    GFile *gfile = gfile_of(A1);
    if (!gfile) {
        RET((uint32_t)-1);
        return;
    }
    char ch = (char)A0;
    if (gfile->std > 1)
        std_write(gfile, &ch, 1);
    else
        fputc(ch, gfile->host_file);
    RET((uint8_t)ch);
}
API(stdio, fputs) {
    GFile *gfile = gfile_of(A1);
    if (!gfile) {
        RET((uint32_t)-1);
        return;
    }
    const char *text = PTR(A0);
    if (gfile->std > 1) {
        std_write(gfile, text, strlen(text));
    } else if (fputs(text, gfile->host_file) < 0) {
        RET((uint32_t)-1);
        return;
    }
    RET(0);
}
API(stdio, puts) {
    const char *text = PTR(A0);
    rt_log("%s\n", text);
    RET(0);
}
API(stdio, fflush) {
    if (!A0) {
        fflush(NULL);
        RET(0);
        return;
    }
    GFile *gfile = gfile_of(A0);
    RET(gfile && gfile->host_file && !gfile->std ? (uint64_t)(int64_t)fflush(gfile->host_file) : 0);
}
API(stdio, feof) {
    GFile *gfile = gfile_of(A0);
    RET(gfile && gfile->host_file ? (feof(gfile->host_file) ? 0x10 : 0) : 0);
}
API(stdio, ferror) {
    GFile *gfile = gfile_of(A0);
    RET(gfile && gfile->host_file ? (ferror(gfile->host_file) ? 0x20 : 0) : 0);
}
API(stdio, clearerr) {
    GFile *gfile = gfile_of(A0);
    if (gfile && gfile->host_file)
        clearerr(gfile->host_file);
}
API(stdio, rewind) {
    GFile *gfile = gfile_of(A0);
    if (gfile && gfile->host_file)
        rewind(gfile->host_file);
}
// setvbuf(file, buffer, mode, size): Microsoft's modes are _IOFBF 0, _IOLBF 0x40, _IONBF 4
API(stdio, setvbuf) {
    GFile *gfile = gfile_of(A0);
    if (!gfile || !gfile->host_file || gfile->std) {
        RET(0);
        return;
    }
    int host_mode = (int)A2 == 4 ? _IONBF : (int)A2 == 0x40 ? _IOLBF : _IOFBF;
    RET((uint64_t)(int64_t)setvbuf(gfile->host_file, NULL, host_mode, A3 ? A3 : BUFSIZ));
}
API(stdio, _fileno) {
    GFile *gfile = gfile_of(A0);
    RET((uint32_t)(gfile ? gfile->fd : -1));
}
// __stdio_common_vfprintf(options, file, format, locale, va)
static int64_t vfprintf_to(uint64_t file, int wide, uint64_t options, const void *format, uint64_t arguments) {
    GFile *gfile = gfile_of(file);
    if (!gfile)
        return -1;
    size_t length;
    void *text = ucrt_format(wide, options, format, arguments, &length);
    char *utf8 = wide ? w16_to_utf8(text) : text;
    size_t utf8_length = wide ? strlen(utf8) : length;
    if (gfile->std > 1)
        std_write(gfile, utf8, utf8_length);
    else if (gfile->host_file)
        fwrite(utf8, 1, utf8_length, gfile->host_file);
    if (wide)
        free(utf8);
    free(text);
    return (int64_t)length;
}
API(stdio, __stdio_common_vfprintf) {
    RET((uint64_t)vfprintf_to(A1, 0, A0, PTR(A2), AN(4)));
}
API(stdio, __stdio_common_vfprintf_s) {
    RET((uint64_t)vfprintf_to(A1, 0, A0, PTR(A2), AN(4)));
}
API(stdio, __stdio_common_vfwprintf) {
    RET((uint64_t)vfprintf_to(A1, 1, A0, PTR(A2), AN(4)));
}

// ---------------- scanf ----------------
// Over UTF-8 bytes or UTF-16 units.
// _CRT_INTERNAL_SCANF_SECURECRT: %s, %c and %[ take a buffer size (an unsigned int, in units) after the pointer
#define OPT_SECURE_SCANF 1

// The text being scanned.
typedef struct {
    int wide;
    const uint8_t *bytes;
    const uint16_t *units;
    size_t at;   // the unit to read next
    size_t length;
} In;

// The next unit of the input, or -1 at its end.
static int in_peek(In *in) {
    if (in->at >= in->length)
        return -1;
    return in->wide ? in->units[in->at] : in->bytes[in->at];
}
static int is_ws(int ch) {
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\v' || ch == '\f';
}
static void skip_whitespace(In *in) {
    while (is_ws(in_peek(in)))
        in->at++;
}

#define SCAN_SIZE_LONG 9   // the 'l' prefix: an integer is a long (4 bytes), a floating-point number a double

// One conversion specification, "%[*][width][size]conversion".
typedef struct {
    int suppress;   // '*': the field is read, and not stored
    int width;   // the most units to read; -1: none given
    int size;   // bytes of a number's target: 1, 2, 4, 8, or SCAN_SIZE_LONG
    int wide_target;   // the target of %s %c %[ takes UTF-16 units
    int conversion;
} ScanConversion;

// A scan in progress.
typedef struct {
    In in;
    uint64_t options;
    uint64_t arguments;   // the guest's va_list
    int64_t assigned;   // fields stored so far
    int any;   // a field was read, stored or not
} Scan;

static void parse_scan_size(Format *format, ScanConversion *conversion) {
    for (;;) {
        uint32_t prefix = format_peek(format, 0);
        if (prefix == 'h') {
            if (format_peek(format, 1) == 'h') {
                conversion->size = 1;
                format->at += 2;
            } else {
                conversion->size = 2;
                conversion->wide_target = 0;
                format->at++;
            }
        } else if (prefix == 'l') {
            if (format_peek(format, 1) == 'l') {
                conversion->size = 8;
                format->at += 2;
            } else {
                conversion->size = SCAN_SIZE_LONG;
                conversion->wide_target = 1;
                format->at++;
            }
        } else if (prefix == 'w') {
            conversion->wide_target = 1;
            format->at++;
        } else if (prefix == 'L' || prefix == 'j' || prefix == 'z' || prefix == 't') {
            conversion->size = 8;
            format->at++;
        } else if (prefix == 'I') {
            if (format_peek(format, 1) == '6' && format_peek(format, 2) == '4') {
                conversion->size = 8;
                format->at += 3;
            } else if (format_peek(format, 1) == '3' && format_peek(format, 2) == '2') {
                conversion->size = 4;
                format->at += 3;
            } else {
                conversion->size = 8;
                format->at++;
            }
        } else {
            break;
        }
    }
}

// Reads what follows a '%' in the format, up to and including the conversion character.
static void parse_scan_conversion(Format *format, ScanConversion *conversion) {
    conversion->suppress = 0;
    conversion->width = -1;
    conversion->size = 4;
    conversion->wide_target = format->wide;
    if (format_peek(format, 0) == '*') {
        conversion->suppress = 1;
        format->at++;
    }
    while (is_digit(format_peek(format, 0))) {
        int so_far = conversion->width < 0 ? 0 : conversion->width;
        conversion->width = so_far * 10 + (int)format_peek(format, 0) - '0';
        format->at++;
    }
    parse_scan_size(format, conversion);
    conversion->conversion = (int)format_peek(format, 0);
    format->at++;
}

// Copies the input's next run of ASCII characters that aren't whitespace, at most `limit` of them, to `text` for
// strtoll or strtod. Returns how many.
static int read_number_text(In *in, char *text, int limit) {
    int length = 0;
    while (length < limit) {
        int ch = in_peek(in);
        if (ch < 0 || ch > 127 || is_ws(ch))
            break;
        text[length++] = (char)ch;
        in->at++;
    }
    text[length] = 0;
    return length;
}

// %d %i %u %o %x %X %p. Returns 0 when the input has no number here: the scan ends.
static int scan_integer(Scan *scan, const ScanConversion *conversion) {
    int kind = conversion->conversion;
    int width = conversion->width;
    char text[80];
    int length = read_number_text(&scan->in, text, width > 0 && width < 79 ? width : 79);
    int base = kind == 'i' ? 0 : kind == 'o' ? 8 : (kind == 'x' || kind == 'X' || kind == 'p') ? 16 : 10;
    char *end;
    unsigned long long value =
        (kind == 'd' || kind == 'i') ? (unsigned long long)strtoll(text, &end, base) : strtoull(text, &end, base);
    scan->in.at -= (size_t)(length - (end - text));   // give back what the number didn't use
    if (end == text)
        return 0;
    scan->any = 1;
    if (conversion->suppress)
        return 1;
    uint64_t target = next_argument(&scan->arguments);
    int size = kind == 'p' ? 8 : conversion->size == SCAN_SIZE_LONG ? 4 : conversion->size;
    if (size == 1)
        wr8(target, (uint8_t)value);
    else if (size == 2)
        wr16(target, (uint16_t)value);
    else if (size == 8)
        wr64(target, value);
    else
        wr32(target, (uint32_t)value);
    scan->assigned++;
    return 1;
}

// %e %E %f %F %g %G %a %A: a float, or a double with 'l' or an 8-byte size. Returns 0 when the input has no
// number here.
static int scan_float(Scan *scan, const ScanConversion *conversion) {
    int width = conversion->width;
    char text[128];
    int length = read_number_text(&scan->in, text, width > 0 && width < 127 ? width : 127);
    char *end;
    double value = strtod(text, &end);
    scan->in.at -= (size_t)(length - (end - text));
    if (end == text)
        return 0;
    scan->any = 1;
    if (conversion->suppress)
        return 1;
    uint64_t target = next_argument(&scan->arguments);
    if (conversion->size == SCAN_SIZE_LONG || conversion->size == 8) {
        memcpy(PTR(target), &value, 8);
    } else {
        float single = (float)value;
        memcpy(PTR(target), &single, 4);
    }
    scan->assigned++;
    return 1;
}

// The set of a %[ conversion: one bit for each UTF-16 unit.
typedef struct {
    uint8_t bits[65536 / 8];
    int negated;   // "[^...]": the units not listed
} ScanSet;

static void scan_set_add(ScanSet *set, int unit) {
    set->bits[unit / 8] |= 1 << (unit % 8);
}

static int scan_set_has(const ScanSet *set, int unit) {
    return ((set->bits[unit / 8] >> (unit % 8)) & 1) != set->negated;
}

// Reads a set from the format, after its '[': "^" first negates it, a "]" first is a member, "a-z" is a range.
static void parse_scan_set(Format *format, ScanSet *set) {
    memset(set->bits, 0, sizeof set->bits);
    if (format_peek(format, 0) == '^') {
        set->negated = 1;
        format->at++;
    }
    if (format_peek(format, 0) == ']') {
        scan_set_add(set, ']');
        format->at++;
    }
    while (format_peek(format, 0) && format_peek(format, 0) != ']') {
        int first = (int)format_peek(format, 0);
        if (format_peek(format, 1) == '-' && format_peek(format, 2) && format_peek(format, 2) != ']') {
            int last = (int)format_peek(format, 2);
            for (int unit = first; unit <= last; unit++)
                scan_set_add(set, unit);
            format->at += 3;
        } else {
            scan_set_add(set, first);
            format->at++;
        }
    }
    if (format_peek(format, 0) == ']')
        format->at++;
}

static void store_text_unit(uint64_t target, size_t index, int wide_target, int unit) {
    if (wide_target)
        wr16(target + 2 * index, (uint16_t)unit);
    else
        wr8(target + index, (uint8_t)unit);
}

// %s %S (up to whitespace), %c %C (exactly the width, 1 without one; no terminator) and %[ (units of the set).
// Returns 0 when nothing was read, or the target's buffer is too small (it is left empty): the scan ends.
static int scan_text(Scan *scan, Format *format, const ScanConversion *conversion) {
    int kind = conversion->conversion;
    int is_characters = kind == 'c' || kind == 'C';
    int is_string = kind == 's' || kind == 'S';
    ScanSet set;
    set.negated = 0;
    if (kind == '[')
        parse_scan_set(format, &set);
    uint64_t target = conversion->suppress ? 0 : next_argument(&scan->arguments);
    uint64_t capacity = (uint64_t)-1;
    if (!conversion->suppress && (scan->options & OPT_SECURE_SCANF))
        capacity = (uint32_t)next_argument(&scan->arguments);
    int limit = conversion->width > 0 ? conversion->width : is_characters ? 1 : 0x7FFFFFFF;
    size_t count = 0;
    while ((int)count < limit) {
        int ch = in_peek(&scan->in);
        if (ch < 0)
            break;
        if (is_string && is_ws(ch))
            break;
        if (kind == '[' && !scan_set_has(&set, ch))
            break;
        if (target) {
            if (count + (is_characters ? 0 : 1) >= capacity) {
                store_text_unit(target, 0, conversion->wide_target, 0);
                return 0;
            }
            store_text_unit(target, count, conversion->wide_target, conversion->wide_target || ch < 256 ? ch : '?');
        }
        count++;
        scan->in.at++;
    }
    if (!count)
        return 0;
    scan->any = 1;
    if (target) {
        if (!is_characters)
            store_text_unit(target, count, conversion->wide_target, 0);
        scan->assigned++;
    }
    return 1;
}

// %n: the number of units read so far, stored through the argument.
static void store_scan_position(Scan *scan, const ScanConversion *conversion) {
    if (conversion->suppress)
        return;
    uint64_t target = next_argument(&scan->arguments);
    if (conversion->size == 8)
        wr64(target, scan->in.at);
    else
        wr32(target, (uint32_t)scan->in.at);
}

// Reads one field. Returns 0 when the scan ends at it.
static int scan_field(Scan *scan, Format *format, const ScanConversion *conversion) {
    switch (conversion->conversion) {
    case 'd':
    case 'i':
    case 'u':
    case 'o':
    case 'x':
    case 'X':
    case 'p':
        return scan_integer(scan, conversion);
    case 'e':
    case 'E':
    case 'f':
    case 'F':
    case 'g':
    case 'G':
    case 'a':
    case 'A':
        return scan_float(scan, conversion);
    case 's':
    case 'S':
    case 'c':
    case 'C':
    case '[':
        return scan_text(scan, format, conversion);
    default:
        return 0;
    }
}

// Scans `input` by `format_text`, storing through the pointers of the guest's va_list at `arguments`. Returns the
// number of fields stored, or -1 when the input ended before the first field.
static int64_t do_scanf(int wide, uint64_t options, const void *input, size_t input_length, const void *format_text,
                        uint64_t arguments) {
    Scan scan = { { wide, input, input, 0, input_length }, options, arguments, 0, 0 };
    Format format = { wide, format_text, 0 };
    while (format_peek(&format, 0)) {
        int unit = (int)format_peek(&format, 0);
        if (is_ws(unit)) {   // whitespace in the format: any amount of it in the input
            skip_whitespace(&scan.in);
            format.at++;
            continue;
        }
        if (unit != '%' || format_peek(&format, 1) == '%') {   // a literal ("%%" is a '%'): the input must have it
            if (unit == '%')
                format.at++;
            if (in_peek(&scan.in) != unit)
                break;
            scan.in.at++;
            format.at++;
            continue;
        }
        format.at++;
        ScanConversion conversion;
        parse_scan_conversion(&format, &conversion);
        int kind = conversion.conversion;
        if (!kind)
            break;
        if (kind == 'n') {
            store_scan_position(&scan, &conversion);
            continue;
        }
        if (kind != 'c' && kind != '[')
            skip_whitespace(&scan.in);
        if (in_peek(&scan.in) < 0) {
            if (!scan.any)
                scan.assigned = -1;
            break;
        }
        if (kind == 'S' || kind == 'C')
            conversion.wide_target = !wide;
        if (!scan_field(&scan, &format, &conversion))
            break;
    }
    return scan.assigned;
}
// __stdio_common_vsscanf(options, buffer, bufcount, format, locale, va)
API(stdio, __stdio_common_vsscanf) {
    size_t length = A2 == TRUNCATE ? strlen(PTR(A1)) : strnlen(PTR(A1), A2);
    RET((uint64_t)do_scanf(0, A0, PTR(A1), length, PTR(A3), AN(5)));
}
API(stdio, __stdio_common_vswscanf) {
    const uint16_t *units = PTR(A1);
    size_t length = 0;
    while ((A2 == TRUNCATE || length < A2) && units[length])
        length++;
    RET((uint64_t)do_scanf(1, A0, units, length, PTR(A3), AN(5)));
}

// ---------------- low-level I/O (file descriptors) ----------------
// _open_osfhandle(handle, flags): a descriptor for a kernel32 file handle (a duplicate of its host descriptor)
API(stdio, _open_osfhandle) {
    uint64_t handle = A0;
    int fd = -1;
    switch (handle >> 32) {
    case 0x53544430:
        fd = 0;
        break;
    case 0x53544431:
        fd = 1;
        break;
    case 0x53544432:
        fd = 2;
        break;
    default: {
        HObj *object = h_get(handle);
        if (object && object->type == HT_FILE)
            fd = object->fd;
    }
    }
    if (fd < 0) {
        ucrt_set_errno(9);
        RET((uint32_t)-1);
        return;
    }
    RET((uint32_t)(fd <= 2 ? fd : dup(fd)));
}
API(stdio, _get_osfhandle) {
    RET(A0 <= 2 ? (0x5354443000000000ull + ((uint64_t)A0 << 32)) : (uint64_t)-1);
}
API(stdio, _close) {
    RET((uint32_t)((int)A0 > 2 ? close((int)A0) : 0));
}
API(stdio, _lseek) {
    off_t position = lseek((int)A0, (off_t)(int32_t)A1, (int)A2);
    RET((uint32_t)(position > INT32_MAX ? -1 : (int32_t)position));
}
API(stdio, _lseeki64) {
    RET((uint64_t)lseek((int)A0, (off_t)A1, (int)A2));
}
API(stdio, _read) {
    ssize_t result = read((int)A0, PTR(A1), (uint32_t)A2);
    if (result < 0)
        ucrt_set_errno(ucrt_errno_from_host(errno));
    RET((uint32_t)(int32_t)result);
}
API(stdio, _write) {
    if ((int)A0 == 1 || (int)A0 == 2) {
        std_write(NULL, PTR(A1), (uint32_t)A2);
        RET((uint32_t)A2);
        return;
    }
    ssize_t result = write((int)A0, PTR(A1), (uint32_t)A2);
    if (result < 0)
        ucrt_set_errno(ucrt_errno_from_host(errno));
    RET((uint32_t)(int32_t)result);
}
API(stdio, _dup) {
    RET((uint32_t)dup((int)A0));
}
API(stdio, _dup2) {
    RET((uint32_t)(dup2((int)A0, (int)A1) < 0 ? -1 : 0));
}
API(stdio, _setmode) {   // the previous mode: _O_TEXT
    RET(0x4000);
}
API(stdio, _set_fmode) {
    RET(0);
}
API(stdio, _get_fmode) {
    if (A0)
        wr32(A0, 0x4000);
    RET(0);
}
static int g_commode;
API(stdio, __p__commode) {
    RET(G(&g_commode));
}
static int g_fmode = 0x4000;
API(stdio, __p__fmode) {
    RET(G(&g_fmode));
}
// _getcwd(buffer, maxlen): the guest's current directory, as GetCurrentDirectoryA reports it
API(stdio, _getcwd) {
    char directory[1024];
    uint64_t saved_rcx = c->rcx;
    uint64_t saved_rdx = c->rdx;
    uint64_t saved_rax = c->rax;
    c->rcx = sizeof directory;
    c->rdx = G(directory);
    I_kernel32_dll_GetCurrentDirectoryA(c);
    uint32_t length = (uint32_t)c->rax;
    c->rcx = saved_rcx;
    c->rdx = saved_rdx;
    c->rax = saved_rax;
    if (!length || length >= sizeof directory) {
        ucrt_set_errno(34);
        RET(0);
        return;
    }
    if (!A0) {
        RET(G(strdup(directory)));
        return;
    }
    if (length + 1 > (uint32_t)A1) {
        ucrt_set_errno(34);
        RET(0);
        return;
    }
    memcpy(PTR(A0), directory, length + 1);
    RET(A0);
}

// ---------------- filesystem ----------------
static char *host_path_of(uint64_t windows_path) {
    char *host_path = rt_host_path(PTR(windows_path));
    if (!host_path)
        ucrt_set_errno(2);
    return host_path;
}
// Runs `expr` on the host path of the guest path in A0 (`expr` names it host_path): 0 for success, -1 and errno.
#define FS_CALL(expr)                                                                                                  \
    do {                                                                                                               \
        char *host_path = host_path_of(A0);                                                                            \
        if (!host_path) {                                                                                              \
            RET((uint32_t)-1);                                                                                         \
            return;                                                                                                    \
        }                                                                                                              \
        int result = (expr);                                                                                           \
        if (result)                                                                                                    \
            ucrt_set_errno(ucrt_errno_from_host(errno));                                                               \
        free(host_path);                                                                                               \
        RET((uint32_t)(result ? -1 : 0));                                                                              \
    } while (0)
API(filesystem, _mkdir) {
    FS_CALL(mkdir(host_path, 0755));
}
API(filesystem, _rmdir) {
    FS_CALL(rmdir(host_path));
}
API(filesystem, remove) {
    FS_CALL(unlink(host_path));
}
API(filesystem, _unlink) {
    FS_CALL(unlink(host_path));
}
API(filesystem, _chmod) {   // read-only flags aren't kept on the Mac
    FS_CALL(access(host_path, F_OK));
}
API(filesystem, rename) {
    char *old_path = host_path_of(A0);
    char *new_path = host_path_of(A1);
    int result = old_path && new_path ? rename(old_path, new_path) : -1;
    if (result && old_path && new_path)
        ucrt_set_errno(ucrt_errno_from_host(errno));
    free(old_path);
    free(new_path);
    RET((uint32_t)(result ? -1 : 0));
}
API(filesystem, _access) {   // _access(path, mode): 0 exists, 2 write, 4 read, 6 both
    char *host_path = host_path_of(A0);
    if (!host_path) {
        RET((uint32_t)-1);
        return;
    }
    int mode = (int)A1;
    int result = access(host_path, (mode & 2 ? W_OK : 0) | (mode & 4 ? R_OK : 0) | F_OK);
    if (result)
        ucrt_set_errno(ucrt_errno_from_host(errno));
    free(host_path);
    RET((uint32_t)(result ? -1 : 0));
}
// Microsoft's st_mode: _S_IFDIR 0x4000, _S_IFREG 0x8000, and the owner's rwx copied to group and others
static uint16_t ms_mode(const struct stat *st) {
    uint16_t mode = S_ISDIR(st->st_mode) ? 0x4000 | 0x49 : 0x8000;
    mode |= 0x124;   // readable
    if (st->st_mode & S_IWUSR)
        mode |= 0x92;
    return mode;
}
// _stat64i32(path, struct _stat64i32 *): dev 0, ino 4 (u16), mode 6, nlink 8, uid 10, gid 12, rdev 16, size 20 (i32),
// atime 24, mtime 32, ctime 40 (64-bit times)
#define STAT_MODE 6
#define STAT_NLINK 8
#define STAT32_SIZE 20
#define STAT32_ATIME 24
#define STAT32_MTIME 32
#define STAT32_CTIME 40
#define STAT32_STRUCT_SIZE 48
API(filesystem, _stat64i32) {
    char *host_path = host_path_of(A0);
    struct stat st;
    if (!host_path || stat(host_path, &st)) {
        if (host_path)
            ucrt_set_errno(ucrt_errno_from_host(errno));
        free(host_path);
        RET((uint32_t)-1);
        return;
    }
    free(host_path);
    uint64_t data = A1;
    memset(PTR(data), 0, STAT32_STRUCT_SIZE);
    wr16(data + STAT_MODE, ms_mode(&st));
    wr16(data + STAT_NLINK, (uint16_t)st.st_nlink);
    wr32(data + STAT32_SIZE, (uint32_t)(st.st_size > INT32_MAX ? INT32_MAX : st.st_size));
    wr64(data + STAT32_ATIME, (uint64_t)st.st_atimespec.tv_sec);
    wr64(data + STAT32_MTIME, (uint64_t)st.st_mtimespec.tv_sec);
    wr64(data + STAT32_CTIME, (uint64_t)st.st_ctimespec.tv_sec);
    RET(0);
}
// _stat64(path, struct _stat64 *): the same with a 64-bit size at 24 and the times at 32, 40, 48
#define STAT64_SIZE 24
#define STAT64_ATIME 32
#define STAT64_MTIME 40
#define STAT64_CTIME 48
#define STAT64_STRUCT_SIZE 56
API(filesystem, _stat64) {
    char *host_path = host_path_of(A0);
    struct stat st;
    if (!host_path || stat(host_path, &st)) {
        if (host_path)
            ucrt_set_errno(ucrt_errno_from_host(errno));
        free(host_path);
        RET((uint32_t)-1);
        return;
    }
    free(host_path);
    uint64_t data = A1;
    memset(PTR(data), 0, STAT64_STRUCT_SIZE);
    wr16(data + STAT_MODE, ms_mode(&st));
    wr16(data + STAT_NLINK, (uint16_t)st.st_nlink);
    wr64(data + STAT64_SIZE, (uint64_t)st.st_size);
    wr64(data + STAT64_ATIME, (uint64_t)st.st_atimespec.tv_sec);
    wr64(data + STAT64_MTIME, (uint64_t)st.st_mtimespec.tv_sec);
    wr64(data + STAT64_CTIME, (uint64_t)st.st_ctimespec.tv_sec);
    RET(0);
}
// _splitpath(path, drive, dir, fname, ext): each output optional
API(filesystem, _splitpath) {
    const char *path = PTR(A0);
    char *drive = PTR(A1);
    char *dir = PTR(A2);
    char *fname = PTR(A3);
    char *ext = PTR(AN(4));
    if (drive)
        *drive = 0;
    if (path[0] && path[1] == ':') {
        if (drive) {
            drive[0] = path[0];
            drive[1] = ':';
            drive[2] = 0;
        }
        path += 2;
    }
    const char *slash = NULL;
    const char *dot = NULL;
    for (const char *cursor = path; *cursor; cursor++) {
        if (*cursor == '\\' || *cursor == '/') {
            slash = cursor;
            dot = NULL;
        } else if (*cursor == '.') {
            dot = cursor;
        }
    }
    const char *base = slash ? slash + 1 : path;
    if (dir) {
        size_t length = (size_t)(base - path);
        memcpy(dir, path, length);
        dir[length] = 0;
    }
    const char *name_end = dot ? dot : base + strlen(base);
    if (fname) {
        size_t length = (size_t)(name_end - base);
        memcpy(fname, base, length);
        fname[length] = 0;
    }
    if (ext)
        strcpy(ext, dot ? dot : "");
}
// _findfirst64i32(spec, struct _finddata64i32_t *): attrib 0, time_create 8, time_access 16, time_write 24,
// size 32 (u32), name 36 (260 chars). The handle is a host pointer to the search.
#define FINDDATA_ATTRIB 0
#define FINDDATA_TIME_CREATE 8
#define FINDDATA_TIME_ACCESS 16
#define FINDDATA_TIME_WRITE 24
#define FINDDATA_SIZE 32
#define FINDDATA_NAME 36
#define FINDDATA_NAME_LEN 260
#define FINDDATA_STRUCT_SIZE 296
#define A_SUBDIR 0x10   // _A_SUBDIR
#define A_ARCH 0x20   // _A_ARCH
typedef struct {
    DIR *directory;
    char *host_dir;
    char *pattern;
} Find;
static int find_fill(Find *find, uint64_t data) {
    struct dirent *entry;
    while ((entry = readdir(find->directory))) {
        if (fnmatch(find->pattern, entry->d_name, FNM_CASEFOLD) && !(strcmp(find->pattern, "*.*") == 0))
            continue;
        char full[2048];
        snprintf(full, sizeof full, "%s/%s", find->host_dir, entry->d_name);
        struct stat st;
        if (stat(full, &st))
            continue;
        memset(PTR(data), 0, FINDDATA_STRUCT_SIZE);
        wr32(data + FINDDATA_ATTRIB, S_ISDIR(st.st_mode) ? A_SUBDIR : A_ARCH);
        wr64(data + FINDDATA_TIME_CREATE, (uint64_t)st.st_birthtimespec.tv_sec);
        wr64(data + FINDDATA_TIME_ACCESS, (uint64_t)st.st_atimespec.tv_sec);
        wr64(data + FINDDATA_TIME_WRITE, (uint64_t)st.st_mtimespec.tv_sec);
        wr32(data + FINDDATA_SIZE, (uint32_t)(st.st_size > UINT32_MAX ? UINT32_MAX : st.st_size));
        snprintf(PTR(data + FINDDATA_NAME), FINDDATA_NAME_LEN, "%s", entry->d_name);
        return 1;
    }
    return 0;
}
API(filesystem, _findfirst64i32) {
    const char *spec = PTR(A0);
    const char *slash = strrchr(spec, '\\');
    const char *forward_slash = strrchr(spec, '/');
    if (forward_slash > slash)
        slash = forward_slash;
    char *windows_dir = slash ? strndup(spec, (size_t)(slash - spec)) : strdup(".");
    char *host_dir = rt_host_path(*windows_dir ? windows_dir : "\\");
    free(windows_dir);
    DIR *directory = host_dir ? opendir(host_dir) : NULL;
    if (!directory) {
        free(host_dir);
        ucrt_set_errno(2);
        RET((uint64_t)-1);
        return;
    }
    Find *find = calloc(1, sizeof *find);
    find->directory = directory;
    find->host_dir = host_dir;
    find->pattern = strdup(slash ? slash + 1 : spec);
    if (!find_fill(find, A1)) {
        closedir(directory);
        free(find->host_dir);
        free(find->pattern);
        free(find);
        ucrt_set_errno(2);
        RET((uint64_t)-1);
        return;
    }
    RET(G(find));
}
API(filesystem, _findnext64i32) {
    Find *find = PTR(A0);
    if (!find || A0 == (uint64_t)-1) {
        RET((uint32_t)-1);
        return;
    }
    if (!find_fill(find, A1)) {
        ucrt_set_errno(2);
        RET((uint32_t)-1);
        return;
    }
    RET(0);
}
API(filesystem, _findclose) {
    Find *find = PTR(A0);
    if (!find || A0 == (uint64_t)-1) {
        RET((uint32_t)-1);
        return;
    }
    closedir(find->directory);
    free(find->host_dir);
    free(find->pattern);
    free(find);
    RET(0);
}
// The UCRT exports _fdopen from the math API set too (api-ms-win-crt-math), and some games import it from there
API(math, _fdopen) {
    I_api_ms_win_crt_stdio_l1_1_0_dll__fdopen(c);
}
