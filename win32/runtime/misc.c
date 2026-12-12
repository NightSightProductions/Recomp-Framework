// The small DLLs: winmm, advapi32, shell32, ole32/oleaut32, gdi32, imm32, iphlpapi, ws2_32, XInput, and the
// not-yet-implemented media and graphics entry points (they fail cleanly and log).
#include <string.h>
#include "rt32.h"
#include <time.h>
#include <math.h>
#include <sys/stat.h>
#include <ifaddrs.h>
#include <net/if_dl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "host/time.h"

#define ERROR_FILE_NOT_FOUND 2
#define ERROR_NOT_SUPPORTED 50
#define ERROR_NO_DATA 232
#define ERROR_DEVICE_NOT_CONNECTED 1167
#define E_FAIL 0x80004005u
#define REGDB_E_CLASSNOTREG 0x80040154u
#define MAX_PATH 260

// ---- winmm ----
SHIM(winmm_timeGetTime, 0) {
    return (uint32_t)(host_uptime_ns() / 1000000ull);
}
SHIM(winmm_timeBeginPeriod, 1) {
    return 0;
}
SHIM(winmm_timeEndPeriod, 1) {
    return 0;
}

// ---- advapi32: no registry ----
SHIM(advapi32_RegOpenKeyExA, 5) {
    return ERROR_FILE_NOT_FOUND;
}
SHIM(advapi32_RegQueryValueExA, 6) {
    return ERROR_FILE_NOT_FOUND;
}
SHIM(advapi32_RegCloseKey, 1) {
    return 0;
}

// ---- shell32 ----
SHIM(shell32_SHGetFolderPathA, 5) {
    // CSIDL_PERSONAL (5), CSIDL_APPDATA (0x1A), CSIDL_LOCAL_APPDATA (0x1C)...: all under the app's data folder,
    // which rt_host_path maps back (rt_game.docs_dir -> rt_data_dir)
    const char *docs_dir = rt_game.docs_dir;
    snprintf(G2H(ARG(4)), MAX_PATH, "%s", docs_dir);
    mkdir(rt_data_dir, 0755);
    return 0;
}
SHIM(shell32_DragAcceptFiles, 2) {
    return 0;
}

// ---- ole32 / oleaut32 ----
SHIM(ole32_CoInitialize, 1) {
    return 0;
}
SHIM(ole32_CoUninitialize, 0) {
    return 0;
}
uint32_t rt_dsound_create(void);   // dsound.c
uint32_t rt_dshow_create_graph(void);   // dshow.m
// CLSID_DirectSound {47d4d946-62e8-11cf-93bc-444553540000}
static const uint8_t CLSID_DirectSound[16] = { 0x46, 0xD9, 0xD4, 0x47, 0xE8, 0x62, 0xCF, 0x11,
                                               0x93, 0xBC, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 };
// CLSID_DirectSound8 {3901cc3f-84b5-4fa4-ba35-aa8172b8a09b}
static const uint8_t CLSID_DirectSound8[16] = { 0x3F, 0xCC, 0x01, 0x39, 0xB5, 0x84, 0xA4, 0x4F,
                                                0xBA, 0x35, 0xAA, 0x81, 0x72, 0xB8, 0xA0, 0x9B };
// CLSID_FilterGraph {e436ebb3-524f-11ce-9f53-0020af0ba770}: DirectShow (dshow.m), e.g. Fallout: New Vegas's music
static const uint8_t CLSID_FilterGraph[16] = { 0xB3, 0xEB, 0x36, 0xE4, 0x4F, 0x52, 0xCE, 0x11,
                                               0x9F, 0x53, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70 };
