// dinput8.dll: DirectInput 8 keyboard and mouse, fed by the host's events window.c/cocoa.c translate.
// The engine reads keyboard and mouse through DirectInput, not window messages.
//   keyboard: 256-byte DIK state (DIK codes are set-1 scancodes, extended keys | 0x80) + buffered events
//   mouse:    relative X/Y/wheel and 8 buttons (DIMOUSESTATE/DIMOUSESTATE2) + buffered events;
//             while an exclusive mouse is acquired the cursor is detached and hidden (mouse look)
// No joysticks are enumerated.
#include "rt.h"
#include "host/mouse.h"
#include "host/time.h"
#include <pthread.h>
#include "cocoa.h"

#define DI_OK 0
#define DI_BUFFEROVERFLOW 1
#define DI_NOEFFECT 1
#define DIERR_NOTACQUIRED 0x8007000Cu
#define DIERR_INVALIDPARAM 0x80070057u
#define DIERR_DEVICENOTREG 0x80040154u
#define DI_NOTATTACHED 1
#define E_NOINTERFACE 0x80004002u
#define E_NOTIMPL 0x80004001u
#define DISCL_EXCLUSIVE 1
#define DIGDD_PEEK 1
#define DIENUM_STOP 0
#define DIPROP_BUFFERSIZE 1   // MAKEDIPROP(1)
#define DIPROPDWORD_DATA 16   // after the DIPROPHEADER { dwSize, dwHeaderSize, dwObj, dwHow }
#define KEY_DOWN 0x80   // a pressed key or button, in the device state and in an event's data
// the first field of GUID_SysMouse {6F1D2B60-...} and GUID_SysKeyboard {6F1D2B61-...}
#define GUID_SYS_MOUSE 0x6F1D2B60u
#define GUID_SYS_KEYBOARD 0x6F1D2B61u
// dwDevType: the DI8DEVTYPE in the low byte, the subtype above it
#define DI8DEVTYPE_MOUSE 0x12
#define DI8DEVTYPE_KEYBOARD 0x13
#define DEVTYPE_MOUSE (DI8DEVTYPE_MOUSE | (1 << 8))   // DI8DEVTYPEMOUSE_UNKNOWN
#define DEVTYPE_KEYBOARD (DI8DEVTYPE_KEYBOARD | (4 << 8))   // DI8DEVTYPEKEYBOARD_PCENH
#define DI8DEVCLASS_POINTER 2
#define DI8DEVCLASS_KEYBOARD 3
// the DIMOUSESTATE fields, which are also the dwOfs of mouse events
#define DIMOFS_X 0
#define DIMOFS_Y 4
#define DIMOFS_Z 8
#define DIMOFS_BUTTON0 12
#define MOUSE_AXES_SIZE 12   // lX, lY, lZ
#define MOUSE_BUTTONS 8   // DIMOUSESTATE2
#define KEYBOARD_STATE_SIZE 256
enum { DEV_KEYBOARD, DEV_MOUSE };
#define QUEUE_LEN 1024   // the most buffered events a device keeps

typedef struct {
    uint32_t ofs;
    uint32_t data;
    uint32_t time;
    uint32_t seq;
} Ev;
typedef struct Dev {
    uint64_t vtbl;   // +0: guest-visible COM vtable
    int kind;
    int refs;
    int acquired;
    int exclusive;
    uint32_t data_size;   // from SetDataFormat
    uint32_t buffer_size;   // DIPROP_BUFFERSIZE (0 = unbuffered)
    Ev queue[QUEUE_LEN];
    int queue_head;   // the oldest buffered event
    int queue_count;
    int overflow;
} Dev;

static pthread_mutex_t dinput_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint8_t keys[KEYBOARD_STATE_SIZE];   // DIK state
// mouse motion not yet read by GetDeviceState
static int32_t mouse_dx;
static int32_t mouse_dy;
static int32_t mouse_dz;
static uint8_t mouse_buttons[MOUSE_BUTTONS];
static uint32_t seq;
static Dev *devices[8];
static int device_count;
static uint64_t di_vtable[11];
static uint64_t device_vtable[32];
static uint64_t di_obj[2];   // the IDirectInput8 object: vtable pointer + refcount

