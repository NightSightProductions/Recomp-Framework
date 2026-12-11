// Game controllers and COM: XInput (imported by ordinal) on the GameController framework (gamepad.m);
// ole32's CoCreateInstance hands out the audio objects and reports "class not registered" for the rest.
#include "rt.h"

#define ERROR_DEVICE_NOT_CONNECTED 1167
#define ERROR_EMPTY 4306
#define E_INVALIDARG 0x80070057u

#define XINPUT_STATE_SIZE 16
#define XUSER_MAX_COUNT 4
#define XUSER_INDEX_ANY 0xFF

// XINPUT_CAPABILITIES: Type, SubType, Flags, then an XINPUT_GAMEPAD of the supported buttons and axes, then an
// XINPUT_VIBRATION of the supported motor speeds
#define CAPS_TYPE 0
#define CAPS_SUBTYPE 1
#define CAPS_FLAGS 2
#define CAPS_BUTTONS 4
#define CAPS_LEFT_TRIGGER 6
#define CAPS_RIGHT_TRIGGER 7
#define CAPS_THUMBS 8   // four 16-bit axes
#define CAPS_LEFT_MOTOR 16
#define CAPS_RIGHT_MOTOR 18
#define CAPS_SIZE 20
#define XINPUT_DEVTYPE_GAMEPAD 1
#define XINPUT_DEVSUBTYPE_GAMEPAD 1
#define XINPUT_CAPS_FFB_SUPPORTED 0x0001
#define ALL_BUTTONS 0xF3FF   // every XINPUT_GAMEPAD button bit
#define THUMB_RESOLUTION 0xFFC0   // the axis bits the gamepad reports

int gamepad_state(int user, uint8_t out[16], int guide);
int gamepad_connected(int user);
int gamepad_rumble(int user, uint16_t left, uint16_t right);
void gamepad_battery(int user, uint8_t *type, uint8_t *level);

