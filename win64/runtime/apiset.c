// Imports that DLLs built against the Windows 10 SDK take through API sets and small system DLLs (first needed by
// PlayFab Party, PartyWin.dll):
//   api-ms-win-core-*            the kernel32 functions under their API-set names
//   api-ms-win-core-version      GetFileVersionInfo*: no version resource (callers treat it as unknown)
//   api-ms-win-core-winrt*       HSTRINGs; no WinRT classes are registered
//   api-ms-win-eventing-*        ETW: registration succeeds, nothing is ever enabled or written
//   api-ms-win-crt-*             the few UCRT functions ucrt.c doesn't have
//   kernel32, rpcrt4, vcruntime140, winhttp: small gaps
#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "rt.h"

// The exported name of a function in an API set: api-ms-win-core-<set>.dll and so on.
#define CORE_API(set, name) void I_api_ms_win_core_##set##_dll_##name(CPU *c)
#define EVENTING_API(set, name) void I_api_ms_win_eventing_##set##_dll_##name(CPU *c)
#define CRT_API(set, name) void I_api_ms_win_crt_##set##_l1_1_0_dll_##name(CPU *c)

#define ERROR_INVALID_PARAMETER 87
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_RESOURCE_TYPE_NOT_FOUND 1813
#define E_INVALIDARG 0x80070057u
#define REGDB_E_CLASSNOTREG 0x80040154u

// ---------------- api-ms-win-core-*: kernel32 ----------------
void I_kernel32_dll_QueryPerformanceCounter(CPU *);
void I_kernel32_dll_DeleteCriticalSection(CPU *);
void I_kernel32_dll_EnterCriticalSection(CPU *);
void I_kernel32_dll_InitializeCriticalSection(CPU *);
void I_kernel32_dll_LeaveCriticalSection(CPU *);
void I_kernel32_dll_GetTickCount(CPU *);
void I_kernel32_dll_GetTickCount64(CPU *);

void I_kernel32_dll_DisableThreadLibraryCalls(CPU *c) {
    RET(1);
}

CORE_API(libraryloader_l1_2_0, DisableThreadLibraryCalls) {
    RET(1);
}

CORE_API(profile_l1_1_0, QueryPerformanceCounter) {
    I_kernel32_dll_QueryPerformanceCounter(c);
}

CORE_API(synch_l1_1_0, DeleteCriticalSection) {
    I_kernel32_dll_DeleteCriticalSection(c);
}

CORE_API(synch_l1_1_0, EnterCriticalSection) {
    I_kernel32_dll_EnterCriticalSection(c);
}

CORE_API(synch_l1_1_0, InitializeCriticalSection) {
    I_kernel32_dll_InitializeCriticalSection(c);
}

CORE_API(synch_l1_1_0, LeaveCriticalSection) {
    I_kernel32_dll_LeaveCriticalSection(c);
}

CORE_API(sysinfo_l1_1_0, GetTickCount) {
    I_kernel32_dll_GetTickCount(c);
}

CORE_API(sysinfo_l1_1_0, GetTickCount64) {
    I_kernel32_dll_GetTickCount64(c);
}

// ---------------- version: no version resources ----------------
// GetFileVersionInfoSizeExW(flags, file name, *handle)
CORE_API(version_l1_1_0, GetFileVersionInfoSizeExW) {
    if (A2)
        wr32(A2, 0);
    set_last_error(ERROR_RESOURCE_TYPE_NOT_FOUND);
    RET(0);
}

CORE_API(version_l1_1_0, GetFileVersionInfoExW) {
    set_last_error(ERROR_RESOURCE_TYPE_NOT_FOUND);
    RET(0);
}

// VerQueryValueW(block, sub-block, *buffer, *length)
CORE_API(version_l1_1_0, VerQueryValueW) {
    if (A2)
        wr64(A2, 0);
    if (A3)
        wr32(A3, 0);
    RET(0);
}

