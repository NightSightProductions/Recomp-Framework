// kernel32 file system: Windows paths mapped onto the host, file handles over POSIX fds,
// directory search, volume queries, FILETIME conversions and the console bits of std I/O.
//
// Path mapping (guest Windows path -> host path):
//   <win_dir>\...    -> the game directory (the host cwd at boot); win_dir is rt_game.win_dir, e.g. C:\Games\X
//   X:\...           -> $<PREFIX>_DATA_DIR/x/... (default ~/Library/Application Support/<data_name>/x/...)
//   relative paths   -> resolved against the guest cwd, win_dir
// Lookups fall back to case-insensitive matching, component by component, so the guest's
// spelling of a path does not need to match the case on disk.
// Overlapped I/O completes synchronously: ReadFile/WriteFile return TRUE, fill the OVERLAPPED and set its event.
#include "rt.h"
#include "handles.h"
#include "game.h"
#include "listing_cache.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <strings.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <copyfile.h>

#define INVALID_HANDLE 0xFFFFFFFFFFFFFFFFull
#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define GENERIC_ALL 0x10000000u
#define FILE_READ_DATA 1u
#define FILE_WRITE_DATA 2u
#define FILE_APPEND_DATA 4u
#define FLAG_OVERLAPPED 0x40000000u
#define FLAG_DELETE_ON_CLOSE 0x04000000u
#define FLAG_BACKUP_SEMANTICS 0x02000000u
#define ATTR_READONLY 0x01u
#define ATTR_HIDDEN 0x02u
#define ATTR_DIRECTORY 0x10u
#define ATTR_ARCHIVE 0x20u

enum {
    ERR_FILE_NOT_FOUND = 2,
    ERR_PATH_NOT_FOUND = 3,
    ERR_TOO_MANY_OPEN = 4,
    ERR_ACCESS_DENIED = 5,
    ERR_INVALID_HANDLE = 6,
    ERR_NO_MORE_FILES = 18,
    ERR_GEN_FAILURE = 31,
    ERR_SHARING = 32,
    ERR_HANDLE_EOF = 38,
    ERR_NOT_SUPPORTED = 50,
    ERR_BAD_NETPATH = 53,
    ERR_FILE_EXISTS = 80,
    ERR_INVALID_PARAMETER = 87,
    ERR_DISK_FULL = 112,
    ERR_INVALID_NAME = 123,
    ERR_NEGATIVE_SEEK = 131,
    ERR_DIR_NOT_EMPTY = 145,
    ERR_ALREADY_EXISTS = 183,
    ERR_FILENAME_TOO_LONG = 206,
    ERR_IO_PENDING = 997,
};
#define STATUS_UNSUCCESSFUL 0xC0000001u
#define STATUS_END_OF_FILE 0xC0000011u
#define INVALID_FILE_SIZE 0xFFFFFFFFu   // also INVALID_SET_FILE_POINTER and INVALID_FILE_ATTRIBUTES
#define MAX_PATH 260
// The structures that describe a file start alike: dwFileAttributes, then the creation, last access and last write
// FILETIMEs.
#define FILEINFO_ATTRIBUTES 0
#define FILEINFO_CREATION 4
#define FILEINFO_ACCESS 12
#define FILEINFO_WRITE 20

extern void I_kernel32_dll_CloseHandle(CPU *c);

// ---------------- path mapping ----------------
static char g_root[PATH_MAX];   // host directory behind rt_game.win_dir
static char g_data[PATH_MAX];   // host directory holding the other drives
#define g_wdir (rt_game.win_dir)   // where the game believes it is installed: the guest path of g_root
// The guest's current directory. It starts as win_dir and, for most games, stays there: SetCurrentDirectory is
// accepted and ignored. With rt_game.guest_cwd the game can change it (Unreal Engine moves to its Binaries folder and
// names everything relative to that: "../../../Game/Content"). A changed value is a malloc'd normalized path that
// is never freed, so readers need no lock.
static char *_Atomic g_cwd_set;
static const char *wcwd(void) {
    const char *cwd = g_cwd_set;
    return cwd ? cwd : rt_game.win_dir;
}
#define g_wcwd (wcwd())
static pthread_once_t paths_once = PTHREAD_ONCE_INIT;
static uint32_t drive_made;   // bit per drive letter: host directory exists

static void mkdir_p(const char *path) {
    char partial[PATH_MAX];
    snprintf(partial, sizeof partial, "%s", path);
    for (char *cursor = partial + 1; *cursor; cursor++)
        if (*cursor == '/') {
            *cursor = 0;
            mkdir(partial, 0755);
            *cursor = '/';
        }
    mkdir(partial, 0755);
}
static void paths_init(void) {
    if (!getcwd(g_root, sizeof g_root))
        snprintf(g_root, sizeof g_root, ".");
    const char *data_dir = rt_game_env("DATA_DIR");
    const char *launcher_data = getenv("RECOMPLAUNCHER_DATA");
    if (data_dir && *data_dir)
        snprintf(g_data, sizeof g_data, "%s", data_dir);
    else if (rt_started_by_recomp_launcher() && launcher_data && *launcher_data)
        snprintf(g_data, sizeof g_data, "%s", launcher_data);
    else
        snprintf(g_data, sizeof g_data, "%s/Library/Application Support/%s", getenv("HOME") ? getenv("HOME") : "/tmp",
                 rt_game.data_name);
    mkdir_p(g_data);
    rt_log("[files] %s -> %s; other drives -> %s/<drive>\n", g_wdir, g_root, g_data);
}

// Normalize a guest path to an absolute "X:\a\b" form (or pass a UNC/device path through).
// Returns 0 if the result does not fit.
static int win_full(const char *in, char *out, size_t size) {
    char slashed[2048];
    size_t in_length = strlen(in);
    if (in_length >= sizeof slashed)
        return 0;
    for (size_t i = 0; i <= in_length; i++)
        slashed[i] = in[i] == '/' ? '\\' : in[i];
    const char *path = slashed;
    if (!strncmp(path, "\\\\?\\", 4))
        path += 4;
    if (path[0] == '\\' && path[1] == '\\')
        return snprintf(out, size, "%s", path) < (int)size;
    char absolute[4096];
    const char *cwd = g_wcwd;
    if (isalpha((unsigned char)path[0]) && path[1] == ':') {
        char drive = (char)toupper((unsigned char)path[0]);
        if (path[2] == '\\')
            snprintf(absolute, sizeof absolute, "%c:%s", drive, path + 2);
        else if (drive == cwd[0])
            snprintf(absolute, sizeof absolute, "%s\\%s", cwd, path + 2);   // drive-relative
        else
            snprintf(absolute, sizeof absolute, "%c:\\%s", drive, path + 2);
    } else if (path[0] == '\\')
        snprintf(absolute, sizeof absolute, "%c:%s", cwd[0], path);
    else
        snprintf(absolute, sizeof absolute, "%s\\%s", cwd, path);
    int trailing = in_length && slashed[in_length - 1] == '\\';

    char *components[512];
    int component_count = 0;
    char *rest = absolute + 3;
    char *token;
    while ((token = strsep(&rest, "\\")) != NULL) {
        if (!*token || !strcmp(token, "."))
            continue;
        if (!strcmp(token, "..")) {
            if (component_count)
                component_count--;
            continue;
        }
        size_t token_length = strlen(token);
        while (token_length > 1 && (token[token_length - 1] == '.' || token[token_length - 1] == ' '))
            token[--token_length] = 0;   // Windows trims these
        if (component_count < 512)
            components[component_count++] = token;
    }
    size_t out_length = (size_t)snprintf(out, size, "%c:", absolute[0]);
    for (int i = 0; i < component_count && out_length < size; i++)
        out_length += (size_t)snprintf(out + out_length, size - out_length, "\\%s", components[i]);
    if ((!component_count || trailing) && out_length < size)
        out_length += (size_t)snprintf(out + out_length, size - out_length, "\\");
    return out_length < size;
}

// Fix the case of each missing component of a host path (below `root_length`, the mapped root) to match the disk.
static void ci_resolve(char *path, size_t root_length) {
    struct stat info;
    if (!lstat(path, &info))
        return;
    size_t slash = root_length;
    while (path[slash]) {   // path[slash] == '/'
        size_t start = slash + 1;
        size_t end = start;
        while (path[end] && path[end] != '/')
            end++;
        char saved = path[end];
        path[end] = 0;
        if (lstat(path, &info)) {
            int found = 0;
            path[slash] = 0;
            DIR *dir = opendir(*path ? path : "/");
            path[slash] = '/';
            if (dir) {
                struct dirent *entry;
                while ((entry = readdir(dir)))
                    if (strlen(entry->d_name) == end - start &&
                        !strncasecmp(entry->d_name, path + start, end - start)) {
                        memcpy(path + start, entry->d_name, end - start);
                        found = 1;
                        break;
                    }
                closedir(dir);
            }
            if (!found) {
                path[end] = saved;
                return;
            }
        }
        path[end] = saved;
        slash = end;
    }
}