// ---------------- xinput1_4.dll ----------------
// XInputGetState(user, XINPUT_STATE*); #100 XInputGetStateEx also reports the Guide button
static void get_state(CPU *c, int guide) {
    uint8_t state[XINPUT_STATE_SIZE];
    static int logged_call;
    static int logged_ok;
    if (!logged_call) {
        logged_call = 1;
        rt_log("[xinput] first XInputGetState(user %u)\n", (uint32_t)A0);
    }
    if (!gamepad_state((int)(uint32_t)A0, state, guide)) {
        RET(ERROR_DEVICE_NOT_CONNECTED);
        return;
    }
    if (!logged_ok) {
        logged_ok = 1;
        rt_log("[xinput] controller %u reported to the game\n", (uint32_t)A0);
    }
    if (A1)
        memcpy(PTR(A1), state, XINPUT_STATE_SIZE);
    RET(0);
}
// XInputSetState(user, XINPUT_VIBRATION* { wLeftMotorSpeed, wRightMotorSpeed })
static void set_state(CPU *c) {
    uint16_t left = A1 ? rd16(A1) : 0;
    uint16_t right = A1 ? rd16(A1 + 2) : 0;
    RET(gamepad_rumble((int)(uint32_t)A0, left, right) ? 0 : ERROR_DEVICE_NOT_CONNECTED);
}
// XInputGetCapabilities(user, flags, XINPUT_CAPABILITIES*): a standard gamepad with every button and axis and both
// motors
static void get_caps(CPU *c) {
    if (!gamepad_connected((int)(uint32_t)A0)) {
        RET(ERROR_DEVICE_NOT_CONNECTED);
        return;
    }
    uint64_t caps = A2;
    if (caps) {
        memset(PTR(caps), 0, CAPS_SIZE);
        wr8(caps + CAPS_TYPE, XINPUT_DEVTYPE_GAMEPAD);
        wr8(caps + CAPS_SUBTYPE, XINPUT_DEVSUBTYPE_GAMEPAD);
        wr16(caps + CAPS_FLAGS, XINPUT_CAPS_FFB_SUPPORTED);
        wr16(caps + CAPS_BUTTONS, ALL_BUTTONS);
        wr8(caps + CAPS_LEFT_TRIGGER, 0xFF);
        wr8(caps + CAPS_RIGHT_TRIGGER, 0xFF);
        for (int i = 0; i < 4; i++)
            wr16(caps + CAPS_THUMBS + 2 * i, THUMB_RESOLUTION);
        wr16(caps + CAPS_LEFT_MOTOR, 0xFFFF);
        wr16(caps + CAPS_RIGHT_MOTOR, 0xFFFF);
    }
    RET(0);
}
// XInputGetBatteryInformation(user, devType, XINPUT_BATTERY_INFORMATION* { BatteryType, BatteryLevel })
static void get_battery(CPU *c) {
    if (!gamepad_connected((int)(uint32_t)A0)) {
        RET(ERROR_DEVICE_NOT_CONNECTED);
        return;
    }
    uint8_t type;
    uint8_t level;
    gamepad_battery((int)(uint32_t)A0, &type, &level);
    if (A2) {
        wr8(A2, type);
        wr8(A2 + 1, level);
    }
    RET(0);
}
// XInputGetKeystroke(user, reserved, XINPUT_KEYSTROKE*): no keystroke queue (the game polls states)
static void get_keystroke(CPU *c) {
    uint32_t user = (uint32_t)A0;
    int any = 0;
    for (int i = 0; i < XUSER_MAX_COUNT; i++)
        any |= gamepad_connected(i);
    RET((user == XUSER_INDEX_ANY ? any : gamepad_connected((int)user)) ? ERROR_EMPTY : ERROR_DEVICE_NOT_CONNECTED);
}
void I_xinput1_4_dll__2(CPU *c) {
    get_state(c, 0);
}
void I_xinput1_4_dll__3(CPU *c) {
    set_state(c);
}
void I_xinput1_4_dll__4(CPU *c) {
    get_caps(c);
}
void I_xinput1_4_dll__5(CPU *c) {   // XInputEnable
}
void I_xinput1_4_dll__7(CPU *c) {
    get_battery(c);
}
void I_xinput1_4_dll__8(CPU *c) {
    get_keystroke(c);
}
void I_xinput1_4_dll__100(CPU *c) {   // XInputGetStateEx (hidden)
    get_state(c, 1);
}
// by name, for GetProcAddress
void I_xinput1_4_dll_XInputGetState(CPU *c) {
    get_state(c, 0);
}
void I_xinput1_4_dll_XInputSetState(CPU *c) {
    set_state(c);
}
void I_xinput1_4_dll_XInputGetCapabilities(CPU *c) {
    get_caps(c);
}
void I_xinput1_4_dll_XInputEnable(CPU *c) {
}
void I_xinput1_4_dll_XInputGetBatteryInformation(CPU *c) {
    get_battery(c);
}
void I_xinput1_4_dll_XInputGetKeystroke(CPU *c) {
    get_keystroke(c);
}
// xinput1_3 (DirectX SDK, older games): same ordinals and functions
void I_xinput1_3_dll__2(CPU *c) {
    get_state(c, 0);
}
void I_xinput1_3_dll__3(CPU *c) {
    set_state(c);
}
void I_xinput1_3_dll__4(CPU *c) {
    get_caps(c);
}
void I_xinput1_3_dll__5(CPU *c) {   // XInputEnable
}
void I_xinput1_3_dll__7(CPU *c) {
    get_battery(c);
}
void I_xinput1_3_dll__8(CPU *c) {
    get_keystroke(c);
}
void I_xinput1_3_dll__100(CPU *c) {
    get_state(c, 1);
}
void I_xinput1_3_dll_XInputGetState(CPU *c) {
    get_state(c, 0);
}
void I_xinput1_3_dll_XInputSetState(CPU *c) {
    set_state(c);
}
void I_xinput1_3_dll_XInputGetCapabilities(CPU *c) {
    get_caps(c);
}
void I_xinput1_3_dll_XInputEnable(CPU *c) {
}
void I_xinput1_3_dll_XInputGetBatteryInformation(CPU *c) {
    get_battery(c);
}
void I_xinput1_3_dll_XInputGetKeystroke(CPU *c) {
    get_keystroke(c);
}
// xinput9_1_0 (the one Windows always has; Wwise's AkMotion takes these three with GetProcAddress and calls them
// unchecked once a controller is there)
void I_xinput9_1_0_dll_XInputGetState(CPU *c) {
    get_state(c, 0);
}
void I_xinput9_1_0_dll_XInputSetState(CPU *c) {
    set_state(c);
}
void I_xinput9_1_0_dll_XInputGetCapabilities(CPU *c) {
    get_caps(c);
}