// a new DirectShow filter graph, handing back the interface asked for (riid) through the graph's own QueryInterface
static uint32_t create_filter_graph(CPU *c, uint32_t riid, uint32_t out) {
    uint32_t graph = rt_dshow_create_graph();
    uint32_t vtable = rd32(graph);
    uint32_t query_interface = rd32(vtable);
    uint32_t query_args[3] = { graph, riid, out };
    uint32_t hr = guest_call(c, query_interface, 3, query_args);
    // drop the creation reference: the caller holds what QueryInterface gave
    uint32_t release_args[1] = { graph };
    guest_call(c, rd32(vtable + 8), 1, release_args);
    return hr;
}
SHIM(ole32_CoCreateInstance, 5) {   // no COM servers, except DirectSound and DirectShow when the game asks for them
    const uint8_t *clsid = gp(ARG(0));
    int com_audio_video = (rt_game.features & RT_F_COM_DSOUND_DSHOW) != 0;   // off: not registered, as before
    if (com_audio_video && clsid && ARG(4)) {
        if (!memcmp(clsid, CLSID_DirectSound, 16) || !memcmp(clsid, CLSID_DirectSound8, 16)) {
            wr32(ARG(4), rt_dsound_create());
            return 0;
        }
        if (!memcmp(clsid, CLSID_FilterGraph, 16))
            return create_filter_graph(c, ARG(3), ARG(4));
    }
    if (clsid)
        rt_log(
            "[ole32] CoCreateInstance {%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x} from 0x%x -> not registered",
            *(uint32_t *)clsid, *(uint16_t *)(clsid + 4), *(uint16_t *)(clsid + 6), clsid[8], clsid[9], clsid[10],
            clsid[11], clsid[12], clsid[13], clsid[14], clsid[15], rd32(c->esp));
    if (ARG(4))
        wr32(ARG(4), 0);
    return REGDB_E_CLASSNOTREG;
}
SHIM(ole32_CoSetProxyBlanket, 8) {
    return 0;
}
SHIM(ole32_CoTaskMemAlloc, 1) {
    return gmalloc(ARG(0));
}
SHIM(ole32_CoTaskMemFree, 1) {
    gfree(ARG(0));
    return 0;
}
// a BSTR points just past its 32-bit byte length
#define BSTR_PREFIX 4
SHIM(oleaut32_ord2, 1) {   // SysAllocString: length-prefixed UTF-16
    size_t length = w_len(WSTR(0));
    uint32_t block = gmalloc((uint32_t)(length * 2 + 6));   // prefix, characters, terminator
    wr32(block, (uint32_t)(length * 2));
    memcpy(G2H(block + BSTR_PREFIX), WSTR(0), length * 2);
    wr16(block + BSTR_PREFIX + (uint32_t)length * 2, 0);
    return block + BSTR_PREFIX;
}
SHIM(oleaut32_ord6, 1) {   // SysFreeString
    if (ARG(0))
        gfree(ARG(0) - BSTR_PREFIX);
    return 0;
}

// ---- gdi32 / imm32 ----
SHIM(gdi32_GetStockObject, 1) {
    return 0x50000u + ARG(0);
}
SHIM(imm32_ImmGetContext, 1) {
    return 0;
}
SHIM(imm32_ImmReleaseContext, 2) {
    return 1;
}
SHIM(imm32_ImmGetCompositionStringA, 4) {
    return 0;
}
SHIM(imm32_ImmGetDefaultIMEWnd, 1) {
    return 0;
}

// ---- networking: the game only checks for an adapter ----
// WSADATA (32-bit): wVersion +0, wHighVersion +2, ... (400 bytes)
#define WSADATA_VERSION 0
#define WSADATA_HIGH_VERSION 2
#define WSADATA_SIZE 400
#define WINSOCK_2_2 0x0202
SHIM(ws2_32_ord115, 2) {   // WSAStartup
    if (ARG(1)) {
        memset(G2H(ARG(1)), 0, WSADATA_SIZE);
        wr16(ARG(1) + WSADATA_VERSION, WINSOCK_2_2);
        wr16(ARG(1) + WSADATA_HIGH_VERSION, WINSOCK_2_2);
    }
    return 0;
}
SHIM(ws2_32_ord116, 0) {   // WSACleanup
    return 0;
}
SHIM(iphlpapi_GetAdaptersAddresses, 5) {
    if (ARG(4))
        wr32(ARG(4), 0);
    return ERROR_NO_DATA;
}
SHIM(iphlpapi_GetIfEntry, 1) {
    return ERROR_NOT_SUPPORTED;
}

