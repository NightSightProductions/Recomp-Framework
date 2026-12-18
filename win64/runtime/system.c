// Small system pieces: winmm timers, the registry (empty), shell folders, user/computer names, and
// leftover kernel32 helpers.
#include "rt.h"
#include "host/time.h"
#include "game.h"
#include <sys/stat.h>
#include <time.h>
#include <spawn.h>
#include <strings.h>

#define ERROR_FILE_NOT_FOUND 2
#define ERROR_INVALID_HANDLE 6
#define ERROR_INVALID_PARAMETER 87
#define ERROR_BUFFER_OVERFLOW 111
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_NO_MORE_ITEMS 259
#define E_FAIL 0x80004005u
#define E_INVALIDARG 0x80070057u
#define MAX_PATH 260

// ---------------- winmm ----------------
static uint64_t ms_now(void) {
    return host_uptime_ns() / 1000000;
}
void I_winmm_dll_timeGetTime(CPU *c) {
    RET((uint32_t)ms_now());
}
#define TIMERR_NOERROR 0
void I_winmm_dll_timeBeginPeriod(CPU *c) {
    RET(TIMERR_NOERROR);
}
void I_winmm_dll_timeEndPeriod(CPU *c) {
    RET(TIMERR_NOERROR);
}
// timeGetDevCaps(TIMECAPS* { wPeriodMin, wPeriodMax }, size): 1 ms to 1000 s
void I_winmm_dll_timeGetDevCaps(CPU *c) {
    if (A0 && (uint32_t)A1 >= 8) {
        wr32(A0, 1);
        wr32(A0 + 4, 1000000);
    }
    RET(TIMERR_NOERROR);
}

// ---------------- kernel32 leftovers ----------------
// QueryUnbiasedInterruptTime(*ULONGLONG): 100 ns units since boot
void I_kernel32_dll_QueryUnbiasedInterruptTime(CPU *c) {
    wr64(A0, host_uptime_ns() / 100);
    RET(1);
}
// MulDiv(a, b, c): a*b/c rounded half away from zero, -1 on division by zero
void I_kernel32_dll_MulDiv(CPU *c) {
    int64_t a = (int32_t)A0;
    int64_t b = (int32_t)A1;
    int64_t divisor = (int32_t)A2;
    if (!divisor) {
        RET((uint32_t)-1);
        return;
    }
    int64_t product = a * b;
    int64_t result =
        (product < 0) != (divisor < 0) ? (product - divisor / 2) / divisor : (product + divisor / 2) / divisor;
    RET((uint32_t)(int32_t)(result > INT32_MAX || result < INT32_MIN ? -1 : result));
}
void I_kernel32_dll_lstrcpyA(CPU *c) {
    strcpy(PTR(A0), PTR(A1));
    RET(A0);
}
void I_kernel32_dll_lstrcpynA(CPU *c) {
    if ((int32_t)A2 > 0)
        strlcpy(PTR(A0), PTR(A1), (size_t)(int32_t)A2);
    RET(A0);
}
void I_kernel32_dll_lstrcatA(CPU *c) {
    strcat(PTR(A0), PTR(A1));
    RET(A0);
}
void I_kernel32_dll_lstrlenA(CPU *c) {
    RET(A0 ? strlen(PTR(A0)) : 0);
}
void I_kernel32_dll_lstrcmpA(CPU *c) {
    int order = strcmp(PTR(A0), PTR(A1));
    RET((uint32_t)(order < 0 ? -1 : order > 0));
}
void I_kernel32_dll_lstrcmpiA(CPU *c) {
    int order = strcasecmp(PTR(A0), PTR(A1));
    RET((uint32_t)(order < 0 ? -1 : order > 0));
}
static uint32_t error_mode;
void I_kernel32_dll_SetErrorMode(CPU *c) {
    uint32_t old = error_mode;
    error_mode = (uint32_t)A0;
    RET(old);
}
void I_kernel32_dll_GetErrorMode(CPU *c) {
    RET(error_mode);
}
// name into a buffer with an in/out size: GetUserName counts the NUL, GetComputerName does not
static int put_name(uint64_t buffer, uint64_t size_address, const char *name, int count_nul) {
    uint32_t need = (uint32_t)strlen(name) + 1;
    uint32_t have = rd32(size_address);
    if (have < need) {
        wr32(size_address, need);
        set_last_error(count_nul ? ERROR_INSUFFICIENT_BUFFER : ERROR_BUFFER_OVERFLOW);
        return 0;
    }
    memcpy(PTR(buffer), name, need);
    wr32(size_address, count_nul ? need : need - 1);
    return 1;
}
// SystemFunction036 (RtlGenRandom)(buffer, length): cryptographic random bytes
void I_advapi32_dll_SystemFunction036(CPU *c) {
    if (A0 && A1)
        arc4random_buf(PTR(A0), (size_t)(uint32_t)A1);
    RET(1);
}
void I_advapi32_dll_GetUserNameA(CPU *c) {
    RET(put_name(A0, A1, "Player", 1));
}
void I_kernel32_dll_GetComputerNameA(CPU *c) {
    RET(put_name(A0, A1, rt_game.computer_name ? rt_game.computer_name : "MAC", 0));
}
// GetComputerNameExA(format, buf, *size): the domain forms are empty (no domain); every host-name form is the
// computer name
#define COMPUTER_NAME_DNS_DOMAIN 2
#define COMPUTER_NAME_PHYSICAL_DNS_DOMAIN 6
void I_kernel32_dll_GetComputerNameExA(CPU *c) {
    uint32_t format = (uint32_t)A0;
    RET(put_name(A1, A2,
                 format == COMPUTER_NAME_DNS_DOMAIN || format == COMPUTER_NAME_PHYSICAL_DNS_DOMAIN ? ""
                 : rt_game.computer_name ? rt_game.computer_name
                                         : "MAC",
                 0));
}