// Guest path -> malloc'd host path, or NULL with the last error set.
static char *host_path(const char *win) {
    pthread_once(&paths_once, paths_init);
    if (!win || !*win) {
        set_last_error(ERR_PATH_NOT_FOUND);
        return NULL;
    }
    if (!strcasecmp(win, "NUL") || !strcasecmp(win, "\\\\.\\NUL"))
        return strdup("/dev/null");
    if (!strcasecmp(win, "CONOUT$"))
        return strdup("/dev/stdout");
    if (!strcasecmp(win, "CONIN$"))
        return strdup("/dev/stdin");
    char full[4096];
    if (!win_full(win, full, sizeof full)) {
        set_last_error(ERR_FILENAME_TOO_LONG);
        return NULL;
    }
    if (full[0] == '\\') {   // UNC and \\.\ devices
        set_last_error(ERR_BAD_NETPATH);
        return NULL;
    }
    const char *rest = full + 2;
    char base[PATH_MAX];
    int in_game_folder = 0;
    size_t win_dir_length = strlen(g_wdir) - 2;   // win_dir without its drive ("\\Games\\X")
    if (toupper((unsigned char)full[0]) == toupper((unsigned char)g_wdir[0]) &&
        !strncasecmp(rest, g_wdir + 2, win_dir_length) && (rest[win_dir_length] == '\\' || !rest[win_dir_length])) {
        snprintf(base, sizeof base, "%s", g_root);
        rest += win_dir_length;
        in_game_folder = 1;
    } else {
        int drive = full[0] - 'A';
        snprintf(base, sizeof base, "%s/%c", g_data, 'a' + drive);
        if (!(__atomic_load_n(&drive_made, __ATOMIC_RELAXED) & (1u << drive))) {
            mkdir(base, 0755);
            __atomic_fetch_or(&drive_made, 1u << drive, __ATOMIC_RELAXED);
        }
    }
    size_t base_length = strlen(base);
    size_t rest_length = strlen(rest);
    char *host = malloc(base_length + rest_length + 1);
    memcpy(host, base, base_length);
    for (size_t i = 0; i <= rest_length; i++)
        host[base_length + i] = rest[i] == '\\' ? '/' : rest[i];
    size_t length = base_length + rest_length;
    while (length > base_length && host[length - 1] == '/')
        host[--length] = 0;
#ifdef HOST_IOS
    // the game folder is usually on another computer there: its listings are asked for once and kept
    if (in_game_folder) {
        rt_listing_resolve(host, base_length);
        return host;
    }
#else
    (void)in_game_folder;
#endif
    ci_resolve(host, base_length);
    return host;
}

char *rt_host_path(const char *win) {
    return host_path(win);
}

static uint32_t errno_err(int error, const char *host) {
    switch (error) {
    case ENOENT:
        if (host) {   // FILE_NOT_FOUND only when the containing directory exists
            char folder[PATH_MAX];
            snprintf(folder, sizeof folder, "%s", host);
            char *slash = strrchr(folder, '/');
            struct stat st;
            if (slash && slash != folder) {
                *slash = 0;
                if (stat(folder, &st) || !S_ISDIR(st.st_mode))
                    return ERR_PATH_NOT_FOUND;
            }
        }
        return ERR_FILE_NOT_FOUND;
    case ENOTDIR:
        return ERR_PATH_NOT_FOUND;
    case EACCES:
    case EPERM:
    case EISDIR:
    case EROFS:
        return ERR_ACCESS_DENIED;
    case EEXIST:
        return ERR_FILE_EXISTS;
    case ENOTEMPTY:
        return ERR_DIR_NOT_EMPTY;
    case ENOSPC:
    case EDQUOT:
        return ERR_DISK_FULL;
    case EMFILE:
    case ENFILE:
        return ERR_TOO_MANY_OPEN;
    case ENAMETOOLONG:
        return ERR_FILENAME_TOO_LONG;
    case EBUSY:
        return ERR_SHARING;
    case EBADF:
        return ERR_INVALID_HANDLE;
    case EINVAL:
        return ERR_INVALID_PARAMETER;
    default:
        return ERR_GEN_FAILURE;
    }
}

// ---------------- small helpers ----------------
static char *arg_str(uint64_t address, int wide) {
    if (!address)
        return NULL;
    if (wide)
        return w16_to_utf8(PTR(address));
    return strdup(PTR(address));
}
// Copy a string result: returns its length if it fit in `capacity` chars (with NUL), else the size needed with NUL.
static uint32_t put_str(uint64_t buf, uint32_t capacity, const char *text, int wide) {
    if (wide) {
        uint16_t *wide_text = utf8_to_w16(text);
        uint32_t length = (uint32_t)w16len(wide_text);
        if (buf && capacity > length)
            memcpy(PTR(buf), wide_text, (length + 1) * 2u);
        free(wide_text);
        return capacity > length ? length : length + 1;
    }
    uint32_t length = (uint32_t)strlen(text);
    if (buf && capacity > length)
        memcpy(PTR(buf), text, length + 1);
    return capacity > length ? length : length + 1;
}
static void put_fixed(uint64_t buf, uint32_t capacity, const char *text) {
    if (buf && capacity) {
        strlcpy(PTR(buf), text, capacity);
    }
}
static uint64_t ts_ft(struct timespec time) {
    return (uint64_t)((int64_t)time.tv_sec + 11644473600ll) * 10000000ull + (uint64_t)time.tv_nsec / 100;
}
static uint32_t attrs_of(const struct stat *st, const char *name) {
    uint32_t attributes = S_ISDIR(st->st_mode) ? ATTR_DIRECTORY : ATTR_ARCHIVE;
    if (!(st->st_mode & S_IWUSR))
        attributes |= ATTR_READONLY;
    if (name && name[0] == '.' && strcmp(name, ".") && strcmp(name, ".."))
        attributes |= ATTR_HIDDEN;
    return attributes;
}
static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}
// stat a guest path; NULL host path on failure (last error set)
static char *stat_path(const char *win, struct stat *st) {
    char *host = host_path(win);
    if (host && stat(host, st)) {
        set_last_error(errno_err(errno, host));
        free(host);
        return NULL;
    }
    return host;
}

// ---------------- file handles ----------------
static void file_close(HObj *file) {
    if (file->fd > 2)
        close(file->fd);
    if ((file->fflags & FLAG_DELETE_ON_CLOSE) && file->name)
        unlink(file->name);
}
// fd behind a guest handle (std handles map to 0/1/2); -1 with ERROR_INVALID_HANDLE
static int fd_of(uint64_t handle, HObj **object_out) {
    if (object_out)
        *object_out = NULL;
    switch (handle >> 32) {
    case 0x53544430:
        return 0;
    case 0x53544431:
        return 1;
    case 0x53544432:
        return 2;
    }
    HObj *object = h_get(handle);
    if (!object || object->type != HT_FILE) {
        set_last_error(ERR_INVALID_HANDLE);
        return -1;
    }
    if (object_out)
        *object_out = object;
    return object->fd;
}

// CreateFile(name, access, share, sec, disposition, flags, template)
static void create_file(CPU *c, int wide) {
    char *win = arg_str(A0, wide);
    uint32_t access = (uint32_t)A1;
    uint32_t disposition = (uint32_t)AN(4);
    uint32_t flags = (uint32_t)AN(5);
    char *host = NULL;
    if (win && !strncmp(win, "\\\\.\\", 4) && strcasecmp(win, "\\\\.\\NUL"))
        set_last_error(ERR_FILE_NOT_FOUND);   // devices
    else
        host = host_path(win);
    if (!host) {
        free(win);
        RET(INVALID_HANDLE);
        return;
    }

    int reads = (access & (GENERIC_READ | GENERIC_ALL | FILE_READ_DATA)) != 0;
    int writes = (access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA)) != 0;
    int open_flags = O_CLOEXEC | (writes ? (reads ? O_RDWR : O_WRONLY) : O_RDONLY);
    if (writes && !(access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA)))
        open_flags |= O_APPEND;
    struct stat st;
    int existed = !stat(host, &st);
    if (existed && S_ISDIR(st.st_mode)) {
        if (!(flags & FLAG_BACKUP_SEMANTICS) || disposition == 1 || disposition == 2) {
            set_last_error(ERR_ACCESS_DENIED);
            goto fail;
        }
        open_flags = O_CLOEXEC | O_RDONLY;
    } else {
        switch (disposition) {
        case 1:
            open_flags |= O_CREAT | O_EXCL;
            break;   // CREATE_NEW
        case 2:
            open_flags |= O_CREAT | O_TRUNC;
            if (!writes)
                open_flags = (open_flags & ~O_ACCMODE) | O_RDWR;
            break;   // CREATE_ALWAYS
        case 3:
            break;   // OPEN_EXISTING
        case 4:
            open_flags |= O_CREAT;
            break;   // OPEN_ALWAYS
        case 5:
            open_flags |= O_TRUNC;
            if (!writes)
                open_flags = (open_flags & ~O_ACCMODE) | O_RDWR;
            break;   // TRUNCATE_EXISTING
        default:
            set_last_error(ERR_INVALID_PARAMETER);
            goto fail;
        }
    }
    int fd = open(host, open_flags, 0644);
    if (fd < 0) {
        set_last_error(errno_err(errno, host));
        goto fail;
    }
    HObj *file = h_alloc(HT_FILE);
    file->fd = fd;
    file->fflags = flags;
    file->name = host;
    file->close = file_close;
    set_last_error(existed && (disposition == 2 || disposition == 4) ? ERR_ALREADY_EXISTS : 0);
    free(win);
    RET(h_new(file));
    return;
