#include "host/time.h"
// More libSystem shims: files/dirs (i386 struct layouts), formatted I/O, 64-bit math helpers,
// sorting with guest callbacks, sockets (disabled), misc.
#include "rt.h"
#include "tables.h"
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <semaphore.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <sys/sysctl.h>
#include <time.h>
#include <math.h>

#define S(n) ((char *)G2H(n))
#define RET(v) (c->eax = (uint32_t)(v))
#define RET64(v)                                                                                                       \
    do {                                                                                                               \
        uint64_t _v = (uint64_t)(v);                                                                                   \
        c->eax = (uint32_t)_v;                                                                                         \
        c->edx = (uint32_t)(_v >> 32);                                                                                 \
    } while (0)
#define RETF(v) FPUSH((double)(v))
#define ARG64(i) ((uint64_t)ARG(i) | ((uint64_t)ARG((i) + 1) << 32))

int gformat_ext(char *out, size_t cap, const char *fmt, uint32_t va);   // shims.c
uint32_t gfile_wrap(FILE *f);
FILE *gfile_host(uint32_t g);
uint32_t g_errno_addr(void);
static void seterr(void) {
    wr32(g_errno_addr(), (uint32_t)errno);
}

// ---------- libgcc 64-bit division ----------
void I____udivdi3(CPU *c) {
    uint64_t divisor = ARG64(2);
    RET64(divisor ? ARG64(0) / divisor : 0);
}
void I____umoddi3(CPU *c) {
    uint64_t divisor = ARG64(2);
    RET64(divisor ? ARG64(0) % divisor : 0);
}
void I____divdi3(CPU *c) {
    int64_t divisor = (int64_t)ARG64(2);
    RET64(divisor ? (int64_t)ARG64(0) / divisor : 0);
}
void I____moddi3(CPU *c) {
    int64_t divisor = (int64_t)ARG64(2);
    RET64(divisor ? (int64_t)ARG64(0) % divisor : 0);
}

// ---------- strings / memory ----------
void I__memmove(CPU *c) {
    MC(ARG(0), ARG(2));
    memmove(S(ARG(0)), S(ARG(1)), ARG(2));
    RET(ARG(0));
}
void I____memmove_chk(CPU *c) {
    MC(ARG(0), ARG(2));
    memmove(S(ARG(0)), S(ARG(1)), ARG(2));
    RET(ARG(0));
}
void I____memcpy_chk(CPU *c) {
    MC(ARG(0), ARG(2));
    memmove(S(ARG(0)), S(ARG(1)), ARG(2));
    RET(ARG(0));
}
void I____memset_chk(CPU *c) {
    MC(ARG(0), ARG(2));
    memset(S(ARG(0)), (int)ARG(1), ARG(2));
    RET(ARG(0));
}
void I____strcpy_chk(CPU *c) {
    MC(ARG(0), (uint32_t)strlen(S(ARG(1))) + 1);
    strcpy(S(ARG(0)), S(ARG(1)));
    RET(ARG(0));
}
void I____strcat_chk(CPU *c) {
    MC(ARG(0) + (uint32_t)strlen(S(ARG(0))), (uint32_t)strlen(S(ARG(1))) + 1);
    strcat(S(ARG(0)), S(ARG(1)));
    RET(ARG(0));
}
void I__bzero(CPU *c) {
    memset(S(ARG(0)), 0, ARG(1));
}
void I__strncmp(CPU *c) {
    RET(strncmp(S(ARG(0)), S(ARG(1)), ARG(2)));
}
void I__strcasecmp(CPU *c) {
    RET(strcasecmp(S(ARG(0)), S(ARG(1))));
}
void I__strncasecmp(CPU *c) {
    RET(strncasecmp(S(ARG(0)), S(ARG(1)), ARG(2)));
}
void I__strdup(CPU *c) {
    RET(gstrdup(S(ARG(0))));
}
void I__strtol(CPU *c) {
    char *end;
    long value = strtol(S(ARG(0)), &end, (int)ARG(2));
    if (ARG(1))
        wr32(ARG(1), H2G(end));
    RET(value > INT32_MAX ? INT32_MAX : value < INT32_MIN ? INT32_MIN : value);
}
void I__strtoull(CPU *c) {
    char *end;
    unsigned long long value = strtoull(S(ARG(0)), &end, (int)ARG(2));
    if (ARG(1))
        wr32(ARG(1), H2G(end));
    RET64(value);
}
void I__atoi(CPU *c) {
    RET(atoi(S(ARG(0))));
}
void I__atof(CPU *c) {
    RETF(atof(S(ARG(0))));
}
void I__strtok(CPU *c) {
    static uint32_t last;
    uint32_t token = ARG(0) ? ARG(0) : last;
    if (!token) {
        RET(0);
        return;
    }
    const char *delimiters = S(ARG(1));
    token += (uint32_t)strspn(S(token), delimiters);
    if (!rd8(token)) {
        last = 0;
        RET(0);
        return;
    }
    uint32_t token_end = token + (uint32_t)strcspn(S(token), delimiters);
    if (rd8(token_end)) {
        wr8(token_end, 0);
        last = token_end + 1;
    } else
        last = 0;
    RET(token);
}

// ---------- formatted output ----------
void I__sprintf(CPU *c) {
    int len = gformat_ext(S(ARG(0)), 1u << 30, S(ARG(1)), c->esp + 4 + 8);
    MC(ARG(0), (uint32_t)len + 1);
    RET(len);
}
void I__snprintf(CPU *c) {
    RET(gformat_ext(S(ARG(0)), ARG(1), S(ARG(2)), c->esp + 4 + 12));
}
void I__vsprintf(CPU *c) {
    int len = gformat_ext(S(ARG(0)), 1u << 30, S(ARG(1)), ARG(2));
    MC(ARG(0), (uint32_t)len + 1);
    RET(len);
}
void I__printf(CPU *c) {
    static char buf[1 << 16];
    int len = gformat_ext(buf, sizeof buf, S(ARG(0)), c->esp + 4 + 4);
    fputs(buf, stdout);
    RET(len);
}
void I__vfprintf(CPU *c) {
    static char buf[1 << 16];
    int len = gformat_ext(buf, sizeof buf, S(ARG(1)), ARG(2));
    fputs(buf, gfile_host(ARG(0)));
    RET(len);
}
void I__puts(CPU *c) {
    RET(puts(S(ARG(0))));
}
void I__NSLog(CPU *c) {
    fprintf(stderr, "[NSLog] (CFString 0x%x)\n", ARG(0));
}