// ---------------- advapi32: an empty registry ----------------
void I_advapi32_dll_RegOpenKeyExA(CPU *c) {
    if (AN(4))
        wr64(AN(4), 0);
    RET(ERROR_FILE_NOT_FOUND);
}
void I_advapi32_dll_RegOpenKeyExW(CPU *c) {
    I_advapi32_dll_RegOpenKeyExA(c);
}
void I_advapi32_dll_RegOpenKeyA(CPU *c) {
    if (A2)
        wr64(A2, 0);
    RET(ERROR_FILE_NOT_FOUND);
}
void I_advapi32_dll_RegCreateKeyExA(CPU *c) {
    if (AN(7))
        wr64(AN(7), 0);
    RET(ERROR_FILE_NOT_FOUND);
}
void I_advapi32_dll_RegQueryValueExA(CPU *c) {
    RET(ERROR_FILE_NOT_FOUND);
}
// RegQueryInfoKeyA(key, class, *classlen, reserved, *subkeys, *maxsubkeylen, *maxclasslen, *values, *maxvaluenamelen,
//                  *maxvaluelen, *secdesclen, *lastwrite): an empty key
void I_advapi32_dll_RegQueryInfoKeyA(CPU *c) {
    if (A2)
        wr32(A2, 0);
    for (int i = 4; i <= 10; i++)
        if (AN(i))
            wr32(AN(i), 0);
    if (AN(11))
        wr64(AN(11), 0);
    RET(0);
}
void I_advapi32_dll_RegEnumValueA(CPU *c) {
    RET(ERROR_NO_MORE_ITEMS);
}

// ---------------- dbghelp.dll: no symbols ----------------
// The game's crash handler and stack tracer see it unavailable.
void I_dbghelp_dll_SymGetOptions(CPU *c) {
    RET(0);
}
void I_dbghelp_dll_SymSetOptions(CPU *c) {
    RET((uint32_t)A0);
}
void I_dbghelp_dll_SymInitialize(CPU *c) {
    RET(0);
}
void I_dbghelp_dll_SymCleanup(CPU *c) {
    RET(1);
}
void I_dbghelp_dll_StackWalk64(CPU *c) {
    RET(0);
}
void I_dbghelp_dll_SymFromAddr(CPU *c) {
    RET(0);
}
void I_dbghelp_dll_SymGetLineFromAddr64(CPU *c) {
    RET(0);
}
void I_dbghelp_dll_SymGetModuleInfo64(CPU *c) {
    RET(0);
}
void I_dbghelp_dll_SymGetModuleBase64(CPU *c) {
    RET(0);
}
void I_dbghelp_dll_SymFunctionTableAccess64(CPU *c) {
    RET(0);
}
void I_dbghelp_dll_UnDecorateSymbolName(CPU *c) {
    if (A1 && A2)
        wr8(A1, 0);
    RET(0);
}
void I_dbghelp_dll_MiniDumpWriteDump(CPU *c) {
    RET(0);
}
void I_advapi32_dll_RegQueryValueExW(CPU *c) {
    RET(ERROR_FILE_NOT_FOUND);
}
void I_advapi32_dll_RegSetValueExA(CPU *c) {
    RET(ERROR_INVALID_HANDLE);
}
void I_advapi32_dll_RegCloseKey(CPU *c) {
    RET(0);
}
void I_advapi32_dll_RegCreateKeyA(CPU *c) {   // no registry (as RegCreateKeyExA)
    if (A2)
        wr64(A2, 0);
    RET(ERROR_FILE_NOT_FOUND);
}
void I_advapi32_dll_RegDeleteValueA(CPU *c) {
    RET(ERROR_FILE_NOT_FOUND);
}

