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
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "rt.h"

#define CORE(set, name) void I_api_ms_win_core_##set##_dll_##name(CPU *c)
#define EVT(set, name) void I_api_ms_win_eventing_##set##_dll_##name(CPU *c)
#define CRT(set, name) void I_api_ms_win_crt_##set##_l1_1_0_dll_##name(CPU *c)

// ---------------- api-ms-win-core-*: kernel32 ----------------
void I_kernel32_dll_QueryPerformanceCounter(CPU *), I_kernel32_dll_DeleteCriticalSection(CPU *),
     I_kernel32_dll_EnterCriticalSection(CPU *), I_kernel32_dll_InitializeCriticalSection(CPU *),
     I_kernel32_dll_LeaveCriticalSection(CPU *), I_kernel32_dll_GetTickCount(CPU *), I_kernel32_dll_GetTickCount64(CPU *);
void I_kernel32_dll_DisableThreadLibraryCalls(CPU *c) { RET(1); }
CORE(libraryloader_l1_2_0, DisableThreadLibraryCalls) { RET(1); }
CORE(profile_l1_1_0, QueryPerformanceCounter) { I_kernel32_dll_QueryPerformanceCounter(c); }
CORE(synch_l1_1_0, DeleteCriticalSection) { I_kernel32_dll_DeleteCriticalSection(c); }
CORE(synch_l1_1_0, EnterCriticalSection) { I_kernel32_dll_EnterCriticalSection(c); }
CORE(synch_l1_1_0, InitializeCriticalSection) { I_kernel32_dll_InitializeCriticalSection(c); }
CORE(synch_l1_1_0, LeaveCriticalSection) { I_kernel32_dll_LeaveCriticalSection(c); }
CORE(sysinfo_l1_1_0, GetTickCount) { I_kernel32_dll_GetTickCount(c); }
CORE(sysinfo_l1_1_0, GetTickCount64) { I_kernel32_dll_GetTickCount64(c); }

// ---------------- version: no version resources ----------------
#define ERROR_RESOURCE_TYPE_NOT_FOUND 1813
CORE(version_l1_1_0, GetFileVersionInfoSizeExW) { if (A2) wr32(A2, 0); set_last_error(ERROR_RESOURCE_TYPE_NOT_FOUND); RET(0); }
CORE(version_l1_1_0, GetFileVersionInfoExW) { set_last_error(ERROR_RESOURCE_TYPE_NOT_FOUND); RET(0); }
CORE(version_l1_1_0, VerQueryValueW) { if (A2) wr64(A2, 0); if (A3) wr32(A3, 0); RET(0); }

// ---------------- WinRT: HSTRINGs; no activatable classes ----------------
// An HSTRING is a guest pointer to { uint32 length, uint32 pad, UTF-16 text, 0 }; NULL is the empty string.
static uint64_t hs_new(const uint16_t *s, uint32_t n) {
    if (!n) return 0;
    uint8_t *h = malloc(8 + 2ull * n + 2);
    memcpy(h, &n, 4); memset(h + 4, 0, 4);
    if (s) memcpy(h + 8, s, 2ull * n);
    memset(h + 8 + 2ull * n, 0, 2);
    return G(h);
}
static uint32_t hs_len(uint64_t h) { return h ? rd32(h) : 0; }
static const uint16_t empty_w[1];
static const uint16_t *hs_buf(uint64_t h) { return h ? (const uint16_t *)PTR(h + 8) : empty_w; }
#define E_INVALIDARG 0x80070057u
#define REGDB_E_CLASSNOTREG 0x80040154u
// WindowsCreateString(src, length, *out)
CORE(winrt_string_l1_1_0, WindowsCreateString) { if (!A2) { RET(E_INVALIDARG); return; } wr64(A2, hs_new(PTR(A0), (uint32_t)A1)); RET(0); }
// WindowsCreateStringReference(src, length, HSTRING_HEADER *, *out): a copy (released never: references aren't deleted)
CORE(winrt_string_l1_1_0, WindowsCreateStringReference) { if (!A3) { RET(E_INVALIDARG); return; } wr64(A3, hs_new(PTR(A0), (uint32_t)A1)); RET(0); }
CORE(winrt_string_l1_1_0, WindowsDeleteString) { free(PTR(A0)); RET(0); }
CORE(winrt_string_l1_1_0, WindowsDuplicateString) { if (!A1) { RET(E_INVALIDARG); return; } wr64(A1, hs_new(hs_buf(A0), hs_len(A0))); RET(0); }
CORE(winrt_string_l1_1_0, WindowsGetStringRawBuffer) { if (A1) wr32(A1, hs_len(A0)); RET(G(hs_buf(A0))); }
CORE(winrt_string_l1_1_0, WindowsConcatString) {
    if (!A2) { RET(E_INVALIDARG); return; }
    uint32_t a = hs_len(A0), b = hs_len(A1);
    uint64_t h = hs_new(NULL, a + b);
    if (h) { memcpy(PTR(h + 8), hs_buf(A0), 2ull * a); memcpy(PTR(h + 8 + 2ull * a), hs_buf(A1), 2ull * b); }
    wr64(A2, h); RET(0);
}
// RoGetActivationFactory(classId, iid, *factory): no WinRT runtime classes
CORE(winrt_l1_1_0, RoGetActivationFactory) {
    char *n = w16_to_utf8(hs_buf(A0));
    rt_log("[winrt] RoGetActivationFactory(%s): class not registered\n", n);
    free(n);
    if (A2) wr64(A2, 0);
    RET(REGDB_E_CLASSNOTREG);
}

