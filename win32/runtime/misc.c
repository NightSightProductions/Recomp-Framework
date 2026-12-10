#include <string.h>
// The small DLLs: winmm, advapi32, shell32, ole32/oleaut32, gdi32, imm32, iphlpapi, ws2_32, XInput, DirectInput,
// Steam (offline), and the not-yet-implemented media and graphics entry points (they fail cleanly and log).
#include "rt32.h"
#include <time.h>
#include <sys/stat.h>
#include <mach/mach_time.h>

// ---- winmm ----
SHIM(winmm_timeGetTime, 0) {
    static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
    return (uint32_t)(mach_absolute_time() * tb.numer / tb.denom / 1000000ull);
}
SHIM(winmm_timeBeginPeriod, 1) { return 0; }
SHIM(winmm_timeEndPeriod, 1) { return 0; }

// ---- advapi32: no registry ----
SHIM(advapi32_RegOpenKeyExA, 5) { return 2; }   // ERROR_FILE_NOT_FOUND
SHIM(advapi32_RegQueryValueExA, 6) { return 2; }
SHIM(advapi32_RegCloseKey, 1) { return 0; }

// ---- shell32 ----
SHIM(shell32_SHGetFolderPathA, 5) {
    // CSIDL_PERSONAL (5), CSIDL_APPDATA (0x1A), CSIDL_LOCAL_APPDATA (0x1C)...: all under the app's data folder,
    // which rt_host_path maps back (rt_game.docs_dir -> rt_data_dir)
    const char *p = rt_game.docs_dir;
    snprintf(G2H(ARG(4)), 260, "%s", p);
    mkdir(rt_data_dir, 0755);
    return 0;
}
SHIM(shell32_DragAcceptFiles, 2) { return 0; }

// ---- shlwapi: path existence checks (the launcher probes for its assets before loading them) ----
static int host_stat_w(const uint16_t *w, struct stat *st) {
    char u[1024], p[1024];
    w_to_utf8(w, u, sizeof u);
    return stat(rt_host_path(u, p, sizeof p), st);
}
SHIM(shlwapi_PathFileExistsW, 1) { struct stat st; return WSTR(0) && host_stat_w(WSTR(0), &st) == 0; }
SHIM(shlwapi_PathIsDirectoryW, 1) { struct stat st; return WSTR(0) && host_stat_w(WSTR(0), &st) == 0 && S_ISDIR(st.st_mode); }