// ---------------- WinRT: HSTRINGs; no activatable classes ----------------
// An HSTRING is a guest pointer to { uint32 length, uint32 pad, UTF-16 text, 0 }; NULL is the empty string.
#define HSTRING_LENGTH_SIZE 4
#define HSTRING_PAD 4   // offset of the padding after the length, and its size
#define HSTRING_TEXT 8   // offset of the text
#define HSTRING_TERMINATOR_SIZE 2

static uint64_t hstring_new(const uint16_t *text, uint32_t length) {
    if (!length)
        return 0;
    uint8_t *hstring = malloc(HSTRING_TEXT + 2ull * length + HSTRING_TERMINATOR_SIZE);
    memcpy(hstring, &length, HSTRING_LENGTH_SIZE);
    memset(hstring + HSTRING_PAD, 0, HSTRING_PAD);
    if (text)
        memcpy(hstring + HSTRING_TEXT, text, 2ull * length);
    memset(hstring + HSTRING_TEXT + 2ull * length, 0, HSTRING_TERMINATOR_SIZE);
    return G(hstring);
}

static uint32_t hstring_length(uint64_t hstring) {
    return hstring ? rd32(hstring) : 0;
}

static const uint16_t empty_text[1];

static const uint16_t *hstring_text(uint64_t hstring) {
    return hstring ? (const uint16_t *)PTR(hstring + HSTRING_TEXT) : empty_text;
}

// WindowsCreateString(src, length, *out)
CORE_API(winrt_string_l1_1_0, WindowsCreateString) {
    if (!A2) {
        RET(E_INVALIDARG);
        return;
    }
    wr64(A2, hstring_new(PTR(A0), (uint32_t)A1));
    RET(0);
}

// WindowsCreateStringReference(src, length, HSTRING_HEADER *, *out): a copy (released never: references aren't deleted)
CORE_API(winrt_string_l1_1_0, WindowsCreateStringReference) {
    if (!A3) {
        RET(E_INVALIDARG);
        return;
    }
    wr64(A3, hstring_new(PTR(A0), (uint32_t)A1));
    RET(0);
}

CORE_API(winrt_string_l1_1_0, WindowsDeleteString) {
    free(PTR(A0));
    RET(0);
}

// WindowsDuplicateString(string, *copy)
CORE_API(winrt_string_l1_1_0, WindowsDuplicateString) {
    if (!A1) {
        RET(E_INVALIDARG);
        return;
    }
    wr64(A1, hstring_new(hstring_text(A0), hstring_length(A0)));
    RET(0);
}

// WindowsGetStringRawBuffer(string, *length) -> the text
CORE_API(winrt_string_l1_1_0, WindowsGetStringRawBuffer) {
    if (A1)
        wr32(A1, hstring_length(A0));
    RET(G(hstring_text(A0)));
}

// WindowsConcatString(first, second, *joined)
CORE_API(winrt_string_l1_1_0, WindowsConcatString) {
    if (!A2) {
        RET(E_INVALIDARG);
        return;
    }
    uint32_t first_length = hstring_length(A0);
    uint32_t second_length = hstring_length(A1);
    uint64_t joined = hstring_new(NULL, first_length + second_length);
    if (joined) {
        memcpy(PTR(joined + HSTRING_TEXT), hstring_text(A0), 2ull * first_length);
        memcpy(PTR(joined + HSTRING_TEXT + 2ull * first_length), hstring_text(A1), 2ull * second_length);
    }
    wr64(A2, joined);
    RET(0);
}

// RoGetActivationFactory(classId, iid, *factory): no WinRT runtime classes
CORE_API(winrt_l1_1_0, RoGetActivationFactory) {
    char *class_name = w16_to_utf8(hstring_text(A0));
    rt_log("[winrt] RoGetActivationFactory(%s): class not registered\n", class_name);
    free(class_name);
    if (A2)
        wr64(A2, 0);
    RET(REGDB_E_CLASSNOTREG);
}