fail:
    free(host);
    free(win);
    RET(INVALID_HANDLE);
}
void I_kernel32_dll_CreateFileA(CPU *c) {
    create_file(c, 0);
}
void I_kernel32_dll_CreateFileW(CPU *c) {
    create_file(c, 1);
}

// full transfer (regular files); one call for terminals/pipes. offset < 0: use the file position.
static int64_t io_all(int fd, uint8_t *buf, size_t size, int64_t offset, int is_write) {
    size_t done = 0;
    while (done < size) {
        ssize_t moved = offset >= 0
                            ? (is_write ? pwrite(fd, buf + done, size - done, offset + (int64_t)done)
                                        : pread(fd, buf + done, size - done, offset + (int64_t)done))
                            : (is_write ? write(fd, buf + done, size - done) : read(fd, buf + done, size - done));
        if (moved < 0) {
            if (errno == EINTR)
                continue;
            return done ? (int64_t)done : -1;
        }
        if (moved == 0)
            break;
        done += (size_t)moved;
        if (!is_write && fd <= 2)
            break;
    }
    return (int64_t)done;
}
// OVERLAPPED: Internal (the status), InternalHigh (the bytes moved), Offset, OffsetHigh, hEvent
#define OVL_STATUS 0
#define OVL_BYTES 8
#define OVL_OFFSET 16
#define OVL_OFFSET_HIGH 20
#define OVL_EVENT 24
// file: the handle's object (NULL if unknown); a file associated with a completion port gets a packet (iocp.c)
static void ovl_done(HObj *file, uint64_t ovl, uint32_t status, uint64_t bytes) {
    wr64(ovl + OVL_STATUS, status);
    wr64(ovl + OVL_BYTES, bytes);
    rt_iocp_complete(file, ovl, status, bytes);
    uint64_t event_handle = rd64(ovl + OVL_EVENT) & ~3ull;   // low bit: "don't post to a completion port"
    if (event_handle) {
        h_lock();
        HObj *event = h_get(event_handle);
        if (event && event->type == HT_EVENT) {
            event->state = 1;
            h_wake(event);
        }
        h_unlock();
    }
}
// ReadFile/WriteFile(h, buf, n, *done, ovl)
static void rw_file(CPU *c, int is_write) {
    uint64_t buf = A1;
    uint64_t done_out = A3;
    uint64_t ovl = AN(4);
    uint32_t size = (uint32_t)A2;
    HObj *file;
    int fd = fd_of(A0, &file);
    if (done_out)
        wr32(done_out, 0);
    if (fd < 0) {
        RET(0);
        return;
    }
    int64_t offset = -1;
    if (ovl) {
        offset = (int64_t)((uint64_t)rd32(ovl + OVL_OFFSET) | (uint64_t)rd32(ovl + OVL_OFFSET_HIGH) << 32);
        if (!(file && (file->fflags & FLAG_OVERLAPPED))) {   // sync handle: also moves the file pointer
            lseek(fd, offset, SEEK_SET);
            offset = -1;
        }
    }
    int64_t moved = io_all(fd, PTR(buf), size, offset, is_write);
    if (moved < 0) {
        uint32_t error = errno_err(errno, NULL);
        if (ovl)
            ovl_done(file, ovl, STATUS_UNSUCCESSFUL, 0);
        set_last_error(error);
        RET(0);
        return;
    }
    if (done_out)
        wr32(done_out, (uint32_t)moved);
    if (ovl) {
        if (!is_write && moved == 0 && size) {
            ovl_done(file, ovl, STATUS_END_OF_FILE, 0);
            set_last_error(ERR_HANDLE_EOF);
            RET(0);
            return;
        }
        ovl_done(file, ovl, 0, (uint64_t)moved);
    }
    RET(1);
}
void I_kernel32_dll_ReadFile(CPU *c) {
    rw_file(c, 0);
}
void I_kernel32_dll_WriteFile(CPU *c) {
    rw_file(c, 1);
}

// ReadFileScatter(h, FILE_SEGMENT_ELEMENT segs[], n, reserved, ovl): reads n bytes at the OVERLAPPED's offset into
// one system page (0x1000, as GetSystemInfo reports) per segment, each segment a 64-bit buffer pointer. Windows
// requires an overlapped, unbuffered handle, and such a read always goes pending: callers (id Tech's
// virtual-texture page streamer) only handle FALSE + ERROR_IO_PENDING followed by GetOverlappedResult. The function
// has no bytes-read output, so on a TRUE return the streamer sees 0 bytes and zero-fills the pages (black textures).
// So the read is done here at once, but reported as pending; the OVERLAPPED already holds the result.
#include <sys/uio.h>
void I_kernel32_dll_ReadFileScatter(CPU *c) {
    uint64_t segs = A1;
    uint64_t ovl = AN(4);
    uint32_t size = (uint32_t)A2;
    const size_t page = 0x1000;
    HObj *file;
    int fd = fd_of(A0, &file);
    if (fd < 0 || !ovl || !segs) {
        set_last_error(ERR_INVALID_PARAMETER);
        RET(0);
        return;
    }
    int64_t offset = (int64_t)((uint64_t)rd32(ovl + OVL_OFFSET) | (uint64_t)rd32(ovl + OVL_OFFSET_HIGH) << 32);
    size_t total = 0;
    size_t npages = (size + page - 1) / page;
    struct iovec iov[256];
    while (total < size) {
        int iov_count = 0;
        size_t want = 0;
        for (size_t page_index = total / page; page_index < npages && iov_count < 256; page_index++, iov_count++) {
            iov[iov_count].iov_base = PTR(rd64(segs + 8 * page_index));
            iov[iov_count].iov_len = (page_index + 1) * page <= size ? page : size - page_index * page;
            want += iov[iov_count].iov_len;
        }
        ssize_t read_bytes = preadv(fd, iov, iov_count, offset + (int64_t)total);
        if (read_bytes < 0) {
            if (errno == EINTR)
                continue;
            ovl_done(file, ovl, STATUS_UNSUCCESSFUL, total);
            set_last_error(errno_err(errno, NULL));
            RET(0);
            return;
        }
        total += (size_t)read_bytes;
        if ((size_t)read_bytes < want)
            break;   // end of file
    }
    if (!total && size)
        ovl_done(file, ovl, STATUS_END_OF_FILE, 0);   // reported by GetOverlappedResult
    else
        ovl_done(file, ovl, 0, total);
    set_last_error(ERR_IO_PENDING);
    RET(0);
}

// GetOverlappedResult(h, ovl, *bytes, wait): everything completed synchronously
void I_kernel32_dll_GetOverlappedResult(CPU *c) {
    uint64_t ovl = A1;
    uint32_t status = (uint32_t)rd64(ovl + OVL_STATUS);
    if (A2)
        wr32(A2, (uint32_t)rd64(ovl + OVL_BYTES));
    if (status == 0) {
        RET(1);
        return;
    }
    set_last_error(status == STATUS_END_OF_FILE ? ERR_HANDLE_EOF : ERR_GEN_FAILURE);
    RET(0);
}