// ---------------- shell32: known folders under C:\users\Player ----------------
static void make_dirs(const char *win) {
    char *host = rt_host_path(win);
    if (!host)
        return;
    for (char *cursor = host + 1; *cursor; cursor++)
        if (*cursor == '/') {
            *cursor = 0;
            mkdir(host, 0755);
            *cursor = '/';
        }
    mkdir(host, 0755);
    free(host);
}
#define CSIDL_PERSONAL 0x05
#define CSIDL_DESKTOPDIRECTORY 0x10
#define CSIDL_APPDATA 0x1A
#define CSIDL_LOCAL_APPDATA 0x1C
#define CSIDL_COMMON_APPDATA 0x23
#define CSIDL_WINDOWS 0x24
#define CSIDL_SYSTEM 0x25
#define CSIDL_PROFILE 0x28
#define CSIDL_COMMON_DOCUMENTS 0x2E
#define CSIDL_FOLDER_MASK 0xFF   // the bits above are flags (CSIDL_FLAG_CREATE...)
static const char *csidl_path(uint32_t csidl) {
    switch (csidl & CSIDL_FOLDER_MASK) {
    case CSIDL_PERSONAL:
        return "C:\\users\\Player\\Documents";
    case CSIDL_APPDATA:
        return "C:\\users\\Player\\AppData\\Roaming";
    case CSIDL_LOCAL_APPDATA:
        return "C:\\users\\Player\\AppData\\Local";
    case CSIDL_COMMON_APPDATA:
        return "C:\\ProgramData";
    case CSIDL_COMMON_DOCUMENTS:
        return "C:\\users\\Public\\Documents";
    case CSIDL_PROFILE:
        return "C:\\users\\Player";
    case CSIDL_DESKTOPDIRECTORY:
        return "C:\\users\\Player\\Desktop";
    case CSIDL_WINDOWS:
        return "C:\\Windows";
    case CSIDL_SYSTEM:
        return "C:\\Windows\\System32";
    default:
        return NULL;
    }
}
// SHGetFolderPath(hwnd, csidl, token, flags, path[MAX_PATH])
static void folder_path(CPU *c, int wide) {
    const char *path = csidl_path((uint32_t)A1);
    if (!path) {
        rt_log("[shell32] SHGetFolderPath(csidl 0x%x) not supported\n", (unsigned)A1);
        RET(E_INVALIDARG);
        return;
    }
    make_dirs(path);
    uint64_t out = AN(4);
    if (wide) {
        uint16_t *utf16 = utf8_to_w16(path);
        memcpy(PTR(out), utf16, (w16len(utf16) + 1) * 2);
        free(utf16);
    } else
        strlcpy(PTR(out), path, MAX_PATH);
    RET(0);
}
void I_shell32_dll_SHGetFolderPathA(CPU *c) {
    folder_path(c, 0);
}
void I_shell32_dll_SHGetFolderPathW(CPU *c) {
    folder_path(c, 1);
}
// SHGetKnownFolderPath(rfid, flags, token, PWSTR *path): the string is CoTaskMemAlloc'd (malloc here)
void I_shell32_dll_SHGetKnownFolderPath(CPU *c) {
    // the folders, by their GUID's first field
    static const struct {
        uint32_t data1;
        const char *path;
    } known[] = {
        { 0x4C5C32FFu, "C:\\users\\Player\\Saved Games" },   // FOLDERID_SavedGames
        { 0xFDD39AD0u, "C:\\users\\Player\\Documents" },   // FOLDERID_Documents
        { 0xF1B32785u, "C:\\users\\Player\\AppData\\Local" },   // FOLDERID_LocalAppData
        { 0x3EB685DBu, "C:\\users\\Player\\AppData\\Roaming" },   // FOLDERID_RoamingAppData
        { 0x62AB5D82u, "C:\\ProgramData" },   // FOLDERID_ProgramData
        { 0x5E6C858Fu, "C:\\users\\Player" },   // FOLDERID_Profile
    };
    uint32_t data1 = A0 ? rd32(A0) : 0;
    for (size_t i = 0; i < sizeof known / sizeof *known; i++)
        if (known[i].data1 == data1) {
            make_dirs(known[i].path);
            wr64(A3, G(utf8_to_w16(known[i].path)));
            RET(0);
            return;
        }
    rt_log("[shell32] SHGetKnownFolderPath({%08X-...}) not supported\n", data1);
    wr64(A3, 0);
    RET(E_FAIL);
}