// sscanf: one conversion at a time through the host sscanf, tracking consumption with %n
static int scan_core(CPU *c, const char *in, const char *fmt, uint32_t va, int wide);
void I__sscanf(CPU *c) {
    RET((uint32_t)scan_core(c, S(ARG(0)), S(ARG(1)), c->esp + 4 + 8, 0));
}
// swscanf: guest wchar_t is 4 bytes (UTF-32). Input and format are narrowed (non-ASCII becomes '?'),
// scanned like sscanf, and %s / %c / %[ results are written back as wide strings.
static char *narrow_w(uint32_t wide) {
    size_t len = 0;
    while (rd32(wide + 4 * (uint32_t)len))
        len++;
    char *narrow = malloc(len + 1);
    for (size_t i = 0; i < len; i++) {
        uint32_t ch = rd32(wide + 4 * (uint32_t)i);
        narrow[i] = ch < 128 ? (char)ch : '?';
    }
    narrow[len] = 0;
    return narrow;
}
void I__swscanf(CPU *c) {
    char *in = narrow_w(ARG(0));
    char *fmt = narrow_w(ARG(1));
    RET((uint32_t)scan_core(c, in, fmt, c->esp + 4 + 8, 1));
    free(in);
    free(fmt);
}
static int scan_core(CPU *c, const char *in, const char *fmt, uint32_t va, int wide) {
    int assigned = 0;
    size_t pos = 0;
    while (*fmt) {
        if (isspace((unsigned char)*fmt)) {
            while (isspace((unsigned char)in[pos]))
                pos++;
            fmt++;
            continue;
        }
        if (*fmt != '%') {
            if (in[pos] != *fmt)
                break;
            pos++;
            fmt++;
            continue;
        }
        if (fmt[1] == '%') {
            if (in[pos] != '%')
                break;
            pos++;
            fmt += 2;
            continue;
        }
        char spec[64];
        int spec_len = 0;
        spec[spec_len++] = *fmt++;
        int suppress = 0;
        if (*fmt == '*') {
            suppress = 1;
            spec[spec_len++] = *fmt++;
        }
        while (isdigit((unsigned char)*fmt))
            spec[spec_len++] = *fmt++;
        int long_count = 0;
        int short_count = 0;
        while (*fmt == 'l' || *fmt == 'h' || *fmt == 'L' || *fmt == 'q') {
            if (*fmt == 'l' || *fmt == 'q')
                long_count++;
            if (*fmt == 'h')
                short_count++;
            spec[spec_len++] = *fmt++;
        }
        char conv = *fmt++;
        if (conv == '[') {
            spec[spec_len++] = '[';
            if (*fmt == '^')
                spec[spec_len++] = *fmt++;
            if (*fmt == ']')
                spec[spec_len++] = *fmt++;
            while (*fmt && *fmt != ']')
                spec[spec_len++] = *fmt++;
            if (*fmt)
                spec[spec_len++] = *fmt++;
        } else
            spec[spec_len++] = conv;
        strcpy(spec + spec_len, "%n");
        int consumed = -1;
        int converted;
        union {
            int i;
            long long ll;
            short s;
            char ch;
            float fl;
            double d;
            char buf[4096];
        } value;
        if (conv == 'n') {
            if (!suppress)
                wr32(rd32(va), (uint32_t)pos);
            va += 4;
            continue;
        }
        converted = sscanf(in + pos, spec, (void *)&value, &consumed);
        if (suppress) {
            if (consumed < 0)
                break;
            pos += consumed;
            continue;
        }
        if (converted != 1 || consumed < 0)
            break;
        uint32_t dst = rd32(va);
        va += 4;
        switch (conv) {
        case 'd':
        case 'i':
        case 'u':
        case 'x':
        case 'X':
        case 'o':
            if (long_count >= 2)
                wr64(dst, (uint64_t)value.ll);
            else if (short_count)
                wr16(dst, (uint16_t)value.s);
            else
                wr32(dst, (uint32_t)value.i);
            break;
        case 'f':
        case 'g':
        case 'e':
        case 'E':
        case 'G':
        case 'a':
            if (long_count)
                wrd(dst, value.d);
            else
                wrf(dst, value.fl);
            break;
        case 'c':
            if (wide)
                wr32(dst, (uint8_t)value.ch);
            else
                wr8(dst, (uint8_t)value.ch);
            break;
        case 's':
        case '[':
            if (wide) {
                size_t i = 0;
                for (; value.buf[i]; i++)
                    wr32(dst + 4 * (uint32_t)i, (uint8_t)value.buf[i]);
                wr32(dst + 4 * (uint32_t)i, 0);
            } else
                strcpy(S(dst), value.buf);
            break;
        default:
            fprintf(stderr, "[rt] sscanf %%%c unsupported\n", conv);
            abort();
        }
        pos += consumed;
        assigned++;
    }
    return assigned ? assigned : (in[0] ? 0 : -1);
}

// ---------- math ----------
void I__floor(CPU *c) {
    RETF(floor(ARGD(0)));
}
void I__ceil(CPU *c) {
    RETF(ceil(ARGD(0)));
}
void I__sin(CPU *c) {
    RETF(sin(ARGD(0)));
}
void I__cos(CPU *c) {
    RETF(cos(ARGD(0)));
}
void I__tan(CPU *c) {
    RETF(tan(ARGD(0)));
}
void I__exp(CPU *c) {
    RETF(exp(ARGD(0)));
}
void I__log(CPU *c) {
    RETF(log(ARGD(0)));
}
void I__powf(CPU *c) {
    RETF(powf(ARGF(0), ARGF(1)));
}
void I__fmodf(CPU *c) {
    RETF(fmodf(ARGF(0), ARGF(1)));
}
void I____fpclassifyf(CPU *c) {
    RET(fpclassify(ARGF(0)));
}

// ---------- qsort with a guest comparator ----------
static void gqsort(CPU *c, uint32_t base, uint32_t count, uint32_t elem_size, uint32_t cmp) {
    // insertion sort (stable); tmp holds the element being inserted, in guest memory for the comparator
    uint32_t tmp = gmalloc(elem_size);
    for (uint32_t i = 1; i < count; i++) {
        memcpy(M + tmp, M + base + i * elem_size, elem_size);
        uint32_t j = i;
        while (j > 0) {
            uint32_t args[2] = { base + (j - 1) * elem_size, tmp };
            if ((int32_t)guest_call(c, cmp, 2, args) <= 0)
                break;
            memcpy(M + base + j * elem_size, M + base + (j - 1) * elem_size, elem_size);
            j--;
        }
        memcpy(M + base + j * elem_size, M + tmp, elem_size);
    }
    gfree(tmp);
}
void I__qsort(CPU *c) {
    gqsort(c, ARG(0), ARG(1), ARG(2), ARG(3));
}

