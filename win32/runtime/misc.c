// The small DLLs: winmm, advapi32, shell32, ole32/oleaut32, gdi32, imm32, iphlpapi, ws2_32, XInput, and the
// not-yet-implemented media and graphics entry points (they fail cleanly and log).
#include <string.h>
#include "rt32.h"
#include <time.h>
#include <sys/stat.h>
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
SHIM(ole32_CoCreateInstance, 5) {   // no COM servers
    const uint8_t *clsid = gp(ARG(0));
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