// ---------------- ETW: registered, never enabled ----------------
// EventRegister(provider GUID, callback, context, *handle): any nonzero handle will do
EVENTING_API(provider_l1_1_0, EventRegister) {
    if (A3)
        wr64(A3, 1);
    RET(0);
}

EVENTING_API(provider_l1_1_0, EventUnregister) {
    RET(0);
}

EVENTING_API(provider_l1_1_0, EventSetInformation) {
    RET(0);
}

EVENTING_API(provider_l1_1_0, EventWriteTransfer) {
    RET(0);
}

// RegisterTraceGuidsW(cb, ctx, guid, count, regs, mof path, mof resource, *handle)
EVENTING_API(classicprovider_l1_1_0, RegisterTraceGuidsW) {
    uint64_t handle_out = AN(7);
    if (handle_out)
        wr64(handle_out, 1);
    RET(0);
}

EVENTING_API(classicprovider_l1_1_0, UnregisterTraceGuids) {
    RET(0);
}

// GetTraceLoggerHandle(buffer) -> INVALID_HANDLE_VALUE
EVENTING_API(classicprovider_l1_1_0, GetTraceLoggerHandle) {
    set_last_error(ERROR_INVALID_PARAMETER);
    RET(~0ull);
}

EVENTING_API(classicprovider_l1_1_0, GetTraceEnableLevel) {
    RET(0);
}

EVENTING_API(classicprovider_l1_1_0, GetTraceEnableFlags) {
    RET(0);
}

EVENTING_API(classicprovider_l1_1_0, TraceMessage) {
    RET(0);
}

// ---------------- UCRT gaps ----------------
// _dsign(double) -> the sign bit, where it sits in the top 16-bit word of the double
CRT_API(math, _dsign) {
    RET(signbit(AD(0)) ? 0x8000 : 0);
}

// What _dtest returns (the UCRT's _DENORM, _FINITE, _INFCODE and _NANCODE; 0 for zero)
#define DTEST_DENORM (-2)
#define DTEST_FINITE (-1)
#define DTEST_ZERO 0
#define DTEST_INFCODE 1
#define DTEST_NANCODE 2

// _dtest(const double *)
CRT_API(math, _dtest) {
    double value;
    memcpy(&value, PTR(A0), 8);
    switch (fpclassify(value)) {
    case FP_NAN:
        RET(DTEST_NANCODE);
        break;
    case FP_INFINITE:
        RET(DTEST_INFCODE);
        break;
    case FP_ZERO:
        RET(DTEST_ZERO);
        break;
    case FP_SUBNORMAL:
        RET((uint64_t)(int64_t)DTEST_DENORM);
        break;
    default:
        RET((uint64_t)(int64_t)DTEST_FINITE);
    }
}

CRT_API(math, lrintf) {
    RET((uint64_t)(int64_t)(int32_t)lrintf(AF(0)));
}

// The DLL's onexit table: _register_onexit_function adds to the process-wide list (ucrt.c), run at exit
CRT_API(runtime, _execute_onexit_table) {
    RET(0);
}

#define EXCEPTION_CONTINUE_SEARCH 0

CRT_API(runtime, _seh_filter_dll) {
    RET(EXCEPTION_CONTINUE_SEARCH);
}

// ---------------- kernel32 ----------------
#define SYSTEMTIME_SIZE 16

// GetSystemTime(SYSTEMTIME *): UTC { year, month, weekday, day, hour, minute, second, ms } as WORDs
void I_kernel32_dll_GetSystemTime(CPU *c) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    struct tm utc;
    gmtime_r(&now.tv_sec, &utc);
    uint16_t fields[8] = { (uint16_t)(utc.tm_year + 1900), (uint16_t)(utc.tm_mon + 1),
                           (uint16_t)utc.tm_wday,          (uint16_t)utc.tm_mday,
                           (uint16_t)utc.tm_hour,          (uint16_t)utc.tm_min,
                           (uint16_t)utc.tm_sec,           (uint16_t)(now.tv_nsec / 1000000) };
    memcpy(PTR(A0), fields, SYSTEMTIME_SIZE);
}

