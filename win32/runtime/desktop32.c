// The smaller Windows DLLs a desktop game links: comctl32, comdlg32, shell32's folders and drag-and-drop, the
// registry's older entry points, and winmm's joysticks, MCI and multimedia timers.
#include "com32.h"
#include "host/time.h"
#include <unistd.h>
#include <sys/stat.h>

#define MAX_PATH 260
#define ERROR_FILE_NOT_FOUND 2

// ---------------- comctl32 ----------------
SHIM(comctl32_ord17, 0) {   // InitCommonControls
    return 0;
}

// ---------------- comdlg32: open and save dialogs are cancelled ----------------
SHIM(comdlg32_GetOpenFileNameA, 1) {
    return 0;
}
SHIM(comdlg32_GetOpenFileNameW, 1) {
    return 0;
}
SHIM(comdlg32_GetSaveFileNameA, 1) {
    return 0;
}
SHIM(comdlg32_GetSaveFileNameW, 1) {
    return 0;
}

// ---------------- advapi32 ----------------
SHIM(advapi32_RegOpenKeyA, 3) {
    return ERROR_FILE_NOT_FOUND;   // no registry, as the framework's RegOpenKeyExA
}

// ---------------- shell32: special folders ----------------
// The folders live under the game's save folder (rt_game.docs_dir, which the framework maps to its data folder), as
// SHGetFolderPathA puts them. An item ID list is a guest copy of the folder's UTF-16 path.
#define CSIDL_APPDATA 0x1A
#define CSIDL_LOCAL_APPDATA 0x1C
#define CSIDL_COMMON_APPDATA 0x23
static void special_folder(uint32_t csidl, char *out, size_t size) {
    switch (csidl & 0xFF) {
    case CSIDL_APPDATA:
        snprintf(out, size, "%s\\AppData\\Roaming", rt_game.docs_dir);
        break;
    case CSIDL_LOCAL_APPDATA:
        snprintf(out, size, "%s\\AppData\\Local", rt_game.docs_dir);
        break;
    case CSIDL_COMMON_APPDATA:
        snprintf(out, size, "%s\\ProgramData", rt_game.docs_dir);
        break;
    default:
        snprintf(out, size, "%s", rt_game.docs_dir);
        break;
    }
}
// Creates the host folder of a Windows path and its parents, like `mkdir -p`
static void make_folders(const char *windows_path) {
    char host[2048];
    rt_host_path(windows_path, host, sizeof host);
    for (char *cursor = host + 1; *cursor; cursor++)
        if (*cursor == '/') {
            *cursor = 0;
            mkdir(host, 0755);
            *cursor = '/';
        }
    mkdir(host, 0755);
}
// (window, CSIDL, out ID list)
SHIM(shell32_SHGetSpecialFolderLocation, 3) {
    char folder[MAX_PATH];
    special_folder(ARG(1), folder, sizeof folder);
    make_folders(folder);
    uint32_t id_list = gcalloc(1, 2 * MAX_PATH);
    utf8_to_w(folder, (uint16_t *)G2H(id_list), MAX_PATH);
    wr32(ARG(2), id_list);
    return 0;
}
SHIM(shell32_SHGetPathFromIDListW, 2) {
    if (!ARG(0))
        return 0;
    uint32_t length = (uint32_t)w_len(WSTR(0));
    memcpy(G2H(ARG(1)), G2H(ARG(0)), 2 * (length + 1));
    return 1;
}
// SHGetMalloc's IMalloc: the guest heap
static uint32_t malloc_Alloc(CPU *c, ComObj *self, const ComMethod *m) {
    return gmalloc(M(1));
}
static uint32_t malloc_Realloc(CPU *c, ComObj *self, const ComMethod *m) {
    return grealloc(M(1), M(2));
}
static uint32_t malloc_Free(CPU *c, ComObj *self, const ComMethod *m) {
    gfree(M(1));
    return 0;
}
static uint32_t malloc_GetSize(CPU *c, ComObj *self, const ComMethod *m) {
    return gmsize(M(1));
}
static uint32_t malloc_DidAlloc(CPU *c, ComObj *self, const ComMethod *m) {
    return 0xFFFFFFFFu;   // -1: can't tell
}
static uint32_t malloc_HeapMinimize(CPU *c, ComObj *self, const ComMethod *m) {
    return 0;
}
static const ComMethod malloc_methods[] = {
    COM_IUNKNOWN,
    { "Alloc", 2, malloc_Alloc, 0, 0, 0 },
    { "Realloc", 3, malloc_Realloc, 0, 0, 0 },
    { "Free", 2, malloc_Free, 0, 0, 0 },
    { "GetSize", 2, malloc_GetSize, 0, 0, 0 },
    { "DidAlloc", 2, malloc_DidAlloc, 0, 0, 0 },
    { "HeapMinimize", 1, malloc_HeapMinimize, 0, 0, 0 },
};
static ComClass malloc_class = { "IMalloc", sizeof malloc_methods / sizeof malloc_methods[0], malloc_methods, 0, NULL };
SHIM(shell32_SHGetMalloc, 1) {
    static uint32_t shell_malloc;
    if (!shell_malloc) {
        ComObj *object = calloc(1, sizeof *object);
        shell_malloc = com_wrap(object, &malloc_class);
    }
    com_addref(com_host(shell_malloc));
    wr32(ARG(0), shell_malloc);
    return 0;
}
// Files dropped on the window: none are
SHIM(shell32_DragQueryFileW, 4) {
    return 0;
}
// ShellExecuteEx (opening a web page, a document): not done on the Mac, said in the log
SHIM(shell32_ShellExecuteExW, 1) {
    rt_log("[shell32] ShellExecuteExW from 0x%x: not supported", rd32(c->esp));
    return 0;
}