// ---------------- starting processes ----------------
// Games start processes mostly to restart themselves (e.g. to switch renderer or game mode: the game's own
// executable with new arguments, then quit) and to open web links. An executable whose name starts with
// rt_game.relaunch_prefix becomes a relaunch of this app with those game arguments; a URL opens in the
// default browser.
int rt_relaunch(int nargs, char **args);
// splits s in place by the Windows command-line rules, simplified: spaces separate, "quotes" group
static int split_args(char *cursor, char **out, int max) {
    int count = 0;
    while (*cursor && count < max) {
        while (*cursor == ' ' || *cursor == '\t')
            cursor++;
        if (!*cursor)
            break;
        char *arg = cursor;
        char *write = cursor;
        int quoted = 0;
        for (; *cursor && (quoted || (*cursor != ' ' && *cursor != '\t')); cursor++) {
            if (*cursor == '"')
                quoted = !quoted;
            else
                *write++ = *cursor;
        }
        if (*cursor)
            cursor++;
        *write = 0;
        out[count++] = arg;
    }
    return count;
}
static int is_game_exe(const char *path) {
    const char *name = strrchr(path, '\\');
    name = name ? name + 1 : path;
    const char *slash = strrchr(name, '/');
    name = slash ? slash + 1 : name;
    const char *prefix = rt_game.relaunch_prefix ? rt_game.relaunch_prefix : rt_game.exe;
    return !strncasecmp(name, prefix, strlen(prefix));
}
// relaunch for a command line "exe args...": returns the new pid when it was the game's executable
static int start_game(const char *app, const char *cmdline) {
    char *dup = strdup(cmdline ? cmdline : "");
    char *argv[64];
    int count = split_args(dup, argv, 64);
    const char *exe = app && *app ? app : count ? argv[0] : "";
    rt_log("[win32] start process \"%s\" with \"%s\"\n", exe, cmdline ? cmdline : "");
    if (!is_game_exe(exe)) {
        free(dup);
        return 0;
    }
    // the exe name itself is not a game argument; with app given, the command line may or may not start with it
    int skip = 1;
    if (app && *app)
        skip = count && is_game_exe(argv[0]);
    int pid = rt_relaunch(count - skip, argv + skip);
    free(dup);
    return pid ? pid : -1;
}
// PROCESS_INFORMATION: hProcess, hThread, dwProcessId, dwThreadId
static void fill_process_info(uint64_t info, int pid) {
    if (!info)
        return;
    wr64(info, 0);
    wr64(info + 8, 0);
    wr32(info + 16, (uint32_t)pid);
    wr32(info + 20, 0);
}
// CreateProcess(app, cmdline, procAttr, threadAttr, inherit, flags, env, dir, startupInfo, processInfo)
void I_kernel32_dll_CreateProcessA(CPU *c) {
    int pid = start_game(A0 ? (const char *)PTR(A0) : NULL, A1 ? (const char *)PTR(A1) : NULL);
    if (pid > 0) {
        fill_process_info(AN(9), pid);
        RET(1);
        return;
    }
    set_last_error(ERROR_FILE_NOT_FOUND);
    RET(0);
}
void I_kernel32_dll_CreateProcessW(CPU *c) {
    char *app = A0 ? w16_to_utf8(PTR(A0)) : NULL;
    char *cmd = A1 ? w16_to_utf8(PTR(A1)) : NULL;
    int pid = start_game(app, cmd);
    free(app);
    free(cmd);
    if (pid > 0) {
        fill_process_info(AN(9), pid);
        RET(1);
        return;
    }
    set_last_error(ERROR_FILE_NOT_FOUND);
    RET(0);
}
// ShellExecute(hwnd, operation, file, parameters, directory, show): above 32 on success, else an error code
#define SHELL_EXECUTE_OK 33
#define SE_ERR_FNF 2
#define SE_ERR_ACCESSDENIED 5
static uint64_t shell_execute(const char *file, const char *params) {
    if (!file)
        return SE_ERR_FNF;
    if (!strncasecmp(file, "http://", 7) || !strncasecmp(file, "https://", 8)) {
        pid_t pid;
        char *argv[] = { "/usr/bin/open", (char *)file, NULL };
        extern char **environ;
        rt_log("[win32] open %s\n", file);
        return posix_spawn(&pid, "/usr/bin/open", NULL, NULL, argv, environ) ? SE_ERR_ACCESSDENIED : SHELL_EXECUTE_OK;
    }
    char cmd[4096];
    snprintf(cmd, sizeof cmd, "\"%s\" %s", file, params ? params : "");
    return start_game(NULL, cmd) > 0 ? SHELL_EXECUTE_OK : SE_ERR_FNF;
}
void I_shell32_dll_ShellExecuteA(CPU *c) {
    RET(shell_execute(A2 ? (const char *)PTR(A2) : NULL, A3 ? (const char *)PTR(A3) : NULL));
}
void I_shell32_dll_ShellExecuteW(CPU *c) {
    char *file = A2 ? w16_to_utf8(PTR(A2)) : NULL;
    char *params = A3 ? w16_to_utf8(PTR(A3)) : NULL;
    uint64_t result = shell_execute(file, params);
    free(file);
    free(params);
    RET(result);
}