// ---------- time ----------
// the guest's timeval and timespec: two 32-bit fields
#define TIMEVAL_SEC 0
#define TIMEVAL_USEC 4
#define TIMEVAL_SIZE 8
#define TIMESPEC_SEC 0
#define TIMESPEC_NSEC 4
#define WIDE_LO 0   // UnsignedWide, on Intel
#define WIDE_HI 4
void I__gettimeofday(CPU *c) {
    struct timeval tv;
    int result = gettimeofday(&tv, NULL);
    if (ARG(0)) {
        wr32(ARG(0) + TIMEVAL_SEC, (uint32_t)tv.tv_sec);
        wr32(ARG(0) + TIMEVAL_USEC, (uint32_t)tv.tv_usec);
    }
    RET(result);
}
void I__nanosleep_UNIX2003(CPU *c) {
    struct timespec ts = { (time_t)(int32_t)rd32(ARG(0) + TIMESPEC_SEC), (long)(int32_t)rd32(ARG(0) + TIMESPEC_NSEC) };
    RET(nanosleep(&ts, NULL));
}
void I__Microseconds(CPU *c) {   // UnsignedWide* {lo, hi} on Intel
    struct timeval tv;
    gettimeofday(&tv, NULL);
    uint64_t microseconds = (uint64_t)tv.tv_sec * 1000000u + tv.tv_usec;
    wr32(ARG(0) + WIDE_LO, (uint32_t)microseconds);
    wr32(ARG(0) + WIDE_HI, (uint32_t)(microseconds >> 32));
}
void I__asctime(CPU *c) {
    static uint32_t text;
    if (!text)
        text = gmalloc(64);
    strcpy(S(text), "Thu Jan  1 00:00:00 1970\n");
    RET(text);
}
void I__Gestalt(CPU *c) {
    uint32_t selector = ARG(0);
    uint32_t value = 0;
    switch (selector) {
    case 0x73797376:
        value = 0x1068;
        break;   // 'sysv'
    case 0x73797331:
        value = 10;
        break;   // 'sys1'
    case 0x73797332:
        value = 6;
        break;   // 'sys2'
    case 0x73797333:
        value = 8;
        break;   // 'sys3'
    case 0x70636c6b:
        value = 2000000000;
        break;   // 'pclk'
    case 0x6d637075:
        value = 2000;
        break;   // 'mcpu'
    case 0x72616d20:
        value = 0x7FFFFFFF;
        break;   // 'ram '
    }
    if (ARG(1))
        wr32(ARG(1), value);
    RET(0);
}
void I__sysctlbyname(CPU *c) {
    const char *name = S(ARG(0));
    uint32_t old_value = ARG(1);
    uint32_t old_len_ptr = ARG(2);
    if (!strcmp(name, "hw.cpufrequency") || !strcmp(name, "hw.cpufrequency_max")) {
        uint64_t frequency = 2400000000ull;
        uint32_t cap = old_len_ptr ? rd32(old_len_ptr) : 8;
        if (old_value) {
            if (cap >= 8)
                wr64(old_value, frequency);
            else
                wr32(old_value, (uint32_t)frequency);
        }
        if (old_len_ptr)
            wr32(old_len_ptr, cap >= 8 ? 8 : 4);
        RET(0);
        return;
    }
    char buf[512];
    size_t len = sizeof buf;
    int result = sysctlbyname(name, buf, &len, NULL, 0);
    if (result == 0 && old_value && old_len_ptr) {
        uint32_t cap = rd32(old_len_ptr);
        if (len > cap)
            len = cap;
        memcpy(M + old_value, buf, len);
    }
    if (result == 0 && old_len_ptr)
        wr32(old_len_ptr, (uint32_t)len);
    RET(result);
}

// ---------- processes / misc ----------
void I__getpid(CPU *c) {
    RET(getpid());
}
void I__getuid(CPU *c) {
    RET(getuid());
}
void I__geteuid(CPU *c) {
    RET(geteuid());
}
void I__getgid(CPU *c) {
    RET(getgid());
}
void I__getegid(CPU *c) {
    RET(getegid());
}
void I__abort(CPU *c) {
    fprintf(stderr, "[rt] guest abort() from %s\n", rt_func_name(rd32(c->esp)));
    abort();
}
void I____assert_rtn(CPU *c) {
    fprintf(stderr, "[rt] guest assertion failed: %s (%s:%d in %s)\n", S(ARG(3)), S(ARG(1)), (int)ARG(2), S(ARG(0)));
    abort();
}
void I__signal(CPU *c) {
    RET(0);
}
void I__sigaction(CPU *c) {
    RET(0);
}
void I__madvise(CPU *c) {
    RET(0);
}
void I__tcgetattr(CPU *c) {
    RET(-1);
}
void I__tcsetattr(CPU *c) {
    RET(-1);
}