// ---- XInput 1.4 (ordinals) ----
// XInput on the GameController framework (win64/runtime/gamepad.m, shared with the 64-bit runtime)
int gamepad_state(int user, uint8_t out[16], int guide);
int gamepad_connected(int user);
int gamepad_rumble(int user, uint16_t left, uint16_t right);
// scripted runs (RT_AUTOKEYS pad keys, cocoa32.m): a controller in slot 0 whose buttons are rt_auto_pad, merged with a
// real one if connected
volatile uint16_t rt_auto_pad;
int rt_auto_pad_on;
// XINPUT_STATE: dwPacketNumber +0, Gamepad { wButtons +4, ... } (16 bytes)
SHIM(xinput1_4_ord2, 2) {   // XInputGetState(user, XINPUT_STATE *)
    uint8_t state[16];
    int real = gamepad_state((int)ARG(0), state, 0);
    if (ARG(0) == 0 && rt_auto_pad_on) {
        // XInput changes dwPacketNumber whenever the state changes, and a game may ignore a state whose number it has
        // already seen: count the scripted button changes into it
        static uint32_t scripted_packets;
        static uint16_t last_buttons;
        if (!real)
            memset(state, 0, 16);
        uint16_t buttons;
        memcpy(&buttons, state + 4, 2);
        buttons |= rt_auto_pad;
        memcpy(state + 4, &buttons, 2);
        if (buttons != last_buttons) {
            last_buttons = buttons;
            scripted_packets++;
        }
        uint32_t packet_number;
        memcpy(&packet_number, state, 4);
        packet_number += scripted_packets;
        memcpy(state, &packet_number, 4);
        real = 1;
    }
    if (!real)
        return ERROR_DEVICE_NOT_CONNECTED;
    if (ARG(1))
        memcpy(G2H(ARG(1)), state, 16);
    return 0;
}
#define VIBRATION_LEFT 0
#define VIBRATION_RIGHT 2
SHIM(xinput1_4_ord3, 2) {   // XInputSetState(user, XINPUT_VIBRATION * {left, right})
    uint32_t vibration = ARG(1);
    return gamepad_rumble((int)ARG(0), vibration ? rd16(vibration + VIBRATION_LEFT) : 0,
                          vibration ? rd16(vibration + VIBRATION_RIGHT) : 0)
               ? 0
               : ERROR_DEVICE_NOT_CONNECTED;
}
// XINPUT_CAPABILITIES: Type +0, SubType +1, Flags +2, Gamepad { wButtons +4, triggers +6 / +7, thumbs +8..+15 },
// Vibration { left +16, right +18 }
#define CAPS_TYPE 0
#define CAPS_SUBTYPE 1
#define CAPS_FLAGS 2
#define CAPS_BUTTONS 4
#define CAPS_LEFT_TRIGGER 6
#define CAPS_RIGHT_TRIGGER 7
#define CAPS_THUMBS 8
#define CAPS_LEFT_MOTOR 16
#define CAPS_RIGHT_MOTOR 18
#define CAPS_SIZE 20
#define XINPUT_DEVTYPE_GAMEPAD 1
#define XINPUT_DEVSUBTYPE_GAMEPAD 1
SHIM(xinput1_4_ord4, 3) {   // XInputGetCapabilities(user, flags, XINPUT_CAPABILITIES *): a full standard gamepad
    if (!gamepad_connected((int)ARG(0)) && !(ARG(0) == 0 && rt_auto_pad_on))
        return ERROR_DEVICE_NOT_CONNECTED;
    uint32_t caps = ARG(2);
    if (caps) {
        memset(G2H(caps), 0, CAPS_SIZE);
        wr8(caps + CAPS_TYPE, XINPUT_DEVTYPE_GAMEPAD);
        wr8(caps + CAPS_SUBTYPE, XINPUT_DEVSUBTYPE_GAMEPAD);
        wr16(caps + CAPS_FLAGS, 0x0001);
        wr16(caps + CAPS_BUTTONS, 0xF3FF);
        wr8(caps + CAPS_LEFT_TRIGGER, 0xFF);
        wr8(caps + CAPS_RIGHT_TRIGGER, 0xFF);
        for (int i = 0; i < 4; i++)
            wr16(caps + CAPS_THUMBS + 2 * i, 0xFFC0);
        wr16(caps + CAPS_LEFT_MOTOR, 0xFFFF);
        wr16(caps + CAPS_RIGHT_MOTOR, 0xFFFF);
    }
    return 0;
}
SHIM(xinput1_4_ord5, 1) {   // XInputEnable
    return 0;
}
// gamepad.m's hooks: the game window gets WM_DEVICECHANGE on connects/disconnects
uint64_t rt_last_surface_hwnd;
void win_from_cocoa(uint64_t hwnd, uint32_t msg, uint64_t wp, uint64_t lp) {
    void rt_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
    rt_post_message((uint32_t)hwnd, msg, (uint32_t)wp, (uint32_t)lp);
}