// shlwapi PathFileExists(path): the game checks its own executable before restarting itself
#include <unistd.h>
char *rt_host_path(const char *guest_path);   // files.c: Windows path -> host path (malloc'd)
void I_shlwapi_dll_PathFileExistsA(CPU *c) {
    char *host_path = A0 ? rt_host_path((const char *)PTR(A0)) : NULL;
    RET(host_path && access(host_path, F_OK) == 0);
    free(host_path);
}

// ---------------- winmm waveOut: PCM playback on a host audio queue ----------------
// One queue per open device. waveOutWrite copies the buffer into the queue; when it has played, its WAVEHDR is
// marked done (WHDR_DONE set, WHDR_INQUEUE cleared) and the caller is told the way it asked: CALLBACK_EVENT sets the
// event, CALLBACK_FUNCTION calls its waveOutProc (on a guest CPU of its own, from the queue's thread),
// CALLBACK_WINDOW posts MM_WOM_DONE; CALLBACK_THREAD is not supported (logged; the flags still change).
#include "host/audio.h"
#include "handles.h"
// WAVEHDR (x64): lpData, dwBufferLength, dwUser, dwFlags, dwLoops, lpNext, reserved
#define WAVEHDR_DATA 0
#define WAVEHDR_LENGTH 8
#define WAVEHDR_FLAGS 24
#define WHDR_DONE 1
#define WHDR_PREPARED 2
#define WHDR_INQUEUE 0x10
#define WOM_OPEN 0x3BB
#define WOM_CLOSE 0x3BC
#define WOM_DONE 0x3BD
#define MMSYSERR_NOERROR 0
#define MMSYSERR_ERROR 1
#define MMSYSERR_INVALHANDLE 5
#define MMSYSERR_NOMEM 7
#define MMSYSERR_INVALPARAM 11
#define WAVERR_BADFORMAT 32
#define WAVERR_STILLPLAYING 33
#define WAVERR_UNPREPARED 34
// waveOutOpen flags
#define WAVE_FORMAT_QUERY 1
#define CALLBACK_TYPEMASK 0x70000
#define CALLBACK_WINDOW 0x10000
#define CALLBACK_THREAD 0x20000
#define CALLBACK_FUNCTION 0x30000
#define CALLBACK_EVENT 0x50000
// WAVEFORMATEX, and the SubFormat GUID of a WAVEFORMATEXTENSIBLE (its first field is the format tag)
#define WAVEFORMAT_TAG 0
#define WAVEFORMAT_CHANNELS 2
#define WAVEFORMAT_RATE 4
#define WAVEFORMAT_BITS 14
#define WAVEFORMAT_EXTRA_SIZE 16
#define WAVEFORMAT_SUBFORMAT 24
#define WAVEFORMATEXTENSIBLE_EXTRA 22
#define WAVE_FORMAT_PCM 1
#define WAVE_FORMAT_IEEE_FLOAT 3
#define WAVE_FORMAT_EXTENSIBLE 0xFFFE
void win_from_cocoa(uint64_t hwnd, uint32_t msg, uint64_t wparam, uint64_t lparam);   // window.c: post to a window
typedef struct WaveOut {
    HostAudioQueue *queue;
    int started;
    int paused;
    uint32_t callback_type;
    uint64_t callback;
    uint64_t instance;
    CPU *cpu;   // CALLBACK_FUNCTION: guest CPU for the queue's thread
    pthread_mutex_t mutex;
    uint64_t queued[256];
    int queued_count;   // headers in the queue, for waveOutReset
} WaveOut;
static void wo_notify(WaveOut *device, uint32_t msg, uint64_t hdr) {
    switch (device->callback_type) {
    case CALLBACK_EVENT: {
        h_lock();
        HObj *object = h_get(device->callback);
        if (object && object->type == HT_EVENT) {
            object->state = 1;
            h_wake(object);
        }
        h_unlock();
        break;
    }
    case CALLBACK_FUNCTION:   // waveOutProc(hwo, msg, instance, param1, param2)
        if (device->callback) {
            if (!device->cpu)
                device->cpu = cpu_new(1u << 18);
            rt_set_cur(device->cpu);
            uint64_t args[5] = { G(device), msg, device->instance, hdr, 0 };
            guest_call(device->cpu, device->callback, 5, args);
        }
        break;
    case CALLBACK_WINDOW:   // MM_WOM_* are the WOM_* values
        if (device->callback)
            win_from_cocoa(device->callback, msg, G(device), hdr);
        break;
    case CALLBACK_THREAD: {
        static int reported;
        if (reported++ < 1)
            rt_log("[winmm] waveOut CALLBACK_THREAD is not supported\n");
        break;
    }
    }
}
static void wo_done(WaveOut *device, uint64_t hdr) {
    pthread_mutex_lock(&device->mutex);
    int found = 0;
    for (int i = 0; i < device->queued_count; i++)
        if (device->queued[i] == hdr) {
            device->queued[i] = device->queued[--device->queued_count];
            found = 1;
            break;
        }
    pthread_mutex_unlock(&device->mutex);
    if (!found)
        return;   // already finished by waveOutReset
    wr32(hdr + WAVEHDR_FLAGS, (rd32(hdr + WAVEHDR_FLAGS) | WHDR_DONE) & ~WHDR_INQUEUE);
    wo_notify(device, WOM_DONE, hdr);
}
static void wo_callback(void *user_data, HostAudioQueue *queue, HostAudioBuffer *buffer) {
    WaveOut *device = user_data;
    uint64_t hdr = (uint64_t)(uintptr_t)host_audio_buffer_user(buffer);
    host_audio_buffer_free(queue, buffer);
    wo_done(device, hdr);
}
// WAVEFORMATEX -> host PCM, 0 if unsupported
static int wo_format(uint64_t format, HostPcmFormat *pcm) {
    uint16_t tag = rd16(format + WAVEFORMAT_TAG);
    uint16_t channels = rd16(format + WAVEFORMAT_CHANNELS);
    uint16_t bits = rd16(format + WAVEFORMAT_BITS);
    uint32_t rate = rd32(format + WAVEFORMAT_RATE);
    if (tag == WAVE_FORMAT_EXTENSIBLE && rd16(format + WAVEFORMAT_EXTRA_SIZE) >= WAVEFORMATEXTENSIBLE_EXTRA)
        tag = rd16(format + WAVEFORMAT_SUBFORMAT) == WAVE_FORMAT_IEEE_FLOAT ? WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM;
    if (!channels || channels > 8 || !rate)
        return 0;
    pcm->rate = rate;
    pcm->channels = channels;
    if (tag == WAVE_FORMAT_PCM && bits == 8)
        pcm->type = HOST_SAMPLES_U8;
    else if (tag == WAVE_FORMAT_PCM && bits == 16)
        pcm->type = HOST_SAMPLES_S16;
    else if (tag == WAVE_FORMAT_IEEE_FLOAT && bits == 32)
        pcm->type = HOST_SAMPLES_F32;
    else
        return 0;
    return 1;
}
static const uint32_t SAMPLE_BITS[] = { [HOST_SAMPLES_U8] = 8, [HOST_SAMPLES_S16] = 16, [HOST_SAMPLES_F32] = 32 };
void I_winmm_dll_waveOutGetNumDevs(CPU *c) {
    RET(1);
}
// waveOutOpen(*hwo, device, WAVEFORMATEX*, callback, instance, flags)
void I_winmm_dll_waveOutOpen(CPU *c) {
    uint64_t out = A0;
    uint64_t format = A2;
    uint64_t callback = A3;
    uint64_t instance = AN(4);
    uint32_t flags = (uint32_t)AN(5);
    HostPcmFormat pcm;
    if (!format || !wo_format(format, &pcm)) {
        RET(WAVERR_BADFORMAT);
        return;
    }
    if (flags & WAVE_FORMAT_QUERY) {
        RET(MMSYSERR_NOERROR);
        return;
    }
    WaveOut *device = calloc(1, sizeof *device);
    device->callback_type = flags & CALLBACK_TYPEMASK;
    device->callback = callback;
    device->instance = instance;
    pthread_mutex_init(&device->mutex, NULL);
    device->queue = host_audio_queue_new(&pcm, wo_callback, device);
    if (!device->queue) {
        free(device);
        RET(MMSYSERR_ERROR);
        return;
    }
    if (out)
        wr64(out, G(device));
    rt_log("[winmm] waveOutOpen: %u ch, %u Hz, %u-bit%s\n", pcm.channels, (uint32_t)pcm.rate, SAMPLE_BITS[pcm.type],
           pcm.type == HOST_SAMPLES_F32 ? " float" : "");
    wo_notify(device, WOM_OPEN, 0);
    RET(MMSYSERR_NOERROR);
}
void I_winmm_dll_waveOutPrepareHeader(CPU *c) {
    if (!A1) {
        RET(MMSYSERR_INVALPARAM);
        return;
    }
    wr32(A1 + WAVEHDR_FLAGS, rd32(A1 + WAVEHDR_FLAGS) | WHDR_PREPARED);
    RET(MMSYSERR_NOERROR);
}
void I_winmm_dll_waveOutUnprepareHeader(CPU *c) {
    if (!A1) {
        RET(MMSYSERR_INVALPARAM);
        return;
    }
    if (rd32(A1 + WAVEHDR_FLAGS) & WHDR_INQUEUE) {
        RET(WAVERR_STILLPLAYING);
        return;
    }
    wr32(A1 + WAVEHDR_FLAGS, rd32(A1 + WAVEHDR_FLAGS) & ~WHDR_PREPARED);
    RET(MMSYSERR_NOERROR);
}
// waveOutWrite(hwo, WAVEHDR*, size)
void I_winmm_dll_waveOutWrite(CPU *c) {
    WaveOut *device = PTR(A0);
    uint64_t hdr = A1;
    if (!device || !hdr) {
        RET(MMSYSERR_INVALHANDLE);
        return;
    }
    if (!(rd32(hdr + WAVEHDR_FLAGS) & WHDR_PREPARED)) {
        RET(WAVERR_UNPREPARED);
        return;
    }
    uint32_t length = rd32(hdr + WAVEHDR_LENGTH);
    HostAudioBuffer *buffer = host_audio_buffer_new(device->queue, length ? length : 1);
    if (!buffer) {
        RET(MMSYSERR_NOMEM);
        return;
    }
    memcpy(host_audio_buffer_data(buffer), PTR(rd64(hdr + WAVEHDR_DATA)), length);
    host_audio_buffer_set_user(buffer, (void *)(uintptr_t)hdr);
    wr32(hdr + WAVEHDR_FLAGS, (rd32(hdr + WAVEHDR_FLAGS) & ~WHDR_DONE) | WHDR_INQUEUE);
    pthread_mutex_lock(&device->mutex);
    if (device->queued_count < 256)
        device->queued[device->queued_count++] = hdr;
    pthread_mutex_unlock(&device->mutex);
    host_audio_queue_enqueue(device->queue, buffer, length);
    if (!device->started && !device->paused) {
        host_audio_queue_start(device->queue);
        device->started = 1;
    }
    RET(0);
}
void I_winmm_dll_waveOutPause(CPU *c) {
    WaveOut *device = PTR(A0);
    if (!device) {
        RET(MMSYSERR_INVALHANDLE);
        return;
    }
    host_audio_queue_pause(device->queue);
    device->paused = 1;
    RET(0);
}
void I_winmm_dll_waveOutRestart(CPU *c) {
    WaveOut *device = PTR(A0);
    if (!device) {
        RET(MMSYSERR_INVALHANDLE);
        return;
    }
    device->paused = 0;
    host_audio_queue_start(device->queue);
    device->started = 1;
    RET(0);
}
// waveOutReset: stop, and every queued buffer is done
void I_winmm_dll_waveOutReset(CPU *c) {
    WaveOut *device = PTR(A0);
    if (!device) {
        RET(MMSYSERR_INVALHANDLE);
        return;
    }
    host_audio_queue_stop(device->queue);
    device->started = 0;
    device->paused = 0;
    for (;;) {
        pthread_mutex_lock(&device->mutex);
        uint64_t hdr = device->queued_count ? device->queued[0] : 0;
        pthread_mutex_unlock(&device->mutex);
        if (!hdr)
            break;
        wo_done(device, hdr);
    }
    RET(0);
}
// waveOutSetVolume(hwo, volume): left in the low word, right in the high word (0 - 0xFFFF); one gain for both
void I_winmm_dll_waveOutSetVolume(CPU *c) {
    WaveOut *device = PTR(A0);
    uint32_t volume = (uint32_t)A1;
    float gain = ((volume & 0xFFFF) + (volume >> 16)) / (2.0f * 65535.0f);
    if (device)
        host_audio_queue_set_volume(device->queue, gain);
    RET(0);
}
void I_winmm_dll_waveOutClose(CPU *c) {
    WaveOut *device = PTR(A0);
    if (!device) {
        RET(MMSYSERR_INVALHANDLE);
        return;
    }
    if (device->queued_count) {   // reset first
        RET(WAVERR_STILLPLAYING);
        return;
    }
    host_audio_queue_dispose(device->queue);
    wo_notify(device, WOM_CLOSE, 0);
    pthread_mutex_destroy(&device->mutex);
    free(device);   // the guest CPU (CALLBACK_FUNCTION) is kept: the queue's thread may still be inside a callback
    RET(0);
}

