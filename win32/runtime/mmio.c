// winmm multimedia file I/O (mmio*): buffered reads and RIFF chunk navigation, through the caller's own I/O
// procedure when it installs one (Fallout: New Vegas reads every WAV from its BSA archives with its own IOProc) or
// on a host file. MMIOINFO (72 bytes): dwFlags, fccIOProc, pIOProc, wErrorRet, htask, cchBuffer, pchBuffer,
// pchNext, pchEndRead, pchEndWrite, lBufOffset, lDiskOffset, adwInfo[3], dwReserved1/2, hmmio.
// Reading only (what games use). The RIFF chunk search follows Fallout-NV-MacOS's recomp/host/mmio.c
// (https://github.com/thetheoryofR/Fallout-NV-MacOS, Copyright (c) 2026 thetheoryofR, MIT license: see d3dx9.c).
#include <fcntl.h>
#include <unistd.h>
#include "rt32.h"

#define MMIOM_READ 0
#define MMIOM_SEEK 2
#define MMIOM_OPEN 3
#define MMIOM_CLOSE 4
#define MMIO_ALLOCBUF 0x10000
#define MMIO_FINDCHUNK 0x10
#define MMIO_FINDRIFF 0x20
#define MMIO_FINDLIST 0x40
#define MMIOERR_CANNOTOPEN 257
#define MMIOERR_CANNOTREAD 259
#define MMIOERR_CHUNKNOTFOUND 265
#define FCC(a, b, c_, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c_) << 16) | ((uint32_t)(d) << 24))

// MMIOINFO fields
#define MMIOINFO_SIZE 72
#define MMIOINFO_FLAGS 0
#define MMIOINFO_IO_PROC 8
#define MMIOINFO_ERROR 12
#define MMIOINFO_BUFFER_SIZE 20
#define MMIOINFO_BUFFER 24
#define MMIOINFO_NEXT 28       // the next byte to read from the buffer
#define MMIOINFO_END_READ 32   // the end of what the buffer holds
#define MMIOINFO_BUFFER_OFFSET 40   // the file position of the buffer's first byte
#define MMIOINFO_DISK_OFFSET 44     // where the file (or the I/O procedure) is positioned
#define MMIOINFO_RESERVED1 60       // 1: the buffer is ours to free
#define MMIOINFO_HANDLE 68
// MMCKINFO fields
#define CHUNK_ID 0
#define CHUNK_SIZE 4
#define CHUNK_TYPE 8
#define CHUNK_DATA_OFFSET 12
#define CHUNK_FLAGS 16

#define MAX_FILES 256
#define DEFAULT_BUFFER_SIZE 8192

typedef struct {
    uint32_t info;   // our guest MMIOINFO (also the HMMIO)
    int fd;
    int used;
} Mmio;
static Mmio files[MAX_FILES];
static pthread_mutex_t files_mutex = PTHREAD_MUTEX_INITIALIZER;

static Mmio *file_of(uint32_t handle) {
    for (int i = 0; i < MAX_FILES; i++) {
        if (files[i].used && files[i].info == handle)
            return &files[i];
    }
    return NULL;
}

static int32_t host_file_io(Mmio *file, uint32_t message, uint32_t param1, uint32_t param2) {
    if (message == MMIOM_READ) {
        ssize_t read_bytes = read(file->fd, G2H(param1), param2);
        if (read_bytes > 0)
            wr32(file->info + MMIOINFO_DISK_OFFSET, rd32(file->info + MMIOINFO_DISK_OFFSET) + (uint32_t)read_bytes);
        return read_bytes < 0 ? -1 : (int32_t)read_bytes;
    }
    if (message == MMIOM_SEEK) {
        off_t position = lseek(file->fd, (int32_t)param1, (int)param2);
        if (position >= 0)
            wr32(file->info + MMIOINFO_DISK_OFFSET, (uint32_t)position);
        return position < 0 ? -1 : (int32_t)position;
    }
    return 0;
}