// ---------------- ETW: registered, never enabled ----------------
EVT(provider_l1_1_0, EventRegister) { if (A3) wr64(A3, 1); RET(0); }
EVT(provider_l1_1_0, EventUnregister) { RET(0); }
EVT(provider_l1_1_0, EventSetInformation) { RET(0); }
EVT(provider_l1_1_0, EventWriteTransfer) { RET(0); }
// RegisterTraceGuidsW(cb, ctx, guid, count, regs, mof path, mof resource, *handle)
EVT(classicprovider_l1_1_0, RegisterTraceGuidsW) { uint64_t h = AN(7); if (h) wr64(h, 1); RET(0); }
EVT(classicprovider_l1_1_0, UnregisterTraceGuids) { RET(0); }
EVT(classicprovider_l1_1_0, GetTraceLoggerHandle) { set_last_error(87); RET(~0ull); }
EVT(classicprovider_l1_1_0, GetTraceEnableLevel) { RET(0); }
EVT(classicprovider_l1_1_0, GetTraceEnableFlags) { RET(0); }
EVT(classicprovider_l1_1_0, TraceMessage) { RET(0); }

// ---------------- UCRT gaps ----------------
CRT(math, _dsign) { RET(signbit(AD(0)) ? 0x8000 : 0); }
// _dtest(const double *): _DENORM -2, _FINITE -1, 0 (zero), _INFCODE 1, _NANCODE 2
CRT(math, _dtest) {
    double d; memcpy(&d, PTR(A0), 8);
    switch (fpclassify(d)) { case FP_NAN: RET(2); break; case FP_INFINITE: RET(1); break; case FP_ZERO: RET(0); break;
    case FP_SUBNORMAL: RET((uint64_t)(int64_t)-2); break; default: RET((uint64_t)(int64_t)-1); }
}
CRT(math, lrintf) { RET((uint64_t)(int64_t)(int32_t)lrintf(AF(0))); }
// The DLL's onexit table: _register_onexit_function adds to the process-wide list (ucrt.c), run at exit
CRT(runtime, _execute_onexit_table) { RET(0); }
CRT(runtime, _seh_filter_dll) { RET(0); }   // EXCEPTION_CONTINUE_SEARCH

// ---------------- api-ms-win-crt-*: functions taken through the API sets by MinGW-built DLLs ----------------
// Games import these from vcruntime140/MSVCR110, which the runtime models; MinGW-w64 binaries (DXVK's d3d11/dxgi)
// take the same small functions through their api-ms-win-crt-* names instead, and the sets split names differently
// (memcpy under "private", memset under "string", ...), so the handful they use are repeated here.
CRT(private, memcpy) { memcpy(PTR(A0), PTR(A1), A2); RET(A0); }
CRT(private, memmove) { memmove(PTR(A0), PTR(A1), A2); RET(A0); }
CRT(private, memcmp) { RET((uint32_t)memcmp(PTR(A0), PTR(A1), A2)); }
CRT(private, memchr) { RET(G(memchr(PTR(A0), (int)A1, A2))); }
CRT(private, strchr) { RET(G(strchr(PTR(A0), (int)A1))); }
CRT(private, longjmp) { rt_longjmp(c, A0, (uint32_t)A1); }
CRT(private, __intrinsic_setjmpex) { rt_log("[apiset] setjmpex called outside a translated setjmp site\n"); RET(0); }