// ---------- file descriptors ----------
static int trace_files = -1;
static void tf(const char *what, const char *path, long result) {
    if (trace_files < 0)
        trace_files = getenv("RT32_TRACE_FILES") != NULL;
    if (trace_files)
        fprintf(stderr, "[file] %s %s -> %ld\n", what, path, result);
}
void I__open_UNIX2003(CPU *c) {
    int fd = open(S(ARG(0)), (int)ARG(1), (int)ARG(2));
    if (fd < 0) {
        if (errno != ENOENT)
            fprintf(stderr, "[file] open %s failed: %s\n", S(ARG(0)), strerror(errno));
        seterr();
    }
    tf("open", S(ARG(0)), fd);
    RET(fd);
}
void I__close_UNIX2003(CPU *c) {
    RET(close((int)ARG(0)));
}
void rt_touch_write(uint32_t guest_addr, uint32_t len);
extern volatile uint64_t rt_hitch_io_ticks;
extern volatile uint64_t rt_hitch_io_bytes;
void I__read_UNIX2003(CPU *c) {
    MC(ARG(1), ARG(2));
    rt_touch_write(ARG(1), ARG(2));
    uint64_t start_ticks = host_uptime_ticks();
    ssize_t bytes_read = read((int)ARG(0), S(ARG(1)), ARG(2));
    rt_hitch_io_ticks += host_uptime_ticks() - start_ticks;
    if (bytes_read > 0)
        rt_hitch_io_bytes += (uint64_t)bytes_read;
    RET(bytes_read);
}
void I__write_UNIX2003(CPU *c) {
    RET(write((int)ARG(0), S(ARG(1)), ARG(2)));
}
void I__lseek(CPU *c) {
    RET64(lseek((int)ARG(0), (off_t)(int64_t)ARG64(1), (int)ARG(3)));
}
void I__ftruncate(CPU *c) {
    RET(ftruncate((int)ARG(0), (off_t)(int64_t)ARG64(1)));
}
void I__fcntl_UNIX2003(CPU *c) {
    RET(fcntl((int)ARG(0), (int)ARG(1), (int)ARG(2)));
}
void I__access(CPU *c) {
    int result = access(S(ARG(0)), (int)ARG(1));
    if (result)
        seterr();
    RET(result);
}
void I__unlink(CPU *c) {
    RET(unlink(S(ARG(0))));
}
void I__mkdir(CPU *c) {
    int result = mkdir(S(ARG(0)), (mode_t)ARG(1));
    if (result)
        seterr();
    RET(result);
}
void I__chdir(CPU *c) {
    RET(chdir(S(ARG(0))));
}
void I__chmod_UNIX2003(CPU *c) {
    RET(chmod(S(ARG(0)), (mode_t)ARG(1)));
}
void I__getcwd(CPU *c) {
    char cwd[1024];
    if (!getcwd(cwd, sizeof cwd)) {
        RET(0);
        return;
    }
    uint32_t dst = ARG(0);
    if (!dst)
        dst = gmalloc((uint32_t)strlen(cwd) + 1);
    else if (strlen(cwd) + 1 > ARG(1)) {
        RET(0);
        return;
    }
    strcpy(S(dst), cwd);
    RET(dst);
}
// mmap: guest gets a private copy (writes are not written back; MAP_SHARED writers use msync)
void I__mmap_UNIX2003(CPU *c) {
    uint32_t len = ARG(1);
    int flags = (int)ARG(3);
    int fd = (int)ARG(4);
    off_t offset = (off_t)(int64_t)ARG64(5);
    uint32_t mapping = gmalloc(len);
    memset(M + mapping, 0, len);
    if (!(flags & MAP_ANON) && fd >= 0) {
        ssize_t bytes_read = pread(fd, M + mapping, len, offset);
        (void)bytes_read;
    }
    RET(mapping);
}
void I__msync_UNIX2003(CPU *c) {
    RET(0);
}

// legacy i386 struct stat (96 bytes)
#define STAT32_DEV 0
#define STAT32_INO 4
#define STAT32_MODE 8
#define STAT32_NLINK 10
#define STAT32_UID 12
#define STAT32_GID 16
#define STAT32_RDEV 20
#define STAT32_ATIME 24   // each time is { sec, nsec }
#define STAT32_MTIME 32
#define STAT32_CTIME 40
#define STAT32_SIZE 48
#define STAT32_BLOCKS 56
#define STAT32_BLKSIZE 64
#define STAT32_STRUCT_SIZE 96
// i386 struct stat64 (108 bytes, 4-byte aligned 64-bit fields)
#define STAT64_DEV 0
#define STAT64_MODE 4
#define STAT64_NLINK 6
#define STAT64_INO 8
#define STAT64_UID 16
#define STAT64_GID 20
#define STAT64_RDEV 24
#define STAT64_ATIME 28
#define STAT64_MTIME 36
#define STAT64_CTIME 44
#define STAT64_BIRTHTIME 52
#define STAT64_SIZE 60
#define STAT64_BLOCKS 68
#define STAT64_BLKSIZE 76
#define STAT64_STRUCT_SIZE 108
static void stat_to_guest(const struct stat *st, uint32_t guest_stat, int inode64) {
    if (!inode64) {
        memset(M + guest_stat, 0, STAT32_STRUCT_SIZE);
        wr32(guest_stat + STAT32_DEV, (uint32_t)st->st_dev);
        wr32(guest_stat + STAT32_INO, (uint32_t)st->st_ino);
        wr16(guest_stat + STAT32_MODE, st->st_mode);
        wr16(guest_stat + STAT32_NLINK, st->st_nlink);
        wr32(guest_stat + STAT32_UID, st->st_uid);
        wr32(guest_stat + STAT32_GID, st->st_gid);
        wr32(guest_stat + STAT32_RDEV, (uint32_t)st->st_rdev);
        wr32(guest_stat + STAT32_ATIME + TIMESPEC_SEC, (uint32_t)st->st_atimespec.tv_sec);
        wr32(guest_stat + STAT32_ATIME + TIMESPEC_NSEC, (uint32_t)st->st_atimespec.tv_nsec);
        wr32(guest_stat + STAT32_MTIME + TIMESPEC_SEC, (uint32_t)st->st_mtimespec.tv_sec);
        wr32(guest_stat + STAT32_MTIME + TIMESPEC_NSEC, (uint32_t)st->st_mtimespec.tv_nsec);
        wr32(guest_stat + STAT32_CTIME + TIMESPEC_SEC, (uint32_t)st->st_ctimespec.tv_sec);
        wr32(guest_stat + STAT32_CTIME + TIMESPEC_NSEC, (uint32_t)st->st_ctimespec.tv_nsec);
        wr64(guest_stat + STAT32_SIZE, (uint64_t)st->st_size);
        wr64(guest_stat + STAT32_BLOCKS, (uint64_t)st->st_blocks);
        wr32(guest_stat + STAT32_BLKSIZE, (uint32_t)st->st_blksize);
    } else {
        memset(M + guest_stat, 0, STAT64_STRUCT_SIZE);
        wr32(guest_stat + STAT64_DEV, (uint32_t)st->st_dev);
        wr16(guest_stat + STAT64_MODE, st->st_mode);
        wr16(guest_stat + STAT64_NLINK, st->st_nlink);
        wr64(guest_stat + STAT64_INO, st->st_ino);
        wr32(guest_stat + STAT64_UID, st->st_uid);
        wr32(guest_stat + STAT64_GID, st->st_gid);
        wr32(guest_stat + STAT64_RDEV, (uint32_t)st->st_rdev);
        wr32(guest_stat + STAT64_ATIME + TIMESPEC_SEC, (uint32_t)st->st_atimespec.tv_sec);
        wr32(guest_stat + STAT64_ATIME + TIMESPEC_NSEC, (uint32_t)st->st_atimespec.tv_nsec);
        wr32(guest_stat + STAT64_MTIME + TIMESPEC_SEC, (uint32_t)st->st_mtimespec.tv_sec);
        wr32(guest_stat + STAT64_MTIME + TIMESPEC_NSEC, (uint32_t)st->st_mtimespec.tv_nsec);
        wr32(guest_stat + STAT64_CTIME + TIMESPEC_SEC, (uint32_t)st->st_ctimespec.tv_sec);
        wr32(guest_stat + STAT64_CTIME + TIMESPEC_NSEC, (uint32_t)st->st_ctimespec.tv_nsec);
        wr32(guest_stat + STAT64_BIRTHTIME + TIMESPEC_SEC, (uint32_t)st->st_birthtimespec.tv_sec);
        wr32(guest_stat + STAT64_BIRTHTIME + TIMESPEC_NSEC, (uint32_t)st->st_birthtimespec.tv_nsec);
        wr64(guest_stat + STAT64_SIZE, (uint64_t)st->st_size);
        wr64(guest_stat + STAT64_BLOCKS, (uint64_t)st->st_blocks);
        wr32(guest_stat + STAT64_BLKSIZE, (uint32_t)st->st_blksize);
    }
}
void I__stat(CPU *c) {
    struct stat st;
    int result = stat(S(ARG(0)), &st);
    tf("stat", S(ARG(0)), result);
    if (!result)
        stat_to_guest(&st, ARG(1), 0);
    else
        seterr();
    RET(result);
}
void I__stat_INODE64(CPU *c) {
    struct stat st;
    int result = stat(S(ARG(0)), &st);
    tf("stat", S(ARG(0)), result);
    if (!result)
        stat_to_guest(&st, ARG(1), 1);
    else
        seterr();
    RET(result);
}
void I__fstat(CPU *c) {
    struct stat st;
    int result = fstat((int)ARG(0), &st);
    if (!result)
        stat_to_guest(&st, ARG(1), 0);
    RET(result);
}
void I__fstat_INODE64(CPU *c) {
    struct stat st;
    int result = fstat((int)ARG(0), &st);
    if (!result)
        stat_to_guest(&st, ARG(1), 1);
    RET(result);
}
// a guest DIR*: { GDIR_MAGIC +0, index into hdirs +4 }, then room for the dirent readdir returns at +16
#define GDIR_MAGIC 0x44495221u   // 'DIR!'
#define GDIR_MAGIC_FIELD 0
#define GDIR_INDEX 4
#define GDIR_ENTRY 16
#define DIRENT_BUFFER_SIZE 1080
// legacy i386 struct dirent (264 bytes)
#define DIRENT32_INO 0
#define DIRENT32_RECLEN 4
#define DIRENT32_TYPE 6
#define DIRENT32_NAMLEN 7
#define DIRENT32_NAME 8
#define DIRENT32_SIZE 264
// struct dirent with 64-bit inodes (1048 bytes)
#define DIRENT64_INO 0
#define DIRENT64_SEEKOFF 8
#define DIRENT64_RECLEN 16
#define DIRENT64_NAMLEN 18
#define DIRENT64_TYPE 20
#define DIRENT64_NAME 21
#define DIRENT64_SIZE 1048