// A message to the caller's I/O procedure, or done on the host file when there is none.
static int32_t io(CPU *c, Mmio *file, uint32_t message, uint32_t param1, uint32_t param2) {
    uint32_t proc = rd32(file->info + MMIOINFO_IO_PROC);
    if (proc) {
        uint32_t args[4] = {file->info, message, param1, param2};
        return (int32_t)guest_call(c, proc, 4, args);
    }
    return host_file_io(file, message, param1, param2);
}

// the logical position: where the next byte read comes from
static uint32_t position_of(uint32_t info) {
    return rd32(info + MMIOINFO_BUFFER_OFFSET) + (rd32(info + MMIOINFO_NEXT) - rd32(info + MMIOINFO_BUFFER));
}

static void empty_buffer_at(uint32_t info, uint32_t position) {
    wr32(info + MMIOINFO_BUFFER_OFFSET, position);
    wr32(info + MMIOINFO_NEXT, rd32(info + MMIOINFO_BUFFER));
    wr32(info + MMIOINFO_END_READ, rd32(info + MMIOINFO_BUFFER));
}

// whether the buffer holds the byte at `position` (or ends right before it)
static int buffer_holds(uint32_t info, uint32_t position) {
    return rd32(info + MMIOINFO_BUFFER) && position >= rd32(info + MMIOINFO_BUFFER_OFFSET) &&
           position <= rd32(info + MMIOINFO_BUFFER_OFFSET) +
                            (rd32(info + MMIOINFO_END_READ) - rd32(info + MMIOINFO_BUFFER));
}

static int seek_to(CPU *c, Mmio *file, uint32_t position) {
    uint32_t info = file->info;
    if (buffer_holds(info, position)) {   // only the read pointer moves
        wr32(info + MMIOINFO_NEXT, rd32(info + MMIOINFO_BUFFER) + (position - rd32(info + MMIOINFO_BUFFER_OFFSET)));
        return 0;
    }
    if (rd32(info + MMIOINFO_DISK_OFFSET) != position && io(c, file, MMIOM_SEEK, position, 0) < 0)
        return -1;
    empty_buffer_at(info, position);
    return 0;
}

// refills the buffer from the logical position
static int32_t fill(CPU *c, Mmio *file) {
    uint32_t info = file->info;
    uint32_t position = position_of(info);
    uint32_t buffer = rd32(info + MMIOINFO_BUFFER);
    uint32_t size = rd32(info + MMIOINFO_BUFFER_SIZE);
    if (rd32(info + MMIOINFO_DISK_OFFSET) != position && io(c, file, MMIOM_SEEK, position, 0) < 0)
        return -1;
    int32_t read_bytes = io(c, file, MMIOM_READ, buffer, size);
    if (read_bytes < 0)
        read_bytes = 0;
    wr32(info + MMIOINFO_BUFFER_OFFSET, position);
    wr32(info + MMIOINFO_NEXT, buffer);
    wr32(info + MMIOINFO_END_READ, buffer + (uint32_t)read_bytes);
    return read_bytes;
}

static int32_t read_file(CPU *c, Mmio *file, uint32_t destination, uint32_t size) {
    uint32_t info = file->info;
    uint32_t done = 0;
    if (!rd32(info + MMIOINFO_BUFFER)) {   // unbuffered: straight from the file into the destination
        uint32_t position = position_of(info);
        if (rd32(info + MMIOINFO_DISK_OFFSET) != position && io(c, file, MMIOM_SEEK, position, 0) < 0)
            return -1;
        int32_t read_bytes = io(c, file, MMIOM_READ, destination, size);
        if (read_bytes > 0)
            wr32(info + MMIOINFO_BUFFER_OFFSET, position + (uint32_t)read_bytes);
        return read_bytes;
    }
    while (done < size) {
        uint32_t next = rd32(info + MMIOINFO_NEXT);
        uint32_t end = rd32(info + MMIOINFO_END_READ);
        if (next < end) {
            uint32_t count = end - next < size - done ? end - next : size - done;
            memcpy(G2H(destination + done), G2H(next), count);
            wr32(info + MMIOINFO_NEXT, next + count);
            done += count;
            continue;
        }
        if (fill(c, file) <= 0)
            break;
    }
    return (int32_t)done;
}