// ---------------- wide names, command line, jobs, affinity ----------------
// the W forms of the names above (sizes in characters)
static int put_name_w(uint64_t buffer, uint64_t size_address, const char *name, int count_nul) {
    uint32_t need = (uint32_t)strlen(name) + 1;
    uint32_t have = rd32(size_address);
    if (have < need) {
        wr32(size_address, need);
        set_last_error(count_nul ? ERROR_INSUFFICIENT_BUFFER : ERROR_BUFFER_OVERFLOW);
        return 0;
    }
    for (uint32_t i = 0; i < need; i++)
        wr16(buffer + 2 * i, (uint16_t)(uint8_t)name[i]);
    wr32(size_address, count_nul ? need : need - 1);
    return 1;
}
void I_advapi32_dll_GetUserNameW(CPU *c) {
    RET(put_name_w(A0, A1, "Player", 1));
}
void I_kernel32_dll_GetComputerNameW(CPU *c) {
    RET(put_name_w(A0, A1, rt_game.computer_name ? rt_game.computer_name : "MAC", 0));
}

// CommandLineToArgvW(cmdline, *argc) -> LPWSTR[] in one LocalAlloc block (the caller frees it with LocalFree).
// Windows' rules: argv[0] runs to the next quote pair or whitespace with no escapes; in later arguments, 2n
// backslashes before a quote are n backslashes and the quote toggles quoting, 2n+1 are n and a literal quote; "" inside
// quotes is a literal quote; other backslashes are literal.
void *rt_heap_alloc(size_t size, int zero);
void I_shell32_dll_CommandLineToArgvW(CPU *c) {
    const uint16_t *cmdline = PTR(A0);
    if (!A1) {
        set_last_error(ERROR_INVALID_PARAMETER);
        RET(0);
        return;
    }
    size_t length = cmdline ? w16len(cmdline) : 0;
    // worst case: every character its own argument (pointer + 1 char + NUL each)
    size_t max_args = length + 2;
    uint8_t *block = rt_heap_alloc(max_args * 8 + (length + max_args) * 2 + 2, 1);
    uint64_t *argv = (uint64_t *)block;
    uint16_t *out = (uint16_t *)(block + max_args * 8);
    int argc = 0;
    size_t i = 0;
    // argv[0]
    argv[argc++] = G(out);
    if (cmdline && cmdline[0] == '"') {
        for (i = 1; i < length && cmdline[i] != '"'; i++)
            *out++ = cmdline[i];
        if (i < length)
            i++;
    } else if (cmdline) {
        for (; i < length && cmdline[i] != ' ' && cmdline[i] != '\t'; i++)
            *out++ = cmdline[i];
    }
    *out++ = 0;
    for (;;) {
        while (i < length && (cmdline[i] == ' ' || cmdline[i] == '\t'))
            i++;
        if (i >= length)
            break;
        argv[argc++] = G(out);
        int quoted = 0;
        while (i < length) {
            if (!quoted && (cmdline[i] == ' ' || cmdline[i] == '\t'))
                break;
            if (cmdline[i] == '\\') {
                size_t backslashes = 0;
                while (i + backslashes < length && cmdline[i + backslashes] == '\\')
                    backslashes++;
                if (i + backslashes < length && cmdline[i + backslashes] == '"') {
                    for (size_t j = 0; j < backslashes / 2; j++)
                        *out++ = '\\';
                    if (backslashes & 1) {
                        *out++ = '"';
                        i += backslashes + 1;
                    } else
                        i += backslashes;   // the quote is handled next
                } else {
                    for (size_t j = 0; j < backslashes; j++)
                        *out++ = '\\';
                    i += backslashes;
                }
                continue;
            }
            if (cmdline[i] == '"') {
                if (quoted && i + 1 < length && cmdline[i + 1] == '"') {
                    *out++ = '"';
                    i += 2;
                    continue;
                }
                quoted = !quoted;
                i++;
                continue;
            }
            *out++ = cmdline[i++];
        }
        *out++ = 0;
    }
    wr32(A1, (uint32_t)argc);
    RET(G(block));
}

