// DirectInput 8 (ANSI interfaces) for 32-bit guests: the system keyboard and mouse, fed by the Cocoa host
// (cocoa32.m: DIK scan codes, mouse deltas and buttons). Joysticks are not enumerated here: games read
// controllers through XInput.
#include "com32.h"
#include <strings.h>

extern uint8_t rt_keys[256];
extern int rt_mouse_dx;
extern int rt_mouse_dy;
extern int rt_mouse_dz;

#define DI_OK 0
#define DI_NOEFFECT 1
#define DIERR_UNSUPPORTED 0x80004001u
#define DIERR_DEVICENOTREG 0x80040154u
#define DIERR_INVALIDPARAM 0x80070057u
#define DIERR_NOTACQUIRED 0x8007000Cu
#define DI_BUFFEROVERFLOW 1
#define DIERR_NOTATTACHED 0x8007048Fu
#define DIGDD_PEEK 1
#define DIENUM_STOP 0
#define DIPROP_BUFFERSIZE 1   // MAKEDIPROP(1)
#define DIPROPDWORD_DATA 16   // after the DIPROPHEADER { dwSize, dwHeaderSize, dwObj, dwHow }
#define DATAFORMAT_DATA_SIZE 12
#define KEY_DOWN 0x80   // a pressed key or button, in the device state and in an event's data

#define DI8DEVTYPE_MOUSE 0x12
#define DI8DEVTYPE_KEYBOARD 0x13
#define DEVTYPE_MOUSE (DI8DEVTYPE_MOUSE | (2u << 8))   // DI8DEVTYPEMOUSE_TRADITIONAL
#define DEVTYPE_KEYBOARD (DI8DEVTYPE_KEYBOARD | (1u << 8))   // subtype 1: DI8DEVTYPEKEYBOARD_PCXT
#define DI8DEVCLASS_ALL 0
#define DI8DEVCLASS_POINTER 2
#define DI8DEVCLASS_KEYBOARD 3
enum { DEV_KEYBOARD = 1, DEV_MOUSE = 2 };