// ---- not yet implemented: fail the way a missing component does on Windows, and say so once ----
#define NOTYET(sym, n, ret, what)                                                                                      \
    SHIM(sym, n) {                                                                                                     \
        static int once;                                                                                               \
        if (!once++)                                                                                                   \
            rt_log("[todo] %s: %s", #sym, what);                                                                       \
        return ret;                                                                                                    \
    }
NOTYET(wmvcore_WMCreateWriter, 2, E_FAIL, "WMCreateWriter")
NOTYET(wmvcore_WMCreateProfileManager, 1, E_FAIL, "WMCreateProfileManager")
NOTYET(avifil32_AVIFileInit, 0, 0, "AVIFileInit")
NOTYET(avifil32_AVIFileExit, 0, 0, "AVIFileExit")
NOTYET(gdiplus_GdiplusStartup, 3, 1, "GDI+ (screenshot encoding) -> GenericError")
NOTYET(gdiplus_GdiplusShutdown, 1, 0, "GdiplusShutdown")
// d3d9: d3d9_bridge.cpp (host d3d9 backends such as DXVK)

// ---- Steam: steam32.c

// ---------------- shell32, the registry's W functions, ole32, oleaut32, psapi, X3DAudio ----------------
SHIM(shell32_CommandLineToArgvW, 2) {   // one LocalAlloc-style block: the pointer array, then the strings
    const uint16_t *line = WSTR(0);
    if (!line) {
        LAST_ERROR = 87;
        return 0;
    }
    size_t length = w_len(line);
    int argc = 0;
    uint16_t *strings = malloc((length + 1) * 2);
    uint32_t starts[128];
    size_t used = 0, position = 0;
    while (position < length && argc < 127) {
        while (position < length && (line[position] == ' ' || line[position] == '\t'))
            position++;
        if (position >= length)
            break;
        starts[argc++] = (uint32_t)used;
        int quoted = 0;
        while (position < length && (quoted || (line[position] != ' ' && line[position] != '\t'))) {
            if (line[position] == '"') {
                quoted = !quoted;
                position++;
                continue;
            }
            strings[used++] = line[position++];
        }
        strings[used++] = 0;
    }
    uint32_t block = gmalloc(4u * (uint32_t)(argc + 1) + 2u * (uint32_t)used + 2),
             string_area = block + 4u * (uint32_t)(argc + 1);
    if (used)
        memcpy(G2H(string_area), strings, used * 2);
    for (int k = 0; k < argc; k++)
        wr32(block + 4u * (uint32_t)k, string_area + 2 * starts[k]);
    wr32(block + 4u * (uint32_t)argc, 0);
    free(strings);
    if (ARG(1))
        wr32(ARG(1), (uint32_t)argc);
    return block;
}
SHIM(shell32_SHGetFolderPathW, 5) {   // same folder as the A version, in UTF-16
    uint16_t wide_path[260];
    utf8_to_w(rt_game.docs_dir, wide_path, 260);
    memcpy(G2H(ARG(4)), wide_path, (w_len(wide_path) + 1) * 2);
    mkdir(rt_data_dir, 0755);
    return 0;
}
SHIM(shell32_ShellExecuteW, 6) {   // (hwnd, verb, file, params, dir, show): log it, report failure (<= 32)
    char file[512] = "";
    if (ARG(2))
        w_to_utf8(WSTR(2), file, sizeof file);
    rt_log("[shell32] ShellExecute %s (not opened)", file);
    return 2;
}
// registry: nothing is stored; every key reads as absent
SHIM(advapi32_RegOpenKeyExW, 5) {
    if (ARG(4))
        wr32(ARG(4), 0);
    return 2;   // ERROR_FILE_NOT_FOUND
}
SHIM(advapi32_RegQueryValueExW, 6) {
    return 2;
}
SHIM(advapi32_RegQueryInfoKeyW, 12) {
    return 2;
}
SHIM(advapi32_RegEnumKeyExA, 8) {
    return 259;   // ERROR_NO_MORE_ITEMS
}
SHIM(advapi32_GetUserNameW, 2) {
    uint16_t wide_name[16];
    utf8_to_w("Player", wide_name, 16);
    uint32_t need = 7;
    if (rd32(ARG(1)) < need) {
        wr32(ARG(1), need);
        LAST_ERROR = 122;
        return 0;
    }
    memcpy(G2H(ARG(0)), wide_name, need * 2);
    wr32(ARG(1), need);
    return 1;
}
// ole32
SHIM(ole32_CoInitializeEx, 2) {
    return 0;
}
SHIM(ole32_CoInitializeSecurity, 9) {
    return 0;
}
SHIM(ole32_CoFreeUnusedLibraries, 0) {
    return 0;
}
SHIM(ole32_CoCreateGuid, 1) {
    for (int i = 0; i < 4; i++)
        wr32(ARG(0) + 4u * (uint32_t)i, arc4random());
    return 0;
}
SHIM(ole32_StringFromGUID2, 3) {   // (guid, buf, cch) -> characters written including the terminator
    const uint8_t *guid = G2H(ARG(0));
    char text[40];
    snprintf(text, sizeof text, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", *(const uint32_t *)guid,
             *(const uint16_t *)(guid + 4), *(const uint16_t *)(guid + 6), guid[8], guid[9], guid[10], guid[11],
             guid[12], guid[13], guid[14], guid[15]);
    if (ARG(2) < 39)
        return 0;
    uint16_t wide_text[40];
    utf8_to_w(text, wide_text, 40);
    memcpy(G2H(ARG(1)), wide_text, 39 * 2);
    return 39;
}
// oleaut32 by ordinal: 7 SysStringLen, 9 VariantClear, 150 SysAllocStringByteLen
SHIM(oleaut32_ord7, 1) {
    return ARG(0) ? rd32(ARG(0) - 4) / 2 : 0;
}
SHIM(oleaut32_ord9, 1) {
    if (ARG(0))
        wr16(ARG(0), 0);
    return 0;   // VT_EMPTY
}
SHIM(oleaut32_ord150, 2) {   // BSTR: length prefix, bytes, two zero bytes
    uint32_t size = ARG(1), block = gmalloc(size + 6);
    if (!block)
        return 0;
    wr32(block, size);
    if (ARG(0))
        memcpy(G2H(block + 4), G2H(ARG(0)), size);
    else
        memset(G2H(block + 4), 0, size);
    wr16(block + 4 + size, 0);
    return block + 4;
}
// psapi
SHIM(psapi_GetPerformanceInfo, 2) {   // PERFORMANCE_INFORMATION (14 DWORDs on 32-bit), in 4 KiB pages
    uint32_t info = ARG(0);
    memset(G2H(info), 0, 56);
    wr32(info, 56);
    wr32(info + 8, 8u << 18);
    wr32(info + 16, 4u << 18);
    wr32(info + 20, 3u << 18);
    wr32(info + 40, 4096);
    wr32(info + 48, 100);
    wr32(info + 52, 1000);
    return 1;
}
SHIM(psapi_GetProcessMemoryInfo, 3) {   // PROCESS_MEMORY_COUNTERS (10 DWORDs)
    uint32_t counters = ARG(1);
    memset(G2H(counters), 0, 40);
    wr32(counters, 40);
    wr32(counters + 8, 1u << 30);
    wr32(counters + 12, 512u << 20);
    wr32(counters + 32, 512u << 20);
    wr32(counters + 36, 1u << 30);
    return 1;
}
// X3DAudio 1.7 (cdecl): positional audio math, reduced to what keeps a sound's loudness right: an inverse-distance gain
// on every channel, with no panning and no doppler shift (a sound is as loud on the left as on the right)
CSHIM(x3daudio1_7_X3DAudioInitialize) {   // (speaker mask, speed of sound, X3DAUDIO_HANDLE out[20 bytes])
    if (ARG(2)) {
        memset(G2H(ARG(2)), 0, 20);
        wr32(ARG(2), ARG(0));
    }
    return 0;
}
CSHIM(x3daudio1_7_X3DAudioCalculate) {   // (handle, listener, emitter, flags, dsp settings)
    uint32_t listener = ARG(1), emitter = ARG(2), dsp = ARG(4);
    if (!dsp)
        return 0;
    float listener_x = rdsf(listener + 24), listener_y = rdsf(listener + 28), listener_z = rdsf(listener + 32);
    float emitter_x = rdsf(emitter + 28), emitter_y = rdsf(emitter + 32), emitter_z = rdsf(emitter + 36),
          scaler = rdsf(emitter + 92);
    float dx = emitter_x - listener_x, dy = emitter_y - listener_y, dz = emitter_z - listener_z,
          distance = sqrtf(dx * dx + dy * dy + dz * dz);
    if (!(scaler > 0))
        scaler = 1;
    float gain = distance > scaler ? scaler / distance : 1.0f;
    uint32_t matrix = rd32(dsp), source_channels = rd32(dsp + 8), destination_channels = rd32(dsp + 12);
    if (matrix)
        for (uint32_t i = 0; i < source_channels * destination_channels && i < 64; i++) {
            float coefficient = gain;
            uint32_t bits;
            memcpy(&bits, &coefficient, 4);
            wr32(matrix + 4 * i, bits);
        }
    float one = 1.0f, zero = 0.0f;
    uint32_t one_bits, zero_bits;
    memcpy(&one_bits, &one, 4);
    memcpy(&zero_bits, &zero, 4);
    wr32(dsp + 16, one_bits);   // LPFDirectCoefficient
    wr32(dsp + 20, one_bits);   // LPFReverbCoefficient
    wr32(dsp + 24, zero_bits);   // ReverbLevel
    wr32(dsp + 28, one_bits);   // DopplerFactor
    uint32_t distance_bits;
    memcpy(&distance_bits, &distance, 4);
    wr32(dsp + 36, distance_bits);
    return 0;
}
CSHIM(xapofx1_5_CreateFX) {
    if (ARG(1))
        wr32(ARG(1), 0);
    return 0x80004005u;   // E_FAIL: no XAPO effects
}

// ---------------- gdi32 and imm32 placeholders ----------------
// The game draws with Direct3D; these cover window-creation and font probing. Handles are dummies.
WEAK_SHIM(gdi32_DeleteObject, 1) {
    return 1;
}
WEAK_SHIM(gdi32_GetObjectW, 3) {
    if (ARG(2) && ARG(1))
        memset(G2H(ARG(2)), 0, ARG(1));
    return 0;
}
WEAK_SHIM(gdi32_TextOutW, 5) {
    return 1;
}
WEAK_SHIM(gdi32_SetTextColor, 2) {
    return 0;
}
WEAK_SHIM(gdi32_SetBkMode, 2) {
    return 1;
}
WEAK_SHIM(gdi32_SetBkColor, 2) {
    return 0;
}
WEAK_SHIM(gdi32_SelectObject, 2) {
    return 0x80001;
}
WEAK_SHIM(gdi32_DeleteDC, 1) {
    return 1;
}
SHIM(gdi32_GetTextExtentPoint32W, 4) {
    wr32(ARG(3), 8 * ARG(2));
    wr32(ARG(3) + 4, 16);
    return 1;
}
WEAK_SHIM(gdi32_CreateCompatibleDC, 1) {
    return 0x80002;
}
WEAK_SHIM(gdi32_CreateCompatibleBitmap, 3) {
    return 0x80003;
}
WEAK_SHIM(gdi32_GetDIBits, 7) {
    return 0;
}
WEAK_SHIM(gdi32_CreateFontIndirectW, 1) {
    return 0x80004;
}
SHIM(gdi32_CreateDCA, 4) {
    return 0x80005;
}
SHIM(gdi32_ChoosePixelFormat, 2) {
    return 1;
}
SHIM(gdi32_SetPixelFormat, 3) {
    return 1;
}
SHIM(gdi32_SwapBuffers, 1) {
    return 1;
}
// imm32: no input method editor (typed text arrives as WM_CHAR)
SHIM(imm32_ImmGetConversionStatus, 3) {
    if (ARG(1))
        wr32(ARG(1), 0);
    if (ARG(2))
        wr32(ARG(2), 0);
    return 1;
}
SHIM(imm32_ImmIsUIMessageW, 4) {
    return 0;
}
SHIM(imm32_ImmCreateContext, 0) {
    return 0x90001;
}
SHIM(imm32_ImmDestroyContext, 1) {
    return 1;
}
SHIM(imm32_ImmGetCompositionStringW, 4) {
    return 0;
}
SHIM(imm32_ImmAssociateContext, 2) {
    return 0;
}
SHIM(imm32_ImmAssociateContextEx, 3) {
    return 1;
}
SHIM(imm32_ImmGetOpenStatus, 1) {
    return 0;
}
SHIM(imm32_ImmSetOpenStatus, 2) {
    return 1;
}
SHIM(imm32_ImmGetIMEFileNameA, 3) {
    return 0;
}
SHIM(imm32_ImmGetProperty, 2) {
    return 0;
}
SHIM(imm32_ImmSetCompositionStringW, 6) {
    return 0;
}
SHIM(imm32_ImmGetCandidateListW, 4) {
    return 0;
}
SHIM(imm32_ImmSetConversionStatus, 3) {
    return 1;
}
SHIM(imm32_ImmNotifyIME, 4) {
    return 1;
}
SHIM(imm32_ImmSetCompositionWindow, 2) {
    return 1;
}
SHIM(imm32_ImmSetCandidateWindow, 2) {
    return 1;
}
SHIM(imm32_ImmGetVirtualKey, 1) {
    return 0;
}

// ---------------- the network adapter (GetAdaptersInfo), XInput 1.3 ----------------
// One Ethernet adapter: the Mac's primary IPv4 address, and a MAC address that is stable for this Mac but is not its
// real one (a hash of it, marked locally administered), so a game that uses the MAC as a machine ID sees the same ID
// every run without the hardware address leaving the machine.
static void primary_if(char ip[16], uint8_t mac[6]) {
    struct ifaddrs *interfaces = NULL, *interface;
    uint8_t real_mac[6] = { 0 };
    snprintf(ip, 16, "127.0.0.1");
    if (!getifaddrs(&interfaces)) {
        for (interface = interfaces; interface; interface = interface->ifa_next) {
            if (!interface->ifa_addr || strcmp(interface->ifa_name, "en0"))
                continue;
            if (interface->ifa_addr->sa_family == AF_INET)
                inet_ntop(AF_INET, &((struct sockaddr_in *)interface->ifa_addr)->sin_addr, ip, 16);
            if (interface->ifa_addr->sa_family == AF_LINK) {
                struct sockaddr_dl *link = (struct sockaddr_dl *)interface->ifa_addr;
                if (link->sdl_alen == 6)
                    memcpy(real_mac, LLADDR(link), 6);
            }
        }
        freeifaddrs(interfaces);
    }
    uint64_t hash = 1469598103934665603ull;   // FNV-1a over the real address and a fixed salt
    const char *salt = "recomp-framework-mac";
    for (int i = 0; i < 6; i++) {
        hash ^= real_mac[i];
        hash *= 1099511628211ull;
    }
    for (const char *cursor = salt; *cursor; cursor++) {
        hash ^= (uint8_t)*cursor;
        hash *= 1099511628211ull;
    }
    for (int i = 0; i < 6; i++)
        mac[i] = (uint8_t)(hash >> (8 * i));
    mac[0] = (uint8_t)((mac[0] & 0xFC) | 0x02);   // unicast, locally administered
}
SHIM(iphlpapi_GetAdaptersInfo, 2) {   // (IP_ADAPTER_INFO *buf, ULONG *size): 648 bytes per adapter (64-bit time_t)
    uint32_t info = ARG(0), size = ARG(1);
    if (!size)
        return 87;
    if (!info || rd32(size) < 648) {
        wr32(size, 648);
        return 111;   // ERROR_BUFFER_OVERFLOW
    }
    char ip[16];
    uint8_t mac[6];
    primary_if(ip, mac);
    memset(G2H(info), 0, 648);
    wr32(info + 4, 1);   // ComboIndex
    snprintf(G2H(info + 8), 260, "{4D36E972-E325-11CE-BFC1-08002BE10318}");
    snprintf(G2H(info + 268), 132, "Ethernet Adapter");
    wr32(info + 400, 6);   // AddressLength
    memcpy(G2H(info + 404), mac, 6);   // Address
    wr32(info + 412, 1);   // Index
    wr32(info + 416, 6);   // Type: MIB_IF_TYPE_ETHERNET
    snprintf(G2H(info + 432), 16, "%s", ip);   // IpAddressList: address
    snprintf(G2H(info + 448), 16, "255.255.255.0");   // and mask
    snprintf(G2H(info + 472), 16, "0.0.0.0");   // GatewayList: address
    snprintf(G2H(info + 488), 16, "0.0.0.0");   // and mask
    return 0;
}
// XInput 1.3 has the same ordinals as 1.4: 2 XInputGetState, 3 XInputSetState
void I_xinput1_4_ord2(CPU *);
void I_xinput1_4_ord3(CPU *);
void I_xinput1_3_ord2(CPU *c) {
    I_xinput1_4_ord2(c);
}
void I_xinput1_3_ord3(CPU *c) {
    I_xinput1_4_ord3(c);
}

// ---------------- delay-loaded DLLs that "load" but offer nothing ----------------
void rt_register_export(const char *dll, const char *name, gfn fn);   // imports.c
// A delay-loaded DLL that LoadLibrary refuses ends the game (the delay-load helper raises 0xC06D007E), so these load
// and their functions fail the way a missing feature does: no DXGI/D3D11 (the game falls back to D3D9), no OpenGL,
// no PhysX SDK. Reached through GetProcAddress (registered exports), not through the import table.
SHIM(dxgi_CreateDXGIFactory, 2) {
    if (ARG(1))
        wr32(ARG(1), 0);
    return 0x887A0004u;   // DXGI_ERROR_UNSUPPORTED
}
SHIM(d3d11_D3D11CreateDevice, 10) {
    if (ARG(7))
        wr32(ARG(7), 0);
    if (ARG(8))
        wr32(ARG(8), 0);
    if (ARG(9))
        wr32(ARG(9), 0);
    return 0x887A0004u;
}
SHIM(opengl32_wglCreateContext, 1) {
    return 0;
}
SHIM(opengl32_wglDeleteContext, 1) {
    return 0;
}
SHIM(opengl32_wglMakeCurrent, 2) {
    return 0;
}
SHIM(opengl32_wglShareLists, 2) {
    return 0;
}
SHIM(opengl32_wglGetProcAddress, 1) {
    return 0;
}
// PhysX 2.8 loader (cdecl): no SDK, as on a PC without the PhysX system software. A game that can't run without
// PhysX has its PhysXLoader and PhysXCore recompiled with it (MODULES in win32.mk) instead.
CSHIM(physxloader_NxCreatePhysicsSDK) {   // (version, allocator, output stream, desc, NxSDKCreateError *)
    rt_log("[physx] NxCreatePhysicsSDK(version 0x%x): no PhysX SDK", ARG(0));
    if (ARG(4))
        wr32(ARG(4), 1);   // NXCE_PHYSX_NOT_FOUND
    return 0;
}
CSHIM(physxloader_NxGetPhysicsSDK) {
    return 0;
}
CSHIM(physxloader_NxReleasePhysicsSDK) {
    return 0;
}
CSHIM(physxloader_NxGetCookingLib) {
    return 0;
}
CSHIM(physxloader_NxGetUtilLib) {
    return 0;
}
CSHIM(physxloader_NxGetPhysicsSDKAllocator) {
    return 0;
}
__attribute__((constructor)) static void register_delay_dlls(void) {
#define REGISTER(dll, name)                                                                                            \
    do {                                                                                                               \
        void I_##dll##_##name(CPU *);                                                                                  \
        rt_register_export(#dll, #name, I_##dll##_##name);                                                             \
    } while (0)
    REGISTER(dxgi, CreateDXGIFactory);
    REGISTER(d3d11, D3D11CreateDevice);
    REGISTER(opengl32, wglCreateContext);
    REGISTER(opengl32, wglDeleteContext);
    REGISTER(opengl32, wglMakeCurrent);
    REGISTER(opengl32, wglShareLists);
    REGISTER(opengl32, wglGetProcAddress);
    REGISTER(physxloader, NxCreatePhysicsSDK);
    REGISTER(physxloader, NxGetPhysicsSDK);
    REGISTER(physxloader, NxReleasePhysicsSDK);
    REGISTER(physxloader, NxGetCookingLib);
    REGISTER(physxloader, NxGetUtilLib);
    REGISTER(physxloader, NxGetPhysicsSDKAllocator);
#undef REGISTER
}

// ---------------- event logging, bitmaps and device caps, window stations ----------------
SHIM(advapi32_RegisterEventSourceA, 2) {
    return 0x91001;
}
SHIM(advapi32_ReportEventA, 9) {
    return 1;
}
SHIM(advapi32_DeregisterEventSource, 1) {
    return 1;
}
WEAK_SHIM(gdi32_BitBlt, 9) {
    return 1;
}
SHIM(gdi32_GetBitmapBits, 3) {
    return 0;
}
WEAK_SHIM(gdi32_GetObjectA, 3) {
    if (ARG(2) && ARG(1))
        memset(G2H(ARG(2)), 0, ARG(1));
    return 0;
}
WEAK_SHIM(gdi32_GetDeviceCaps, 2) {
    extern int rt_screen_w, rt_screen_h;
    switch (ARG(1)) {
    case 8:   // HORZRES
        return (uint32_t)rt_screen_w;
    case 10:   // VERTRES
        return (uint32_t)rt_screen_h;
    case 12:   // BITSPIXEL
        return 32;
    case 14:   // PLANES
        return 1;
    case 88:   // LOGPIXELSX
    case 90:   // LOGPIXELSY
        return 96;
    case 116:   // VREFRESH
        return 60;
    default:
        return 0;
    }
}
WEAK_SHIM(user32_GetDesktopWindow, 0) {
    return 0x10000;
}
SHIM(user32_GetProcessWindowStation, 0) {
    return 0x92001;
}
SHIM(user32_GetUserObjectInformationW, 5) {   // UOI_FLAGS: an interactive window station (WSF_VISIBLE)
    if (ARG(1) == 1 && ARG(3) >= 12) {
        wr32(ARG(2), 0);
        wr32(ARG(2) + 4, 0);
        wr32(ARG(2) + 8, 1);
        if (ARG(4))
            wr32(ARG(4), 12);
        return 1;
    }
    if (ARG(4))
        wr32(ARG(4), 0);
    return 0;
}

// ---------------- d3dx9_43 ----------------
// D3DXMatrixInverse(D3DXMATRIX *out, float *determinant, const D3DXMATRIX *m) -> out, or NULL for a singular
// matrix (out untouched). 4x4 floats; cofactor expansion in doubles (out may alias m).
SHIM(d3dx9_43_D3DXMatrixInverse, 3) {
    float input[16];
    memcpy(input, G2H(ARG(2)), sizeof input);
    double m[16], inv[16];
    for (int i = 0; i < 16; i++)
        m[i] = input[i];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] +
             m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] -
             m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] +
             m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] -
              m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] -
             m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] +
             m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] -
             m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] +
              m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] +
             m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] -
             m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] +
              m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] -
              m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] -
             m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] +
             m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] -
              m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] -
              m[8] * m[2] * m[5];
    double determinant = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (ARG(1)) {
        float determinant_float = (float)determinant;
        memcpy(G2H(ARG(1)), &determinant_float, 4);
    }
    if (determinant == 0.0)
        return 0;
    float out[16];
    for (int i = 0; i < 16; i++)
        out[i] = (float)(inv[i] / determinant);
    memcpy(G2H(ARG(0)), out, sizeof out);
    return ARG(0);
}

// ---- user name, ShellExecuteA, common controls ----
SHIM(advapi32_GetUserNameA, 2) {   // (buffer, DWORD *size in/out, counting the terminator)
    const char *name = "Player";
    uint32_t need = (uint32_t)strlen(name) + 1;
    if (!ARG(1))
        return 0;
    if (!ARG(0) || rd32(ARG(1)) < need) {
        wr32(ARG(1), need);
        return 0;
    }
    memcpy(G2H(ARG(0)), name, need);
    wr32(ARG(1), need);
    return 1;
}
SHIM(shell32_ShellExecuteA, 6) {   // opening a web page or file from the game: not done; > 32 would mean success
    rt_log("[shell32] ShellExecuteA %s %s: ignored", ARG(1) ? STR(1) : "(open)", ARG(2) ? STR(2) : "");
    return 2;   // SE_ERR_FNF
}
SHIM(comctl32_InitCommonControlsEx, 1) {
    return 1;
}
SHIM(comctl32_ImageList_LoadImageA, 7) {
    return 0;
}
SHIM(comctl32_ImageList_Destroy, 1) {
    return 1;
}