CRT(string, memset) { memset(PTR(A0), (int)A1, A2); RET(A0); }
CRT(string, strcoll) { RET((uint32_t)strcmp(PTR(A0), PTR(A1))); }
CRT(string, strxfrm) {
    char *d = PTR(A0); const char *s = PTR(A1); size_t n = strlen(s);
    if (A2) { size_t k = n < A2 - 1 ? n : A2 - 1; memcpy(d, s, k); d[k] = 0; }
    RET(n);
}
CRT(string, wcscoll) {
    const uint16_t *a = PTR(A0), *b = PTR(A1);
    for (; *a && *a == *b; a++, b++) {}
    RET((uint32_t)(*a - *b));
}
CRT(string, wcsxfrm) {
    uint16_t *d = PTR(A0); const uint16_t *s = PTR(A1); size_t n = 0;
    while (s[n]) n++;
    if (A2) { size_t k = n < A2 - 1 ? n : A2 - 1; memcpy(d, s, k * 2); d[k] = 0; }
    RET(n);
}

// btowc/wctob and the UTF-8 forms of wcrtomb/mbsrtowcs
CRT(convert, btowc) { int ch = (int)A0; RET(ch == -1 ? 0xFFFF : (uint32_t)(uint8_t)ch); }
CRT(convert, wctob) { uint32_t ch = (uint32_t)A0; RET(ch < 0x80 ? ch : (uint64_t)(int64_t)-1); }
CRT(convert, wcrtomb) {   // wcrtomb(char *s, wchar_t wc, mbstate_t *ps): UTF-8 bytes written, or -1
    char *s = PTR(A0); uint32_t ch = (uint32_t)A1;
    if (!s) { RET(1); return; }
    if (ch < 0x80) { s[0] = (char)ch; RET(1); }
    if (ch < 0x800) { s[0] = (char)(0xC0 | (ch >> 6)); s[1] = (char)(0x80 | (ch & 0x3F)); RET(2); }
    s[0] = (char)(0xE0 | (ch >> 12)); s[1] = (char)(0x80 | ((ch >> 6) & 0x3F)); s[2] = (char)(0x80 | (ch & 0x3F)); RET(3);
}
CRT(convert, mbsrtowcs) {   // mbsrtowcs(dst, *src, len, state): characters converted (not counting the null), or -1
    uint64_t sp = rd64(A1); const uint8_t *s = PTR(sp); uint16_t *d = PTR(A0); size_t len = A2, i = 0, b = 0;
    for (;;) {
        uint32_t ch = s[b];
        if (!ch) break;
        size_t n = ch < 0x80 ? 1 : (ch & 0xE0) == 0xC0 ? 2 : (ch & 0xF0) == 0xE0 ? 3 : 0;
        if (!n || (i + 1 >= len && d)) break;
        if (n == 1) ch = s[b];
        else if (n == 2) ch = ((uint32_t)(s[b] & 0x1F) << 6) | (s[b + 1] & 0x3F);
        else ch = ((uint32_t)(s[b] & 0x0F) << 12) | ((uint32_t)(s[b + 1] & 0x3F) << 6) | (s[b + 2] & 0x3F);
        if (d) d[i] = (uint16_t)ch;
        i++; b += n;
    }
    if (d) { d[i] = 0; wr64(A1, s[b] ? sp + b : 0); }
    RET(i);
}

