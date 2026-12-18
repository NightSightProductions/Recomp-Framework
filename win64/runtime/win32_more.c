// Win32 and C runtime functions first needed by SILENT HILL 2: time, locale names, process and system queries, NUMA,
// one-time initialization, consoles, and the small CRT entries the engine's startup touches.
#include "rt.h"
#include "handles.h"
#include "game.h"
#include <ctype.h>
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <wctype.h>

#define CRT(set, name) void I_api_ms_win_crt_##set##_l1_1_0_dll_##name(CPU *c)
#define INVALID_HANDLE 0xFFFFFFFFFFFFFFFFull

// Win32 error codes: GetLastError values, which the registry functions return directly
#define ERROR_SUCCESS 0
#define ERROR_INVALID_FUNCTION 1
#define ERROR_FILE_NOT_FOUND 2
#define ERROR_ACCESS_DENIED 5
#define ERROR_INVALID_HANDLE 6
#define ERROR_NOT_ENOUGH_MEMORY 8
#define ERROR_INVALID_DATA 13
#define ERROR_NO_MORE_FILES 18
#define ERROR_BAD_LENGTH 24
#define ERROR_NOT_SUPPORTED 50
#define ERROR_INVALID_PARAMETER 87
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_MOD_NOT_FOUND 126
#define ERROR_BAD_EXE_FORMAT 193
#define ERROR_MORE_DATA 234
#define ERROR_NO_MORE_ITEMS 259
#define ERROR_MR_MID_NOT_FOUND 317
#define ERROR_UNABLE_TO_MOVE_REPLACEMENT 1176
#define ERROR_NO_SUCH_PRIVILEGE 1313
#define ERROR_RESOURCE_TYPE_NOT_FOUND 1813
// HRESULTs
#define E_FAIL 0x80004005u
#define CO_E_CLASSSTRING 0x800401F3u
#define TRUST_E_NOSIGNATURE 0x800B0100u

// FILETIME: a count of 100 ns ticks since 1601-01-01
#define FILETIME_TICKS_PER_SECOND 10000000ull
#define FILETIME_TICKS_PER_MICROSECOND 10
#define NANOSECONDS_PER_FILETIME_TICK 100
#define SECONDS_FROM_1601_TO_1970 11644473600ll
#define MICROSECONDS_FROM_1601_TO_1970 11644473600000000ll
#define MICROSECONDS_PER_SECOND 1000000
#define NANOSECONDS_PER_MILLISECOND 1000000

// a string result in a guest buffer of capacity units (wide: UTF-16): the length written, or the size needed with
// the terminator when it does not fit (the GetXxx convention), as files.c's put_str
static uint32_t put_text(uint64_t buffer, uint32_t capacity, const char *text, int wide) {
    if (!wide) {
        uint32_t length = (uint32_t)strlen(text);
        if (!buffer || capacity <= length)
            return length + 1;
        memcpy(PTR(buffer), text, length + 1);
        return length;
    }
    uint16_t *wide_text = utf8_to_w16(text);
    uint32_t length = (uint32_t)w16len(wide_text);
    if (!buffer || capacity <= length) {
        free(wide_text);
        return length + 1;
    }
    memcpy(PTR(buffer), wide_text, (length + 1) * 2);
    free(wide_text);
    return length;
}
static uint64_t unix_to_filetime(int64_t seconds, int64_t nanoseconds) {
    return (uint64_t)(seconds + SECONDS_FROM_1601_TO_1970) * FILETIME_TICKS_PER_SECOND +
           (uint64_t)nanoseconds / NANOSECONDS_PER_FILETIME_TICK;
}

// ---------------- time ----------------
// GetLocalTime(SYSTEMTIME *): local { year, month, weekday, day, hour, minute, second, ms } as WORDs
void I_kernel32_dll_GetLocalTime(CPU *c) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    struct tm local;
    localtime_r(&now.tv_sec, &local);
    uint16_t system_time[8] = {
        (uint16_t)(local.tm_year + 1900), (uint16_t)(local.tm_mon + 1),
        (uint16_t)local.tm_wday,          (uint16_t)local.tm_mday,
        (uint16_t)local.tm_hour,          (uint16_t)local.tm_min,
        (uint16_t)local.tm_sec,           (uint16_t)(now.tv_nsec / NANOSECONDS_PER_MILLISECOND)
    };
    memcpy(PTR(A0), system_time, sizeof system_time);
}
// GetDynamicTimeZoneInformation(DYNAMIC_TIME_ZONE_INFORMATION *, 432 bytes): TIME_ZONE_INFORMATION (172 bytes), then
// TimeZoneKeyName[128] and DynamicDaylightTimeDisabled
#define TIME_ZONE_STANDARD_NAME 4
#define TIME_ZONE_STANDARD_NAME_BYTES 64   // WCHAR[32]
#define DYNAMIC_TIME_ZONE_KEY_NAME 172
#define DYNAMIC_TIME_ZONE_DAYLIGHT_TIME_DISABLED 428
#define DYNAMIC_TIME_ZONE_INFORMATION_SIZE 432
void I_kernel32_dll_GetTimeZoneInformation(CPU *c);
void I_kernel32_dll_GetDynamicTimeZoneInformation(CPU *c) {
    uint64_t info = A0;
    memset(PTR(info), 0, DYNAMIC_TIME_ZONE_INFORMATION_SIZE);
    I_kernel32_dll_GetTimeZoneInformation(c);
    // the key name: the zone's name
    memcpy(PTR(info + DYNAMIC_TIME_ZONE_KEY_NAME), PTR(info + TIME_ZONE_STANDARD_NAME), TIME_ZONE_STANDARD_NAME_BYTES);
    wr8(info + DYNAMIC_TIME_ZONE_DAYLIGHT_TIME_DISABLED, 1);
    RET(0);
}
// CompareFileTime(a, b): -1, 0, 1
void I_kernel32_dll_CompareFileTime(CPU *c) {
    uint64_t first = rd64(A0);
    uint64_t second = rd64(A1);
    RET((uint32_t)(first < second ? -1 : first > second));
}
// GetProcessTimes(process, *creation, *exit, *kernel, *user)
void I_kernel32_dll_GetProcessTimes(CPU *c) {
    static uint64_t started;
    if (!started) {
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        started = unix_to_filetime(now.tv_sec, now.tv_nsec);
    }
    struct rusage usage;
    getrusage(RUSAGE_SELF, &usage);
    if (A1)
        wr64(A1, started);
    if (A2)
        wr64(A2, 0);
    if (A3)
        wr64(A3, (uint64_t)usage.ru_stime.tv_sec * FILETIME_TICKS_PER_SECOND +
                     (uint64_t)usage.ru_stime.tv_usec * FILETIME_TICKS_PER_MICROSECOND);
    if (AN(4))
        wr64(AN(4), (uint64_t)usage.ru_utime.tv_sec * FILETIME_TICKS_PER_SECOND +
                        (uint64_t)usage.ru_utime.tv_usec * FILETIME_TICKS_PER_MICROSECOND);
    RET(1);
}

// ---------------- locale names (the user's locale is reported as en-US, as GetUserDefaultLCID does) ----------------
#define USER_LOCALE_NAME "en-US"
#define USER_LOCALE_ID 0x409   // en-US
#define GEOID_UNITED_STATES 244
#define GEO_ISO2 4
#define GEO_ISO3 5
void I_kernel32_dll_GetUserDefaultLocaleName(CPU *c) {
    uint32_t length = put_text(A0, (uint32_t)A1, USER_LOCALE_NAME, 1);
    RET(length < (uint32_t)A1 ? length + 1 : 0);
}
// LCIDToLocaleName(lcid, name, n, flags) / LocaleNameToLCID(name, flags) / ResolveLocaleName(in, out, n)
void I_kernel32_dll_LCIDToLocaleName(CPU *c) {
    uint32_t length = put_text(A1, (uint32_t)A2, USER_LOCALE_NAME, 1);
    RET(length < (uint32_t)A2 || !A1 ? length + (A1 ? 1 : 0) : 0);
}
void I_kernel32_dll_LocaleNameToLCID(CPU *c) {
    RET(USER_LOCALE_ID);
}
void I_kernel32_dll_ResolveLocaleName(CPU *c) {
    uint32_t length = put_text(A1, (uint32_t)A2, USER_LOCALE_NAME, 1);
    RET(length < (uint32_t)A2 ? length + 1 : 0);
}
// GetLocaleInfoW(lcid, type, buf, n): GetLocaleInfoEx's values
void I_kernel32_dll_GetLocaleInfoEx(CPU *c);
void I_kernel32_dll_GetLocaleInfoW(CPU *c) {
    c->rcx = 0;
    I_kernel32_dll_GetLocaleInfoEx(c);
}
void I_kernel32_dll_GetUserGeoID(CPU *c) {
    RET(GEOID_UNITED_STATES);
}
// GetGeoInfoW(geoid, type, buf, n, lang): GEO_ISO2 and GEO_ISO3; other types are not known
void I_kernel32_dll_GetGeoInfoW(CPU *c) {
    const char *country_code = (uint32_t)A1 == GEO_ISO2 ? "US" : (uint32_t)A1 == GEO_ISO3 ? "USA" : NULL;
    if (!country_code) {
        set_last_error(ERROR_INVALID_PARAMETER);
        RET(0);
        return;
    }
    uint32_t length = put_text(A2, (uint32_t)A3, country_code, 1);
    RET(A2 && length >= (uint32_t)A3 ? 0 : length + 1);
}
// Get{Number,Currency,Date,Time}FormatEx: no formatting tables; the callers fall back to their own formatting
void I_kernel32_dll_GetNumberFormatEx(CPU *c) {
    set_last_error(ERROR_INVALID_PARAMETER);
    RET(0);
}
void I_kernel32_dll_GetCurrencyFormatEx(CPU *c) {
    set_last_error(ERROR_INVALID_PARAMETER);
    RET(0);
}
void I_kernel32_dll_GetDateFormatEx(CPU *c) {
    set_last_error(ERROR_INVALID_PARAMETER);
    RET(0);
}
void I_kernel32_dll_GetTimeFormatEx(CPU *c) {
    set_last_error(ERROR_INVALID_PARAMETER);
    RET(0);
}