#define FILE_CURRENT 1
#define FILE_END 2
static int whence_of(uint32_t method) {
    if (method == FILE_CURRENT)
        return SEEK_CUR;
    if (method == FILE_END)
        return SEEK_END;
    return SEEK_SET;
}
// SetFilePointer(h, lo, *hi, method) -> new low dword
void I_kernel32_dll_SetFilePointer(CPU *c) {
    int fd = fd_of(A0, NULL);
    if (fd < 0) {
        RET(INVALID_FILE_SIZE);
        return;
    }
    int64_t dist = A2 ? (int64_t)((uint64_t)rd32(A2) << 32 | (uint32_t)A1) : (int64_t)(int32_t)A1;
    off_t position = lseek(fd, dist, whence_of((uint32_t)A3));
    if (position < 0) {
        set_last_error(ERR_NEGATIVE_SEEK);
        RET(INVALID_FILE_SIZE);
        return;
    }
    if (A2)
        wr32(A2, (uint32_t)((uint64_t)position >> 32));
    set_last_error(0);
    RET((uint32_t)position);
}
// SetFilePointerEx(h, LARGE_INTEGER dist, *newpos, method)
void I_kernel32_dll_SetFilePointerEx(CPU *c) {
    int fd = fd_of(A0, NULL);
    if (fd < 0) {
        RET(0);
        return;
    }
    off_t position = lseek(fd, (int64_t)A1, whence_of((uint32_t)A3));
    if (position < 0) {
        set_last_error(ERR_NEGATIVE_SEEK);
        RET(0);
        return;
    }
    if (A2)
        wr64(A2, (uint64_t)position);
    RET(1);
}
void I_kernel32_dll_GetFileSize(CPU *c) {
    int fd = fd_of(A0, NULL);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) {
        set_last_error(ERR_INVALID_HANDLE);
        RET(INVALID_FILE_SIZE);
        return;
    }
    if (A1)
        wr32(A1, (uint32_t)((uint64_t)st.st_size >> 32));
    set_last_error(0);
    RET((uint32_t)st.st_size);
}
void I_kernel32_dll_GetFileSizeEx(CPU *c) {
    int fd = fd_of(A0, NULL);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) {
        set_last_error(ERR_INVALID_HANDLE);
        RET(0);
        return;
    }
    wr64(A1, (uint64_t)st.st_size);
    RET(1);
}
void I_kernel32_dll_GetFileTime(CPU *c) {
    int fd = fd_of(A0, NULL);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) {
        set_last_error(ERR_INVALID_HANDLE);
        RET(0);
        return;
    }
    if (A1)
        wr64(A1, ts_ft(st.st_birthtimespec));
    if (A2)
        wr64(A2, ts_ft(st.st_atimespec));
    if (A3)
        wr64(A3, ts_ft(st.st_mtimespec));
    RET(1);
}
// GetFileInformationByHandle(h, BY_HANDLE_FILE_INFORMATION*): the common start, then the volume serial, the size,
// the link count and the file index (each 64-bit value high half first). The UCRT's fstat uses it.
#define BHFI_VOLUME_SERIAL 28
#define BHFI_SIZE_HIGH 32
#define BHFI_SIZE_LOW 36
#define BHFI_LINKS 40
#define BHFI_INDEX_HIGH 44
#define BHFI_INDEX_LOW 48
void I_kernel32_dll_GetFileInformationByHandle(CPU *c) {
    HObj *file;
    int fd = fd_of(A0, &file);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) {
        set_last_error(ERR_INVALID_HANDLE);
        RET(0);
        return;
    }
    uint64_t info = A1;
    wr32(info + FILEINFO_ATTRIBUTES, attrs_of(&st, file && file->name ? file->name : ""));
    wr64(info + FILEINFO_CREATION, ts_ft(st.st_birthtimespec));
    wr64(info + FILEINFO_ACCESS, ts_ft(st.st_atimespec));
    wr64(info + FILEINFO_WRITE, ts_ft(st.st_mtimespec));
    wr32(info + BHFI_VOLUME_SERIAL, (uint32_t)st.st_dev);
    wr32(info + BHFI_SIZE_HIGH, (uint32_t)((uint64_t)st.st_size >> 32));
    wr32(info + BHFI_SIZE_LOW, (uint32_t)st.st_size);
    wr32(info + BHFI_LINKS, (uint32_t)st.st_nlink);
    wr32(info + BHFI_INDEX_HIGH, (uint32_t)((uint64_t)st.st_ino >> 32));
    wr32(info + BHFI_INDEX_LOW, (uint32_t)st.st_ino);
    RET(1);
}
// CancelIo(h): overlapped I/O here completes inside the call that starts it, so nothing is ever outstanding
void I_kernel32_dll_CancelIo(CPU *c) {
    RET(1);
}
void I_kernel32_dll_SetEndOfFile(CPU *c) {
    int fd = fd_of(A0, NULL);
    if (fd < 0) {
        RET(0);
        return;
    }
    off_t position = lseek(fd, 0, SEEK_CUR);
    if (position < 0 || ftruncate(fd, position)) {
        set_last_error(errno_err(errno, NULL));
        RET(0);
        return;
    }
    RET(1);
}
void I_kernel32_dll_FlushFileBuffers(CPU *c) {
    int fd = fd_of(A0, NULL);
    if (fd < 0) {
        RET(0);
        return;
    }
    if (fd > 2)
        fsync(fd);
    RET(1);
}
// the FILE_INFO_BY_HANDLE_CLASS values handled
#define FILE_BASIC_INFO_CLASS 0
#define FILE_STANDARD_INFO_CLASS 1
#define FILE_DISPOSITION_INFO_CLASS 4
#define FILE_END_OF_FILE_INFO_CLASS 6
// FILE_BASIC_INFO: CreationTime, LastAccessTime, LastWriteTime, ChangeTime, FileAttributes
#define BASIC_INFO_CREATION 0
#define BASIC_INFO_ACCESS 8
#define BASIC_INFO_WRITE 16
#define BASIC_INFO_CHANGE 24
#define BASIC_INFO_ATTRIBUTES 32
#define BASIC_INFO_SIZE 40
// FILE_STANDARD_INFO: AllocationSize, EndOfFile, NumberOfLinks, DeletePending, Directory
#define STANDARD_INFO_ALLOCATION 0
#define STANDARD_INFO_END_OF_FILE 8
#define STANDARD_INFO_LINKS 16
#define STANDARD_INFO_DELETE_PENDING 20
#define STANDARD_INFO_DIRECTORY 21
#define STANDARD_INFO_SIZE 24
// GetFileInformationByHandleEx(h, class, buf, size): FileBasicInfo and FileStandardInfo
void I_kernel32_dll_GetFileInformationByHandleEx(CPU *c) {
    HObj *file;
    int fd = fd_of(A0, &file);
    struct stat st;
    uint64_t info = A2;
    if (fd < 0 || fstat(fd, &st)) {
        set_last_error(ERR_INVALID_HANDLE);
        RET(0);
        return;
    }
    switch ((uint32_t)A1) {
    case FILE_BASIC_INFO_CLASS:
        if ((uint32_t)A3 < BASIC_INFO_SIZE)
            break;
        memset(PTR(info), 0, BASIC_INFO_SIZE);
        wr64(info + BASIC_INFO_CREATION, ts_ft(st.st_birthtimespec));
        wr64(info + BASIC_INFO_ACCESS, ts_ft(st.st_atimespec));
        wr64(info + BASIC_INFO_WRITE, ts_ft(st.st_mtimespec));
        wr64(info + BASIC_INFO_CHANGE, ts_ft(st.st_ctimespec));
        wr32(info + BASIC_INFO_ATTRIBUTES, attrs_of(&st, file && file->name ? base_name(file->name) : NULL));
        RET(1);
        return;
    case FILE_STANDARD_INFO_CLASS:
        if ((uint32_t)A3 < STANDARD_INFO_SIZE)
            break;
        memset(PTR(info), 0, STANDARD_INFO_SIZE);
        wr64(info + STANDARD_INFO_ALLOCATION, (uint64_t)st.st_blocks * 512);
        wr64(info + STANDARD_INFO_END_OF_FILE, (uint64_t)st.st_size);
        wr32(info + STANDARD_INFO_LINKS, (uint32_t)st.st_nlink);
        wr8(info + STANDARD_INFO_DELETE_PENDING, file && (file->fflags & FLAG_DELETE_ON_CLOSE));
        wr8(info + STANDARD_INFO_DIRECTORY, S_ISDIR(st.st_mode));
        RET(1);
        return;
    default:
        rt_log("[files] GetFileInformationByHandleEx class %u not supported\n", (unsigned)A1);
        set_last_error(ERR_NOT_SUPPORTED);
        RET(0);
        return;
    }
    set_last_error(ERR_INVALID_PARAMETER);
    RET(0);
}
// SetFileInformationByHandle(h, class, buf, size): FileDispositionInfo, FileEndOfFileInfo, FileBasicInfo (ignored)
void I_kernel32_dll_SetFileInformationByHandle(CPU *c) {
    HObj *file;
    int fd = fd_of(A0, &file);
    if (fd < 0) {
        RET(0);
        return;
    }
    switch ((uint32_t)A1) {
    case FILE_BASIC_INFO_CLASS:
        RET(1);
        return;
    case FILE_DISPOSITION_INFO_CLASS:   // { DeleteFile }
        if (file) {
            if (rd8(A2))
                file->fflags |= FLAG_DELETE_ON_CLOSE;
            else
                file->fflags &= ~FLAG_DELETE_ON_CLOSE;
        }
        RET(1);
        return;
    case FILE_END_OF_FILE_INFO_CLASS:   // { EndOfFile }
        if (ftruncate(fd, (off_t)rd64(A2))) {
            set_last_error(errno_err(errno, NULL));
            RET(0);
            return;
        }
        RET(1);
        return;
    default:
        rt_log("[files] SetFileInformationByHandle class %u not supported\n", (unsigned)A1);
        set_last_error(ERR_NOT_SUPPORTED);
        RET(0);
    }
}
// No other process shares these files: byte-range locks always succeed.
void I_kernel32_dll_LockFile(CPU *c) {
    RET(1);
}
void I_kernel32_dll_UnlockFile(CPU *c) {
    RET(1);
}
void I_kernel32_dll_LockFileEx(CPU *c) {
    HObj *file = NULL;
    fd_of(A0, &file);
    if (AN(5))
        ovl_done(file, AN(5), 0, 0);
    RET(1);
}
void I_kernel32_dll_UnlockFileEx(CPU *c) {
    HObj *file = NULL;
    fd_of(A0, &file);
    if (AN(4))
        ovl_done(file, AN(4), 0, 0);
    RET(1);
}