static Mmio *claim_file(void) {
    Mmio *file = NULL;
    pthread_mutex_lock(&files_mutex);
    for (int k = 0; k < MAX_FILES && !file; k++) {
        if (!files[k].used) {
            file = &files[k];
            file->used = 1;
        }
    }
    pthread_mutex_unlock(&files_mutex);
    return file;
}

// a buffer: the caller's, or one allocated (default 8 KiB) that mmioClose frees
static void set_up_buffer(uint32_t info) {
    uint32_t size = rd32(info + MMIOINFO_BUFFER_SIZE) ? rd32(info + MMIOINFO_BUFFER_SIZE) : DEFAULT_BUFFER_SIZE;
    uint32_t buffer = rd32(info + MMIOINFO_BUFFER) ? rd32(info + MMIOINFO_BUFFER) : gmalloc(size);
    if (!rd32(info + MMIOINFO_BUFFER))
        wr32(info + MMIOINFO_RESERVED1, 1);
    wr32(info + MMIOINFO_BUFFER_SIZE, size);
    wr32(info + MMIOINFO_BUFFER, buffer);
    empty_buffer_at(info, 0);
}

SHIM(winmm_mmioOpenA, 3) {   // (file name, MMIOINFO * (IOProc, buffer size), flags)
    uint32_t user = ARG(1);
    uint32_t flags = ARG(2);
    uint32_t info = gcalloc(1, MMIOINFO_SIZE);
    if (user)
        memcpy(G2H(info), G2H(user), MMIOINFO_SIZE);
    wr32(info + MMIOINFO_FLAGS, flags & ~MMIO_ALLOCBUF);
    wr32(info + MMIOINFO_BUFFER_OFFSET, 0);
    wr32(info + MMIOINFO_DISK_OFFSET, 0);
    wr32(info + MMIOINFO_HANDLE, info);
    Mmio *file = claim_file();
    if (!file) {
        gfree(info);
        return 0;
    }
    file->info = info;
    file->fd = -1;
    int ok;
    if (rd32(info + MMIOINFO_IO_PROC)) {
        ok = io(c, file, MMIOM_OPEN, ARG(0), 0) == 0;
    } else {
        char path[1024];
        rt_host_path(STR(0), path, sizeof path);
        file->fd = open(path, O_RDONLY);
        ok = file->fd >= 0;
    }
    // RT_TRACE_FILES: every file opened, with the other file traces; a failed open is always logged
    static int trace = -1;
    if (trace < 0)
        trace = getenv("RT_TRACE_FILES") != NULL;
    if (trace || !ok) {
        static int logged;
        if (logged++ < 2000)
            rt_log("[mmio] open %s%s", ARG(0) ? (const char *)STR(0) : "(null)", ok ? "" : ": failed");
    }
    if (!ok) {
        if (user)
            wr16(user + MMIOINFO_ERROR, MMIOERR_CANNOTOPEN);
        file->used = 0;
        gfree(info);
        return 0;
    }
    if ((flags & MMIO_ALLOCBUF) || (user && rd32(user + MMIOINFO_BUFFER)))
        set_up_buffer(info);
    return info;
}

SHIM(winmm_mmioClose, 2) {
    Mmio *file = file_of(ARG(0));
    if (!file)
        return MMIOERR_CANNOTREAD;
    if (rd32(file->info + MMIOINFO_IO_PROC))
        io(c, file, MMIOM_CLOSE, ARG(1), 0);
    else if (file->fd >= 0)
        close(file->fd);
    if (rd32(file->info + MMIOINFO_RESERVED1))
        gfree(rd32(file->info + MMIOINFO_BUFFER));
    gfree(file->info);
    file->used = 0;
    return 0;
}

SHIM(winmm_mmioRead, 3) {
    Mmio *file = file_of(ARG(0));
    if (!file)
        return 0xFFFFFFFFu;
    return (uint32_t)read_file(c, file, ARG(1), ARG(2));
}