// ---------- directories: guest DIR = {magic, host index, dirent buffer...} ----------
#define NDIRS 64
static DIR *hdirs[NDIRS];
static uint32_t gopendir(const char *path) {
    DIR *dir = opendir(path);
    if (!dir) {
        seterr();
        return 0;
    }
    for (int i = 0; i < NDIRS; i++)
        if (!hdirs[i]) {
            hdirs[i] = dir;
            uint32_t guest_dir = gmalloc(GDIR_ENTRY + DIRENT_BUFFER_SIZE);
            wr32(guest_dir + GDIR_MAGIC_FIELD, GDIR_MAGIC);
            wr32(guest_dir + GDIR_INDEX, (uint32_t)i);
            return guest_dir;
        }
    closedir(dir);
    return 0;
}
void I__opendir_UNIX2003(CPU *c) {
    uint32_t guest_dir = gopendir(S(ARG(0)));
    tf("opendir", S(ARG(0)), guest_dir != 0);
    RET(guest_dir);
}
void I__opendir_INODE64_UNIX2003(CPU *c) {
    uint32_t guest_dir = gopendir(S(ARG(0)));
    tf("opendir", S(ARG(0)), guest_dir != 0);
    RET(guest_dir);
}
void I__closedir_UNIX2003(CPU *c) {
    uint32_t guest_dir = ARG(0);
    int i = (int)rd32(guest_dir + GDIR_INDEX);
    closedir(hdirs[i]);
    hdirs[i] = NULL;
    gfree(guest_dir);
    RET(0);
}
static void greaddir(CPU *c, int inode64) {
    uint32_t guest_dir = ARG(0);
    struct dirent *entry = readdir(hdirs[rd32(guest_dir + GDIR_INDEX)]);
    if (!entry) {
        RET(0);
        return;
    }
    uint32_t guest_entry = guest_dir + GDIR_ENTRY;
    memset(M + guest_entry, 0, DIRENT_BUFFER_SIZE);
    if (!inode64) {
        wr32(guest_entry + DIRENT32_INO, (uint32_t)entry->d_ino);
        wr16(guest_entry + DIRENT32_RECLEN, DIRENT32_SIZE);
        wr8(guest_entry + DIRENT32_TYPE, entry->d_type);
        size_t name_len = strlen(entry->d_name);
        if (name_len > 255)
            name_len = 255;
        wr8(guest_entry + DIRENT32_NAMLEN, (uint8_t)name_len);
        memcpy(M + guest_entry + DIRENT32_NAME, entry->d_name, name_len);
    } else {
        wr64(guest_entry + DIRENT64_INO, entry->d_ino);
        wr64(guest_entry + DIRENT64_SEEKOFF, entry->d_seekoff);
        wr16(guest_entry + DIRENT64_RECLEN, DIRENT64_SIZE);
        size_t name_len = strlen(entry->d_name);
        if (name_len > 1023)
            name_len = 1023;
        wr16(guest_entry + DIRENT64_NAMLEN, (uint16_t)name_len);
        wr8(guest_entry + DIRENT64_TYPE, entry->d_type);
        memcpy(M + guest_entry + DIRENT64_NAME, entry->d_name, name_len);
    }
    RET(guest_entry);
}
void I__readdir(CPU *c) {
    greaddir(c, 0);
}
void I__readdir_INODE64(CPU *c) {
    greaddir(c, 1);
}

// ---------- stdio extras ----------
void I__fopen_DARWIN_EXTSN(CPU *c) {
    FILE *file = fopen(S(ARG(0)), S(ARG(1)));
    if (!file) {
        if (errno != ENOENT)
            fprintf(stderr, "[file] fopen %s failed: %s\n", S(ARG(0)), strerror(errno));
        seterr();
    }
    tf("fopen", S(ARG(0)), file != NULL);
    RET(gfile_wrap(file));
}
void I__feof(CPU *c) {
    RET(feof(gfile_host(ARG(0))));
}
void I__fgetc(CPU *c) {
    RET(fgetc(gfile_host(ARG(0))));
}
void I__fileno(CPU *c) {
    RET(fileno(gfile_host(ARG(0))));
}