// ---------------- system and process queries ----------------
void I_kernel32_dll_GetSystemInfo(CPU *c);
void I_kernel32_dll_GetNativeSystemInfo(CPU *c) {
    I_kernel32_dll_GetSystemInfo(c);
}
// no large pages
void I_kernel32_dll_GetLargePageMinimum(CPU *c) {
    RET(0);
}
// One NUMA node, one processor group
void I_kernel32_dll_GetNumaHighestNodeNumber(CPU *c) {
    if (A0)
        wr32(A0, 0);
    RET(1);
}
void I_kernel32_dll_GetNumaNodeProcessorMask(CPU *c) {
    if ((uint8_t)A0) {
        set_last_error(ERROR_INVALID_PARAMETER);
        RET(0);
        return;
    }
    wr64(A1, rt_cpu_mask());
    RET(1);
}
// GetNumaNodeProcessorMaskEx(node, GROUP_AFFINITY *): { KAFFINITY Mask; WORD Group; WORD Reserved[3]; }
#define GROUP_AFFINITY_SIZE 16
void I_kernel32_dll_GetNumaNodeProcessorMaskEx(CPU *c) {
    if ((uint16_t)A0) {
        set_last_error(ERROR_INVALID_PARAMETER);
        RET(0);
        return;
    }
    memset(PTR(A1), 0, GROUP_AFFINITY_SIZE);
    wr64(A1, rt_cpu_mask());
    RET(1);
}
void I_kernel32_dll_GetNumaProcessorNode(CPU *c) {
    wr8(A1, 0);
    RET(1);
}
void I_kernel32_dll_GetNumaProcessorNodeEx(CPU *c) {
    wr16(A1, 0);
    RET(1);
}
// GetThreadIdealProcessorEx(thread, PROCESSOR_NUMBER *): { Group, Number, Reserved }
#define PROCESSOR_NUMBER_SIZE 4
void I_kernel32_dll_GetThreadIdealProcessorEx(CPU *c) {
    if (A1)
        memset(PTR(A1), 0, PROCESSOR_NUMBER_SIZE);
    RET(1);
}
// GetSystemPowerStatus(SYSTEM_POWER_STATUS *, 12 bytes): on AC power, no battery information
#define POWER_STATUS_AC_LINE_STATUS 0
#define POWER_STATUS_BATTERY_FLAG 1
#define POWER_STATUS_BATTERY_LIFE_PERCENT 2
#define POWER_STATUS_SYSTEM_STATUS_FLAG 3
#define POWER_STATUS_BATTERY_LIFE_TIME 4
#define POWER_STATUS_BATTERY_FULL_LIFE_TIME 8
#define AC_LINE_ONLINE 1
#define BATTERY_FLAG_NO_SYSTEM_BATTERY 128
#define BATTERY_PERCENTAGE_UNKNOWN 255
#define BATTERY_LIFE_UNKNOWN 0xFFFFFFFFu
void I_kernel32_dll_GetSystemPowerStatus(CPU *c) {
    uint64_t status = A0;
    wr8(status + POWER_STATUS_AC_LINE_STATUS, AC_LINE_ONLINE);
    wr8(status + POWER_STATUS_BATTERY_FLAG, BATTERY_FLAG_NO_SYSTEM_BATTERY);
    wr8(status + POWER_STATUS_BATTERY_LIFE_PERCENT, BATTERY_PERCENTAGE_UNKNOWN);
    wr8(status + POWER_STATUS_SYSTEM_STATUS_FLAG, 0);
    wr32(status + POWER_STATUS_BATTERY_LIFE_TIME, BATTERY_LIFE_UNKNOWN);
    wr32(status + POWER_STATUS_BATTERY_FULL_LIFE_TIME, BATTERY_LIFE_UNKNOWN);
    RET(1);
}
// K32GetProcessMemoryInfo(process, PROCESS_MEMORY_COUNTERS[_EX] *, cb): the process's physical footprint
#define MEMORY_COUNTERS_CB 0
#define MEMORY_COUNTERS_PEAK_WORKING_SET_SIZE 8
#define MEMORY_COUNTERS_WORKING_SET_SIZE 16
#define MEMORY_COUNTERS_PAGEFILE_USAGE 56
#define MEMORY_COUNTERS_PEAK_PAGEFILE_USAGE 64
#define MEMORY_COUNTERS_PRIVATE_USAGE 72   // only in PROCESS_MEMORY_COUNTERS_EX
#define MEMORY_COUNTERS_SIZE 72
#define MEMORY_COUNTERS_EX_SIZE 80
void I_kernel32_dll_K32GetProcessMemoryInfo(CPU *c) {
    uint64_t counters = A1;
    uint32_t size = (uint32_t)A2;
    if (size < MEMORY_COUNTERS_SIZE) {
        set_last_error(ERROR_BAD_LENGTH);
        RET(0);
        return;
    }
    task_vm_info_data_t vm_info;
    mach_msg_type_number_t vm_info_count = TASK_VM_INFO_COUNT;
    uint64_t footprint = 0;
    uint64_t peak_footprint = 0;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm_info, &vm_info_count) == KERN_SUCCESS) {
        footprint = vm_info.phys_footprint;
        peak_footprint = (uint64_t)vm_info.ledger_phys_footprint_peak;
    }
    if (peak_footprint < footprint)
        peak_footprint = footprint;
    memset(PTR(counters), 0, size >= MEMORY_COUNTERS_EX_SIZE ? MEMORY_COUNTERS_EX_SIZE : MEMORY_COUNTERS_SIZE);
    wr32(counters + MEMORY_COUNTERS_CB,
         size >= MEMORY_COUNTERS_EX_SIZE ? MEMORY_COUNTERS_EX_SIZE : MEMORY_COUNTERS_SIZE);
    wr64(counters + MEMORY_COUNTERS_PEAK_WORKING_SET_SIZE, peak_footprint);
    wr64(counters + MEMORY_COUNTERS_WORKING_SET_SIZE, footprint);
    wr64(counters + MEMORY_COUNTERS_PAGEFILE_USAGE, footprint);
    wr64(counters + MEMORY_COUNTERS_PEAK_PAGEFILE_USAGE, peak_footprint);
    if (size >= MEMORY_COUNTERS_EX_SIZE)
        wr64(counters + MEMORY_COUNTERS_PRIVATE_USAGE, footprint);
    RET(1);
}
void I_kernel32_dll_GetProcessHandleCount(CPU *c) {
    if (A1)
        wr32(A1, 64);
    RET(1);
}
// GetExitCodeProcess(process, *code): this process is the only one there is
#define STILL_ACTIVE 259
void I_kernel32_dll_GetExitCodeProcess(CPU *c) {
    if (A1)
        wr32(A1, STILL_ACTIVE);
    RET(1);
}
void I_kernel32_dll_SetThreadErrorMode(CPU *c) {
    if (A1)
        wr32(A1, 0);
    RET(1);
}
void I_kernel32_dll_SetHandleInformation(CPU *c) {
    RET(1);
}
void I_kernel32_dll_VirtualUnlock(CPU *c) {
    RET(1);
}
// SetCriticalSectionSpinCount(section, count): the previous spin count
void I_kernel32_dll_SetCriticalSectionSpinCount(CPU *c) {
    RET(0);
}
void I_kernel32_dll_DebugBreak(CPU *c) {
    rt_log("[win32] DebugBreak (return 0x%llx)\n", (unsigned long long)rd64(c->rsp));
    rt_backtrace(c);
}
// RtlCaptureStackBackTrace(skip, capture, frames, *hash): no frames captured
void I_kernel32_dll_RtlCaptureStackBackTrace(CPU *c) {
    if (AN(4))
        wr32(AN(4), 0);
    RET(0);
}
// SetDllDirectoryW / GetDllDirectoryW: translated DLLs are found by the runtime, not by a search path
void I_kernel32_dll_SetDllDirectoryW(CPU *c) {
    RET(1);
}
void I_kernel32_dll_GetDllDirectoryW(CPU *c) {
    if (A1 && A0)
        wr16(A1, 0);
    RET(0);
}
// resources: the image's resource section is not served
void I_kernel32_dll_FindResourceW(CPU *c) {
    set_last_error(ERROR_RESOURCE_TYPE_NOT_FOUND);
    RET(0);
}
void I_kernel32_dll_LoadResource(CPU *c) {
    RET(0);
}
void I_kernel32_dll_LockResource(CPU *c) {
    RET(0);
}
void I_kernel32_dll_SizeofResource(CPU *c) {
    RET(0);
}
// process and thread snapshots: none (callers treat INVALID_HANDLE_VALUE as "no list")
void I_kernel32_dll_CreateToolhelp32Snapshot(CPU *c) {
    set_last_error(ERROR_ACCESS_DENIED);
    RET(INVALID_HANDLE);
}
void I_kernel32_dll_Process32FirstW(CPU *c) {
    set_last_error(ERROR_NO_MORE_FILES);
    RET(0);
}
void I_kernel32_dll_Process32NextW(CPU *c) {
    set_last_error(ERROR_NO_MORE_FILES);
    RET(0);
}
void I_kernel32_dll_Thread32First(CPU *c) {
    set_last_error(ERROR_NO_MORE_FILES);
    RET(0);
}
void I_kernel32_dll_Thread32Next(CPU *c) {
    set_last_error(ERROR_NO_MORE_FILES);
    RET(0);
}
// K32EnumProcessModules[Ex](process, modules, cb, *needed): the exe
#define MODULE_HANDLE_SIZE 8
void I_kernel32_dll_K32EnumProcessModules(CPU *c) {
    if ((uint32_t)A2 >= MODULE_HANDLE_SIZE)
        wr64(A1, gimage_base);
    if (A3)
        wr32(A3, MODULE_HANDLE_SIZE);
    RET(1);
}
void I_kernel32_dll_K32EnumProcessModulesEx(CPU *c) {
    I_kernel32_dll_K32EnumProcessModules(c);
}
// K32GetModuleFileNameExW(process, module, name, n) / QueryFullProcessImageNameW(process, flags, name, *n)
void I_kernel32_dll_GetModuleFileNameW(CPU *c);
void I_kernel32_dll_K32GetModuleFileNameExW(CPU *c) {
    c->rcx = A1;
    c->rdx = A2;
    c->r8 = A3;
    I_kernel32_dll_GetModuleFileNameW(c);
}
void I_kernel32_dll_QueryFullProcessImageNameW(CPU *c) {
    uint64_t size_pointer = A3;
    uint32_t capacity = rd32(size_pointer);
    c->rcx = 0;
    c->rdx = A2;
    c->r8 = capacity;
    I_kernel32_dll_GetModuleFileNameW(c);
    uint32_t length = (uint32_t)c->rax;
    if (!length || length >= capacity) {
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        RET(0);
        return;
    }
    wr32(size_pointer, length);
    RET(1);
}
// GetModuleHandleExA(flags, name or address, *module)
#define GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS 4
void I_kernel32_dll_GetModuleHandleExW(CPU *c);
void I_kernel32_dll_GetModuleHandleExA(CPU *c) {
    if ((A0 & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) || !A1) {
        I_kernel32_dll_GetModuleHandleExW(c);
        return;
    }
    uint16_t *wide_name = utf8_to_w16(PTR(A1));
    c->rdx = G(wide_name);
    I_kernel32_dll_GetModuleHandleExW(c);
    free(wide_name);
}