// Job objects (id Tech 7 puts itself in one so its child processes die with it): accepted, no effect
void I_kernel32_dll_CreateJobObjectA(CPU *c) {
    static uint64_t job;
    if (!job) {
        HObj *object = h_alloc(HT_OTHER);
        job = h_new(object);
    }
    RET(job);
}
void I_kernel32_dll_CreateJobObjectW(CPU *c) {
    I_kernel32_dll_CreateJobObjectA(c);
}
void I_kernel32_dll_SetInformationJobObject(CPU *c) {
    RET(1);
}
void I_kernel32_dll_AssignProcessToJobObject(CPU *c) {
    RET(1);
}
// SetThreadGroupAffinity(thread, GROUP_AFFINITY *new, *old): macOS has no thread pinning; report group 0, all CPUs
void I_kernel32_dll_SetThreadGroupAffinity(CPU *c) {
    uint64_t old = A2;   // GROUP_AFFINITY: Mask +0, Group +8, Reserved[3] +10
    if (A1)
        h_thread_affinity(A0, rd64(A1));
    if (old) {
        wr64(old, rt_cpu_mask());
        wr16(old + 8, 0);
        wr16(old + 10, 0);
        wr16(old + 12, 0);
        wr16(old + 14, 0);
    }
    RET(1);
}