// ---------- POSIX named semaphores ----------
#define NSEMS 256
static sem_t *hsems[NSEMS];
void I__sem_open(CPU *c) {
    sem_t *sem = sem_open(S(ARG(0)), (int)ARG(1), (mode_t)ARG(2), ARG(3));
    if (sem == SEM_FAILED) {
        seterr();
        RET(-1);
        return;
    }
    for (int i = 1; i < NSEMS; i++)
        if (!hsems[i]) {
            hsems[i] = sem;
            RET(i);
            return;
        }
    RET(-1);
}
void I__sem_close(CPU *c) {
    int i = (int)ARG(0);
    RET(sem_close(hsems[i]));
    hsems[i] = NULL;
}
void I__sem_unlink(CPU *c) {
    RET(sem_unlink(S(ARG(0))));
}
void I__sem_post(CPU *c) {
    RET(sem_post(hsems[ARG(0)]));
}
void I__sem_wait_UNIX2003(CPU *c) {
    RET(sem_wait(hsems[ARG(0)]));
}
void I__sem_trywait(CPU *c) {
    RET(sem_trywait(hsems[ARG(0)]));
}

// ---------- sockets: networking features are disabled in the port ----------
#define NONET(n)                                                                                                       \
    void I__##n(CPU *c) {                                                                                              \
        errno = ENETDOWN;                                                                                              \
        seterr();                                                                                                      \
        RET(-1);                                                                                                       \
    }
// clang-format off
NONET(socket)
NONET(connect_UNIX2003)
NONET(bind_UNIX2003)
NONET(listen_UNIX2003)
NONET(accept_UNIX2003)
NONET(send_UNIX2003)
NONET(sendto_UNIX2003)
NONET(recv_UNIX2003)
NONET(recvfrom_UNIX2003)
NONET(setsockopt)
NONET(getsockopt)
NONET(shutdown)
NONET(getpeername_UNIX2003)
NONET(getsockname_UNIX2003)
NONET(select_UNIX2003)
NONET(select_DARWIN_EXTSN)
// clang-format on
void I__gethostbyname(CPU *c) {
    RET(0);
}

// ---- Darwin / compiler-rt helpers (BioShock Infinite) ----
void I____bzero(CPU *c) {
    MC(ARG(0), ARG(1));
    memset(S(ARG(0)), 0, ARG(1));
}
void I____fixunsdfdi(CPU *c) {   // double -> unsigned 64-bit, result in edx:eax
    double value = ARGD(0);
    uint64_t result = value <= 0 ? 0 : (uint64_t)value;
    c->eax = (uint32_t)result;
    c->edx = (uint32_t)(result >> 32);
}
void I____fixunssfdi(CPU *c) {   // float -> unsigned 64-bit, result in edx:eax
    float value = ARGF(0);
    uint64_t result = value <= 0 ? 0 : (uint64_t)value;
    c->eax = (uint32_t)result;
    c->edx = (uint32_t)(result >> 32);
}
void I____isfinitef(CPU *c) {
    float value = ARGF(0);
    RET((value == value && value - value == 0) ? 1 : 0);
}
// munmap pairs with the gmalloc-backed mmap above
void I__munmap_UNIX2003(CPU *c) {
    if (ARG(0))
        gfree(ARG(0));
    RET(0);
}

// Darwin memset_pattern4/8/16(void *b, const void *pattern, size_t len): repeat the pattern, last copy truncated
static void memset_pat(CPU *c, uint32_t pattern_size) {
    uint32_t dst = ARG(0);
    uint32_t pattern = ARG(1);
    uint32_t len = ARG(2);
    MC(dst, len);
    for (uint32_t i = 0; i < len; i++)
        M[dst + i] = M[pattern + (i % pattern_size)];
}
void I__memset_pattern4(CPU *c) {
    memset_pat(c, 4);
}
void I__memset_pattern8(CPU *c) {
    memset_pat(c, 8);
}
void I__memset_pattern16(CPU *c) {
    memset_pat(c, 16);
}

// BSD strlcpy/strlcat on guest memory; both return the length they tried to create
void I__strlcpy(CPU *c) {
    uint32_t dst = ARG(0);
    uint32_t src = ARG(1);
    uint32_t size = ARG(2);
    uint32_t src_len = (uint32_t)strlen(S(src));
    if (size) {
        uint32_t copy_len = src_len >= size ? size - 1 : src_len;
        MC(dst, copy_len + 1);
        memmove(M + dst, M + src, copy_len);
        M[dst + copy_len] = 0;
    }
    RET(src_len);
}
void I__strlcat(CPU *c) {
    uint32_t dst = ARG(0);
    uint32_t src = ARG(1);
    uint32_t size = ARG(2);
    uint32_t src_len = (uint32_t)strlen(S(src));
    uint32_t dst_len = 0;
    while (dst_len < size && M[dst + dst_len])
        dst_len++;
    if (dst_len == size) {   // dst not NUL-terminated within size
        RET(size + src_len);
        return;
    }
    uint32_t room = size - dst_len - 1;
    uint32_t copy_len = src_len > room ? room : src_len;
    MC(dst + dst_len, copy_len + 1);
    memmove(M + dst + dst_len, M + src, copy_len);
    M[dst + dst_len + copy_len] = 0;
    RET(dst_len + src_len);
}