// _fstat64(fd, struct _stat64 *): same layout as _stat64 (ucrt_stdio.c), from the host fd
CRT(filesystem, _fstat64) {
    struct stat st; uint64_t b = A1;
    if (fstat((int)A0, &st)) { RET((uint64_t)(int64_t)-1); return; }
    memset(PTR(b), 0, 56);
    wr16(b + 6, (uint16_t)(S_ISDIR(st.st_mode) ? 0040000 : 0100000) | (uint16_t)(st.st_mode & 0777));
    wr16(b + 8, (uint16_t)st.st_nlink);
    wr64(b + 24, (uint64_t)st.st_size);
    wr64(b + 32, (uint64_t)st.st_atimespec.tv_sec);
    wr64(b + 40, (uint64_t)st.st_mtimespec.tv_sec);
    wr64(b + 48, (uint64_t)st.st_ctimespec.tv_sec);
    RET(0);
}
// _lock_file/_unlock_file serialize stdio on one stream; ucrt_stdio's FILE objects are host FILEs but the
// library is already per-stream locked around each call, so these only need to match the interface.
CRT(filesystem, _lock_file) { (void)c; }
CRT(filesystem, _unlock_file) { (void)c; }

// _assert(expr, file, line): the char* form of _wassert
CRT(runtime, _assert) {
    rt_log("[ucrt] assertion failed: %s, %s line %u\n", A0 ? (const char *)PTR(A0) : "?",
           A1 ? (const char *)PTR(A1) : "?", (uint32_t)A2);
    rt_backtrace(c); abort();
}
// _beginthreadex(security, stack, start, arg, flags, *tid): a guest thread, like CreateThread
uint64_t rt_create_thread(uint64_t stack, uint64_t start, uint64_t param, uint32_t flags, uint32_t *tid);
CRT(runtime, _beginthreadex) {
    uint32_t tid = 0;
    uint64_t h = rt_create_thread(A1 ? A1 : (1u << 20), A2, A3, (uint32_t)AN(4), &tid);
    if (h && AN(5)) wr32(AN(5), tid);
    RET(h);
}
CRT(runtime, _endthreadex) { (void)c; pthread_exit(NULL); }

// wcsftime(buf, max, format, tm): format through the host's strftime, widened back
CRT(time, wcsftime) {
    uint16_t *out = PTR(A0); size_t max = A1;
    char *fmt = A2 ? w16_to_utf8(PTR(A2)) : NULL;
    char tmp[1024]; size_t n = 0;
    if (fmt) n = strftime(tmp, sizeof tmp, fmt, PTR(A3));
    free(fmt);
    if (n && n < max) { uint16_t *w = utf8_to_w16(tmp); size_t i = 0; while (w[i] && i + 1 < max) { out[i] = w[i]; i++; } out[i] = 0; free(w); RET(i); }
    if (out && max) out[0] = 0;
    RET(0);
}

// rand_s(unsigned int *): a full 32-bit random value, 0 returned
CRT(utility, rand_s) { uint32_t r = (uint32_t)arc4random(); if (A0) wr32(A0, r); RET(0); }

// ---------------- kernel32 ----------------
// GetSystemTime(SYSTEMTIME *): UTC { year, month, weekday, day, hour, minute, second, ms } as WORDs
void I_kernel32_dll_GetSystemTime(CPU *c) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    struct tm t; gmtime_r(&ts.tv_sec, &t);
    uint16_t v[8] = { (uint16_t)(t.tm_year + 1900), (uint16_t)(t.tm_mon + 1), (uint16_t)t.tm_wday, (uint16_t)t.tm_mday,
                      (uint16_t)t.tm_hour, (uint16_t)t.tm_min, (uint16_t)t.tm_sec, (uint16_t)(ts.tv_nsec / 1000000) };
    memcpy(PTR(A0), v, 16);
}
// GetUserPreferredUILanguages(flags, *count, buffer, *size): "en-US" (a double-NUL-terminated list)
void I_kernel32_dll_GetUserPreferredUILanguages(CPU *c) {
    static const uint16_t list[] = { 'e', 'n', '-', 'U', 'S', 0, 0 };
    uint32_t need = 7;
    if (A1) wr32(A1, 1);
    if (A2 && A3 && rd32(A3) >= need) memcpy(PTR(A2), list, sizeof list);
    else if (A2) { if (A3) wr32(A3, need); set_last_error(122); RET(0); return; }
    if (A3) wr32(A3, need);
    RET(1);
}
// TerminateThread(handle, code): a thread can't be killed safely here
void I_kernel32_dll_TerminateThread(CPU *c) { rt_log("[win32] TerminateThread: not supported\n"); RET(0); }