static uint32_t now_ms(void) {
    return (uint32_t)(host_uptime_ns() / 1000000);
}
static void push(int kind, uint32_t ofs, uint32_t data) {   // dinput_mutex held
    for (int i = 0; i < device_count; i++) {
        Dev *device = devices[i];
        if (device->kind != kind || !device->acquired || !device->buffer_size)
            continue;
        if (device->queue_count >= (int)device->buffer_size || device->queue_count >= QUEUE_LEN) {
            device->overflow = 1;
            continue;
        }
        device->queue[(device->queue_head + device->queue_count++) % QUEUE_LEN] = (Ev){ ofs, data, now_ms(), seq };
    }
    seq++;
}

// ---------------- feeds (called by window.c / cocoa.c on the main thread) ----------------
void di_key(uint32_t scan, int ext, int down) {
    uint32_t dik = (scan & 0x7F) | (ext ? 0x80 : 0);
    if (!dik)
        return;
    pthread_mutex_lock(&dinput_mutex);
    if (!!(keys[dik] & KEY_DOWN) != !!down) {
        keys[dik] = down ? KEY_DOWN : 0;
        push(DEV_KEYBOARD, dik, down ? KEY_DOWN : 0);
    }
    pthread_mutex_unlock(&dinput_mutex);
}
// rawinput.c
void rt_raw_mouse_move(int dx, int dy);
void rt_raw_mouse_wheel(int dz);
void rt_raw_mouse_button(int b, int down);
void di_mouse_move(int dx, int dy) {
    if (!dx && !dy)
        return;
    rt_raw_mouse_move(dx, dy);
    pthread_mutex_lock(&dinput_mutex);
    mouse_dx += dx;
    mouse_dy += dy;
    if (dx)
        push(DEV_MOUSE, DIMOFS_X, (uint32_t)dx);
    if (dy)
        push(DEV_MOUSE, DIMOFS_Y, (uint32_t)dy);
    pthread_mutex_unlock(&dinput_mutex);
}
void di_mouse_wheel(int dz) {
    rt_raw_mouse_wheel(dz);
    pthread_mutex_lock(&dinput_mutex);
    mouse_dz += dz;
    push(DEV_MOUSE, DIMOFS_Z, (uint32_t)dz);
    pthread_mutex_unlock(&dinput_mutex);
}
void di_mouse_button(int button, int down) {
    if (button < 0 || button > 7)
        return;
    rt_raw_mouse_button(button, down);
    pthread_mutex_lock(&dinput_mutex);
    mouse_buttons[button] = down ? KEY_DOWN : 0;
    push(DEV_MOUSE, DIMOFS_BUTTON0 + (uint32_t)button, down ? KEY_DOWN : 0);
    pthread_mutex_unlock(&dinput_mutex);
}