// ---------------- attributes / file operations by name ----------------
static void get_attrs(CPU *c, int wide) {
    char *win = arg_str(A0, wide);
    struct stat st;
    char *host = stat_path(win, &st);
    RET(host ? attrs_of(&st, base_name(host)) : INVALID_FILE_SIZE);
    free(host);
    free(win);
}
void I_kernel32_dll_GetFileAttributesA(CPU *c) {
    get_attrs(c, 0);
}
void I_kernel32_dll_GetFileAttributesW(CPU *c) {
    get_attrs(c, 1);
}
// GetFileAttributesEx(name, level, WIN32_FILE_ATTRIBUTE_DATA*): the common start, then the size, high half first.
// WIN32_FIND_DATA has the same fields.
#define FILEINFO_SIZE_HIGH 28
#define FILEINFO_SIZE_LOW 32
static void get_attrs_ex(CPU *c, int wide) {
    char *win = arg_str(A0, wide);
    struct stat st;
    uint64_t info = A2;
    char *host = stat_path(win, &st);
    if (host) {
        wr32(info + FILEINFO_ATTRIBUTES, attrs_of(&st, base_name(host)));
        wr64(info + FILEINFO_CREATION, ts_ft(st.st_birthtimespec));
        wr64(info + FILEINFO_ACCESS, ts_ft(st.st_atimespec));
        wr64(info + FILEINFO_WRITE, ts_ft(st.st_mtimespec));
        uint64_t size = S_ISDIR(st.st_mode) ? 0 : (uint64_t)st.st_size;
        wr32(info + FILEINFO_SIZE_HIGH, (uint32_t)(size >> 32));
        wr32(info + FILEINFO_SIZE_LOW, (uint32_t)size);
    }
    RET(host != NULL);
    free(host);
    free(win);
}
void I_kernel32_dll_GetFileAttributesExA(CPU *c) {
    get_attrs_ex(c, 0);
}
void I_kernel32_dll_GetFileAttributesExW(CPU *c) {
    get_attrs_ex(c, 1);
}
static void set_attrs(CPU *c, int wide) {
    char *win = arg_str(A0, wide);
    struct stat st;
    char *host = stat_path(win, &st);
    if (host)
        chmod(host, ((uint32_t)A1 & ATTR_READONLY) ? (st.st_mode & ~0222) : (st.st_mode | S_IWUSR));
    RET(host != NULL);
    free(host);
    free(win);
}
void I_kernel32_dll_SetFileAttributesA(CPU *c) {
    set_attrs(c, 0);
}
void I_kernel32_dll_SetFileAttributesW(CPU *c) {
    set_attrs(c, 1);
}

static void path_op(CPU *c, int wide, int op) {   // 0 DeleteFile, 1 CreateDirectory, 2 RemoveDirectory
    char *win = arg_str(A0, wide);
    char *host = host_path(win);
    int ok = 0;
    struct stat st;
    if (host) {
        int result;
        if (op == 0) {
            if (!stat(host, &st) && S_ISDIR(st.st_mode)) {
                errno = EISDIR;
                result = -1;
            } else
                result = unlink(host);
        } else if (op == 1)
            result = mkdir(host, 0755);
        else
            result = rmdir(host);
        ok = result == 0;
        if (!ok)
            set_last_error(op == 1 && errno == EEXIST ? ERR_ALREADY_EXISTS : errno_err(errno, host));
    }
    RET(ok);
    free(host);
    free(win);
}
void I_kernel32_dll_DeleteFileA(CPU *c) {
    path_op(c, 0, 0);
}
void I_kernel32_dll_DeleteFileW(CPU *c) {
    path_op(c, 1, 0);
}
void I_kernel32_dll_CreateDirectoryA(CPU *c) {
    path_op(c, 0, 1);
}
void I_kernel32_dll_CreateDirectoryW(CPU *c) {
    path_op(c, 1, 1);
}
void I_kernel32_dll_RemoveDirectoryA(CPU *c) {
    path_op(c, 0, 2);
}
void I_kernel32_dll_RemoveDirectoryW(CPU *c) {
    path_op(c, 1, 2);
}

// MoveFileEx(src, dst, flags): REPLACE_EXISTING 1, COPY_ALLOWED 2, DELAY_UNTIL_REBOOT 4
static void move_file(CPU *c, int wide) {
    char *win_src = arg_str(A0, wide);
    char *win_dst = arg_str(A1, wide);
    uint32_t flags = (uint32_t)A2;
    char *src = host_path(win_src);
    char *dst = win_dst ? host_path(win_dst) : NULL;
    int ok = 0;
    struct stat st;
    if (!win_dst && (flags & 4))
        ok = 1;   // delete at reboot: never happens
    else if (src && dst) {
        if (!(flags & 1) && !stat(dst, &st))
            set_last_error(ERR_ALREADY_EXISTS);
        else if (!rename(src, dst))
            ok = 1;
        else if (errno == EXDEV && (flags & 2) && !copyfile(src, dst, NULL, COPYFILE_ALL) && !unlink(src))
            ok = 1;
        else
            set_last_error(errno_err(errno, src));
    }
    RET(ok);
    free(src);
    free(dst);
    free(win_src);
    free(win_dst);
}
void I_kernel32_dll_MoveFileExA(CPU *c) {
    move_file(c, 0);
}
void I_kernel32_dll_MoveFileExW(CPU *c) {
    move_file(c, 1);
}
void I_kernel32_dll_MoveFileA(CPU *c) {
    c->r8 = 2;
    move_file(c, 0);
}
void I_kernel32_dll_MoveFileW(CPU *c) {
    c->r8 = 2;
    move_file(c, 1);
}
// CopyFile(src, dst, failIfExists)
static void copy_file(CPU *c, int wide) {
    char *win_src = arg_str(A0, wide);
    char *win_dst = arg_str(A1, wide);
    char *src = host_path(win_src);
    char *dst = host_path(win_dst);
    int ok = 0;
    struct stat st;
    if (src && dst) {
        if (A2 && !stat(dst, &st))
            set_last_error(ERR_FILE_EXISTS);
        else if (stat(src, &st))
            set_last_error(errno_err(errno, src));
        else if (copyfile(src, dst, NULL, COPYFILE_DATA | COPYFILE_STAT))
            set_last_error(errno_err(errno, dst));
        else
            ok = 1;
    }
    RET(ok);
    free(src);
    free(dst);
    free(win_src);
    free(win_dst);
}
void I_kernel32_dll_CopyFileA(CPU *c) {
    copy_file(c, 0);
}
void I_kernel32_dll_CopyFileW(CPU *c) {
    copy_file(c, 1);
}