// mmioDescend(h, MMCKINFO *ck {ckid, cksize, fccType, dwDataOffset, dwFlags}, const MMCKINFO *parent, flags)
SHIM(winmm_mmioDescend, 4) {
    Mmio *file = file_of(ARG(0));
    uint32_t chunk = ARG(1);
    uint32_t parent = ARG(2);
    uint32_t flags = ARG(3);
    if (!file || !chunk)
        return MMIOERR_CANNOTREAD;
    uint32_t wanted_id = rd32(chunk + CHUNK_ID);
    uint32_t wanted_type = rd32(chunk + CHUNK_TYPE);
    uint32_t header = gmalloc(12);
    // the search stops at the end of the parent chunk, or never on its own without one
    uint64_t limit =
        parent ? (uint64_t)rd32(parent + CHUNK_DATA_OFFSET) + rd32(parent + CHUNK_SIZE) : (uint64_t)1 << 40;
    uint32_t result = MMIOERR_CHUNKNOTFOUND;
    for (;;) {
        uint32_t at = position_of(file->info);
        if ((uint64_t)at + 8 > limit || read_file(c, file, header, 8) != 8)
            break;
        uint32_t id = rd32(header);
        uint32_t size = rd32(header + 4);
        uint32_t type = 0;
        uint32_t data = at + 8;
        int container = id == FCC('R', 'I', 'F', 'F') || id == FCC('L', 'I', 'S', 'T');
        if (container) {
            if (read_file(c, file, header + 8, 4) != 4)
                break;
            type = rd32(header + 8);
        }
        int match = 1;
        if (flags & MMIO_FINDCHUNK)
            match = id == wanted_id;
        if (flags & MMIO_FINDRIFF)
            match = id == FCC('R', 'I', 'F', 'F') && type == wanted_type;
        if (flags & MMIO_FINDLIST)
            match = id == FCC('L', 'I', 'S', 'T') && type == wanted_type;
        if (match) {
            wr32(chunk + CHUNK_ID, id);
            wr32(chunk + CHUNK_SIZE, size);
            wr32(chunk + CHUNK_TYPE, type);
            wr32(chunk + CHUNK_DATA_OFFSET, data);
            wr32(chunk + CHUNK_FLAGS, 0);
            if (container)
                seek_to(c, file, data + 4);   // positioned after the form type
            result = 0;
            break;
        }
        if (seek_to(c, file, data + size + (size & 1)) < 0)   // skip it (chunks are word aligned)
            break;
    }
    gfree(header);
    return result;
}

SHIM(winmm_mmioAscend, 3) {   // to the end of the chunk (padded to a word)
    Mmio *file = file_of(ARG(0));
    uint32_t chunk = ARG(1);
    if (!file || !chunk)
        return MMIOERR_CANNOTREAD;
    uint32_t size = rd32(chunk + CHUNK_SIZE);
    return seek_to(c, file, rd32(chunk + CHUNK_DATA_OFFSET) + size + (size & 1)) < 0 ? MMIOERR_CANNOTREAD : 0;
}

SHIM(winmm_mmioGetInfo, 3) {   // the caller reads straight from the buffer (pchNext .. pchEndRead)
    Mmio *file = file_of(ARG(0));
    if (!file || !ARG(1))
        return MMIOERR_CANNOTREAD;
    memcpy(G2H(ARG(1)), G2H(file->info), MMIOINFO_SIZE);
    return 0;
}

SHIM(winmm_mmioAdvance, 3) {   // (h, MMIOINFO * from GetInfo, flags): the caller consumed up to pchNext; refill
    Mmio *file = file_of(ARG(0));
    uint32_t user_info = ARG(1);
    if (!file || !user_info)
        return MMIOERR_CANNOTREAD;
    wr32(file->info + MMIOINFO_NEXT, rd32(user_info + MMIOINFO_NEXT));
    if (!rd32(file->info + MMIOINFO_BUFFER))
        return MMIOERR_CANNOTREAD;
    if (fill(c, file) < 0)
        return MMIOERR_CANNOTREAD;
    memcpy(G2H(user_info), G2H(file->info), MMIOINFO_SIZE);
    return 0;
}