// ---------------- IDirectInputDevice8 ----------------
#define THIS_D ((Dev *)PTR(A0))
static void d_QueryInterface(CPU *c) {
    THIS_D->refs++;
    wr64(A2, A0);
    RET(DI_OK);
}
static void d_AddRef(CPU *c) {
    RET((uint32_t)++THIS_D->refs);
}
static void d_Release(CPU *c) {
    RET((uint32_t)(--THIS_D->refs > 0 ? THIS_D->refs : 0));
}
// GetCapabilities(DIDEVCAPS*)
#define DIDEVCAPS_FLAGS 4
#define DIDEVCAPS_DEVTYPE 8
#define DIDEVCAPS_AXES 12
#define DIDEVCAPS_BUTTONS 16
#define DIDC_ATTACHED 1
#define DIDC_EMULATED 4
static void d_GetCapabilities(CPU *c) {
    Dev *device = THIS_D;
    uint64_t caps = A1;
    uint32_t size = rd32(caps);
    if (size > 4)
        memset(PTR(caps + 4), 0, size - 4);
    wr32(caps + DIDEVCAPS_FLAGS, DIDC_ATTACHED | DIDC_EMULATED);
    if (device->kind == DEV_MOUSE) {
        wr32(caps + DIDEVCAPS_DEVTYPE, DEVTYPE_MOUSE);
        wr32(caps + DIDEVCAPS_AXES, 3);
        wr32(caps + DIDEVCAPS_BUTTONS, 5);
    } else {
        wr32(caps + DIDEVCAPS_DEVTYPE, DEVTYPE_KEYBOARD);
        wr32(caps + DIDEVCAPS_BUTTONS, 128);
    }
    RET(DI_OK);
}
static void d_EnumObjects(CPU *c) {
    RET(DI_OK);
}
static void d_GetProperty(CPU *c) {
    if (A1 == DIPROP_BUFFERSIZE) {
        wr32(A2 + DIPROPDWORD_DATA, THIS_D->buffer_size);
        RET(DI_OK);
        return;
    }
    RET(DI_OK);
}
static void d_SetProperty(CPU *c) {
    if (A1 == DIPROP_BUFFERSIZE) {
        pthread_mutex_lock(&dinput_mutex);
        THIS_D->buffer_size = rd32(A2 + DIPROPDWORD_DATA);
        if (THIS_D->buffer_size > QUEUE_LEN)
            THIS_D->buffer_size = QUEUE_LEN;
        pthread_mutex_unlock(&dinput_mutex);
    }
    RET(DI_OK);
}
static void set_mouse_capture(int on) {
    static int captured;
    if (on == captured)
        return;
    captured = on;
    host_mouse_follow(!on);
    cocoa_cursor_visible(!on);
}
static void d_Acquire(CPU *c) {
    Dev *device = THIS_D;
    pthread_mutex_lock(&dinput_mutex);
    int was_acquired = device->acquired;
    device->acquired = 1;
    if (!was_acquired && device->kind == DEV_MOUSE) {
        mouse_dz = 0;
        mouse_dy = 0;
        mouse_dx = 0;
    }
    pthread_mutex_unlock(&dinput_mutex);
    if (device->kind == DEV_MOUSE && device->exclusive)
        set_mouse_capture(1);
    RET(was_acquired ? DI_NOEFFECT : DI_OK);
}
static void d_Unacquire(CPU *c) {
    Dev *device = THIS_D;
    pthread_mutex_lock(&dinput_mutex);
    int was_acquired = device->acquired;
    device->acquired = 0;
    device->queue_count = 0;
    pthread_mutex_unlock(&dinput_mutex);
    if (device->kind == DEV_MOUSE && device->exclusive)
        set_mouse_capture(0);
    RET(was_acquired ? DI_OK : DI_NOEFFECT);
}
// GetDeviceState(cbData, data)
static void d_GetDeviceState(CPU *c) {
    Dev *device = THIS_D;
    uint32_t size = (uint32_t)A1;
    uint8_t *out = PTR(A2);
    if (!device->acquired) {
        RET(DIERR_NOTACQUIRED);
        return;
    }
    pthread_mutex_lock(&dinput_mutex);
    memset(out, 0, size);
    if (device->kind == DEV_KEYBOARD)
        memcpy(out, keys, size < KEYBOARD_STATE_SIZE ? size : KEYBOARD_STATE_SIZE);
    else {   // DIMOUSESTATE (16 bytes) / DIMOUSESTATE2 (20): lX, lY, lZ, rgbButtons[4 or 8]
        int32_t axes[3] = { mouse_dx, mouse_dy, mouse_dz };
        memcpy(out, axes, size < MOUSE_AXES_SIZE ? size : MOUSE_AXES_SIZE);
        if (size > MOUSE_AXES_SIZE)
            memcpy(out + DIMOFS_BUTTON0, mouse_buttons,
                   size - MOUSE_AXES_SIZE < MOUSE_BUTTONS ? size - MOUSE_AXES_SIZE : MOUSE_BUTTONS);
        mouse_dz = 0;
        mouse_dy = 0;
        mouse_dx = 0;
    }
    pthread_mutex_unlock(&dinput_mutex);
    RET(DI_OK);
}
// GetDeviceData(cbObjectData, DIDEVICEOBJECTDATA *rgdod, DWORD *inout, flags)
#define OBJECTDATA_OFS 0
#define OBJECTDATA_DATA 4
#define OBJECTDATA_TIMESTAMP 8
#define OBJECTDATA_SEQUENCE 12
#define OBJECTDATA_APPDATA 16
#define OBJECTDATA_SIZE 24   // x64, with uAppData
static void d_GetDeviceData(CPU *c) {
    Dev *device = THIS_D;
    uint32_t size = (uint32_t)A1;
    uint64_t out = A2;
    uint64_t count_inout = A3;
    uint32_t flags = (uint32_t)AN(4);
    if (!device->acquired) {
        RET(DIERR_NOTACQUIRED);
        return;
    }
    if (!device->buffer_size) {
        RET(DIERR_INVALIDPARAM);
        return;
    }
    pthread_mutex_lock(&dinput_mutex);
    uint32_t want = rd32(count_inout);
    uint32_t got = 0;
    if (!out) {
        got = (uint32_t)device->queue_count < want ? (uint32_t)device->queue_count : want;
        if (!(flags & DIGDD_PEEK) && want) {
            device->queue_head = (device->queue_head + (int)got) % QUEUE_LEN;
            device->queue_count -= (int)got;
        }
    } else {
        for (; got < want && (int)got < device->queue_count; got++) {
            Ev *event = &device->queue[(device->queue_head + (int)got) % QUEUE_LEN];
            uint64_t item = out + (uint64_t)got * size;
            wr32(item + OBJECTDATA_OFS, event->ofs);
            wr32(item + OBJECTDATA_DATA, event->data);
            wr32(item + OBJECTDATA_TIMESTAMP, event->time);
            wr32(item + OBJECTDATA_SEQUENCE, event->seq);
            if (size >= OBJECTDATA_SIZE)
                wr64(item + OBJECTDATA_APPDATA, 0);
        }
        if (!(flags & DIGDD_PEEK)) {
            device->queue_head = (device->queue_head + (int)got) % QUEUE_LEN;
            device->queue_count -= (int)got;
        }
    }
    int overflowed = device->overflow;
    device->overflow = 0;
    pthread_mutex_unlock(&dinput_mutex);
    wr32(count_inout, got);
    RET(overflowed ? DI_BUFFEROVERFLOW : DI_OK);
}
// SetDataFormat(DIDATAFORMAT* { dwSize, dwObjSize, dwFlags, dwDataSize, ... })
#define DATAFORMAT_DATA_SIZE 12
static void d_SetDataFormat(CPU *c) {
    THIS_D->data_size = rd32(A1 + DATAFORMAT_DATA_SIZE);
    RET(DI_OK);
}
static void d_SetEventNotification(CPU *c) {
    RET(DI_OK);
}
static void d_SetCooperativeLevel(CPU *c) {
    THIS_D->exclusive = ((uint32_t)A2 & DISCL_EXCLUSIVE) != 0;
    RET(DI_OK);
}
static void d_GetObjectInfo(CPU *c) {
    RET(DIERR_INVALIDPARAM);
}
// DIDEVICEINSTANCEW: dwSize, guidInstance, guidProduct, dwDevType, tszInstanceName[260], tszProductName[260], ...
#define INSTANCE_GUID 4
#define INSTANCE_PRODUCT_GUID 20
#define INSTANCE_DEVTYPE 36
#define INSTANCE_NAME 40
#define INSTANCE_PRODUCT_NAME 560
#define INSTANCE_NAME_CHARS 260
static void d_GetDeviceInfo(CPU *c) {
    Dev *device = THIS_D;
    uint64_t info = A1;
    uint32_t size = rd32(info);
    if (size > 4)
        memset(PTR(info + 4), 0, size - 4);
    wr32(info + INSTANCE_GUID, device->kind == DEV_MOUSE ? GUID_SYS_MOUSE : GUID_SYS_KEYBOARD);
    wr32(info + INSTANCE_PRODUCT_GUID, device->kind == DEV_MOUSE ? GUID_SYS_MOUSE : GUID_SYS_KEYBOARD);
    wr32(info + INSTANCE_DEVTYPE, device->kind == DEV_MOUSE ? DEVTYPE_MOUSE : DEVTYPE_KEYBOARD);
    const char *name = device->kind == DEV_MOUSE ? "Mouse" : "Keyboard";
    for (int i = 0; name[i] && size >= INSTANCE_NAME + 2u * INSTANCE_NAME_CHARS; i++) {
        wr16(info + INSTANCE_NAME + 2ull * i, (uint16_t)name[i]);
        wr16(info + INSTANCE_PRODUCT_NAME + 2ull * i, (uint16_t)name[i]);
    }
    RET(DI_OK);
}
static void d_Poll(CPU *c) {
    RET(DI_NOEFFECT);
}
static void d_unsupported(CPU *c) {   // effects, action maps
    RET(E_NOTIMPL);
}