// ---------------- directory search ----------------
// WIN32_FIND_DATAW (592 bytes): attrs +0, ctime +4, atime +12, mtime +20, sizeHigh +28, sizeLow +32, name[260] +44,
// alt[14] +564
// WIN32_FIND_DATAA (320 bytes): same up to +44, name[260] +44, alt[14] +304
typedef struct {
    DIR *dir;
    int wide;
    char pattern[1024];
} Find;
static int wild_match(const char *pattern, const char *name) {
    for (; *pattern; pattern++, name++) {
        if (*pattern == '*') {
            while (pattern[1] == '*')
                pattern++;
            if (!pattern[1])
                return 1;
            for (; *name; name++)
                if (wild_match(pattern + 1, name))
                    return 1;
            return wild_match(pattern + 1, name);
        }
        if (!*name)
            return 0;
        if (*pattern != '?' && tolower((unsigned char)*pattern) != tolower((unsigned char)*name))
            return 0;
    }
    return !*name;
}
static int find_match(const char *pat, const char *name) {
    if (!strcmp(pat, "*.*") || wild_match(pat, name))
        return 1;
    size_t length = strlen(pat);   // "name.*" also matches "name" (no extension)
    if (length >= 2 && pat[length - 2] == '.' && pat[length - 1] == '*') {
        char stem[1024];
        snprintf(stem, sizeof stem, "%.*s", (int)(length - 2), pat);
        return wild_match(stem, name);
    }
    return 0;
}
#define FIND_DATAW_SIZE 592
#define FIND_DATAA_SIZE 320
#define FIND_DATA_NAME 44
static void fill_find(uint64_t data, int wide, const char *name, const struct stat *st) {
    memset(PTR(data), 0, wide ? FIND_DATAW_SIZE : FIND_DATAA_SIZE);
    wr32(data + FILEINFO_ATTRIBUTES, attrs_of(st, name));
    wr64(data + FILEINFO_CREATION, ts_ft(st->st_birthtimespec));
    wr64(data + FILEINFO_ACCESS, ts_ft(st->st_atimespec));
    wr64(data + FILEINFO_WRITE, ts_ft(st->st_mtimespec));
    uint64_t size = S_ISDIR(st->st_mode) ? 0 : (uint64_t)st->st_size;
    wr32(data + FILEINFO_SIZE_HIGH, (uint32_t)(size >> 32));
    wr32(data + FILEINFO_SIZE_LOW, (uint32_t)size);
    if (wide) {
        uint16_t *utf16 = utf8_to_w16(name);
        size_t length = w16len(utf16);
        if (length > MAX_PATH - 1)
            length = MAX_PATH - 1;
        memcpy(PTR(data + FIND_DATA_NAME), utf16, length * 2);
        free(utf16);
    } else
        strlcpy(PTR(data + FIND_DATA_NAME), name, MAX_PATH);
}
static int find_next(Find *search, uint64_t data) {
    if (!search->dir)
        return 0;
    struct dirent *entry;
    struct stat st;
    while ((entry = readdir(search->dir))) {
        if (!find_match(search->pattern, entry->d_name))
            continue;
        if (fstatat(dirfd(search->dir), entry->d_name, &st, 0))
            continue;   // dangling symlink
        fill_find(data, search->wide, entry->d_name, &st);
        return 1;
    }
    return 0;
}
static void find_close(HObj *object) {
    Find *search = object->data;
    if (search) {
        if (search->dir)
            closedir(search->dir);
        free(search);
    }
}

static uint64_t find_first(const char *win, uint64_t data, int wide) {
    pthread_once(&paths_once, paths_init);
    char full[4096];
    if (!win || !*win) {
        set_last_error(ERR_FILE_NOT_FOUND);
        return INVALID_HANDLE;
    }
    if (!win_full(win, full, sizeof full)) {
        set_last_error(ERR_FILENAME_TOO_LONG);
        return INVALID_HANDLE;
    }
    char *slash = strrchr(full, '\\');
    if (!slash || !slash[1]) {
        set_last_error(ERR_FILE_NOT_FOUND);
        return INVALID_HANDLE;
    }
    Find *search = calloc(1, sizeof *search);
    search->wide = wide;
    snprintf(search->pattern, sizeof search->pattern, "%s", slash + 1);
    if (!strpbrk(search->pattern, "*?")) {
        // no wildcard: a single lookup of that exact entry
        struct stat st;
        char *host = stat_path(full, &st);
        free(search);
        if (!host)
            return INVALID_HANDLE;
        fill_find(data, wide, base_name(host), &st);
        free(host);
        HObj *object = h_alloc(HT_FIND);
        object->data = calloc(1, sizeof(Find));
        object->close = find_close;
        return h_new(object);
    }
    if (slash == full + 2)
        slash[1] = 0;
    else
        *slash = 0;   // keep "X:\" for the root
    char *host = host_path(full);
    search->dir = host ? opendir(host) : NULL;
    if (!search->dir) {
        if (host)
            set_last_error(ERR_PATH_NOT_FOUND);
        free(host);
        free(search);
        return INVALID_HANDLE;
    }
    free(host);
    if (!find_next(search, data)) {
        closedir(search->dir);
        free(search);
        set_last_error(ERR_FILE_NOT_FOUND);
        return INVALID_HANDLE;
    }
    HObj *object = h_alloc(HT_FIND);
    object->data = search;
    object->close = find_close;
    return h_new(object);
}
static void find_first_shim(CPU *c, int wide, uint64_t data) {
    char *win = arg_str(A0, wide);
    RET(find_first(win, data, wide));
    free(win);
}
void I_kernel32_dll_FindFirstFileA(CPU *c) {
    find_first_shim(c, 0, A1);
}
void I_kernel32_dll_FindFirstFileW(CPU *c) {
    find_first_shim(c, 1, A1);
}
// FindFirstFileEx(name, infoLevel, data, searchOp, filter, flags): the extra options are hints only
void I_kernel32_dll_FindFirstFileExA(CPU *c) {
    find_first_shim(c, 0, A2);
}
void I_kernel32_dll_FindFirstFileExW(CPU *c) {
    find_first_shim(c, 1, A2);
}
static void find_next_shim(CPU *c, int wide) {
    HObj *object = h_get(A0);
    if (!object || object->type != HT_FIND) {
        set_last_error(ERR_INVALID_HANDLE);
        RET(0);
        return;
    }
    Find *search = object->data;
    search->wide = wide;
    if (find_next(search, A1)) {
        RET(1);
        return;
    }
    set_last_error(ERR_NO_MORE_FILES);
    RET(0);
}
void I_kernel32_dll_FindNextFileA(CPU *c) {
    find_next_shim(c, 0);
}
void I_kernel32_dll_FindNextFileW(CPU *c) {
    find_next_shim(c, 1);
}
void I_kernel32_dll_FindClose(CPU *c) {
    I_kernel32_dll_CloseHandle(c);
}