// ---- wide-character libc on guest memory (wchar_t = 32-bit; BioShock Infinite) ----
#include <wchar.h>
#define WP(a) ((wchar_t *)(M + (a)))
#define G_OF(p) ((uint32_t)((uint8_t *)(p) - M))
void I__wcslen(CPU *c) {
    RET(wcslen(WP(ARG(0))));
}
void I__wcscpy(CPU *c) {
    MC(ARG(0), 4 * ((uint32_t)wcslen(WP(ARG(1))) + 1));
    wcscpy(WP(ARG(0)), WP(ARG(1)));
    RET(ARG(0));
}
void I__wcsncpy(CPU *c) {
    MC(ARG(0), 4 * ARG(2));
    wcsncpy(WP(ARG(0)), WP(ARG(1)), ARG(2));
    RET(ARG(0));
}
void I__wcscat(CPU *c) {
    MC(ARG(0), 4 * ((uint32_t)(wcslen(WP(ARG(0))) + wcslen(WP(ARG(1)))) + 1));
    wcscat(WP(ARG(0)), WP(ARG(1)));
    RET(ARG(0));
}
void I__wcschr(CPU *c) {
    wchar_t *found = wcschr(WP(ARG(0)), (wchar_t)ARG(1));
    RET(found ? G_OF(found) : 0);
}
void I__wcsrchr(CPU *c) {
    wchar_t *found = wcsrchr(WP(ARG(0)), (wchar_t)ARG(1));
    RET(found ? G_OF(found) : 0);
}
void I__wcsstr(CPU *c) {
    wchar_t *found = wcsstr(WP(ARG(0)), WP(ARG(1)));
    RET(found ? G_OF(found) : 0);
}
void I__wcscmp(CPU *c) {
    RET(wcscmp(WP(ARG(0)), WP(ARG(1))));
}
void I__wcsncmp(CPU *c) {
    RET(wcsncmp(WP(ARG(0)), WP(ARG(1)), ARG(2)));
}
void I__wcslcpy(CPU *c) {
    uint32_t dst = ARG(0);
    uint32_t src = ARG(1);
    uint32_t size = ARG(2);
    uint32_t src_len = (uint32_t)wcslen(WP(src));
    if (size) {
        uint32_t copy_len = src_len >= size ? size - 1 : src_len;
        MC(dst, 4 * (copy_len + 1));
        memmove(M + dst, M + src, 4 * copy_len);
        wr32(dst + 4 * copy_len, 0);
    }
    RET(src_len);
}
void I__wcslcat(CPU *c) {
    uint32_t dst = ARG(0);
    uint32_t src = ARG(1);
    uint32_t size = ARG(2);
    uint32_t src_len = (uint32_t)wcslen(WP(src));
    uint32_t dst_len = 0;
    while (dst_len < size && rd32(dst + 4 * dst_len))
        dst_len++;
    if (dst_len == size) {
        RET(size + src_len);
        return;
    }
    uint32_t room = size - dst_len - 1;
    uint32_t copy_len = src_len > room ? room : src_len;
    MC(dst + 4 * dst_len, 4 * (copy_len + 1));
    memmove(M + dst + 4 * dst_len, M + src, 4 * copy_len);
    wr32(dst + 4 * (dst_len + copy_len), 0);
    RET(dst_len + src_len);
}
static int w_in_sep(uint32_t sep, uint32_t ch) {
    for (uint32_t k = 0; rd32(sep + 4 * k); k++)
        if (rd32(sep + 4 * k) == ch)
            return 1;
    return 0;
}
void I__wcstok(CPU *c) {   // (ws, sep, wchar_t **last); the saved position is a 32-bit guest pointer
    uint32_t cursor = ARG(0);
    uint32_t sep = ARG(1);
    uint32_t last_ptr = ARG(2);
    if (!cursor)
        cursor = rd32(last_ptr);
    if (!cursor) {
        RET(0);
        return;
    }
    while (rd32(cursor) && w_in_sep(sep, rd32(cursor)))
        cursor += 4;
    if (!rd32(cursor)) {
        wr32(last_ptr, 0);
        RET(0);
        return;
    }
    uint32_t tok = cursor;
    while (rd32(cursor) && !w_in_sep(sep, rd32(cursor)))
        cursor += 4;
    if (rd32(cursor)) {
        wr32(cursor, 0);
        wr32(last_ptr, cursor + 4);
    } else
        wr32(last_ptr, 0);
    RET(tok);
}
static void w_endptr(uint32_t end_ptr, wchar_t *end) {
    if (end_ptr)
        wr32(end_ptr, G_OF(end));
}
void I__wcstol(CPU *c) {
    wchar_t *end;
    long value = wcstol(WP(ARG(0)), &end, (int)ARG(2));
    w_endptr(ARG(1), end);
    RET((uint32_t)(value > 0x7FFFFFFFL ? 0x7FFFFFFFL : value < -0x80000000L ? -0x80000000L : value));
}
void I__wcstoul(CPU *c) {
    wchar_t *end;
    unsigned long value = wcstoul(WP(ARG(0)), &end, (int)ARG(2));
    w_endptr(ARG(1), end);
    RET((uint32_t)(value > 0xFFFFFFFFUL ? 0xFFFFFFFFUL : value));
}
void I__wcstoll(CPU *c) {
    wchar_t *end;
    long long value = wcstoll(WP(ARG(0)), &end, (int)ARG(2));
    w_endptr(ARG(1), end);
    RET64(value);
}
void I__wcstoull(CPU *c) {
    wchar_t *end;
    unsigned long long value = wcstoull(WP(ARG(0)), &end, (int)ARG(2));
    w_endptr(ARG(1), end);
    RET64(value);
}
void I__wcstod(CPU *c) {
    wchar_t *end;
    double value = wcstod(WP(ARG(0)), &end);
    w_endptr(ARG(1), end);
    RETF(value);
}
void I__wcstombs(CPU *c) {   // UTF-8 encode; dst == 0 counts only
    uint32_t dst = ARG(0);
    uint32_t src = ARG(1);
    uint32_t cap = ARG(2);
    uint32_t written = 0;
    for (;; src += 4) {
        uint32_t ch = rd32(src);
        char utf8[4];
        uint32_t utf8_len;
        if (!ch) {
            if (dst && written < cap)
                M[dst + written] = 0;
            break;
        }
        if (ch < 0x80) {
            utf8[0] = (char)ch;
            utf8_len = 1;
        } else if (ch < 0x800) {
            utf8[0] = (char)(0xC0 | (ch >> 6));
            utf8[1] = (char)(0x80 | (ch & 63));
            utf8_len = 2;
        } else if (ch < 0x10000) {
            utf8[0] = (char)(0xE0 | (ch >> 12));
            utf8[1] = (char)(0x80 | ((ch >> 6) & 63));
            utf8[2] = (char)(0x80 | (ch & 63));
            utf8_len = 3;
        } else {
            utf8[0] = (char)(0xF0 | (ch >> 18));
            utf8[1] = (char)(0x80 | ((ch >> 12) & 63));
            utf8[2] = (char)(0x80 | ((ch >> 6) & 63));
            utf8[3] = (char)(0x80 | (ch & 63));
            utf8_len = 4;
        }
        if (dst) {
            if (written + utf8_len > cap)
                break;
            memcpy(M + dst + written, utf8, utf8_len);
        }
        written += utf8_len;
    }
    RET(written);
}