// ---------------- rpcrt4 ----------------
// UuidFromStringA("xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx", UUID *): RPC_S_OK 0, RPC_S_INVALID_STRING_UUID 1705
void I_rpcrt4_dll_UuidFromStringA(CPU *c) {
    uint8_t out[16] = {0};
    const char *s = A0 ? PTR(A0) : "";
    if (A0) {
        unsigned d1, d2, d3, b[8];
        if (strlen(s) != 36 || sscanf(s, "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x", &d1, &d2, &d3, &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &b[6], &b[7]) != 11) { RET(1705); return; }
        memcpy(out, &d1, 4); uint16_t w2 = (uint16_t)d2, w3 = (uint16_t)d3; memcpy(out + 4, &w2, 2); memcpy(out + 6, &w3, 2);
        for (int i = 0; i < 8; i++) out[8 + i] = (uint8_t)b[i];
    }
    memcpy(PTR(A1), out, 16);
    RET(0);
}

// ---------------- vcruntime140 ----------------
void I_vcruntime140_dll___std_type_info_destroy_list(CPU *c) {}

// ---------------- winhttp ----------------
// WinHttpCrackUrl(url, length, flags, URL_COMPONENTS *): { size +0, scheme +8/+16, nScheme +20, host +24/+32, port +36,
// user +40/+48, password +56/+64, path +72/+80, extra +88/+96 }. A component with a buffer is copied into it (length
// = its size in, the text length out); with no buffer and a nonzero length it points into the URL.
static int crack_part(uint64_t uc, int off, uint64_t url, uint32_t at, uint32_t n) {
    uint64_t buf = rd64(uc + off); uint32_t len = rd32(uc + off + 8);
    if (!len && !buf) return 1;
    if (buf) {
        if (len <= n) { wr32(uc + off + 8, n + 1); return 0; }
        memcpy(PTR(buf), PTR(url + 2ull * at), 2ull * n); wr16(buf + 2ull * n, 0);
    } else wr64(uc + off, url + 2ull * at);
    wr32(uc + off + 8, n);
    return 1;
}
void I_winhttp_dll_WinHttpCrackUrl(CPU *c) {
    uint64_t url = A0, uc = A3;
    const uint16_t *w = PTR(url);
    uint32_t n = (uint32_t)A1; if (!n) while (w[n]) n++;
    uint32_t i = 0;
    while (i + 2 < n && !(w[i] == ':' && w[i + 1] == '/' && w[i + 2] == '/')) i++;
    if (i + 2 >= n) { set_last_error(12006); RET(0); return; }   // ERROR_WINHTTP_UNRECOGNIZED_SCHEME
    uint32_t scheme_n = i, host = i + 3;
    char sch[8] = {0}; for (uint32_t k = 0; k < scheme_n && k < 7; k++) sch[k] = (char)tolower(w[k]);
    int https = !strcmp(sch, "https");
    if (!https && strcmp(sch, "http")) { set_last_error(12006); RET(0); return; }
    uint32_t end = host; while (end < n && w[end] != '/' && w[end] != '?' && w[end] != '#') end++;
    uint32_t user = host, user_n = 0, pass = 0, pass_n = 0;
    for (uint32_t k = host; k < end; k++) if (w[k] == '@') {
        uint32_t colon = host; while (colon < k && w[colon] != ':') colon++;
        user_n = colon - host; if (colon < k) { pass = colon + 1; pass_n = k - pass; }
        host = k + 1; break;
    }
    uint32_t port_at = host; while (port_at < end && w[port_at] != ':') port_at++;
    uint32_t port = https ? 443 : 80;
    if (port_at < end) { port = 0; for (uint32_t k = port_at + 1; k < end; k++) port = port * 10 + (w[k] - '0'); }
    uint32_t path = end, path_end = end; while (path_end < n && w[path_end] != '?' && w[path_end] != '#') path_end++;
    int ok = 1;
    ok &= crack_part(uc, 8, url, 0, scheme_n);
    wr32(uc + 20, https ? 2 : 1);
    ok &= crack_part(uc, 24, url, host, port_at - host);
    wr16(uc + 36, (uint16_t)port);
    ok &= crack_part(uc, 40, url, user, user_n);
    ok &= crack_part(uc, 56, url, pass, pass_n);
    ok &= crack_part(uc, 72, url, path, path_end - path);
    ok &= crack_part(uc, 88, url, path_end, n - path_end);
    if (!ok) { set_last_error(122); RET(0); return; }
    RET(1);
}