// ---------------- path queries ----------------
static void get_cwd(CPU *c, int wide) {
    RET(put_str(A1, (uint32_t)A0, g_wcwd, wide));
}
void I_kernel32_dll_GetCurrentDirectoryA(CPU *c) {
    get_cwd(c, 0);
}
void I_kernel32_dll_GetCurrentDirectoryW(CPU *c) {
    get_cwd(c, 1);
}
// SetCurrentDirectory: the guest cwd stays win_dir, unless the game opts in (rt_game.guest_cwd). Then the directory
// has to exist, as on Windows.
static void set_cwd(CPU *c, const char *dir) {
    if (!rt_game.guest_cwd) {
        RET(1);
        return;
    }
    char full[4096];
    struct stat st;
    if (!dir || !*dir || !win_full(dir, full, sizeof full)) {
        set_last_error(ERR_INVALID_NAME);
        RET(0);
        return;
    }
    char *host = host_path(full);
    if (!host || stat(host, &st) || !S_ISDIR(st.st_mode)) {
        free(host);
        set_last_error(ERR_PATH_NOT_FOUND);
        RET(0);
        return;
    }
    free(host);
    size_t length = strlen(full);
    if (length > 3 && full[length - 1] == '\\')
        full[length - 1] = 0;   // "C:\a\b", but "C:\" keeps its backslash
    g_cwd_set = strdup(full);
    RET(1);
}
void I_kernel32_dll_SetCurrentDirectoryA(CPU *c) {
    set_cwd(c, PTR(A0));
}
void I_kernel32_dll_SetCurrentDirectoryW(CPU *c) {
    char *dir = A0 ? w16_to_utf8(PTR(A0)) : NULL;
    set_cwd(c, dir);
    free(dir);
}
// set *filepart to the character after the last backslash of the result (NULL if it ends with one)
static void set_filepart(uint64_t buf, uint64_t filepart_out, int wide) {
    if (!filepart_out)
        return;
    uint64_t last = 0;
    uint64_t i = 0;
    if (wide) {
        for (; rd16(buf + 2 * i); i++)
            if (rd16(buf + 2 * i) == '\\')
                last = buf + 2 * (i + 1);
    } else {
        for (; rd8(buf + i); i++)
            if (rd8(buf + i) == '\\')
                last = buf + i + 1;
    }
    wr64(filepart_out, last && (wide ? rd16(last) : rd8(last)) ? last : 0);
}
// GetFullPathName(name, n, buf, *filepart)
static void full_path(CPU *c, int wide) {
    char *win = arg_str(A0, wide);
    char full[4096];
    if (!win || !*win) {
        set_last_error(ERR_INVALID_NAME);
        RET(0);
        free(win);
        return;
    }
    if (!win_full(win, full, sizeof full)) {
        set_last_error(ERR_FILENAME_TOO_LONG);
        RET(0);
        free(win);
        return;
    }
    uint32_t length = put_str(A2, (uint32_t)A1, full, wide);
    if (length < (uint32_t)A1)
        set_filepart(A2, A3, wide);
    RET(length);
    free(win);
}
void I_kernel32_dll_GetFullPathNameA(CPU *c) {
    full_path(c, 0);
}
void I_kernel32_dll_GetFullPathNameW(CPU *c) {
    full_path(c, 1);
}
static void temp_path(CPU *c, int wide) {
    char *host = host_path("C:\\Temp");
    if (host) {
        mkdir_p(host);
        free(host);
    }
    RET(put_str(A1, (uint32_t)A0, "C:\\Temp\\", wide));
}
void I_kernel32_dll_GetTempPathA(CPU *c) {
    temp_path(c, 0);
}
void I_kernel32_dll_GetTempPathW(CPU *c) {
    temp_path(c, 1);
}
// GetTempFileNameA(path, prefix, unique, out[MAX_PATH]): with unique == 0 the file is created
void I_kernel32_dll_GetTempFileNameA(CPU *c) {
    const char *dir = PTR(A0);
    const char *prefix = A1 ? PTR(A1) : "";
    uint32_t unique = (uint32_t)A2 & 0xFFFF;
    size_t dir_length = strlen(dir);
    const char *sep = dir_length && dir[dir_length - 1] == '\\' ? "" : "\\";
    static uint32_t counter;
    char name[1024];
    if (unique) {
        snprintf(name, sizeof name, "%s%s%.3s%X.TMP", dir, sep, prefix, unique);
        strlcpy(PTR(A3), name, MAX_PATH);
        RET(unique);
        return;
    }
    for (int tries = 0; tries < 65535; tries++) {
        unique = (__atomic_add_fetch(&counter, 1, __ATOMIC_RELAXED) + (uint32_t)getpid()) & 0xFFFF;
        if (!unique)
            continue;
        snprintf(name, sizeof name, "%s%s%.3s%X.TMP", dir, sep, prefix, unique);
        char *host = host_path(name);
        if (!host) {
            RET(0);
            return;
        }
        int fd = open(host, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0644);
        int error = errno;
        free(host);
        if (fd >= 0) {
            close(fd);
            strlcpy(PTR(A3), name, MAX_PATH);
            RET(unique);
            return;
        }
        if (error != EEXIST) {
            set_last_error(errno_err(error, NULL));
            RET(0);
            return;
        }
    }
    set_last_error(ERR_FILE_EXISTS);
    RET(0);
}
// SearchPath(path, file, ext, n, buf, *filepart): searches `path` (';'-separated) or the guest cwd
static void search_path(CPU *c, int wide) {
    char *path = arg_str(A0, wide);
    char *file = arg_str(A1, wide);
    char *ext = arg_str(A2, wide);
    uint32_t capacity = (uint32_t)A3;
    uint64_t buf = AN(4);
    uint64_t filepart_out = AN(5);
    char dirs[4096];
    snprintf(dirs, sizeof dirs, "%s", path ? path : g_wcwd);
    int add_ext = ext && file && !strchr(base_name(file), '.');
    uint32_t length = 0;
    char *rest = dirs;
    char *dir;
    while (file && !length && (dir = strsep(&rest, ";"))) {
        char candidate[4096];
        char full[4096];
        struct stat st;
        int is_absolute = (isalpha((unsigned char)file[0]) && file[1] == ':') || file[0] == '\\' || file[0] == '/';
        snprintf(candidate, sizeof candidate, is_absolute ? "%2$s%3$s" : "%1$s\\%2$s%3$s", dir, file,
                 add_ext ? ext : "");
        if (!win_full(candidate, full, sizeof full))
            continue;
        char *host = host_path(full);
        if (host && !stat(host, &st)) {
            length = put_str(buf, capacity, full, wide);
            if (length < capacity)
                set_filepart(buf, filepart_out, wide);
        }
        free(host);
        if (is_absolute)
            break;
    }
    if (!length)
        set_last_error(ERR_FILE_NOT_FOUND);
    RET(length);
    free(path);
    free(file);
    free(ext);
}
void I_kernel32_dll_SearchPathA(CPU *c) {
    search_path(c, 0);
}
void I_kernel32_dll_SearchPathW(CPU *c) {
    search_path(c, 1);
}
void I_kernel32_dll_GetSystemDirectoryA(CPU *c) {
    RET(put_str(A0, (uint32_t)A1, "C:\\Windows\\System32", 0));
}
void I_kernel32_dll_GetSystemDirectoryW(CPU *c) {
    RET(put_str(A0, (uint32_t)A1, "C:\\Windows\\System32", 1));
}
void I_kernel32_dll_GetWindowsDirectoryA(CPU *c) {
    RET(put_str(A0, (uint32_t)A1, "C:\\Windows", 0));
}
void I_kernel32_dll_GetWindowsDirectoryW(CPU *c) {
    RET(put_str(A0, (uint32_t)A1, "C:\\Windows", 1));
}

// ---------------- volumes ----------------
static int drive_root(const char *root) {
    return !root || (isalpha((unsigned char)root[0]) && root[1] == ':');
}
static void drive_type(CPU *c, int wide) {   // DRIVE_FIXED / NO_ROOT_DIR
    char *root = arg_str(A0, wide);
    RET(drive_root(root) ? 3 : 1);
    free(root);
}
void I_kernel32_dll_GetDriveTypeA(CPU *c) {
    drive_type(c, 0);
}
void I_kernel32_dll_GetDriveTypeW(CPU *c) {
    drive_type(c, 1);
}
static int fs_stats(const char *win, struct statfs *stats) {
    pthread_once(&paths_once, paths_init);
    char *host = win ? host_path(win) : NULL;
    int failed = statfs(host ? host : g_root, stats);
    if (failed && host)
        failed = statfs(g_root, stats);
    free(host);
    if (failed)
        set_last_error(ERR_PATH_NOT_FOUND);
    return !failed;
}
// GetDiskFreeSpaceA(root, *sectorsPerCluster, *bytesPerSector, *freeClusters, *totalClusters)
void I_kernel32_dll_GetDiskFreeSpaceA(CPU *c) {
    struct statfs stats;
    if (!fs_stats(PTR(A0), &stats)) {
        RET(0);
        return;
    }
    uint64_t cluster_size = 4096;
    uint64_t free_clusters = (uint64_t)stats.f_bavail * stats.f_bsize / cluster_size;
    uint64_t total_clusters = (uint64_t)stats.f_blocks * stats.f_bsize / cluster_size;
    if (A1)
        wr32(A1, 8);
    if (A2)
        wr32(A2, 512);
    if (A3)
        wr32(A3, free_clusters > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)free_clusters);
    if (AN(4))
        wr32(AN(4), total_clusters > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)total_clusters);
    RET(1);
}
// GetDiskFreeSpaceExA(dir, *availToCaller, *total, *totalFree)
void I_kernel32_dll_GetDiskFreeSpaceExA(CPU *c) {
    struct statfs stats;
    if (!fs_stats(PTR(A0), &stats)) {
        RET(0);
        return;
    }
    if (A1)
        wr64(A1, (uint64_t)stats.f_bavail * stats.f_bsize);
    if (A2)
        wr64(A2, (uint64_t)stats.f_blocks * stats.f_bsize);
    if (A3)
        wr64(A3, (uint64_t)stats.f_bfree * stats.f_bsize);
    RET(1);
}
// GetVolumeInformationA(root, volName, volNameSize, *serial, *maxComponent, *fsFlags, fsName, fsNameSize)
void I_kernel32_dll_GetVolumeInformationA(CPU *c) {
    put_fixed(A1, (uint32_t)A2, rt_game.name);
    if (A3)
        wr32(A3, 0xD00F2016u);
    if (AN(4))
        wr32(AN(4), 255);
    if (AN(5))
        wr32(AN(5), 0x2 | 0x4);   // FILE_CASE_PRESERVED_NAMES | FILE_UNICODE_ON_DISK
    put_fixed(AN(6), (uint32_t)AN(7), "NTFS");
    RET(1);
}