// GetUserPreferredUILanguages(flags, *count, buffer, *size): "en-US" (a double-NUL-terminated list)
void I_kernel32_dll_GetUserPreferredUILanguages(CPU *c) {
    static const uint16_t languages[] = { 'e', 'n', '-', 'U', 'S', 0, 0 };
    uint32_t characters_needed = 7;
    if (A1)
        wr32(A1, 1);
    if (A2 && A3 && rd32(A3) >= characters_needed) {
        memcpy(PTR(A2), languages, sizeof languages);
    } else if (A2) {
        if (A3)
            wr32(A3, characters_needed);
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        RET(0);
        return;
    }
    if (A3)
        wr32(A3, characters_needed);
    RET(1);
}

// TerminateThread(handle, code): a thread can't be killed safely here
void I_kernel32_dll_TerminateThread(CPU *c) {
    rt_log("[win32] TerminateThread: not supported\n");
    RET(0);
}

// ---------------- rpcrt4 ----------------
#define RPC_S_OK 0
#define RPC_S_INVALID_STRING_UUID 1705
#define UUID_TEXT_LENGTH 36
#define UUID_SIZE 16

// UuidFromStringA("xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx", UUID *): a NULL string gives the nil UUID
void I_rpcrt4_dll_UuidFromStringA(CPU *c) {
    uint8_t uuid[UUID_SIZE] = { 0 };
    const char *text = A0 ? PTR(A0) : "";
    if (A0) {
        unsigned data1, data2, data3, data4[8];
        if (strlen(text) != UUID_TEXT_LENGTH ||
            sscanf(text, "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x", &data1, &data2, &data3, &data4[0], &data4[1],
                   &data4[2], &data4[3], &data4[4], &data4[5], &data4[6], &data4[7]) != 11) {
            RET(RPC_S_INVALID_STRING_UUID);
            return;
        }
        memcpy(uuid, &data1, 4);
        uint16_t data2_word = (uint16_t)data2;
        uint16_t data3_word = (uint16_t)data3;
        memcpy(uuid + 4, &data2_word, 2);
        memcpy(uuid + 6, &data3_word, 2);
        for (int i = 0; i < 8; i++)
            uuid[8 + i] = (uint8_t)data4[i];
    }
    memcpy(PTR(A1), uuid, UUID_SIZE);
    RET(RPC_S_OK);
}

// ---------------- vcruntime140 ----------------
void I_vcruntime140_dll___std_type_info_destroy_list(CPU *c) {
}

// ---------------- winhttp ----------------
#define ERROR_WINHTTP_UNRECOGNIZED_SCHEME 12006
#define INTERNET_SCHEME_HTTP 1
#define INTERNET_SCHEME_HTTPS 2
#define INTERNET_DEFAULT_HTTP_PORT 80
#define INTERNET_DEFAULT_HTTPS_PORT 443

// URL_COMPONENTS { dwStructSize +0, then for each component a text pointer and, 8 bytes after it, a length }
#define URL_COMPONENTS_lpszScheme 8
#define URL_COMPONENTS_nScheme 20
#define URL_COMPONENTS_lpszHostName 24
#define URL_COMPONENTS_nPort 36
#define URL_COMPONENTS_lpszUserName 40
#define URL_COMPONENTS_lpszPassword 56
#define URL_COMPONENTS_lpszUrlPath 72
#define URL_COMPONENTS_lpszExtraInfo 88
#define URL_COMPONENT_LENGTH 8   // a component's length field, from its text pointer