// ---------------- IDirectInput8 ----------------
// CreateDevice(this, REFGUID, **device, outer)
static void di_CreateDevice(CPU *c) {
    uint32_t guid_data1 = rd32(A1);
    int kind = guid_data1 == GUID_SYS_MOUSE ? DEV_MOUSE : guid_data1 == GUID_SYS_KEYBOARD ? DEV_KEYBOARD : -1;
    if (kind < 0 || device_count == 8) {
        rt_log("[dinput] CreateDevice({%08X-...}) not available\n", guid_data1);
        wr64(A2, 0);
        RET(DIERR_DEVICENOTREG);
        return;
    }
    Dev *device = calloc(1, sizeof *device);
    device->vtbl = G(device_vtable);
    device->kind = kind;
    device->refs = 1;
    pthread_mutex_lock(&dinput_mutex);
    devices[device_count++] = device;
    pthread_mutex_unlock(&dinput_mutex);
    wr64(A2, G(device));
    rt_log("[dinput] %s created\n", kind == DEV_MOUSE ? "mouse" : "keyboard");
    RET(DI_OK);
}
// EnumDevices(this, type, callback, ref, flags): keyboard and mouse only; no game controllers
static void di_EnumDevices(CPU *c) {
    uint32_t type = (uint32_t)A1;
    uint64_t callback = A2;
    uint64_t ref = A3;
    static uint8_t instances[2][1100];
    for (int k = 0; k < 2; k++) {   // the keyboard, then the mouse
        uint32_t devclass = k == 0 ? DI8DEVCLASS_KEYBOARD : DI8DEVCLASS_POINTER;
        if (type && type != devclass && type != (uint32_t)(k == 0 ? DI8DEVTYPE_KEYBOARD : DI8DEVTYPE_MOUSE))
            continue;
        uint64_t info = G(instances[k]);
        memset(instances[k], 0, sizeof instances[k]);
        wr32(info, 1092);
        wr32(info + INSTANCE_GUID, k ? GUID_SYS_MOUSE : GUID_SYS_KEYBOARD);
        wr32(info + INSTANCE_PRODUCT_GUID, k ? GUID_SYS_MOUSE : GUID_SYS_KEYBOARD);
        wr32(info + INSTANCE_DEVTYPE, k ? DEVTYPE_MOUSE : DEVTYPE_KEYBOARD);
        uint64_t args[2] = { info, ref };
        if ((uint32_t)guest_call(c, callback, 2, args) == DIENUM_STOP)
            break;
    }
    RET(DI_OK);
}
static void di_QueryInterface(CPU *c) {
    wr64(A2, A0);
    RET(DI_OK);
}
static void di_AddRef(CPU *c) {
    RET((uint32_t)++di_obj[1]);
}
static void di_Release(CPU *c) {
    RET((uint32_t)(di_obj[1] > 1 ? --di_obj[1] : 0));
}
static void di_GetDeviceStatus(CPU *c) {
    uint32_t guid_data1 = rd32(A1);
    RET(guid_data1 == GUID_SYS_MOUSE || guid_data1 == GUID_SYS_KEYBOARD ? DI_OK : DI_NOTATTACHED);
}
static void di_ok(CPU *c) {
    RET(DI_OK);
}