// ---------------- ole32.dll ----------------
#define REGDB_E_CLASSNOTREG 0x80040154u
static void guid_str(uint64_t guid, char *out, size_t size) {
    if (!guid) {
        snprintf(out, size, "(null)");
        return;
    }
    const uint8_t *bytes = PTR(guid);
    snprintf(out, size, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", rd32(guid), rd16(guid + 4),
             rd16(guid + 6), bytes[8], bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
}
void I_ole32_dll_CoInitialize(CPU *c) {
    RET(0);
}
void I_ole32_dll_CoInitializeEx(CPU *c) {
    RET(0);
}
void I_ole32_dll_CoUninitialize(CPU *c) {
}
void I_ole32_dll_CoInitializeSecurity(CPU *c) {
    RET(0);
}
// CoCreateGuid(GUID *): a random (version 4) GUID
void I_ole32_dll_CoCreateGuid(CPU *c) {
    if (!A0) {
        RET(E_INVALIDARG);
        return;
    }
    uint8_t *guid = PTR(A0);
    arc4random_buf(guid, 16);
    guid[7] = (uint8_t)((guid[7] & 0x0F) | 0x40);   // version 4: Data3's high nibble
    guid[8] = (uint8_t)((guid[8] & 0x3F) | 0x80);   // variant 10
    RET(0);
}
// CoCreateInstance(rclsid, outer, clsctx, riid, *ppv)
uint32_t xaudio2_cocreate(uint64_t clsid, uint64_t iid, uint64_t ppv);   // xaudio2.c
uint32_t wasapi_cocreate(uint64_t clsid, uint64_t iid, uint64_t ppv);   // wasapi.c
void I_ole32_dll_CoCreateInstance(CPU *c) {
    if (A0 && AN(4)) {
        uint32_t hr = xaudio2_cocreate(A0, A3, AN(4));
        if (hr != REGDB_E_CLASSNOTREG) {
            RET(hr);
            return;
        }
    }
    if (A0 && AN(4)) {
        uint32_t hr = wasapi_cocreate(A0, A3, AN(4));
        if (hr != REGDB_E_CLASSNOTREG) {
            RET(hr);
            return;
        }
    }
    char clsid_text[48];
    char iid_text[48];
    guid_str(A0, clsid_text, sizeof clsid_text);
    guid_str(A3, iid_text, sizeof iid_text);
    static char logged_classes[32][48];
    static int logged_count;
    int already_logged = 0;
    for (int i = 0; i < logged_count; i++)
        if (!strcmp(logged_classes[i], clsid_text))
            already_logged = 1;
    if (!already_logged) {
        if (logged_count < 32)
            strcpy(logged_classes[logged_count++], clsid_text);
        rt_log("[ole32] CoCreateInstance(%s, %s): class not available\n", clsid_text, iid_text);
    }
    if (AN(4))
        wr64(AN(4), 0);
    RET(REGDB_E_CLASSNOTREG);
}
void I_ole32_dll_CoTaskMemAlloc(CPU *c) {
    RET(G(malloc(A0 ? A0 : 1)));
}
void I_ole32_dll_CoTaskMemFree(CPU *c) {
    free(PTR(A0));
}
void I_ole32_dll_CoTaskMemRealloc(CPU *c) {
    RET(G(realloc(PTR(A0), A1 ? A1 : 1)));
}