// wide printf family: the wide format becomes a UTF-8 format, gformat_ext formats it, and the result is decoded back
static int wformat(uint32_t dst, uint32_t cap, uint32_t wfmt, uint32_t va, char *out, size_t outcap) {
    char narrow_fmt[4096];
    size_t fmt_len = 0;
    for (uint32_t wide_char = wfmt; fmt_len + 5 < sizeof narrow_fmt; wide_char += 4) {
        uint32_t ch = rd32(wide_char);
        if (!ch)
            break;
        if (ch < 0x80)
            narrow_fmt[fmt_len++] = (char)ch;
        else if (ch < 0x800) {
            narrow_fmt[fmt_len++] = (char)(0xC0 | (ch >> 6));
            narrow_fmt[fmt_len++] = (char)(0x80 | (ch & 63));
        } else if (ch < 0x10000) {
            narrow_fmt[fmt_len++] = (char)(0xE0 | (ch >> 12));
            narrow_fmt[fmt_len++] = (char)(0x80 | ((ch >> 6) & 63));
            narrow_fmt[fmt_len++] = (char)(0x80 | (ch & 63));
        } else {
            narrow_fmt[fmt_len++] = (char)(0xF0 | (ch >> 18));
            narrow_fmt[fmt_len++] = (char)(0x80 | ((ch >> 12) & 63));
            narrow_fmt[fmt_len++] = (char)(0x80 | ((ch >> 6) & 63));
            narrow_fmt[fmt_len++] = (char)(0x80 | (ch & 63));
        }
    }
    narrow_fmt[fmt_len] = 0;
    int len = gformat_ext(out, outcap, narrow_fmt, va);
    if (len < 0 || (size_t)len >= outcap)
        return -1;
    if (!dst)
        return len;
    uint32_t written = 0;   // decode UTF-8 into dst (cap wide chars including the terminator)
    for (int i = 0; i < len;) {
        unsigned char lead = (unsigned char)out[i];
        uint32_t code_point;
        int seq_len;
        if (lead < 0x80) {
            code_point = lead;
            seq_len = 1;
        } else if ((lead >> 5) == 6 && i + 1 < len) {
            code_point = ((lead & 31) << 6) | (out[i + 1] & 63);
            seq_len = 2;
        } else if ((lead >> 4) == 14 && i + 2 < len) {
            code_point = ((lead & 15) << 12) | ((out[i + 1] & 63) << 6) | (out[i + 2] & 63);
            seq_len = 3;
        } else if ((lead >> 3) == 30 && i + 3 < len) {
            code_point = ((lead & 7) << 18) | ((out[i + 1] & 63) << 12) | ((out[i + 2] & 63) << 6) | (out[i + 3] & 63);
            seq_len = 4;
        } else {
            code_point = lead;
            seq_len = 1;
        }
        if (written + 1 >= cap) {   // swprintf: -1 when it does not fit
            if (cap)
                wr32(dst + 4 * (cap - 1), 0);
            return -1;
        }
        wr32(dst + 4 * written++, code_point);
        i += seq_len;
    }
    if (cap)
        wr32(dst + 4 * written, 0);
    return (int)written;
}
void I__swprintf(CPU *c) {
    static _Thread_local char out[1 << 16];
    RET(wformat(ARG(0), ARG(1), ARG(2), c->esp + 4 + 12, out, sizeof out));
}
void I__vswprintf(CPU *c) {
    static _Thread_local char out[1 << 16];
    RET(wformat(ARG(0), ARG(1), ARG(2), ARG(3), out, sizeof out));
}
void I__wprintf(CPU *c) {
    static _Thread_local char out[1 << 16];
    int len = wformat(0, 0, ARG(0), c->esp + 4 + 4, out, sizeof out);
    if (len >= 0)
        fputs(out, stdout);
    RET(len);
}

// ---- remaining libm: doubles take 2 arg slots, floats 1; results go back on the x87 stack ----
void I__acos(CPU *c) {
    RETF(acos(ARGD(0)));
}
void I__asin(CPU *c) {
    RETF(asin(ARGD(0)));
}
void I__atan(CPU *c) {
    RETF(atan(ARGD(0)));
}
void I__log10(CPU *c) {
    RETF(log10(ARGD(0)));
}
void I__atan2f(CPU *c) {
    RETF(atan2f(ARGF(0), ARGF(1)));
}

// ---- small libc batch (BioShock Infinite) ----
#include <sys/time.h>
#include <CommonCrypto/CommonDigest.h>
void I__strspn(CPU *c) {
    RET(strspn(S(ARG(0)), S(ARG(1))));
}
void I__strtoll(CPU *c) {   // (str, char **end, base) -> long long in edx:eax
    char *end = NULL;
    long long value = strtoll(S(ARG(0)), ARG(1) ? &end : NULL, (int)ARG(2));
    if (ARG(1))
        wr32(ARG(1), ARG(0) + (uint32_t)(end - S(ARG(0))));
    c->eax = (uint32_t)(uint64_t)value;
    c->edx = (uint32_t)((uint64_t)value >> 32);
}
void I__putchar(CPU *c) {
    RET(putchar((int)ARG(0)));
}
void I__gethostname(CPU *c) {
    int result = gethostname(S(ARG(0)), (size_t)ARG(1));
    if (result)
        seterr();
    RET(result);
}
void I__utimes(CPU *c) {   // (path, const struct timeval[2]) : 32-bit timeval is {int32 sec, int32 usec}
    struct timeval tv[2];
    struct timeval *times = NULL;
    if (ARG(1)) {
        for (int i = 0; i < 2; i++) {
            tv[i].tv_sec = (int32_t)rd32(ARG(1) + TIMEVAL_SIZE * i + TIMEVAL_SEC);
            tv[i].tv_usec = (int32_t)rd32(ARG(1) + TIMEVAL_SIZE * i + TIMEVAL_USEC);
        }
        times = tv;
    }
    int r = utimes(S(ARG(0)), times);
    if (r)
        seterr();
    RET(r);
}
void I___exit(CPU *c) {
    fprintf(stderr, "[rt] guest called _exit(%d)\n", (int)ARG(0));
    fflush(stderr);
    _exit((int)ARG(0));
}
void I__ptrace(CPU *c) {   // PT_DENY_ATTACH anti-debug: pretend it worked
    RET(0);
}
void I__dlsym(CPU *c) {
    fprintf(stderr, "[rt] dlsym(\"%s\") -> NULL\n", S(ARG(1)));
    RET(0);
}
void I__flockfile(CPU *c) {
    (void)c;
}
void I__funlockfile(CPU *c) {
    (void)c;
}
void I__CC_MD5(CPU *c) {
    CC_MD5(G2H(ARG(0)), (CC_LONG)ARG(1), (unsigned char *)G2H(ARG(2)));
    RET(ARG(2));
}
// networking: report "no network" (BioShock Infinite is single-player; online features fail gracefully)
void I__getifaddrs(CPU *c) {
    if (ARG(0))
        wr32(ARG(0), 0);
    errno = ENOTSUP;
    seterr();
    RET((uint32_t)-1);
}
void I__freeifaddrs(CPU *c) {
    (void)c;
}
void I__ldexpf(CPU *c) {
    RETF(ldexpf(ARGF(0), (int)ARG(1)));
}
void I__exp2f(CPU *c) {
    RETF(exp2f(ARGF(0)));
}