// ---------------- winmm: joysticks ----------------
// Joysticks reach games through XInput and DirectInput (gamepad.m): the old joystick API finds none
#define MMSYSERR_NODRIVER 6
#define JOYERR_UNPLUGGED 167
SHIM(winmm_joyGetDevCapsW, 3) {
    return MMSYSERR_NODRIVER;
}
SHIM(winmm_joyGetPosEx, 2) {
    return JOYERR_UNPLUGGED;
}

// ---------------- winmm: MCI ----------------
// No MCI devices (CD audio, MIDI sequencer): every command fails as on a PC without them
#define MCIERR_DEVICE_NOT_INSTALLED 0x146
SHIM(winmm_mciSendCommandA, 4) {
    return MCIERR_DEVICE_NOT_INSTALLED;
}
SHIM(winmm_mciSendCommandW, 4) {
    return MCIERR_DEVICE_NOT_INSTALLED;
}

// ---------------- winmm: multimedia timers ----------------
// timeSetEvent's callback runs on a timer thread of its own, as on Windows: (timer ID, 0, user data, 0, 0)
#define TIME_PERIODIC 1
#define MAX_MEDIA_TIMERS 16
typedef struct {
    _Atomic int active;
    uint32_t id;
    uint32_t delay_ms;
    uint32_t callback;
    uint32_t user;
    int periodic;
    RtThread *thread;
} MediaTimer;
RtThread *rt_thread_new(uint32_t stack_size);
void rt_thread_attach(RtThread *thread);
static MediaTimer media_timers[MAX_MEDIA_TIMERS];
static pthread_mutex_t media_timer_mutex = PTHREAD_MUTEX_INITIALIZER;

static void *media_timer_thread(void *argument) {
    MediaTimer *timer = argument;
    rt_thread_attach(timer->thread);
    uint64_t next = host_uptime_ns() + (uint64_t)timer->delay_ms * 1000000ull;
    while (timer->active) {
        uint64_t now = host_uptime_ns();
        if (now < next) {
            usleep((useconds_t)((next - now) / 1000));
            continue;
        }
        uint32_t args[5] = { timer->id, 0, timer->user, 0, 0 };
        guest_call(timer->thread->cpu, timer->callback, 5, args);
        if (!timer->periodic)
            timer->active = 0;
        next += (uint64_t)timer->delay_ms * 1000000ull;
    }
    return NULL;
}
// (delay, resolution, callback, user data, flags): the timer's ID, or 0
SHIM(winmm_timeSetEvent, 5) {
    pthread_mutex_lock(&media_timer_mutex);
    int slot = -1;
    for (int i = 0; i < MAX_MEDIA_TIMERS && slot < 0; i++)
        if (!media_timers[i].active && !media_timers[i].thread)
            slot = i;
    if (slot < 0) {
        pthread_mutex_unlock(&media_timer_mutex);
        return 0;
    }
    MediaTimer *timer = &media_timers[slot];
    timer->id = (uint32_t)slot + 1;
    timer->delay_ms = ARG(0) ? ARG(0) : 1;
    timer->callback = ARG(2);
    timer->user = ARG(3);
    timer->periodic = (ARG(4) & TIME_PERIODIC) != 0;
    timer->thread = rt_thread_new(0x100000);
    timer->active = 1;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 64u << 20);   // host stack: translated frames are big
    pthread_t thread;
    pthread_create(&thread, &attributes, media_timer_thread, timer);
    pthread_detach(thread);
    pthread_mutex_unlock(&media_timer_mutex);
    return timer->id;
}
// Stops the timer; its thread ends after the callback in progress, and its slot isn't reused
SHIM(winmm_timeKillEvent, 1) {
    uint32_t id = ARG(0);
    if (!id || id > MAX_MEDIA_TIMERS)
        return 97;   // MMSYSERR_INVALPARAM
    media_timers[id - 1].active = 0;
    return 0;
}