// ---- ole32 / oleaut32 ----
SHIM(ole32_CoInitialize, 1) { return 0; }
SHIM(ole32_CoInitializeEx, 2) { return 0; }
SHIM(ole32_CoUninitialize, 0) { return 0; }
static _Thread_local unsigned ro_refs;
SHIM(advapi32_RegisterTraceGuidsW, 8) {
    if (!ARG(7)) return 87;
    wr64(ARG(7), 1); return 0; // registered, no tracing sessions enabled
}
SHIM(advapi32_UnregisterTraceGuids, 2) { return 0; }
SHIM(advapi32_TraceEvent, 3) { return 0; }
RAWSHIM(advapi32_GetTraceLoggerHandle) { c->eax = 0xffffffffu; c->edx = 0xffffffffu; c->esp += 4; }
SHIM(advapi32_GetTraceEnableLevel, 2) { return 0; }
SHIM(advapi32_GetTraceEnableFlags, 2) { return 0; }
static _Thread_local uint32_t ro_mode;
SHIM(combase_RoInitialize, 1) {
    if (ARG(0) > 1) return 0x80070057u;
    if (ro_refs && ro_mode != ARG(0)) return 0x80010106u;
    ro_mode = ARG(0); return ro_refs++ ? 1 : 0;
}
SHIM(combase_RoUninitialize, 0) { if (ro_refs) ro_refs--; return 0; }
__attribute__((constructor)) static void combase_exports(void) {
    extern void rt_register_export(const char *, const char *, gfn);
    rt_register_export("combase", "RoInitialize", I_combase_RoInitialize);
    rt_register_export("combase", "RoUninitialize", I_combase_RoUninitialize);
    rt_register_export("advapi32", "RegisterTraceGuidsW", I_advapi32_RegisterTraceGuidsW);
    rt_register_export("advapi32", "UnregisterTraceGuids", I_advapi32_UnregisterTraceGuids);
    rt_register_export("advapi32", "TraceEvent", I_advapi32_TraceEvent);
    rt_register_export("advapi32", "GetTraceLoggerHandle", I_advapi32_GetTraceLoggerHandle);
    rt_register_export("advapi32", "GetTraceEnableLevel", I_advapi32_GetTraceEnableLevel);
    rt_register_export("advapi32", "GetTraceEnableFlags", I_advapi32_GetTraceEnableFlags);
}
SHIM(ole32_CoCreateInstance, 5) {   // no COM servers except the audio engine: REGDB_E_CLASSNOTREG
    // The CRIWARE audio layer creates XAudio2 through CoCreateInstance (CLSID_XAudio2), not XAudio2Create.
    extern uint32_t xaudio2_cocreate(uint32_t clsid, uint32_t iid, uint32_t ppv);
    uint32_t hr = xaudio2_cocreate(ARG(0), ARG(3), ARG(4));
    if (hr != 0x80040154u) return hr;   // REGDB_E_CLASSNOTREG: not an audio class, keep looking
    const uint8_t *g = gp(ARG(0));
    if (g) rt_log("[ole32] CoCreateInstance {%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x} from 0x%x -> not registered",
                  *(uint32_t *)g, *(uint16_t *)(g + 4), *(uint16_t *)(g + 6), g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15], rd32(c->esp));
    if (ARG(4)) wr32(ARG(4), 0);
    return 0x80040154u;
}
SHIM(ole32_CoSetProxyBlanket, 8) { return 0; }
SHIM(ole32_CoTaskMemAlloc, 1) { return gmalloc(ARG(0)); }
SHIM(ole32_CoTaskMemFree, 1) { gfree(ARG(0)); return 0; }
SHIM(oleaut32_ord2, 1) {   // SysAllocString: length-prefixed UTF-16
    size_t n = w_len(WSTR(0));
    uint32_t p = gmalloc((uint32_t)(n * 2 + 6));
    wr32(p, (uint32_t)(n * 2)); memcpy(G2H(p + 4), WSTR(0), n * 2); wr16(p + 4 + (uint32_t)n * 2, 0);
    return p + 4;
}
SHIM(oleaut32_ord6, 1) { if (ARG(0)) gfree(ARG(0) - 4); return 0; }   // SysFreeString

// ---- gdi32 / imm32 ----
SHIM(gdi32_GetStockObject, 1) { return 0x50000u + ARG(0); }
SHIM(imm32_ImmGetContext, 1) { return 0; }
SHIM(imm32_ImmReleaseContext, 2) { return 1; }
SHIM(imm32_ImmGetCompositionStringA, 4) { return 0; }
SHIM(imm32_ImmGetDefaultIMEWnd, 1) { return 0; }

// ---- networking: the game only checks for an adapter ----
SHIM(ws2_32_ord115, 2) { if (ARG(1)) { memset(G2H(ARG(1)), 0, 400); wr16(ARG(1), 0x0202); wr16(ARG(1) + 2, 0x0202); } return 0; }   // WSAStartup
SHIM(ws2_32_ord116, 0) { return 0; }                                                                                              // WSACleanup
SHIM(iphlpapi_GetAdaptersAddresses, 5) { if (ARG(4)) wr32(ARG(4), 0); return 232; }   // ERROR_NO_DATA
SHIM(iphlpapi_GetIfEntry, 1) { return 50; }   // ERROR_NOT_SUPPORTED