// ---------------- one-time initialization (the two-call form) ----------------
// INIT_ONCE as InitOnceExecuteOnce keeps it (handles.c): 0 not run, 1 running, 2 done. A context given to
// InitOnceComplete is kept in the upper bits (contexts are pointers aligned to 4, as Windows requires).
#define ONCE_NOT_RUN 0
#define ONCE_RUNNING 1
#define ONCE_DONE 2
#define ONCE_STATE_MASK 3ull
#define INIT_ONCE_CHECK_ONLY 1
#define INIT_ONCE_INIT_FAILED 4
static pthread_mutex_t once_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t once_changed = PTHREAD_COND_INITIALIZER;
// InitOnceBeginInitialize(once, flags, *pending, *context)
void I_kernel32_dll_InitOnceBeginInitialize(CPU *c) {
    uint64_t *once = PTR(A0);
    uint32_t flags = (uint32_t)A1;
    uint64_t pending = A2;
    uint64_t context = A3;
    for (;;) {
        uint64_t value = __atomic_load_n(once, __ATOMIC_ACQUIRE);
        if ((value & ONCE_STATE_MASK) == ONCE_DONE) {
            wr32(pending, 0);
            if (context)
                wr64(context, value & ~ONCE_STATE_MASK);
            RET(1);
            return;
        }
        if (flags & INIT_ONCE_CHECK_ONLY) {   // not initialized yet
            set_last_error(ERROR_INVALID_FUNCTION);
            RET(0);
            return;
        }
        if (value == ONCE_NOT_RUN) {
            uint64_t expected = ONCE_NOT_RUN;
            if (__atomic_compare_exchange_n(once, &expected, ONCE_RUNNING, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                wr32(pending, 1);
                RET(1);
                return;
            }
            continue;
        }
        pthread_mutex_lock(&once_mutex);
        while (__atomic_load_n(once, __ATOMIC_ACQUIRE) == ONCE_RUNNING) {
            struct timespec poll_interval = { 0, 2000000 };   // (InitOnceExecuteOnce signals its own condition: poll)
            pthread_cond_timedwait_relative_np(&once_changed, &once_mutex, &poll_interval);
        }
        pthread_mutex_unlock(&once_mutex);
    }
}
// InitOnceComplete(once, flags, context): INIT_ONCE_INIT_FAILED puts it back to "not run"
void I_kernel32_dll_InitOnceComplete(CPU *c) {
    uint64_t *once = PTR(A0);
    pthread_mutex_lock(&once_mutex);
    __atomic_store_n(once,
                     ((uint32_t)A1 & INIT_ONCE_INIT_FAILED) ? ONCE_NOT_RUN : ((A2 & ~ONCE_STATE_MASK) | ONCE_DONE),
                     __ATOMIC_RELEASE);
    pthread_cond_broadcast(&once_changed);
    pthread_mutex_unlock(&once_mutex);
    RET(1);
}

// ---------------- consoles: there is none ----------------
void I_kernel32_dll_GetConsoleWindow(CPU *c) {
    RET(0);
}
void I_kernel32_dll_AttachConsole(CPU *c) {
    set_last_error(ERROR_INVALID_HANDLE);
    RET(0);
}
void I_kernel32_dll_FreeConsole(CPU *c) {
    RET(1);
}
void I_kernel32_dll_SetConsoleCtrlHandler(CPU *c) {
    RET(1);
}
void I_kernel32_dll_SetConsoleMode(CPU *c) {
    set_last_error(ERROR_INVALID_HANDLE);
    RET(0);
}
void I_kernel32_dll_SetConsoleTextAttribute(CPU *c) {
    set_last_error(ERROR_INVALID_HANDLE);
    RET(0);
}
void I_kernel32_dll_SetConsoleTitleA(CPU *c) {
    RET(1);
}
void I_kernel32_dll_SetConsoleTitleW(CPU *c) {
    RET(1);
}
void I_kernel32_dll_SetConsoleWindowInfo(CPU *c) {
    set_last_error(ERROR_INVALID_HANDLE);
    RET(0);
}
void I_kernel32_dll_ReadConsoleA(CPU *c) {
    set_last_error(ERROR_INVALID_HANDLE);
    RET(0);
}
void I_kernel32_dll_WriteConsoleA(CPU *c) {
    if (A1 && (uint32_t)A2)
        fwrite(PTR(A1), 1, (uint32_t)A2, stderr);
    if (A3)
        wr32(A3, (uint32_t)A2);
    RET(1);
}

// ---------------- files ----------------
// GetDiskFreeSpaceExW(dir, *availToCaller, *total, *totalFree)
void I_kernel32_dll_GetDiskFreeSpaceExA(CPU *c);
void I_kernel32_dll_GetDiskFreeSpaceExW(CPU *c) {
    char *directory = A0 ? w16_to_utf8(PTR(A0)) : NULL;
    c->rcx = G(directory);
    I_kernel32_dll_GetDiskFreeSpaceExA(c);
    free(directory);
}
// GetDiskFreeSpaceW(root, *sectorsPerCluster, *bytesPerSector, *freeClusters, *totalClusters): a game can size its
// unbuffered reads by the sector size it reports
void I_kernel32_dll_GetDiskFreeSpaceA(CPU *c);
void I_kernel32_dll_GetDiskFreeSpaceW(CPU *c) {
    char *root = A0 ? w16_to_utf8(PTR(A0)) : NULL;
    c->rcx = G(root);
    I_kernel32_dll_GetDiskFreeSpaceA(c);
    free(root);
}
// GetLongPathNameW(short, long, n): there are no short names, so the path is its own long form (it has to exist)
void I_kernel32_dll_GetLongPathNameW(CPU *c) {
    char *path = w16_to_utf8(PTR(A0));
    char *host_path = rt_host_path(path);
    struct stat file_info;
    if (!host_path || stat(host_path, &file_info)) {
        free(host_path);
        free(path);
        set_last_error(ERROR_FILE_NOT_FOUND);
        RET(0);
        return;
    }
    uint32_t length = put_text(A1, (uint32_t)A2, path, 1);
    free(host_path);
    free(path);
    RET(length);
}
// SetFileTime(file, *creation, *access, *write): the write time is the one a host file keeps
void I_kernel32_dll_SetFileTime(CPU *c) {
    HObj *file = h_get(A0);
    if (!file || file->type != HT_FILE) {
        set_last_error(ERROR_INVALID_HANDLE);
        RET(0);
        return;
    }
    if (A3) {
        uint64_t write_time = rd64(A3);
        int64_t unix_microseconds =
            (int64_t)(write_time / FILETIME_TICKS_PER_MICROSECOND) - MICROSECONDS_FROM_1601_TO_1970;
        struct timeval access_and_write[2] = {
            { unix_microseconds / MICROSECONDS_PER_SECOND, (int)(unix_microseconds % MICROSECONDS_PER_SECOND) },
            { unix_microseconds / MICROSECONDS_PER_SECOND, (int)(unix_microseconds % MICROSECONDS_PER_SECOND) }
        };
        futimes(file->fd, access_and_write);
    }
    RET(1);
}
// FormatMessageW(flags, source, id, lang, buffer, size, args): FormatMessageA's text in UTF-16
#define FORMAT_MESSAGE_ALLOCATE_BUFFER 0x100
#define FORMAT_MESSAGE_FROM_STRING 0x400
#define FORMAT_MESSAGE_FROM_HMODULE 0x800
void I_kernel32_dll_FormatMessageW(CPU *c) {
    uint32_t flags = (uint32_t)A0;
    uint32_t id = (uint32_t)A2;
    uint32_t size = (uint32_t)AN(5);
    uint64_t buffer = AN(4);
    char text[96];
    if (flags & (FORMAT_MESSAGE_FROM_HMODULE | FORMAT_MESSAGE_FROM_STRING)) {   // not served
        set_last_error(ERROR_MR_MID_NOT_FOUND);
        RET(0);
        return;
    }
    snprintf(text, sizeof text, id == 0 ? "The operation completed successfully.\r\n" : "Error %u.\r\n", id);
    uint16_t *wide_text = utf8_to_w16(text);
    size_t length = w16len(wide_text);
    if (flags & FORMAT_MESSAGE_ALLOCATE_BUFFER) {   // a LocalAlloc'd buffer through buffer
        extern void *rt_heap_alloc(size_t size, int zero);
        uint16_t *allocated = rt_heap_alloc((length + 1 > size ? length + 1 : size) * 2, 0);
        if (!allocated) {
            free(wide_text);
            set_last_error(ERROR_NOT_ENOUGH_MEMORY);
            RET(0);
            return;
        }
        memcpy(allocated, wide_text, (length + 1) * 2);
        wr64(buffer, G(allocated));
    } else {
        if (!buffer || size <= length) {
            free(wide_text);
            set_last_error(ERROR_INSUFFICIENT_BUFFER);
            RET(0);
            return;
        }
        memcpy(PTR(buffer), wide_text, (length + 1) * 2);
    }
    free(wide_text);
    RET(length);
}

// ---------------- C runtime ----------------
CRT(conio, _cputs) {
    if (A0)
        fputs(PTR(A0), stderr);
    RET(0);
}
CRT(heap, _get_heap_handle) {
    extern uint64_t g_process_heap;
    RET(g_process_heap);
}
#define CRT_HEAPOK -2
CRT(heap, _heapchk) {
    RET(CRT_HEAPOK);
}
CRT(string, iswxdigit) {
    RET(iswxdigit((wint_t)(uint16_t)A0) != 0);
}
// signal(sig, handler): the handlers are remembered, never called (faults are the runtime's to report); SIG_DFL back
CRT(runtime, signal) {
    RET(0);
}
// the Windows C runtime's numbers, which are not the host's
#define CRT_SIGABRT 22
#define CRT_EINVAL 22
CRT(runtime, raise) {
    rt_log("[crt] raise(%d) (return 0x%llx)\n", (int)A0, (unsigned long long)rd64(c->rsp));
    rt_backtrace(c);
    if ((int)A0 == CRT_SIGABRT)
        abort();
    RET(0);
}
// strerror_s(buf, n, errnum)
CRT(runtime, strerror_s) {
    if (!A0 || !A1) {
        RET(CRT_EINVAL);
        return;
    }
    snprintf(PTR(A0), (size_t)A1, "%s", strerror((int)A2));
    RET(0);
}
// _beginthreadex(security, stack, start, arg, flags, *tid): CreateThread with a 32-bit thread function result
void I_kernel32_dll_CreateThread(CPU *c);
CRT(runtime, _beginthreadex) {
    I_kernel32_dll_CreateThread(c);
}
void I_kernel32_dll_ExitThread(CPU *c);
CRT(runtime, _endthreadex) {
    I_kernel32_dll_ExitThread(c);
}

// ---------------- dbghelp (the rest is in system.c): the image's headers; no symbols ----------------
// ImageNtHeader(base): the PE header of a mapped image (the loader keeps the first page of each image)
#define IMAGE_DOS_SIGNATURE 0x5A4D   // "MZ"
#define DOS_HEADER_LFANEW 0x3c   // e_lfanew: the offset of the PE header
void I_dbghelp_dll_ImageNtHeader(CPU *c) {
    uint64_t image = A0;
    if (!image || rd16(image) != IMAGE_DOS_SIGNATURE) {
        set_last_error(ERROR_BAD_EXE_FORMAT);
        RET(0);
        return;
    }
    RET(image + rd32(image + DOS_HEADER_LFANEW));
}
void I_dbghelp_dll_SymInitializeW(CPU *c) {
    RET(1);
}
void I_dbghelp_dll_SymSetSearchPathW(CPU *c) {
    RET(1);
}
void I_dbghelp_dll_SymLoadModuleExW(CPU *c) {
    set_last_error(ERROR_SUCCESS);
    RET(0);
}
void I_dbghelp_dll_SymUnloadModule64(CPU *c) {
    RET(1);
}
void I_dbghelp_dll_SymGetModuleInfoW64(CPU *c) {
    set_last_error(ERROR_MOD_NOT_FOUND);
    RET(0);
}

// ---------------- advapi32: security descriptors are accepted and ignored ----------------
#define SECURITY_DESCRIPTOR_SIZE 40
void I_advapi32_dll_InitializeSecurityDescriptor(CPU *c) {
    if (A0)
        memset(PTR(A0), 0, SECURITY_DESCRIPTOR_SIZE);
    RET(1);
}
void I_advapi32_dll_SetSecurityDescriptorDacl(CPU *c) {
    RET(1);
}

// ---------------- C runtime: wide-string conversions ----------------
// The number at the start of a UTF-16 string, parsed by the host's strto* on a narrow copy (digits, signs and
// exponents are ASCII; anything else ends the number). *endp gets the wide position where parsing stopped.
static size_t narrow_number(uint64_t wide_text, char *narrow, size_t capacity) {
    size_t length = 0;
    for (; length < capacity - 1; length++) {
        uint16_t unit = rd16(wide_text + 2 * length);
        if (!unit)
            break;
        narrow[length] = unit < 128 ? (char)unit : '\x01';
    }
    narrow[length] = 0;
    return length;
}
CRT(convert, wcstod) {
    char text[512];
    char *end;
    narrow_number(A0, text, sizeof text);
    double value = strtod(text, &end);
    if (A1)
        wr64(A1, A0 + 2 * (uint64_t)(end - text));
    RETD(value);
}
#define WINDOWS_ULONG_MAX 0xFFFFFFFFull   // unsigned long is 32 bits on Windows
CRT(convert, wcstoul) {
    char text[512];
    char *end;
    narrow_number(A0, text, sizeof text);
    errno = 0;
    unsigned long long value = strtoull(text, &end, (int)A2);
    if (A1)
        wr64(A1, A0 + 2 * (uint64_t)(end - text));
    const char *first_character = text;
    while (isspace((unsigned char)*first_character))
        first_character++;
    if (errno == ERANGE || (*first_character != '-' && value > WINDOWS_ULONG_MAX))
        value = WINDOWS_ULONG_MAX;
    RET((uint32_t)value);
}
CRT(convert, _wcstoi64) {
    char text[512];
    char *end;
    narrow_number(A0, text, sizeof text);
    long long value = strtoll(text, &end, (int)A2);
    if (A1)
        wr64(A1, A0 + 2 * (uint64_t)(end - text));
    RET((uint64_t)value);
}
CRT(convert, _wcstoui64) {
    char text[512];
    char *end;
    narrow_number(A0, text, sizeof text);
    unsigned long long value = strtoull(text, &end, (int)A2);
    if (A1)
        wr64(A1, A0 + 2 * (uint64_t)(end - text));
    RET(value);
}
CRT(convert, _wtoi64) {
    char text[512];
    narrow_number(A0, text, sizeof text);
    RET((uint64_t)strtoll(text, NULL, 10));
}

// ---------------- C runtime: time zone, math, misc ----------------
// __tzname(): char *[2] (standard and daylight names); __timezone(): long * (seconds west of UTC); _tzset()
#define SECONDS_PER_HOUR 3600
static char tz_standard_name[32] = "UTC", tz_daylight_name[32] = "UTC";
static uint64_t tz_names[2];
static int32_t tz_seconds_west;
static void tz_load(void) {
    time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    tzset();
    if (tzname[0])
        snprintf(tz_standard_name, sizeof tz_standard_name, "%s", tzname[0]);
    if (tzname[1])
        snprintf(tz_daylight_name, sizeof tz_daylight_name, "%s", tzname[1]);
    tz_names[0] = G(tz_standard_name);
    tz_names[1] = G(tz_daylight_name);
    tz_seconds_west = (int32_t)(-local.tm_gmtoff + (local.tm_isdst > 0 ? SECONDS_PER_HOUR : 0));
}
CRT(time, _tzset) {
    tz_load();
}
CRT(time, __tzname) {
    if (!tz_names[0])
        tz_load();
    RET(G(tz_names));
}
CRT(time, __timezone) {
    if (!tz_names[0])
        tz_load();
    RET(G(&tz_seconds_west));
}
#include <math.h>
CRT(math, copysignf) {
    RETF(copysignf(AF(0), AF(1)));
}
CRT(math, logbf) {
    RETF(logbf(AF(0)));
}
CRT(math, modff) {
    float integer_part;
    float fraction = modff(AF(0), &integer_part);
    wr32(A1, *(uint32_t *)&integer_part);
    RETF(fraction);
}
CRT(math, nextafterf) {
    RETF(nextafterf(AF(0), AF(1)));
}
// div(numer, denom): div_t { quot, rem } fits a register, returned in rax
CRT(utility, div) {
    int32_t numerator = (int32_t)A0;
    int32_t denominator = (int32_t)A1;
    RET(denominator ? ((uint64_t)(uint32_t)(numerator % denominator) << 32) | (uint32_t)(numerator / denominator) : 0);
}
// _mbspbrk(str, set): single-byte code page
CRT(multibyte, _mbspbrk) {
    char *found = strpbrk(PTR(A0), PTR(A1));
    RET(G(found));
}

// ---------------- advapi32: tokens and privileges (none to adjust), registry writes, the event log ----------------
void I_advapi32_dll_OpenProcessToken(CPU *c) {
    set_last_error(ERROR_ACCESS_DENIED);
    RET(0);
}
void I_advapi32_dll_LookupPrivilegeValueW(CPU *c) {
    set_last_error(ERROR_NO_SUCH_PRIVILEGE);
    RET(0);
}
void I_advapi32_dll_AdjustTokenPrivileges(CPU *c) {
    set_last_error(ERROR_INVALID_HANDLE);
    RET(0);
}
void I_advapi32_dll_AllocateLocallyUniqueId(CPU *c) {
    static _Atomic uint64_t next_id = 0x1000;
    wr64(A0, next_id++);
    RET(1);
}
// there is no registry to write
void I_advapi32_dll_RegCreateKeyExW(CPU *c) {
    RET(ERROR_ACCESS_DENIED);
}
void I_advapi32_dll_RegSetValueExW(CPU *c) {
    RET(ERROR_ACCESS_DENIED);
}
void I_advapi32_dll_RegisterEventSourceW(CPU *c) {
    RET(0);
}
void I_advapi32_dll_DeregisterEventSource(CPU *c) {
    RET(1);
}
void I_advapi32_dll_ReportEventW(CPU *c) {
    RET(0);
}

// ---------------- version.dll: files carry no version resources here ----------------
void I_version_dll_GetFileVersionInfoSizeW(CPU *c) {
    if (A1)
        wr32(A1, 0);
    set_last_error(ERROR_RESOURCE_TYPE_NOT_FOUND);
    RET(0);
}
void I_version_dll_GetFileVersionInfoW(CPU *c) {
    set_last_error(ERROR_RESOURCE_TYPE_NOT_FOUND);
    RET(0);
}
void I_version_dll_VerQueryValueW(CPU *c) {
    RET(0);
}

// ---------------- graphics entry points of the Windows RHIs: no Direct3D here ----------------
// A game whose renderer is replaced never needs them; code that probes them (adapter lists for crash reports and
// hardware surveys, a fallback RHI's "is it supported") is told there is no device.
// Weak: a build with D3D11_BACKEND = dxmt has Direct3D 11, and optional/d3d11_dxmt.c defines these in their place.
#define UNLESS_DXMT __attribute__((weak))
UNLESS_DXMT void I_dxgi_dll_CreateDXGIFactory(CPU *c) {
    if (A1)
        wr64(A1, 0);
    RET(E_FAIL);
}
UNLESS_DXMT void I_dxgi_dll_CreateDXGIFactory1(CPU *c) {
    if (A1)
        wr64(A1, 0);
    RET(E_FAIL);
}
UNLESS_DXMT void I_d3d11_dll_D3D11CreateDevice(CPU *c) {
    RET(E_FAIL);
}
void I_d3d9_dll_D3DPERF_BeginEvent(CPU *c) {
    RET(0);
}
void I_d3d9_dll_D3DPERF_EndEvent(CPU *c) {
    RET(0);
}

// ---------------- dwmapi / uxtheme / UI Automation / IME: no compositor API, no themes, no assistive clients ----------------
void I_dwmapi_dll_DwmFlush(CPU *c) {
    RET(0);
}
void I_dwmapi_dll_DwmIsCompositionEnabled(CPU *c) {
    if (A0)
        wr32(A0, 1);
    RET(0);
}
void I_dwmapi_dll_DwmSetWindowAttribute(CPU *c) {
    RET(0);
}
void I_dwmapi_dll_DwmGetCompositionTimingInfo(CPU *c) {
    RET(E_FAIL);
}
void I_uxtheme_dll_SetWindowTheme(CPU *c) {
    RET(0);
}
void I_uiautomationcore_dll_UiaClientsAreListening(CPU *c) {
    RET(0);
}
void I_uiautomationcore_dll_UiaHostProviderFromHwnd(CPU *c) {
    if (A1)
        wr64(A1, 0);
    RET(E_FAIL);
}
void I_uiautomationcore_dll_UiaRaiseAutomationEvent(CPU *c) {
    RET(0);
}
void I_uiautomationcore_dll_UiaRaiseAutomationPropertyChangedEvent(CPU *c) {
    RET(0);
}
void I_uiautomationcore_dll_UiaReturnRawElementProvider(CPU *c) {
    RET(0);
}
void I_imm32_dll_ImmGetContext(CPU *c) {
    RET(0);
}
void I_imm32_dll_ImmReleaseContext(CPU *c) {
    RET(1);
}
void I_imm32_dll_ImmCreateContext(CPU *c) {
    RET(0);
}
void I_imm32_dll_ImmDestroyContext(CPU *c) {
    RET(1);
}
void I_imm32_dll_ImmAssociateContext(CPU *c) {
    RET(0);
}
void I_imm32_dll_ImmGetCompositionStringW(CPU *c) {
    RET(0);
}
void I_imm32_dll_ImmGetDescriptionW(CPU *c) {
    RET(0);
}
void I_imm32_dll_ImmGetIMEFileNameW(CPU *c) {
    RET(0);
}
void I_imm32_dll_ImmGetProperty(CPU *c) {
    RET(0);
}
void I_imm32_dll_ImmNotifyIME(CPU *c) {
    RET(0);
}
void I_imm32_dll_ImmSetCandidateWindow(CPU *c) {
    RET(0);
}
void I_imm32_dll_ImmSetCompositionWindow(CPU *c) {
    RET(0);
}

// ---------------- device enumeration (SetupAPI, the configuration manager, HID): no devices ----------------
// Games look here for controllers they talk to directly (DualSense features over HID). Controllers come through
// XInput (gamepad.m); an empty device list sends such code down its "not connected" path.
// The monitor class ({4d36e96e-e325-11ce-bfc1-08002be10318}) has one device, the monitor EnumDisplayDevicesW names
// (MONITOR\APP0000\...), with an EDID in its registry key that gives the screen's size. Unreal reads a monitor's native
// size this way (SetupDiGetClassDevsEx, SetupDiEnumDeviceInfo, CM_Get_Device_ID, SetupDiOpenDevRegKey, RegEnumValue
// "EDID") and leaves a monitor it finds no EDID for out of its list. Every other class has no devices.
#include "host/display.h"
// the handles of the monitor's device set, registry key and device instance
#define MONITOR_DEVICE_SET 0x5345545550000001ull
#define MONITOR_REGISTRY_KEY 0x5345545550000002ull
#define MONITOR_DEVICE_INSTANCE 0x4D4F4E31u
#define CR_NO_SUCH_DEVNODE 13u
#define REG_BINARY 3
// an ASCII string as UTF-16 into a guest buffer of capacity characters
static void put_monitor_text(uint64_t address, const char *text, uint32_t capacity) {
    uint32_t i = 0;
    for (; text[i] && i + 1 < capacity; i++)
        wr16(address + 2 * i, (uint8_t)text[i]);
    wr16(address + 2 * i, 0);
}
void I_setupapi_dll_SetupDiGetClassDevsExW(CPU *c) {
    static const uint8_t monitor_class_guid[16] = { 0x6e, 0xe9, 0x36, 0x4d, 0x25, 0xe3, 0xce, 0x11,
                                                    0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 };
    if (A0 && !memcmp(PTR(A0), monitor_class_guid, 16)) {
        RET(MONITOR_DEVICE_SET);
        return;
    }
    set_last_error(ERROR_INVALID_DATA);
    RET(INVALID_HANDLE);
}
// SetupDiEnumDeviceInfo(set, index, SP_DEVINFO_DATA*): cbSize +0, ClassGuid +4, DevInst +20, Reserved +24
#define DEVINFO_DATA_DEV_INST 20
void I_setupapi_dll_SetupDiEnumDeviceInfo(CPU *c) {
    if (A0 != MONITOR_DEVICE_SET || (uint32_t)A1 != 0 || !A2) {
        set_last_error(ERROR_NO_MORE_ITEMS);
        RET(0);
        return;
    }
    wr32(A2 + DEVINFO_DATA_DEV_INST, MONITOR_DEVICE_INSTANCE);
    RET(1);
}
void I_setupapi_dll_SetupDiOpenDevRegKey(CPU *c) {
    if (A0 == MONITOR_DEVICE_SET) {
        RET(MONITOR_REGISTRY_KEY);
        return;
    }
    set_last_error(ERROR_INVALID_HANDLE);
    RET(INVALID_HANDLE);
}
// CM_Get_Device_IDW(devinst, buffer, length in characters, flags)
void I_setupapi_dll_CM_Get_Device_IDW(CPU *c) {
    if ((uint32_t)A0 != MONITOR_DEVICE_INSTANCE || !A1) {
        RET(CR_NO_SUCH_DEVNODE);
        return;
    }
    put_monitor_text(A1, "DISPLAY\\APP0000\\4&0&0&UID0", (uint32_t)A2);
    RET(0);
}
// The EDID block: the screen's size in centimetres, and the first detailed timing descriptor, whose active pixel
// counts are 12 bits each (the low 8 bits in one byte, the high 4 in the upper half of another).
#define EDID_SIZE 128
#define EDID_WIDTH_CM 21
#define EDID_HEIGHT_CM 22
#define EDID_DETAILED_TIMING 54
#define TIMING_HORIZONTAL_ACTIVE_LOW 2
#define TIMING_HORIZONTAL_ACTIVE_HIGH 4
#define TIMING_VERTICAL_ACTIVE_LOW 5
#define TIMING_VERTICAL_ACTIVE_HIGH 7
#define EDID_MAX_ACTIVE_PIXELS 4095
// RegEnumValueW(key, index, name, &name length, reserved, &type, data, &data size): the monitor's key has "EDID"
void I_advapi32_dll_RegEnumValueW(CPU *c) {
    uint64_t name = A2;
    uint64_t name_length_pointer = A3;
    uint64_t type_pointer = AN(5);
    uint64_t data = AN(6);
    uint64_t data_size_pointer = AN(7);
    if (A0 != MONITOR_REGISTRY_KEY || (uint32_t)A1 != 0 || !name || !name_length_pointer ||
        rd32(name_length_pointer) < 5) {
        RET(ERROR_NO_MORE_ITEMS);
        return;
    }
    uint8_t edid[EDID_SIZE] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
    uint32_t pixel_width = 1920;
    uint32_t pixel_height = 1080;
    double point_width;
    double point_height;
    host_main_display_points(&point_width, &point_height);
    double pixels_per_point = host_main_display_pixels_per_point();
    if (point_width > 0 && point_height > 0 && pixels_per_point > 0) {
        pixel_width = (uint32_t)(point_width * pixels_per_point + 0.5);
        pixel_height = (uint32_t)(point_height * pixels_per_point + 0.5);
    }
    if (pixel_width > EDID_MAX_ACTIVE_PIXELS)
        pixel_width = EDID_MAX_ACTIVE_PIXELS;
    if (pixel_height > EDID_MAX_ACTIVE_PIXELS)
        pixel_height = EDID_MAX_ACTIVE_PIXELS;
    double mm_width;
    double mm_height;
    host_main_display_millimetres(&mm_width, &mm_height);
    edid[EDID_WIDTH_CM] = (uint8_t)(mm_width / 10 > 255 ? 255 : mm_width / 10);
    edid[EDID_HEIGHT_CM] = (uint8_t)(mm_height / 10 > 255 ? 255 : mm_height / 10);
    edid[EDID_DETAILED_TIMING + TIMING_HORIZONTAL_ACTIVE_LOW] = (uint8_t)pixel_width;
    edid[EDID_DETAILED_TIMING + TIMING_HORIZONTAL_ACTIVE_HIGH] = (uint8_t)(pixel_width >> 8 << 4);
    edid[EDID_DETAILED_TIMING + TIMING_VERTICAL_ACTIVE_LOW] = (uint8_t)pixel_height;
    edid[EDID_DETAILED_TIMING + TIMING_VERTICAL_ACTIVE_HIGH] = (uint8_t)(pixel_height >> 8 << 4);
    put_monitor_text(name, "EDID", 5);
    wr32(name_length_pointer, 4);
    if (type_pointer)
        wr32(type_pointer, REG_BINARY);
    if (data_size_pointer) {
        uint32_t data_capacity = rd32(data_size_pointer);
        wr32(data_size_pointer, sizeof edid);
        if (data && data_capacity < sizeof edid) {
            RET(ERROR_MORE_DATA);
            return;
        }
    }
    if (data)
        memcpy(PTR(data), edid, sizeof edid);
    RET(0);
}
void I_setupapi_dll_SetupDiGetClassDevsW(CPU *c) {
    set_last_error(ERROR_INVALID_DATA);
    RET(INVALID_HANDLE);
}
void I_setupapi_dll_SetupDiGetClassDevsA(CPU *c) {
    set_last_error(ERROR_INVALID_DATA);
    RET(INVALID_HANDLE);
}
void I_setupapi_dll_SetupDiEnumDeviceInterfaces(CPU *c) {
    set_last_error(ERROR_NO_MORE_ITEMS);
    RET(0);
}
void I_setupapi_dll_SetupDiGetDeviceInterfaceDetailW(CPU *c) {
    set_last_error(ERROR_INVALID_HANDLE);
    RET(0);
}
void I_setupapi_dll_SetupDiGetDevicePropertyW(CPU *c) {
    set_last_error(ERROR_INVALID_HANDLE);
    RET(0);
}
void I_setupapi_dll_SetupDiGetDeviceRegistryPropertyW(CPU *c) {
    set_last_error(ERROR_INVALID_HANDLE);
    RET(0);
}
void I_setupapi_dll_SetupDiDestroyDeviceInfoList(CPU *c) {
    RET(1);
}
void I_setupapi_dll_SetupGetInfDriverStoreLocationW(CPU *c) {
    set_last_error(ERROR_FILE_NOT_FOUND);
    RET(0);
}
void I_setupapi_dll_CM_Locate_DevNodeW(CPU *c) {
    RET(CR_NO_SUCH_DEVNODE);
}
// CM_Get_Device_ID_List_SizeW(*length, filter, flags): an empty list: its terminator
void I_setupapi_dll_CM_Get_Device_ID_List_SizeW(CPU *c) {
    if (A0)
        wr32(A0, 1);
    RET(0);
}
void I_setupapi_dll_CM_Get_Device_ID_ListW(CPU *c) {
    if (A1 && (uint32_t)A2)
        wr16(A1, 0);
    RET(0);
}
void I_cfgmgr32_dll_CM_Get_DevNode_PropertyW(CPU *c) {
    RET(CR_NO_SUCH_DEVNODE);
}
void I_cfgmgr32_dll_CM_MapCrToWin32Err(CPU *c) {
    RET((uint32_t)A0 ? (uint32_t)A1 : 0);
}
void I_hid_dll_HidD_GetHidGuid(CPU *c) {   // {4D1E55B2-F16F-11CF-88CB-001111000030}
    static const uint8_t hid_guid[16] = { 0xB2, 0x55, 0x1E, 0x4D, 0x6F, 0xF1, 0xCF, 0x11,
                                          0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30 };
    memcpy(PTR(A0), hid_guid, 16);
}
void I_hid_dll_HidD_GetAttributes(CPU *c) {
    RET(0);
}
void I_hid_dll_HidD_GetPreparsedData(CPU *c) {
    RET(0);
}
void I_hid_dll_HidD_FreePreparsedData(CPU *c) {
    RET(1);
}
void I_hid_dll_HidD_GetFeature(CPU *c) {
    RET(0);
}
void I_hid_dll_HidD_SetFeature(CPU *c) {
    RET(0);
}
void I_hid_dll_HidD_GetManufacturerString(CPU *c) {
    RET(0);
}
void I_hid_dll_HidD_GetProductString(CPU *c) {
    RET(0);
}
void I_hid_dll_HidD_GetSerialNumberString(CPU *c) {
    RET(0);
}
#define HIDP_STATUS_INVALID_PREPARSED_DATA 0xC0110001u
void I_hid_dll_HidP_GetCaps(CPU *c) {
    RET(HIDP_STATUS_INVALID_PREPARSED_DATA);
}
void I_hid_dll_HidP_GetValueCaps(CPU *c) {
    RET(HIDP_STATUS_INVALID_PREPARSED_DATA);
}

// ---------------- DirectSound (ordinals): no DirectSound devices; audio goes through XAudio2 / WASAPI ----------------
#define DSERR_NODRIVER 0x88780078u
void I_dsound_dll__1(CPU *c) {   // DirectSoundCreate
    if (A1)
        wr64(A1, 0);
    RET(DSERR_NODRIVER);
}
void I_dsound_dll__3(CPU *c) {   // DirectSoundEnumerateW: no devices reported
    RET(0);
}
void I_dsound_dll__6(CPU *c) {   // DirectSoundCaptureCreate
    if (A1)
        wr64(A1, 0);
    RET(DSERR_NODRIVER);
}
void I_dsound_dll__8(CPU *c) {   // DirectSoundCaptureEnumerateW
    RET(0);
}
void I_dsound_dll__11(CPU *c) {   // DirectSoundCreate8
    if (A1)
        wr64(A1, 0);
    RET(DSERR_NODRIVER);
}
void I_dsound_dll__12(CPU *c) {   // DirectSoundCaptureCreate8
    if (A1)
        wr64(A1, 0);
    RET(DSERR_NODRIVER);
}

// ---------------- network bits ----------------
#define WINHTTP_PROXY_INFO_SIZE 24
#define WINHTTP_CURRENT_USER_IE_PROXY_CONFIG_SIZE 32
void I_winhttp_dll_WinHttpGetDefaultProxyConfiguration(CPU *c) {   // no proxy
    if (A0)
        memset(PTR(A0), 0, WINHTTP_PROXY_INFO_SIZE);
    RET(1);
}
void I_winhttp_dll_WinHttpGetIEProxyConfigForCurrentUser(CPU *c) {
    if (A0)
        memset(PTR(A0), 0, WINHTTP_CURRENT_USER_IE_PROXY_CONFIG_SIZE);
    RET(1);
}
void I_iphlpapi_dll_IcmpCreateFile(CPU *c) {
    set_last_error(ERROR_NOT_SUPPORTED);
    RET(INVALID_HANDLE);
}
void I_iphlpapi_dll_IcmpCloseHandle(CPU *c) {
    RET(1);
}
void I_iphlpapi_dll_IcmpSendEcho(CPU *c) {
    set_last_error(ERROR_NOT_SUPPORTED);
    RET(0);
}
// nothing here is Authenticode-signed
void I_wintrust_dll_WinVerifyTrust(CPU *c) {
    RET(TRUST_E_NOSIGNATURE);
}

// ---------------- msvcp140 ----------------
void I_msvcp140_dll__Thrd_hardware_concurrency(CPU *c) {
    RET(rt_ncpu());
}

// ---------------- calling another shim with stack arguments ----------------
// Shims read arguments 4 and up from the guest stack (AN). To forward to one with different stack arguments, a frame
// is built below the caller's: [return address][32 bytes of shadow space][arguments 4..].
static void call_shim(CPU *c, void (*shim)(CPU *), uint64_t arg0, uint64_t arg1, uint64_t arg2, uint64_t arg3,
                      int stack_argument_count, const uint64_t *stack_arguments) {
    uint64_t caller_rsp = c->rsp;
    c->rsp = (caller_rsp - 8 * (uint64_t)(6 + stack_argument_count)) & ~15ull;
    c->rsp -= 8;
    wr64(c->rsp, rd64(caller_rsp));
    for (int i = 0; i < stack_argument_count; i++)
        wr64(c->rsp + 8 + 8 * (uint64_t)(4 + i), stack_arguments[i]);
    c->rcx = arg0;
    c->rdx = arg1;
    c->r8 = arg2;
    c->r9 = arg3;
    shim(c);
    c->rsp = caller_rsp;
}

// ---------------- kernel32: more files ----------------
// CreateFile2(name, access, share, disposition, CREATEFILE2_EXTENDED_PARAMETERS *): CreateFileW with the attributes
// and flags from the parameter block { dwSize, dwFileAttributes, dwFileFlags, dwSecurityQosFlags, lpSecurityAttributes,
// hTemplateFile }
#define CREATEFILE2_FILE_ATTRIBUTES 4
#define CREATEFILE2_FILE_FLAGS 8
#define FILE_ATTRIBUTE_NORMAL 0x80
void I_kernel32_dll_CreateFileW(CPU *c);
void I_kernel32_dll_CreateFile2(CPU *c) {
    uint64_t parameters = AN(4);
    // CreateFileW's disposition, flags and attributes, template file
    uint64_t stack_arguments[3] = { (uint32_t)A3,
                                    parameters ? (rd32(parameters + CREATEFILE2_FILE_ATTRIBUTES) |
                                                  rd32(parameters + CREATEFILE2_FILE_FLAGS))
                                               : FILE_ATTRIBUTE_NORMAL,
                                    0 };
    call_shim(c, I_kernel32_dll_CreateFileW, A0, A1, A2, 0, 3, stack_arguments);
}
// CreateFileMappingW(file, security, protect, sizeHigh, sizeLow, name)
void I_kernel32_dll_CreateFileMappingA(CPU *c);
void I_kernel32_dll_CreateFileMappingW(CPU *c) {
    char *name = AN(5) ? w16_to_utf8(PTR(AN(5))) : NULL;
    uint64_t stack_arguments[2] = { AN(4), G(name) };
    call_shim(c, I_kernel32_dll_CreateFileMappingA, A0, A1, A2, A3, 2, stack_arguments);
    free(name);
}
void I_kernel32_dll_FlushViewOfFile(CPU *c) {
    RET(1);
}
// GetOverlappedResultEx(file, ovl, *bytes, ms, alertable)
void I_kernel32_dll_GetOverlappedResult(CPU *c);
void I_kernel32_dll_GetOverlappedResultEx(CPU *c) {
    c->r9 = (uint32_t)A3 != 0;
    I_kernel32_dll_GetOverlappedResult(c);
}
void I_kernel32_dll_GetFinalPathNameByHandleW(CPU *c) {
    set_last_error(ERROR_NOT_SUPPORTED);
    RET(0);
}
void I_kernel32_dll_ReOpenFile(CPU *c) {
    set_last_error(ERROR_NOT_SUPPORTED);
    RET(INVALID_HANDLE);
}
void I_kernel32_dll_CreatePipe(CPU *c) {
    set_last_error(ERROR_NOT_SUPPORTED);
    RET(0);
}
void I_kernel32_dll_GetThreadContext(CPU *c) {
    set_last_error(ERROR_NOT_SUPPORTED);
    RET(0);
}
// ReplaceFileW(replaced, replacement, backup, flags, ...): the replacement takes the replaced file's name
void I_kernel32_dll_ReplaceFileW(CPU *c) {
    char *replaced = w16_to_utf8(PTR(A0));
    char *replacement = w16_to_utf8(PTR(A1));
    char *host_replaced = rt_host_path(replaced);
    char *host_replacement = rt_host_path(replacement);
    int moved = host_replaced && host_replacement && !rename(host_replacement, host_replaced);
    if (!moved)
        set_last_error(ERROR_UNABLE_TO_MOVE_REPLACEMENT);
    free(host_replaced);
    free(host_replacement);
    free(replaced);
    free(replacement);
    RET(moved);
}

// ---------------- C runtime: threads, files, errors ----------------
// _beginthread(start, stack, arg): a thread whose function returns nothing; -1 on failure
void I_kernel32_dll_CreateThread(CPU *c);
CRT(runtime, _beginthread) {
    uint64_t stack_arguments[2] = { 0, 0 };
    call_shim(c, I_kernel32_dll_CreateThread, 0, (uint32_t)A1, A0, A2, 2, stack_arguments);
    if (!c->rax)
        RET(~0ull);
}
CRT(runtime, _endthread) {
    I_kernel32_dll_ExitThread(c);
}
#define ERROR_MESSAGE_COUNT 43   // the Windows C runtime's _sys_nerr
CRT(runtime, __sys_nerr) {
    static int32_t count = ERROR_MESSAGE_COUNT;
    RET(G(&count));
}
CRT(runtime, __sys_errlist) {
    static uint64_t messages[ERROR_MESSAGE_COUNT];
    static char message_text[ERROR_MESSAGE_COUNT][64];
    if (!messages[0])
        for (int i = ERROR_MESSAGE_COUNT - 1; i >= 0; i--) {
            snprintf(message_text[i], sizeof message_text[i], "%s", strerror(i));
            messages[i] = G(message_text[i]);
        }
    RET(G(messages));
}
CRT(environment, _putenv) {
    RET(0);
}
CRT(filesystem, _lock_file) {
}
CRT(filesystem, _unlock_file) {
}
void I_vcruntime140_dll__set_purecall_handler(CPU *c) {
    RET(0);
}
// __current_exception() / __current_exception_context(): the per-thread slots of the exception being handled
void I_vcruntime140_dll___current_exception(CPU *c) {
    static __thread uint64_t slot;
    RET(G(&slot));
}
void I_vcruntime140_dll___current_exception_context(CPU *c) {
    static __thread uint64_t slot;
    RET(G(&slot));
}

// ---------------- ole32 / oleaut32 ----------------
void I_ole32_dll_OleInitialize(CPU *c) {
    RET(0);
}
void I_ole32_dll_OleUninitialize(CPU *c) {
}
void I_ole32_dll_RegisterDragDrop(CPU *c) {
    RET(0);
}
void I_ole32_dll_RevokeDragDrop(CPU *c) {
    RET(0);
}
void I_ole32_dll_ReleaseStgMedium(CPU *c) {
}
#define PROPVARIANT_SIZE 24
#define VARIANT_SIZE 24
void I_ole32_dll_PropVariantClear(CPU *c) {
    if (A0)
        memset(PTR(A0), 0, PROPVARIANT_SIZE);
    RET(0);
}
void I_ole32_dll_PropVariantCopy(CPU *c) {
    memcpy(PTR(A0), PTR(A1), PROPVARIANT_SIZE);
    RET(0);
}
// GUID: { DWORD Data1; WORD Data2; WORD Data3; BYTE Data4[8]; }
#define GUID_DATA2 4
#define GUID_DATA3 6
#define GUID_DATA4 8
#define GUID_STRING_LENGTH 39
// StringFromGUID2(guid, buf, cch): "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}", 39 characters with the terminator
void I_ole32_dll_StringFromGUID2(CPU *c) {
    const uint8_t *guid = PTR(A0);
    char text[40];
    if ((int32_t)A2 < GUID_STRING_LENGTH) {
        RET(0);
        return;
    }
    snprintf(text, sizeof text, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", rd32(A0), rd16(A0 + GUID_DATA2),
             rd16(A0 + GUID_DATA3), guid[GUID_DATA4 + 0], guid[GUID_DATA4 + 1], guid[GUID_DATA4 + 2],
             guid[GUID_DATA4 + 3], guid[GUID_DATA4 + 4], guid[GUID_DATA4 + 5], guid[GUID_DATA4 + 6],
             guid[GUID_DATA4 + 7]);
    for (int i = 0; i < GUID_STRING_LENGTH; i++)
        wr16(A1 + 2 * (uint64_t)i, (uint16_t)text[i]);
    RET(GUID_STRING_LENGTH);
}
// IIDFromString(string, iid): the same form back
void I_ole32_dll_IIDFromString(CPU *c) {
    char text[64];
    narrow_number(A0, text, sizeof text);
    unsigned data1, data2, data3, data4[8];
    if (sscanf(text, "{%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x}", &data1, &data2, &data3, &data4[0], &data4[1], &data4[2],
               &data4[3], &data4[4], &data4[5], &data4[6], &data4[7]) != 11) {
        RET(CO_E_CLASSSTRING);
        return;
    }
    wr32(A1, data1);
    wr16(A1 + GUID_DATA2, (uint16_t)data2);
    wr16(A1 + GUID_DATA3, (uint16_t)data3);
    for (int i = 0; i < 8; i++)
        wr8(A1 + GUID_DATA4 + (uint64_t)i, (uint8_t)data4[i]);
    RET(0);
}
// BSTR: a UTF-16 string with its byte length in the 4 bytes before it
#define BSTR_PREFIX_SIZE 4
void I_oleaut32_dll__2(CPU *c) {   // SysAllocString(wstr)
    if (!A0) {
        RET(0);
        return;
    }
    size_t byte_length = w16len(PTR(A0)) * 2;
    uint8_t *block = malloc(byte_length + BSTR_PREFIX_SIZE + 2);
    *(uint32_t *)block = (uint32_t)byte_length;
    memcpy(block + BSTR_PREFIX_SIZE, PTR(A0), byte_length + 2);
    RET(G(block + BSTR_PREFIX_SIZE));
}
void I_oleaut32_dll__6(CPU *c) {   // SysFreeString(bstr)
    if (A0)
        free((uint8_t *)PTR(A0) - BSTR_PREFIX_SIZE);
}
void I_oleaut32_dll__10(CPU *c) {   // VariantCopy(dst, src): by value
    memcpy(PTR(A0), PTR(A1), VARIANT_SIZE);
    RET(0);
}
void I_oleaut32_dll__26(CPU *c) {   // SafeArrayPutElement
    RET(E_FAIL);
}
void I_oleaut32_dll__411(CPU *c) {   // SafeArrayCreateVector: no array
    RET(0);
}

// ---------------- user32: menus, dialogs, drawing, touch, raw input lists ----------------
void I_user32_dll_SystemParametersInfoW(CPU *c) {
    set_last_error(ERROR_INVALID_PARAMETER);
    RET(0);
}
#define KEYBOARD_LAYOUT_US_ENGLISH 0x04090409
void I_user32_dll_GetKeyboardLayoutList(CPU *c) {
    if ((int32_t)A0 > 0 && A1)
        wr64(A1, KEYBOARD_LAYOUT_US_ENGLISH);
    RET(1);
}
void I_user32_dll_ActivateKeyboardLayout(CPU *c) {
    RET(KEYBOARD_LAYOUT_US_ENGLISH);
}
// EnumDisplayDevicesW(device, index, DISPLAY_DEVICEW*, flags): one adapter with one monitor, as EnumDisplayDevicesA.
// DISPLAY_DEVICEW: cb +0, DeviceName[32] +4, DeviceString[128] +68, StateFlags +324, DeviceID[128] +328, DeviceKey[128] +584.
// (Unreal builds its monitor list from this, and a game may offer HDR only on the monitor flagged as primary.)
#define DISPLAY_DEVICE_NAME 4
#define DISPLAY_DEVICE_STRING 68
#define DISPLAY_DEVICE_STATE_FLAGS 324
#define DISPLAY_DEVICE_ID 328
#define DISPLAY_DEVICE_KEY 584
#define DISPLAY_DEVICE_NAME_LENGTH 32
#define DISPLAY_DEVICE_STRING_LENGTH 128
#define DISPLAY_DEVICE_ID_LENGTH 128
// StateFlags of an adapter
#define DISPLAY_DEVICE_ATTACHED_TO_DESKTOP 0x1
#define DISPLAY_DEVICE_PRIMARY_DEVICE 0x4
// StateFlags of a monitor
#define DISPLAY_DEVICE_ACTIVE 0x1
#define DISPLAY_DEVICE_ATTACHED 0x2
// an ASCII string as UTF-16 into a guest buffer of capacity characters
static void put_display_text(uint64_t address, const char *text, int capacity) {
    int i = 0;
    for (; text[i] && i < capacity - 1; i++)
        wr16(address + 2 * i, (uint8_t)text[i]);
    wr16(address + 2 * i, 0);
}
void I_user32_dll_EnumDisplayDevicesW(CPU *c) {
    uint64_t device = A2;
    if ((uint32_t)A1 != 0 || !device) {
        RET(0);
        return;
    }
    uint32_t size = rd32(device);
    if (size < DISPLAY_DEVICE_ID) {
        RET(0);
        return;
    }
    memset(PTR(device + DISPLAY_DEVICE_NAME), 0, size - DISPLAY_DEVICE_NAME);   // everything after cb
    put_display_text(device + DISPLAY_DEVICE_NAME, A0 ? "\\\\.\\DISPLAY1\\Monitor0" : "\\\\.\\DISPLAY1",
                     DISPLAY_DEVICE_NAME_LENGTH);
    put_display_text(device + DISPLAY_DEVICE_STRING, A0 ? "Built-in Display" : "Apple GPU",
                     DISPLAY_DEVICE_STRING_LENGTH);
    wr32(device + DISPLAY_DEVICE_STATE_FLAGS,
         A0 ? (DISPLAY_DEVICE_ACTIVE | DISPLAY_DEVICE_ATTACHED)
            : (DISPLAY_DEVICE_ATTACHED_TO_DESKTOP | DISPLAY_DEVICE_PRIMARY_DEVICE));
    if (size >= DISPLAY_DEVICE_KEY)
        put_display_text(device + DISPLAY_DEVICE_ID,
                         A0 ? "MONITOR\\APP0000\\{4d36e96e-e325-11ce-bfc1-08002be10318}\\0000" : "PCI\\VEN_106B",
                         DISPLAY_DEVICE_ID_LENGTH);
    RET(1);
}
void I_user32_dll_GetRawInputDeviceList(CPU *c) {
    if (A1)
        wr32(A1, 0);
    RET(0);
}
void I_user32_dll_GetRawInputDeviceInfoA(CPU *c) {
    set_last_error(ERROR_INVALID_HANDLE);
    RET(0xFFFFFFFFu);
}
void I_user32_dll_RegisterTouchWindow(CPU *c) {
    RET(0);
}
void I_user32_dll_GetTouchInputInfo(CPU *c) {
    RET(0);
}
void I_user32_dll_CloseTouchInputHandle(CPU *c) {
    RET(0);
}
void I_user32_dll_LoadImageW(CPU *c) {
    RET(0);
}
void I_user32_dll_FlashWindowEx(CPU *c) {
    RET(0);
}
void I_user32_dll_SetWindowDisplayAffinity(CPU *c) {
    RET(1);
}
void I_user32_dll_GetWindowDisplayAffinity(CPU *c) {
    if (A1)
        wr32(A1, 0);
    RET(1);
}
#define WINDOW_STATION_HANDLE 0x57530001
void I_user32_dll_GetProcessWindowStation(CPU *c) {
    RET(WINDOW_STATION_HANDLE);
}
// GetUserObjectInformationW(obj, index, buf, n, *needed): UOI_FLAGS: a visible window station; UOI_NAME
#define UOI_FLAGS 1
#define UOI_NAME 2
// USEROBJECTFLAGS { fInherit, fReserved, dwFlags }
#define USEROBJECTFLAGS_INHERIT 0
#define USEROBJECTFLAGS_RESERVED 4
#define USEROBJECTFLAGS_FLAGS 8
#define USEROBJECTFLAGS_SIZE 12
#define WSF_VISIBLE 1
#define WINDOW_STATION_NAME "WinSta0"
#define WINDOW_STATION_NAME_BYTES 16   // in UTF-16, with the terminator
void I_user32_dll_GetUserObjectInformationW(CPU *c) {
    uint32_t index = (uint32_t)A1;
    uint32_t size = (uint32_t)A3;
    uint64_t needed_pointer = AN(4);
    if (index == UOI_FLAGS) {
        if (needed_pointer)
            wr32(needed_pointer, USEROBJECTFLAGS_SIZE);
        if (size < USEROBJECTFLAGS_SIZE) {
            set_last_error(ERROR_INSUFFICIENT_BUFFER);
            RET(0);
            return;
        }
        wr32(A2 + USEROBJECTFLAGS_INHERIT, 0);
        wr32(A2 + USEROBJECTFLAGS_RESERVED, 0);
        wr32(A2 + USEROBJECTFLAGS_FLAGS, WSF_VISIBLE);
        RET(1);
        return;
    }
    if (index == UOI_NAME) {
        uint32_t length = put_text(A2, size / 2, WINDOW_STATION_NAME, 1);
        if (needed_pointer)
            wr32(needed_pointer, WINDOW_STATION_NAME_BYTES);
        if (length >= size / 2) {
            set_last_error(ERROR_INSUFFICIENT_BUFFER);
            RET(0);
            return;
        }
        RET(1);
        return;
    }
    set_last_error(ERROR_INVALID_PARAMETER);
    RET(0);
}
void I_user32_dll_AllowSetForegroundWindow(CPU *c) {
    RET(1);
}
void I_user32_dll_CreatePopupMenu(CPU *c) {
    RET(0);
}
void I_user32_dll_DeleteMenu(CPU *c) {
    RET(0);
}
void I_user32_dll_EnableMenuItem(CPU *c) {
    RET(0xFFFFFFFFu);
}
void I_user32_dll_GetSystemMenu(CPU *c) {
    RET(0);
}
void I_user32_dll_InsertMenuItemW(CPU *c) {
    RET(0);
}
void I_user32_dll_TrackPopupMenu(CPU *c) {
    RET(0);
}
void I_user32_dll_DrawIconEx(CPU *c) {
    RET(1);
}
void I_user32_dll_DrawStateW(CPU *c) {
    RET(1);
}
void I_user32_dll_DrawTextW(CPU *c) {
    RET(0);
}
void I_user32_dll_FillRect(CPU *c) {
    RET(1);
}
void I_user32_dll_GetDCEx(CPU *c) {
    RET(0);
}
void I_user32_dll_GetDlgItemTextW(CPU *c) {
    if (A2 && (int32_t)A3 > 0)
        wr16(A2, 0);
    RET(0);
}
void I_user32_dll_SetDlgItemTextW(CPU *c) {
    RET(0);
}
void I_user32_dll_IsDialogMessageW(CPU *c) {
    RET(0);
}
void I_user32_dll_EnumChildWindows(CPU *c) {
    RET(1);
}
void I_user32_dll_GetMessageExtraInfo(CPU *c) {
    RET(0);
}
void I_user32_dll_RegisterHotKey(CPU *c) {
    RET(0);
}
void I_user32_dll_UnregisterHotKey(CPU *c) {
    RET(0);
}
void I_user32_dll_SendInput(CPU *c) {
    RET(0);
}
void I_user32_dll_SetWindowRgn(CPU *c) {
    RET(1);
}
// MsgWaitForMultipleObjects(n, handles, waitAll, ms, wakeMask): waits on the handles in slices of 10 ms and reports
// "input available" (WAIT_OBJECT_0 + n) at the end of a slice, so the caller's message loop keeps turning
#define WAIT_TIMEOUT 0x102
#define MAXIMUM_WAIT_OBJECTS 64
#define MESSAGE_WAIT_SLICE_MS 10
void I_user32_dll_MsgWaitForMultipleObjects(CPU *c) {
    uint32_t count = (uint32_t)A0;
    uint32_t timeout_ms = (uint32_t)A3;
    uint64_t handles[MAXIMUM_WAIT_OBJECTS];
    if (count > MAXIMUM_WAIT_OBJECTS)
        count = MAXIMUM_WAIT_OBJECTS;
    for (uint32_t i = 0; i < count; i++)
        handles[i] = rd64(A1 + 8 * (uint64_t)i);
    uint32_t slice_ms = timeout_ms < MESSAGE_WAIT_SLICE_MS ? timeout_ms : MESSAGE_WAIT_SLICE_MS;
    uint32_t result = count ? h_wait((int)count, handles, (uint32_t)A2 != 0, slice_ms) : WAIT_TIMEOUT;
    if (!count && slice_ms)
        usleep(slice_ms * 1000);
    RET(result == WAIT_TIMEOUT ? (timeout_ms <= slice_ms ? WAIT_TIMEOUT : count) : result);
}

// ---------------- gdi32: nothing is drawn with GDI ----------------
#define NULLREGION 1
void I_gdi32_dll_CombineRgn(CPU *c) {
    RET(NULLREGION);
}
void I_gdi32_dll_CreateFontIndirectW(CPU *c) {
    RET(0);
}
void I_gdi32_dll_CreateFontW(CPU *c) {
    RET(0);
}
void I_gdi32_dll_GetObjectW(CPU *c) {
    RET(0);
}
void I_gdi32_dll_GetTextExtentPoint32W(CPU *c) {
    if (A3)
        wr64(A3, 0);
    RET(1);
}
void I_gdi32_dll_SetBkMode(CPU *c) {
    RET(1);
}
void I_gdi32_dll_SetTextAlign(CPU *c) {
    RET(0);
}
void I_gdi32_dll_TextOutW(CPU *c) {
    RET(1);
}
void I_gdi32_dll_ExtTextOutW(CPU *c) {
    RET(1);
}
void I_gdi32_dll_MoveToEx(CPU *c) {
    RET(1);
}
void I_gdi32_dll_LineTo(CPU *c) {
    RET(1);
}
void I_gdi32_dll_Polygon(CPU *c) {
    RET(1);
}
void I_gdi32_dll_Rectangle(CPU *c) {
    RET(1);
}
void I_gdi32_dll_RoundRect(CPU *c) {
    RET(1);
}

// ---- steam_api64 game-server entry points (delay-loaded by Unreal's OnlineSubsystemSteam): no server here
void I_steam_api64_dll_SteamGameServer_GetHSteamUser(CPU *c) {
    RET(0);
}
void I_steam_api64_dll_SteamInternal_GameServer_Init(CPU *c) {
    RET(0);
}
void I_steam_api64_dll_SteamGameServer_Shutdown(CPU *c) {
    RET(0);
}
void I_steam_api64_dll_SteamGameServer_RunCallbacks(CPU *c) {
    RET(0);
}
void I_steam_api64_dll_SteamAPI_RestartAppIfNecessary(CPU *c) {
    RET(0);
}