// One component of the URL (`length` characters from `start`) into URL_COMPONENTS, at the offset of its text pointer.
// A component with a buffer is copied into it (length = its size in, the text length out); with no buffer and a
// nonzero length it points into the URL. Returns 0 when the buffer is too small (the length needed is stored).
static int crack_part(uint64_t components, int text_offset, uint64_t url, uint32_t start, uint32_t length) {
    uint64_t buffer = rd64(components + text_offset);
    uint32_t buffer_length = rd32(components + text_offset + URL_COMPONENT_LENGTH);
    if (!buffer_length && !buffer)
        return 1;
    if (buffer) {
        if (buffer_length <= length) {
            wr32(components + text_offset + URL_COMPONENT_LENGTH, length + 1);
            return 0;
        }
        memcpy(PTR(buffer), PTR(url + 2ull * start), 2ull * length);
        wr16(buffer + 2ull * length, 0);
    } else {
        wr64(components + text_offset, url + 2ull * start);
    }
    wr32(components + text_offset + URL_COMPONENT_LENGTH, length);
    return 1;
}

// WinHttpCrackUrl(url, length, flags, URL_COMPONENTS *): scheme://[user[:password]@]host[:port][path][extra]
void I_winhttp_dll_WinHttpCrackUrl(CPU *c) {
    uint64_t url = A0;
    uint64_t components = A3;
    const uint16_t *text = PTR(url);
    uint32_t length = (uint32_t)A1;
    if (!length) {
        while (text[length])
            length++;
    }
    uint32_t i = 0;
    while (i + 2 < length && !(text[i] == ':' && text[i + 1] == '/' && text[i + 2] == '/'))
        i++;
    if (i + 2 >= length) {
        set_last_error(ERROR_WINHTTP_UNRECOGNIZED_SCHEME);
        RET(0);
        return;
    }
    uint32_t scheme_length = i;
    uint32_t host = i + 3;
    char scheme[8] = { 0 };
    for (uint32_t k = 0; k < scheme_length && k < 7; k++)
        scheme[k] = (char)tolower(text[k]);
    int https = !strcmp(scheme, "https");
    if (!https && strcmp(scheme, "http")) {
        set_last_error(ERROR_WINHTTP_UNRECOGNIZED_SCHEME);
        RET(0);
        return;
    }
    uint32_t authority_end = host;
    while (authority_end < length && text[authority_end] != '/' && text[authority_end] != '?' &&
           text[authority_end] != '#')
        authority_end++;
    uint32_t user = host;
    uint32_t user_length = 0;
    uint32_t password = 0;
    uint32_t password_length = 0;
    for (uint32_t k = host; k < authority_end; k++) {
        if (text[k] == '@') {
            uint32_t colon = host;
            while (colon < k && text[colon] != ':')
                colon++;
            user_length = colon - host;
            if (colon < k) {
                password = colon + 1;
                password_length = k - password;
            }
            host = k + 1;
            break;
        }
    }
    uint32_t host_end = host;
    while (host_end < authority_end && text[host_end] != ':')
        host_end++;
    uint32_t port = https ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;
    if (host_end < authority_end) {
        port = 0;
        for (uint32_t k = host_end + 1; k < authority_end; k++)
            port = port * 10 + (text[k] - '0');
    }
    uint32_t path = authority_end;
    uint32_t path_end = authority_end;
    while (path_end < length && text[path_end] != '?' && text[path_end] != '#')
        path_end++;
    int all_fit = 1;
    all_fit &= crack_part(components, URL_COMPONENTS_lpszScheme, url, 0, scheme_length);
    wr32(components + URL_COMPONENTS_nScheme, https ? INTERNET_SCHEME_HTTPS : INTERNET_SCHEME_HTTP);
    all_fit &= crack_part(components, URL_COMPONENTS_lpszHostName, url, host, host_end - host);
    wr16(components + URL_COMPONENTS_nPort, (uint16_t)port);
    all_fit &= crack_part(components, URL_COMPONENTS_lpszUserName, url, user, user_length);
    all_fit &= crack_part(components, URL_COMPONENTS_lpszPassword, url, password, password_length);
    all_fit &= crack_part(components, URL_COMPONENTS_lpszUrlPath, url, path, path_end - path);
    all_fit &= crack_part(components, URL_COMPONENTS_lpszExtraInfo, url, path_end, length - path_end);
    if (!all_fit) {
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        RET(0);
        return;
    }
    RET(1);
}