// ---- XInput 1.4 (ordinals): no controller yet (GameController bridge comes with the input layer) ----
// XInput on the GameController framework (framework/runtime/gamepad.m, shared with the 64-bit runtime)
int gamepad_state(int user, uint8_t out[16], int guide);
int gamepad_connected(int user);
int gamepad_rumble(int user, uint16_t left, uint16_t right);
// scripted runs (RT_AUTOKEYS pad keys / RT_INPUT_SCRIPT, cocoa32.m + input_script.c): a controller in slot 0
// whose state is the script overlay, merged with a real one if connected
volatile uint16_t rt_auto_pad; int rt_auto_pad_on;
extern volatile uint16_t rt_script_buttons; extern int rt_script_pad_on;
extern volatile uint8_t rt_script_lt, rt_script_rt;
extern volatile int16_t rt_script_lx, rt_script_ly, rt_script_rx, rt_script_ry;
SHIM(xinput1_4_ord2, 2) {   // XInputGetState(user, XINPUT_STATE *)
    uint8_t st[16];
    int real = gamepad_state((int)ARG(0), st, 0);
    if (ARG(0) == 0 && (rt_auto_pad_on || rt_script_pad_on)) {
        static uint32_t pkt; static uint8_t last[16]; static int have;
        if (!real) memset(st, 0, 16);
        uint16_t b; memcpy(&b, st + 4, 2); b |= rt_auto_pad | rt_script_buttons; memcpy(st + 4, &b, 2);
        if (rt_script_lt) st[6] = rt_script_lt;
        if (rt_script_rt) st[7] = rt_script_rt;
        if (rt_script_lx || rt_script_ly) { memcpy(st + 8, (const void *)&rt_script_lx, 2); memcpy(st + 10, (const void *)&rt_script_ly, 2); }
        if (rt_script_rx || rt_script_ry) { memcpy(st + 12, (const void *)&rt_script_rx, 2); memcpy(st + 14, (const void *)&rt_script_ry, 2); }
        if (!have || memcmp(st, last, 16)) { memcpy(last, st, 16); have = 1; pkt++; }
        uint32_t pk; memcpy(&pk, st, 4); pk += pkt; memcpy(st, &pk, 4);
        real = 1;
    }
    if (!real) return 1167;    // ERROR_DEVICE_NOT_CONNECTED
    if (ARG(1)) memcpy(G2H(ARG(1)), st, 16);
    return 0;
}
SHIM(xinput1_4_ord3, 2) {   // XInputSetState(user, XINPUT_VIBRATION * {left, right})
    uint32_t v = ARG(1);
    return gamepad_rumble((int)ARG(0), v ? rd16(v) : 0, v ? rd16(v + 2) : 0) ? 0 : 1167;
}
SHIM(xinput1_4_ord4, 3) {   // XInputGetCapabilities(user, flags, XINPUT_CAPABILITIES *): a full standard gamepad
    if (!gamepad_connected((int)ARG(0)) && !(ARG(0) == 0 && (rt_auto_pad_on || rt_script_pad_on))) return 1167;
    uint32_t p = ARG(2);
    if (p) {
        memset(G2H(p), 0, 20);
        wr8(p, 1); wr8(p + 1, 1); wr16(p + 2, 0x0001);
        wr16(p + 4, 0xF3FF); wr8(p + 6, 0xFF); wr8(p + 7, 0xFF);
        for (int i = 0; i < 4; i++) wr16(p + 8 + 2 * i, 0xFFC0);
        wr16(p + 16, 0xFFFF); wr16(p + 18, 0xFFFF);
    }
    return 0;
}
SHIM(xinput1_4_ord5, 1) { return 0; }      // XInputEnable
RAWSHIM(xinput1_3_ord2) { I_xinput1_4_ord2(c); }
RAWSHIM(xinput1_3_ord3) { I_xinput1_4_ord3(c); }
RAWSHIM(xinput1_3_ord4) { I_xinput1_4_ord4(c); }
RAWSHIM(xinput1_3_ord5) { I_xinput1_4_ord5(c); }
// gamepad.m's hooks: the game window gets WM_DEVICECHANGE on connects/disconnects
uint64_t rt_last_surface_hwnd;
void win_from_cocoa(uint64_t h, uint32_t msg, uint64_t wp, uint64_t lp) {
    void rt_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
    rt_post_message((uint32_t)h, msg, (uint32_t)wp, (uint32_t)lp);
}

// ---- not yet implemented: fail the way a missing component does on Windows, and say so once ----
#define NOTYET(sym, n, ret, what) SHIM(sym, n) { static int once; if (!once++) rt_log("[todo] %s: %s", #sym, what); return ret; }
NOTYET(wmvcore_WMCreateWriter, 2, 0x80004005u, "WMCreateWriter")
NOTYET(wmvcore_WMCreateProfileManager, 1, 0x80004005u, "WMCreateProfileManager")
NOTYET(avifil32_AVIFileInit, 0, 0, "AVIFileInit")
NOTYET(avifil32_AVIFileExit, 0, 0, "AVIFileExit")
NOTYET(gdiplus_GdiplusStartup, 3, 1, "GDI+ (screenshot encoding) -> GenericError")
NOTYET(gdiplus_GdiplusShutdown, 1, 0, "GdiplusShutdown")
// d3d9: d3d9_bridge.cpp (host d3d9 backends such as DXVK)

// ---- Steam: steam32.c