typedef struct {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t data4[8];
} Guid;
static const Guid GUID_SysMouse = { 0x6F1D2B60, 0xD5A0, 0x11CF, { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };
static const Guid GUID_SysKeyboard = { 0x6F1D2B61, 0xD5A0, 0x11CF, { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };

// ---- keyboard state and buffered events ----
static uint8_t dik_state[256];
typedef struct {
    uint8_t dik, down;
    uint32_t time, seq;
} KeyEvent;
static KeyEvent key_events[256];
static int key_events_head;
static int key_events_tail;
static uint32_t key_sequence;
static pthread_mutex_t key_mutex = PTHREAD_MUTEX_INITIALIZER;
void rt_dinput_key(uint8_t dik, int down) {
    pthread_mutex_lock(&key_mutex);
    dik_state[dik] = down ? 0x80 : 0;
    int next_tail = (key_events_tail + 1) & 255;
    if (next_tail != key_events_head) {
        key_events[key_events_tail] = (KeyEvent){ dik, (uint8_t)(down ? 0x80 : 0), 0, key_sequence++ };
        key_events_tail = next_tail;
    }
    pthread_mutex_unlock(&key_mutex);
}
// for game code (FNV-Mac-Extension)
int rt_dinput_key_down(int dik) {
    return dik >= 0 && dik < 256 && (dik_state[dik] & KEY_DOWN);
}
// Script control of input (FNV-Mac-Extension's TapKey/HoldKey/DisableKey): keys 0-255 are DIK scan codes, 256-263
// mouse buttons. Held keys read as down, a tap reads as down for the next two state reads (and queues a press and a
// release), a disabled key reads as up and its events are dropped.
#define SCRIPT_KEYS 264
#define SCRIPT_MOUSE_BUTTON0 256
static uint8_t key_hold[SCRIPT_KEYS];
static uint8_t key_tap[SCRIPT_KEYS];
static uint8_t key_off[SCRIPT_KEYS];
enum { KEY_CONTROL_HOLD = 0, KEY_CONTROL_TAP = 1, KEY_CONTROL_DISABLE = 2 };
// queues a key event; the caller holds key_mutex
static void queue_key_event(uint8_t dik, int down) {
    int next_tail = (key_events_tail + 1) & 255;
    if (next_tail != key_events_head) {
        key_events[key_events_tail] = (KeyEvent){ dik, (uint8_t)(down ? KEY_DOWN : 0), 0, key_sequence++ };
        key_events_tail = next_tail;
    }
}
void rt_dinput_key_control(int key, int what, int on) {   // what: KEY_CONTROL_*
    if (key < 0 || key >= SCRIPT_KEYS)
        return;
    pthread_mutex_lock(&key_mutex);
    if (what == KEY_CONTROL_HOLD)
        key_hold[key] = on ? KEY_DOWN : 0;
    else if (what == KEY_CONTROL_TAP) {
        key_tap[key] = 2;
        if (key < 256) {
            queue_key_event((uint8_t)key, 1);
            queue_key_event((uint8_t)key, 0);
        }
    } else
        key_off[key] = on != 0;
    pthread_mutex_unlock(&key_mutex);
}
int rt_dinput_key_disabled(int key) {
    return key >= 0 && key < SCRIPT_KEYS && key_off[key];
}
// a key's state as scripts ask for it (NVSE's IsKeyPressed flags): 1 what the game sees (the user's keys and the
// script's held and tapped ones, less the disabled), 2 the user's own, 4 the script's held and tapped ones; 8 and 16
// count a disabled key as it would be if it weren't (user, script disabled: one switch here)
int rt_dinput_key_state(int key, int flags) {
    if (key < 0 || key >= SCRIPT_KEYS)
        return 0;
    static const int mouse_button_vk[] = { 1, 2, 4, 3, 5, 6, 7, 8 };   // rt_keys index of mouse button 0..7
    int user = key < 256 ? (dik_state[key] & KEY_DOWN) != 0 : rt_keys[mouse_button_vk[key - SCRIPT_MOUSE_BUTTON0]] != 0;
    int script = key_hold[key] || key_tap[key];
    int off = key_off[key] && !(flags & 0x18);
    if (!flags)
        flags = 1;
    return ((flags & 1) && (user || script) && !off) || ((flags & 2) && user) || ((flags & 4) && script);
}

// ---- mouse: buffered events (DIDEVICEOBJECTDATA with the DIMOUSESTATE offsets: X 0, Y 4, Z 8, buttons 12..);
// Unreal Engine 3 reads the mouse only this way. An event's time field holds its data. ----
#define MOUSE_EVENTS 1024
static KeyEvent mouse_events[MOUSE_EVENTS];
static int mouse_events_head;
static int mouse_events_tail;
// RT_TRACE_KEYS=1 also logs mouse buttons (arriving and read by the game); a full queue is always logged
static int trace_buttons(void) {
    static int enabled = -1;
    if (enabled < 0)
        enabled = getenv("RT_TRACE_KEYS") != NULL;
    return enabled;
}
static void mouse_event(uint32_t offset, uint32_t data) {
    pthread_mutex_lock(&key_mutex);
    // motion on the same axis as the newest queued event adds to it (a game that reads the mouse through
    // GetDeviceState drains this queue rarely or never: Fallout: New Vegas); when full, the oldest event goes, so
    // what is queued is always the latest
    int last = (mouse_events_tail - 1) & (MOUSE_EVENTS - 1);
    if (offset < 12 && mouse_events_head != mouse_events_tail && mouse_events[last].dik == offset) {
        mouse_events[last].time += data;
        mouse_events[last].seq = key_sequence++;
    } else {
        int next_tail = (mouse_events_tail + 1) & (MOUSE_EVENTS - 1);
        if (next_tail == mouse_events_head)
            mouse_events_head = (mouse_events_head + 1) & (MOUSE_EVENTS - 1);
        mouse_events[mouse_events_tail] = (KeyEvent){ (uint8_t)offset, 0, data, key_sequence++ };
        mouse_events_tail = next_tail;
    }
    pthread_mutex_unlock(&key_mutex);
    if (offset >= 12 && trace_buttons())
        rt_log("[dinput] mouse button %u %s", offset - 12, data ? "down" : "up");
}
void rt_dinput_mouse_move(int dx, int dy) {
    if (dx)
        mouse_event(0, (uint32_t)dx);
    if (dy)
        mouse_event(4, (uint32_t)dy);
}
void rt_dinput_mouse_wheel(int dz) {
    if (dz)
        mouse_event(8, (uint32_t)dz);
}
void rt_dinput_mouse_button(int button, int down) {
    if (button >= 0 && button < 8)
        mouse_event(12u + (uint32_t)button, down ? KEY_DOWN : 0);
}

typedef struct {
    ComObj base;
    int kind;   // DEV_KEYBOARD or DEV_MOUSE
    int acquired;
    uint32_t cooperative_level;   // SetCooperativeLevel flags (DISCL_EXCLUSIVE)
    uint32_t data_size;   // from SetDataFormat
    uint32_t buffer;   // DIPROP_BUFFERSIZE
} DiDev;

// ---- IDirectInputDevice8A ----
#define DIDEVCAPS_FLAGS 4
#define DIDEVCAPS_DEVTYPE 8
#define DIDEVCAPS_AXES 12
#define DIDEVCAPS_BUTTONS 16
#define DIDC_ATTACHED 1
#define DIDC_EMULATED 4
static uint32_t dev_GetCapabilities(CPU *c, ComObj *self, const ComMethod *m) {
    DiDev *device = (DiDev *)self;
    uint32_t caps = M(1);
    if (!caps)
        return DIERR_INVALIDPARAM;
    uint32_t size = rd32(caps);
    memset(G2H(caps + DIDEVCAPS_FLAGS), 0, size > 4 ? size - 4 : 0);
    wr32(caps + DIDEVCAPS_FLAGS, DIDC_ATTACHED | DIDC_EMULATED);
    wr32(caps + DIDEVCAPS_DEVTYPE, device->kind == DEV_KEYBOARD ? DEVTYPE_KEYBOARD : DEVTYPE_MOUSE);
    wr32(caps + DIDEVCAPS_AXES, device->kind == DEV_MOUSE ? 3 : 0);
    wr32(caps + DIDEVCAPS_BUTTONS, device->kind == DEV_MOUSE ? 5 : 128);   // buttons / keys
    return DI_OK;
}
static uint32_t dev_EnumObjects(CPU *c, ComObj *self, const ComMethod *m) {
    return DI_OK;
}
static uint32_t dev_GetProperty(CPU *c, ComObj *self, const ComMethod *m) {
    DiDev *device = (DiDev *)self;
    if (M(1) == DIPROP_BUFFERSIZE && M(2)) {
        wr32(M(2) + DIPROPDWORD_DATA, device->buffer);
        return DI_OK;
    }
    return DIERR_UNSUPPORTED;
}
static uint32_t dev_SetProperty(CPU *c, ComObj *self, const ComMethod *m) {
    DiDev *device = (DiDev *)self;
    if (M(1) == DIPROP_BUFFERSIZE && M(2))
        device->buffer = rd32(M(2) + DIPROPDWORD_DATA);
    return DI_OK;
}
// an exclusive mouse hides the system cursor while acquired, as on Windows (RT_F_MOUSE_GRAB)
#define DISCL_EXCLUSIVE 1
void rt_cocoa_set_cursor_exclusive(int on);
static uint32_t dev_SetCooperativeLevel(CPU *c, ComObj *self, const ComMethod *m) {
    ((DiDev *)self)->cooperative_level = M(2);
    return DI_OK;
}
static uint32_t dev_Acquire(CPU *c, ComObj *self, const ComMethod *m) {
    DiDev *device = (DiDev *)self;
    int was = device->acquired;
    device->acquired = 1;
    if (device->kind == DEV_MOUSE && (device->cooperative_level & DISCL_EXCLUSIVE) &&
        (rt_game.features & RT_F_MOUSE_GRAB))
        rt_cocoa_set_cursor_exclusive(1);
    return was ? DI_NOEFFECT : DI_OK;
}
static uint32_t dev_Unacquire(CPU *c, ComObj *self, const ComMethod *m) {
    DiDev *device = (DiDev *)self;
    device->acquired = 0;
    if (device->kind == DEV_MOUSE && (rt_game.features & RT_F_MOUSE_GRAB))
        rt_cocoa_set_cursor_exclusive(0);
    return DI_OK;
}
#define DIMOFS_X 0
#define DIMOFS_Y 4
#define DIMOFS_Z 8
#define DIMOFS_BUTTON0 12
#define VK_LBUTTON 1
#define VK_RBUTTON 2
#define VK_MBUTTON 4
// a mouse button for GetDeviceState: the user's, or held by a script, unless a script disabled it
static uint8_t mouse_button_state(int vk, int button) {
    int key = SCRIPT_MOUSE_BUTTON0 + button;
    return (rt_keys[vk] || key_hold[key]) && !key_off[key] ? KEY_DOWN : 0;
}
static uint32_t dev_GetDeviceState(CPU *c, ComObj *self, const ComMethod *m) {
    DiDev *device = (DiDev *)self;
    uint32_t size = M(1);
    uint32_t state = M(2);
    if (!state)
        return DIERR_INVALIDPARAM;
    memset(G2H(state), 0, size);
    if (device->kind == DEV_KEYBOARD) {
        pthread_mutex_lock(&key_mutex);
        uint8_t *keys = G2H(state);
        for (uint32_t k = 0; k < size && k < 256; k++) {
            uint8_t value = dik_state[k] | key_hold[k] | (key_tap[k] ? KEY_DOWN : 0);
            if (key_tap[k])
                key_tap[k]--;
            keys[k] = key_off[k] ? 0 : value;
        }
        pthread_mutex_unlock(&key_mutex);
    } else {
        // DIMOUSESTATE / DIMOUSESTATE2: relative axes since the last read, then buttons
        int dx = __atomic_exchange_n(&rt_mouse_dx, 0, __ATOMIC_RELAXED);
        int dy = __atomic_exchange_n(&rt_mouse_dy, 0, __ATOMIC_RELAXED);
        int dz = __atomic_exchange_n(&rt_mouse_dz, 0, __ATOMIC_RELAXED);
        if (size >= DIMOFS_BUTTON0) {
            wr32(state + DIMOFS_X, (uint32_t)dx);
            wr32(state + DIMOFS_Y, (uint32_t)dy);
            wr32(state + DIMOFS_Z, (uint32_t)dz);
        }
        if (size >= DIMOFS_BUTTON0 + 1)
            wr8(state + DIMOFS_BUTTON0, mouse_button_state(VK_LBUTTON, 0));
        if (size >= DIMOFS_BUTTON0 + 2)
            wr8(state + DIMOFS_BUTTON0 + 1, mouse_button_state(VK_RBUTTON, 1));
        if (size >= DIMOFS_BUTTON0 + 3)
            wr8(state + DIMOFS_BUTTON0 + 2, mouse_button_state(VK_MBUTTON, 2));
    }
    return DI_OK;
}
// GetDeviceData(cbObjectData, DIDEVICEOBJECTDATA *rgdod, DWORD *pdwInOut, flags): buffered key events
#define OBJECTDATA_OFS 0
#define OBJECTDATA_DATA 4
#define OBJECTDATA_TIMESTAMP 8
#define OBJECTDATA_SEQUENCE 12
#define OBJECTDATA_APPDATA 16
#define OBJECTDATA_SIZE_WITH_APPDATA 20
// the mouse's buffered events: {offset, data, timestamp, sequence[, app data]}
static uint32_t mouse_device_data(CPU *c, uint32_t object_size, uint32_t objects, uint32_t want, uint32_t flags) {
    uint32_t got = 0;
    pthread_mutex_lock(&key_mutex);
    int index = mouse_events_head;
    while (index != mouse_events_tail && got < want) {
        if (objects) {
            uint32_t entry = objects + got * object_size;
            const KeyEvent *event = &mouse_events[index];
            wr32(entry + OBJECTDATA_OFS, event->dik);
            wr32(entry + OBJECTDATA_DATA, event->time);
            wr32(entry + OBJECTDATA_TIMESTAMP, 0);
            wr32(entry + OBJECTDATA_SEQUENCE, event->seq);
            if (event->dik >= 12 && trace_buttons() && !(flags & DIGDD_PEEK))
                rt_log("[dinput] game read button %u %s", event->dik - 12, event->time ? "down" : "up");
            if (object_size >= OBJECTDATA_SIZE_WITH_APPDATA)
                wr32(entry + OBJECTDATA_APPDATA, 0);
        }
        got++;
        index = (index + 1) & (MOUSE_EVENTS - 1);
    }
    if (!objects && !(flags & DIGDD_PEEK) && trace_buttons())   // a flush: what it throws away
        for (int i = mouse_events_head; i != index; i = (i + 1) & (MOUSE_EVENTS - 1))
            if (mouse_events[i].dik >= 12)
                rt_log("[dinput] game flushed button %u %s unread (from 0x%x)", mouse_events[i].dik - 12,
                       mouse_events[i].time ? "down" : "up", rd32(c->esp));
    if (!(flags & DIGDD_PEEK))
        mouse_events_head = index;
    pthread_mutex_unlock(&key_mutex);
    return got;
}
static uint32_t dev_GetDeviceData(CPU *c, ComObj *self, const ComMethod *m) {
    DiDev *device = (DiDev *)self;
    uint32_t object_size = M(1);
    uint32_t objects = M(2);
    uint32_t count_addr = M(3);   // in: how many objects fit, out: how many were written
    uint32_t flags = M(4);
    if (!count_addr)
        return DIERR_INVALIDPARAM;
    uint32_t want = rd32(count_addr);
    uint32_t got = 0;
    if (device->kind == DEV_MOUSE) {
        wr32(count_addr, mouse_device_data(c, object_size, objects, want, flags));
        return DI_OK;
    }
    if (device->kind != DEV_KEYBOARD) {
        wr32(count_addr, 0);
        return DI_OK;
    }
    pthread_mutex_lock(&key_mutex);
    int index = key_events_head;
    while (index != key_events_tail && got < want) {
        if (key_off[key_events[index].dik]) {   // a disabled key: never seen
            index = (index + 1) & 255;
            continue;
        }
        if (objects) {
            uint32_t entry = objects + got * object_size;
            wr32(entry + OBJECTDATA_OFS, key_events[index].dik);
            wr32(entry + OBJECTDATA_DATA, key_events[index].down);
            wr32(entry + OBJECTDATA_TIMESTAMP, key_events[index].time);
            wr32(entry + OBJECTDATA_SEQUENCE, key_events[index].seq);
            if (object_size >= OBJECTDATA_SIZE_WITH_APPDATA)
                wr32(entry + OBJECTDATA_APPDATA, 0);
        }
        got++;
        index = (index + 1) & 255;
    }
    if (!(flags & DIGDD_PEEK))   // a peek leaves them queued
        key_events_head = index;
    pthread_mutex_unlock(&key_mutex);
    wr32(count_addr, got);
    return DI_OK;
}
static uint32_t dev_SetDataFormat(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(1))
        ((DiDev *)self)->data_size = rd32(M(1) + DATAFORMAT_DATA_SIZE);
    return DI_OK;
}
static uint32_t dev_ok(CPU *c, ComObj *self, const ComMethod *m) {
    return DI_OK;
}
// DIDEVICEINSTANCEA (580 bytes): dwSize, guidInstance, guidProduct, dwDevType, tszInstanceName[260],
// tszProductName[260], ...
#define INSTANCE_GUID 4
#define INSTANCE_PRODUCT_GUID 20
#define INSTANCE_DEVTYPE 36
#define INSTANCE_NAME 40
#define INSTANCE_PRODUCT_NAME 300
#define INSTANCE_NAME_CHARS 260
#define INSTANCE_SIZE 580
static uint32_t dev_GetDeviceInfo(CPU *c, ComObj *self, const ComMethod *m) {
    DiDev *device = (DiDev *)self;
    uint32_t info = M(1);
    if (!info)
        return DIERR_INVALIDPARAM;
    uint32_t size = rd32(info);
    memset(G2H(info + INSTANCE_GUID), 0, size > 4 ? size - 4 : 0);
    const Guid *guid = device->kind == DEV_KEYBOARD ? &GUID_SysKeyboard : &GUID_SysMouse;
    memcpy(G2H(info + INSTANCE_GUID), guid, 16);
    memcpy(G2H(info + INSTANCE_PRODUCT_GUID), guid, 16);
    wr32(info + INSTANCE_DEVTYPE, device->kind == DEV_KEYBOARD ? DEVTYPE_KEYBOARD : DEVTYPE_MOUSE);
    snprintf(G2H(info + INSTANCE_NAME), INSTANCE_NAME_CHARS, "%s", device->kind == DEV_KEYBOARD ? "Keyboard" : "Mouse");
    snprintf(G2H(info + INSTANCE_PRODUCT_NAME), INSTANCE_NAME_CHARS, "%s",
             device->kind == DEV_KEYBOARD ? "Keyboard" : "Mouse");
    return DI_OK;
}

#define DEV(name, n, fn) { name, n, fn, 0, 0, 0 }
#define DEVX(name, n, r) { name, n, NULL, r, 0, 0 }
static const ComMethod didev_m[] = {
    { "QueryInterface", 3, com_QueryInterface, 0, 0, 0 },
    { "AddRef", 1, com_AddRef, 0, 0, 0 },
    { "Release", 1, com_Release, 0, 0, 0 },
    DEV("GetCapabilities", 2, dev_GetCapabilities),
    DEV("EnumObjects", 4, dev_EnumObjects),
    DEV("GetProperty", 3, dev_GetProperty),
    DEV("SetProperty", 3, dev_SetProperty),
    DEV("Acquire", 1, dev_Acquire),
    DEV("Unacquire", 1, dev_Unacquire),
    DEV("GetDeviceState", 3, dev_GetDeviceState),
    DEV("GetDeviceData", 5, dev_GetDeviceData),
    DEV("SetDataFormat", 2, dev_SetDataFormat),
    DEV("SetEventNotification", 2, dev_ok),
    DEV("SetCooperativeLevel", 3, dev_SetCooperativeLevel),
    DEVX("GetObjectInfo", 4, DIERR_UNSUPPORTED),
    DEV("GetDeviceInfo", 2, dev_GetDeviceInfo),
    DEV("RunControlPanel", 3, dev_ok),
    DEV("Initialize", 4, dev_ok),
    DEVX("CreateEffect", 5, DIERR_UNSUPPORTED),
    DEV("EnumEffects", 4, dev_ok),
    DEVX("GetEffectInfo", 3, DIERR_UNSUPPORTED),
    DEVX("GetForceFeedbackState", 2, DIERR_UNSUPPORTED),
    DEVX("SendForceFeedbackCommand", 2, DIERR_UNSUPPORTED),
    DEV("EnumCreatedEffectObjects", 4, dev_ok),
    DEVX("Escape", 2, DIERR_UNSUPPORTED),
    DEV("Poll", 1, dev_ok),
    DEVX("SendDeviceData", 5, DIERR_UNSUPPORTED),
    DEVX("EnumEffectsInFile", 5, DIERR_UNSUPPORTED),
    DEVX("WriteEffectToFile", 5, DIERR_UNSUPPORTED),
    DEVX("BuildActionMap", 4, DIERR_UNSUPPORTED),
    DEVX("SetActionMap", 4, DIERR_UNSUPPORTED),
    DEVX("GetImageInfo", 2, DIERR_UNSUPPORTED),
};
static ComClass didev_cls = { "IDirectInputDevice8A", sizeof didev_m / sizeof didev_m[0], didev_m, 0, NULL };

// ---- IDirectInput8A ----
static uint32_t di_CreateDevice(CPU *c, ComObj *self, const ComMethod *m) {
    Guid guid;
    memcpy(&guid, G2H(M(1)), 16);
    int kind = !memcmp(&guid, &GUID_SysKeyboard, 16) ? DEV_KEYBOARD
               : !memcmp(&guid, &GUID_SysMouse, 16)  ? DEV_MOUSE
                                                     : 0;
    if (!kind || !M(2)) {
        if (M(2))
            wr32(M(2), 0);
        return DIERR_DEVICENOTREG;
    }
    DiDev *device = calloc(1, sizeof *device);
    device->kind = kind;
    rt_log("[dinput8] %s device created", kind == DEV_KEYBOARD ? "keyboard" : "mouse");
    wr32(M(2), com_wrap(&device->base, &didev_cls));
    return DI_OK;
}
static uint32_t di_EnumDevices(CPU *c, ComObj *self, const ComMethod *m) {
    uint32_t type = M(1);
    uint32_t callback = M(2);
    uint32_t context = M(3);
    for (int kind = DEV_KEYBOARD; kind <= DEV_MOUSE; kind++) {
        // a device class (DI8DEVCLASS_*) or a device type (DI8DEVTYPE_* in the low byte)
        int match = type == DI8DEVCLASS_ALL ||
                    (kind == DEV_KEYBOARD && (type == DI8DEVCLASS_KEYBOARD || (type & 0xFF) == DI8DEVTYPE_KEYBOARD)) ||
                    (kind == DEV_MOUSE && (type == DI8DEVCLASS_POINTER || (type & 0xFF) == DI8DEVTYPE_MOUSE));
        if (!match || !callback)
            continue;
        uint32_t instance = gcalloc(1, INSTANCE_SIZE);
        wr32(instance, INSTANCE_SIZE);
        const Guid *guid = kind == DEV_KEYBOARD ? &GUID_SysKeyboard : &GUID_SysMouse;
        memcpy(G2H(instance + INSTANCE_GUID), guid, 16);
        memcpy(G2H(instance + INSTANCE_PRODUCT_GUID), guid, 16);
        wr32(instance + INSTANCE_DEVTYPE, kind == DEV_KEYBOARD ? DEVTYPE_KEYBOARD : DEVTYPE_MOUSE);
        snprintf(G2H(instance + INSTANCE_NAME), INSTANCE_NAME_CHARS, "%s", kind == DEV_KEYBOARD ? "Keyboard" : "Mouse");
        snprintf(G2H(instance + INSTANCE_PRODUCT_NAME), INSTANCE_NAME_CHARS, "%s",
                 kind == DEV_KEYBOARD ? "Keyboard" : "Mouse");
        uint32_t args[2] = { instance, context };
        uint32_t result = guest_call(c, callback, 2, args);
        gfree(instance);
        if (result == DIENUM_STOP)
            break;
    }
    return DI_OK;
}
static uint32_t di_GetDeviceStatus(CPU *c, ComObj *self, const ComMethod *m) {
    Guid guid;
    memcpy(&guid, G2H(M(1)), 16);
    return (!memcmp(&guid, &GUID_SysKeyboard, 16) || !memcmp(&guid, &GUID_SysMouse, 16)) ? DI_OK : DIERR_NOTATTACHED;
}
static const ComMethod di_m[] = {
    { "QueryInterface", 3, com_QueryInterface, 0, 0, 0 },
    { "AddRef", 1, com_AddRef, 0, 0, 0 },
    { "Release", 1, com_Release, 0, 0, 0 },
    DEV("CreateDevice", 4, di_CreateDevice),
    DEV("EnumDevices", 5, di_EnumDevices),
    DEV("GetDeviceStatus", 2, di_GetDeviceStatus),
    DEV("RunControlPanel", 3, dev_ok),
    DEV("Initialize", 3, dev_ok),
    DEVX("FindDevice", 4, DIERR_DEVICENOTREG),
    DEV("EnumDevicesBySemantics", 6, dev_ok),
    DEVX("ConfigureDevices", 5, DIERR_UNSUPPORTED),
};
static ComClass di_cls = { "IDirectInput8A", sizeof di_m / sizeof di_m[0], di_m, 0, NULL };

// DirectInput8Create(HINSTANCE, DWORD version, REFIID, LPVOID *out, LPUNKNOWN outer)
SHIM(dinput8_DirectInput8Create, 5) {
    if (!ARG(3))
        return DIERR_INVALIDPARAM;
    ComObj *object = calloc(1, sizeof *object);
    wr32(ARG(3), com_wrap(object, &di_cls));
    if (rt_verbose)
        rt_log("[dinput8] DirectInput8Create(version 0x%x)", ARG(1));
    return DI_OK;
}