// ---------------- FILETIME / SYSTEMTIME ----------------
// SYSTEMTIME: wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds
#define SYSTEMTIME_YEAR 0
#define SYSTEMTIME_MONTH 2
#define SYSTEMTIME_DAY_OF_WEEK 4
#define SYSTEMTIME_DAY 6
#define SYSTEMTIME_HOUR 8
#define SYSTEMTIME_MINUTE 10
#define SYSTEMTIME_SECOND 12
#define SYSTEMTIME_MILLISECONDS 14
static void put_systime(uint64_t systime, const struct tm *fields, uint32_t ms) {
    wr16(systime + SYSTEMTIME_YEAR, (uint16_t)(fields->tm_year + 1900));
    wr16(systime + SYSTEMTIME_MONTH, (uint16_t)(fields->tm_mon + 1));
    wr16(systime + SYSTEMTIME_DAY_OF_WEEK, (uint16_t)fields->tm_wday);
    wr16(systime + SYSTEMTIME_DAY, (uint16_t)fields->tm_mday);
    wr16(systime + SYSTEMTIME_HOUR, (uint16_t)fields->tm_hour);
    wr16(systime + SYSTEMTIME_MINUTE, (uint16_t)fields->tm_min);
    wr16(systime + SYSTEMTIME_SECOND, (uint16_t)fields->tm_sec);
    wr16(systime + SYSTEMTIME_MILLISECONDS, (uint16_t)ms);
}
static int get_systime(uint64_t systime, time_t *out, uint32_t *ms) {
    struct tm fields;
    memset(&fields, 0, sizeof fields);
    fields.tm_year = rd16(systime + SYSTEMTIME_YEAR) - 1900;
    fields.tm_mon = rd16(systime + SYSTEMTIME_MONTH) - 1;
    fields.tm_mday = rd16(systime + SYSTEMTIME_DAY);
    fields.tm_hour = rd16(systime + SYSTEMTIME_HOUR);
    fields.tm_min = rd16(systime + SYSTEMTIME_MINUTE);
    fields.tm_sec = rd16(systime + SYSTEMTIME_SECOND);
    *ms = rd16(systime + SYSTEMTIME_MILLISECONDS);
    if (fields.tm_mon < 0 || fields.tm_mon > 11 || fields.tm_mday < 1 || fields.tm_mday > 31 || fields.tm_hour > 23 ||
        fields.tm_min > 59 || fields.tm_sec > 59 || *ms > 999)
        return 0;
    *out = timegm(&fields);
    return 1;
}
static time_t ft_time(uint64_t ft, uint32_t *ms) {
    if (ms)
        *ms = (uint32_t)(ft / 10000 % 1000);
    return (time_t)((int64_t)(ft / 10000000) - 11644473600ll);
}
void I_kernel32_dll_FileTimeToSystemTime(CPU *c) {
    uint64_t ft = rd64(A0);
    uint32_t ms;
    time_t unix_time = ft_time(ft, &ms);
    struct tm tm;
    if ((int64_t)ft < 0 || !gmtime_r(&unix_time, &tm)) {
        set_last_error(ERR_INVALID_PARAMETER);
        RET(0);
        return;
    }
    put_systime(A1, &tm, ms);
    RET(1);
}
void I_kernel32_dll_SystemTimeToFileTime(CPU *c) {
    time_t unix_time;
    uint32_t ms;
    if (!get_systime(A0, &unix_time, &ms)) {
        set_last_error(ERR_INVALID_PARAMETER);
        RET(0);
        return;
    }
    wr64(A1, (uint64_t)((int64_t)unix_time + 11644473600ll) * 10000000ull + ms * 10000ull);
    RET(1);
}
void I_kernel32_dll_FileTimeToLocalFileTime(CPU *c) {
    uint64_t ft = rd64(A0);
    time_t unix_time = ft_time(ft, NULL);
    struct tm tm;
    localtime_r(&unix_time, &tm);
    wr64(A1, ft + (uint64_t)((int64_t)tm.tm_gmtoff * 10000000ll));
    RET(1);
}
void I_kernel32_dll_LocalFileTimeToFileTime(CPU *c) {
    uint64_t ft = rd64(A0);
    time_t unix_time = ft_time(ft, NULL);
    struct tm tm;
    localtime_r(&unix_time, &tm);
    wr64(A1, ft - (uint64_t)((int64_t)tm.tm_gmtoff * 10000000ll));
    RET(1);
}
// FileTimeToDosDateTime(ft, *date, *time)
void I_kernel32_dll_FileTimeToDosDateTime(CPU *c) {
    time_t unix_time = ft_time(rd64(A0), NULL);
    struct tm tm;
    if (!gmtime_r(&unix_time, &tm) || tm.tm_year < 80 || tm.tm_year > 207) {
        set_last_error(ERR_INVALID_PARAMETER);
        RET(0);
        return;
    }
    if (A1)
        wr16(A1, (uint16_t)((tm.tm_year - 80) << 9 | (tm.tm_mon + 1) << 5 | tm.tm_mday));
    if (A2)
        wr16(A2, (uint16_t)(tm.tm_hour << 11 | tm.tm_min << 5 | tm.tm_sec / 2));
    RET(1);
}
// SystemTimeToTzSpecificLocalTime(tz or NULL, *utc, *local): a given zone applies its base Bias only
void I_kernel32_dll_SystemTimeToTzSpecificLocalTime(CPU *c) {
    time_t unix_time;
    uint32_t ms;
    struct tm tm;
    if (!get_systime(A1, &unix_time, &ms)) {
        set_last_error(ERR_INVALID_PARAMETER);
        RET(0);
        return;
    }
    if (A0) {
        unix_time -= (time_t)(int32_t)rd32(A0) * 60;
        gmtime_r(&unix_time, &tm);
    } else
        localtime_r(&unix_time, &tm);
    put_systime(A2, &tm, ms);
    RET(1);
}
// TIME_ZONE_INFORMATION (172 bytes): Bias +0, StandardName[32] +4, StandardDate +68, StandardBias +84,
// DaylightName[32] +88, DaylightDate +152, DaylightBias +168. The current offset is reported as a fixed bias.
void I_kernel32_dll_GetTimeZoneInformation(CPU *c) {
    uint64_t info = A0;
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    memset(PTR(info), 0, 172);
    wr32(info, (uint32_t)(int32_t)(-tm.tm_gmtoff / 60));
    uint16_t *zone_name = utf8_to_w16(tm.tm_zone ? tm.tm_zone : "UTC");
    size_t length = w16len(zone_name);
    if (length > 31)
        length = 31;
    memcpy(PTR(info + 4), zone_name, length * 2);
    memcpy(PTR(info + 88), zone_name, length * 2);
    free(zone_name);
    RET(0);   // TIME_ZONE_ID_UNKNOWN: no transition dates
}

// ---------------- console / std handles ----------------
// GetConsoleMode fails, so the CRT treats std handles as files and writes through WriteFile.
void I_kernel32_dll_GetConsoleMode(CPU *c) {
    set_last_error(ERR_INVALID_HANDLE);
    RET(0);
}
#define CP_UTF8 65001
void I_kernel32_dll_GetConsoleCP(CPU *c) {
    RET(CP_UTF8);
}
void I_kernel32_dll_GetConsoleOutputCP(CPU *c) {
    RET(CP_UTF8);
}
void I_kernel32_dll_AllocConsole(CPU *c) {
    set_last_error(ERR_ACCESS_DENIED);
    RET(0);
}
void I_kernel32_dll_GetConsoleScreenBufferInfo(CPU *c) {
    set_last_error(ERR_INVALID_HANDLE);
    RET(0);
}
void I_kernel32_dll_SetConsoleScreenBufferSize(CPU *c) {
    set_last_error(ERR_INVALID_HANDLE);
    RET(0);
}
void I_kernel32_dll_SetStdHandle(CPU *c) {
    RET(1);
}
void I_kernel32_dll_ReadConsoleW(CPU *c) {
    set_last_error(ERR_INVALID_HANDLE);
    RET(0);
}
void I_kernel32_dll_PeekNamedPipe(CPU *c) {
    set_last_error(ERR_INVALID_HANDLE);
    RET(0);
}
// WriteConsoleW(h, buf, nchars, *written, reserved)
void I_kernel32_dll_WriteConsoleW(CPU *c) {
    int fd = fd_of(A0, NULL);
    uint32_t char_count = (uint32_t)A2;
    if (fd < 0) {
        RET(0);
        return;
    }
    uint16_t *wide_text = malloc((char_count + 1) * 2u);
    memcpy(wide_text, PTR(A1), char_count * 2u);
    wide_text[char_count] = 0;
    char *utf8 = w16_to_utf8(wide_text);
    io_all(fd, (uint8_t *)utf8, strlen(utf8), -1, 1);
    free(utf8);
    free(wide_text);
    if (A3)
        wr32(A3, char_count);
    RET(1);
}

// GetShortPathName(long, short, cch): with 8.3 names off (the default on current Windows), the short form is the path
// itself. Returns the length copied, or the buffer size needed (with the NUL) when cch is too small.
void I_kernel32_dll_GetShortPathNameW(CPU *c) {
    const uint16_t *src = PTR(A0);
    size_t n = w16len(src);
    if (A2 > n && A1) {
        memmove(PTR(A1), src, (n + 1) * 2);
        RET(n);
        return;
    }
    RET(n + 1);
}
void I_kernel32_dll_GetShortPathNameA(CPU *c) {
    const char *src = PTR(A0);
    size_t n = strlen(src);
    if (A2 > n && A1) {
        memmove(PTR(A1), src, n + 1);
        RET(n);
        return;
    }
    RET(n + 1);
}