static pthread_once_t di_once = PTHREAD_ONCE_INIT;
static void build(void) {
    gfn di_methods[11] = { di_QueryInterface, di_AddRef,          di_Release,   di_CreateDevice,
                           di_EnumDevices,    di_GetDeviceStatus, di_ok,        di_ok,
                           d_unsupported,     d_unsupported,      d_unsupported };
    for (int i = 0; i < 11; i++)
        di_vtable[i] = rt_host_fn(di_methods[i], "IDirectInput8");
    gfn device_methods[32] = { d_QueryInterface,
                               d_AddRef,
                               d_Release,
                               d_GetCapabilities,
                               d_EnumObjects,
                               d_GetProperty,
                               d_SetProperty,
                               d_Acquire,
                               d_Unacquire,
                               d_GetDeviceState,
                               d_GetDeviceData,
                               d_SetDataFormat,
                               d_SetEventNotification,
                               d_SetCooperativeLevel,
                               d_GetObjectInfo,
                               d_GetDeviceInfo,
                               di_ok,
                               di_ok,
                               d_unsupported,
                               d_unsupported,
                               d_unsupported,
                               d_unsupported,
                               d_unsupported,
                               d_unsupported,
                               d_unsupported,
                               d_Poll,
                               d_unsupported,
                               d_unsupported,
                               d_unsupported,
                               d_unsupported,
                               d_unsupported,
                               d_unsupported };
    for (int i = 0; i < 32; i++)
        device_vtable[i] = rt_host_fn(device_methods[i], "IDirectInputDevice8");
    di_obj[0] = G(di_vtable);
    di_obj[1] = 1;
}
// DirectInput8Create(hinst, version, riid, **out, outer)
void I_dinput8_dll_DirectInput8Create(CPU *c) {
    pthread_once(&di_once, build);
    if (!A3) {
        RET(DIERR_INVALIDPARAM);
        return;
    }
    di_obj[1]++;
    wr64(A3, G(di_obj));
    rt_log("[dinput] DirectInput8Create(version 0x%x)\n", (unsigned)A1);
    RET(DI_OK);
}
