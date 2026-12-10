// dinput8.dll: DirectInput 8 keyboard, mouse and game controllers, fed by the AppKit events window.c/cocoa.m
// translate and by the GameController pads in gamepad.m.
//   keyboard: 256-byte DIK state (DIK codes are set-1 scancodes, extended keys | 0x80) + buffered events
//   mouse:    relative X/Y/wheel and 8 buttons (DIMOUSESTATE/DIMOUSESTATE2) + buffered events;
//             while an exclusive mouse is acquired the cursor is detached and hidden (mouse look)
//   gamepads: the connected GameController controllers are enumerated (DI8DEVCLASS_GAMECTRL) as joysticks
//             with the Xbox layout: LX, LY, RX, RY, LT(Z), RT(Rz), a POV hat and 13 buttons; the state is
//             filled according to whatever data format the game set (c_dfDIJoystick / c_dfDIJoystick2 / custom)
#include "rt.h"
#include "gamepad.h"
#include <pthread.h>
#include <CoreGraphics/CoreGraphics.h>
#include "cocoa.h"

#define DI_OK 0
#define DI_BUFFEROVERFLOW 1
#define DI_NOEFFECT 1
#define DI_NOTATTACHED 1
#define DIDC_ATTACHED 0x00000001
#define didft_axis(t) (((t) & ~3u) | 3u)                 // DIDFT_MAKEINSTANCE | DIDFT_AXIS
#define DIERR_NOTACQUIRED 0x8007000Cu
#define DIERR_INVALIDPARAM 0x80070057u
#define DIERR_DEVICENOTREG 0x80040154u
#define E_NOINTERFACE 0x80004002u
#define DISCL_EXCLUSIVE 1
#define DIGDD_PEEK 1
enum { DEV_KEYBOARD, DEV_MOUSE, DEV_GAMEPAD };
// device classes / types (DIDEVTYPE)
#define DI8DEVCLASS_GAMECTRL 4
#define DI8DEVTYPE_JOYSTICK 0x14
#define DI8DEVTYPE_GAMEPAD 0x15
// DirectInput object GUID first dwords (the rest is the shared {xxxxxxxx-C9F3-11CF-BFC7-444553540000} base)
#define GUID1_XAXIS 0xA36D02E0u
#define GUID1_YAXIS 0xA36D02E1u
#define GUID1_ZAXIS 0xA36D02E2u
#define GUID1_RXAXIS 0xA36D02F4u
#define GUID1_RYAXIS 0xA36D02F5u
#define GUID1_RZAXIS 0xA36D02E3u
#define GUID1_SLIDER 0xA36D02E4u
#define GUID1_BUTTON 0xA36D02F0u
#define GUID1_POV 0xA36D02F2u
// Product and instance GUIDs come from the shared virtual-controller identity.

typedef struct { uint32_t ofs, data, time, seq; } Ev;
typedef struct { uint32_t guid1, ofs, type; } DObj;
typedef struct Dev {
    uint64_t vtbl;                       // +0: guest-visible COM vtable
    int kind, refs, acquired, exclusive;
    int pad_slot;                        // DEV_GAMEPAD: GameController slot
    uint32_t data_size;                  // from SetDataFormat
    uint32_t buf_cap;                    // DIPROP_BUFFERSIZE (0 = unbuffered)
    DObj obj[80]; int nobj;              // the object list from SetDataFormat
    int32_t axmin[6], axmax[6];          // per-axis DIPROP_RANGE
    Ev q[1024]; int qh, qn, overflow;
} Dev;

static pthread_mutex_t dmu = PTHREAD_MUTEX_INITIALIZER;
static uint8_t keys[256];               // DIK state
static int32_t mx, my, mz;              // mouse motion not yet read by GetDeviceState
static uint8_t mbuttons[8];
static uint32_t seq;
static Dev *devs[8]; static int ndevs;
static uint64_t vt_di[11], vt_dev[32];
static uint64_t di_obj[2];               // the IDirectInput8 object: vtable pointer + refcount

static uint32_t now_ms(void) { return (uint32_t)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000); }
static void push(int kind, uint32_t ofs, uint32_t data) {   // dmu held
    for (int i = 0; i < ndevs; i++) {
        Dev *d = devs[i];
        if (d->kind != kind || !d->acquired || !d->buf_cap) continue;
        if (d->qn >= (int)d->buf_cap || d->qn >= 1024) { d->overflow = 1; continue; }
        d->q[(d->qh + d->qn++) % 1024] = (Ev){ ofs, data, now_ms(), seq };
    }
    seq++;
}

// ---------------- feeds (called by window.c / cocoa.m on the main thread) ----------------
void di_key(uint32_t scan, int ext, int down) {
    uint32_t dik = (scan & 0x7F) | (ext ? 0x80 : 0);
    if (!dik) return;
    pthread_mutex_lock(&dmu);
    if (!!(keys[dik] & 0x80) != !!down) { keys[dik] = down ? 0x80 : 0; push(DEV_KEYBOARD, dik, down ? 0x80 : 0); }
    pthread_mutex_unlock(&dmu);
}
void rt_raw_mouse_move(int dx, int dy); void rt_raw_mouse_wheel(int dz); void rt_raw_mouse_button(int b, int down);   // rawinput.c
void di_mouse_move(int dx, int dy) {
    if (!dx && !dy) return;
    rt_raw_mouse_move(dx, dy);
    pthread_mutex_lock(&dmu);
    mx += dx; my += dy;
    if (dx) push(DEV_MOUSE, 0, (uint32_t)dx);   // DIMOFS_X
    if (dy) push(DEV_MOUSE, 4, (uint32_t)dy);   // DIMOFS_Y
    pthread_mutex_unlock(&dmu);
}
void di_mouse_wheel(int dz) {
    rt_raw_mouse_wheel(dz);
    pthread_mutex_lock(&dmu);
    mz += dz; push(DEV_MOUSE, 8, (uint32_t)dz);  // DIMOFS_Z
    pthread_mutex_unlock(&dmu);
}
void di_mouse_button(int b, int down) {
    if (b < 0 || b > 7) return;
    rt_raw_mouse_button(b, down);
    pthread_mutex_lock(&dmu);
    mbuttons[b] = down ? 0x80 : 0; push(DEV_MOUSE, 12 + (uint32_t)b, down ? 0x80 : 0);   // DIMOFS_BUTTON0..7
    pthread_mutex_unlock(&dmu);
}

// ---------------- IDirectInputDevice8 ----------------
#define THIS_D ((Dev *)PTR(A0))
static void d_QueryInterface(CPU *c) { THIS_D->refs++; wr64(A2, A0); RET(DI_OK); }
static void d_AddRef(CPU *c) { RET((uint32_t)++THIS_D->refs); }
static void d_Release(CPU *c) { RET((uint32_t)(--THIS_D->refs > 0 ? THIS_D->refs : 0)); }
// GetCapabilities(DIDEVCAPS*): dwSize +0, dwFlags +4, dwDevType +8, dwAxes +12, dwButtons +16, dwPOVs +20
static void d_GetCapabilities(CPU *c) {
    Dev *d = THIS_D; uint64_t p = A1; uint32_t sz = rd32(p);
    if (sz > 4) memset(PTR(p + 4), 0, sz - 4);
    wr32(p + 4, 1 | 4);   // DIDC_ATTACHED | DIDC_EMULATED
    if (d->kind == DEV_MOUSE) { wr32(p + 8, 0x12 | (1 << 8)); wr32(p + 12, 3); wr32(p + 16, 5); }   // DI8DEVTYPE_MOUSE / unknown
    else if (d->kind == DEV_GAMEPAD) { wr32(p + 8, DI8DEVTYPE_GAMEPAD | (1 << 8)); wr32(p + 12, 6); wr32(p + 16, 13); wr32(p + 20, 1); }
    else { wr32(p + 8, 0x13 | (4 << 8)); wr32(p + 16, 128); }                                      // DI8DEVTYPE_KEYBOARD / PCENH
    RET(DI_OK);
}
static void d_EnumObjects(CPU *c) {
    Dev *d = THIS_D;
    if (d->kind != DEV_GAMEPAD) { RET(DI_OK); return; }
    // DIDEVICEOBJECTINSTANCEW: dwSize +0, guidType +4, dwOfs +20, dwType +24, dwFlags +28, tszName[260] +32
    uint64_t cb = A1, ref = A2;
    static const struct { uint32_t g1, ofs, type; const char *nm; } objs[] = {
        { GUID1_XAXIS, 0, 3, "X Axis" }, { GUID1_YAXIS, 4, 3, "Y Axis" }, { GUID1_ZAXIS, 8, 3, "Z Axis" },
        { GUID1_RXAXIS, 12, 3, "X Rotation" }, { GUID1_RYAXIS, 16, 3, "Y Rotation" }, { GUID1_RZAXIS, 20, 3, "Z Rotation" },
        { GUID1_POV, 32, 4, "Hat Switch" },
        { GUID1_BUTTON, 48, 12, "Button 0" }, { GUID1_BUTTON, 49, 12, "Button 1" }, { GUID1_BUTTON, 50, 12, "Button 2" },
        { GUID1_BUTTON, 51, 12, "Button 3" }, { GUID1_BUTTON, 52, 12, "Button 4" }, { GUID1_BUTTON, 53, 12, "Button 5" },
        { GUID1_BUTTON, 54, 12, "Button 6" }, { GUID1_BUTTON, 55, 12, "Button 7" }, { GUID1_BUTTON, 56, 12, "Button 8" },
        { GUID1_BUTTON, 57, 12, "Button 9" }, { GUID1_BUTTON, 58, 12, "Button 10" }, { GUID1_BUTTON, 59, 12, "Button 11" },
        { GUID1_BUTTON, 60, 12, "Button 12" },
    };
    uint8_t inst[576];
    uint32_t filter = (uint32_t)A3;
    for (size_t k = 0; k < sizeof objs / sizeof *objs; k++) {
        uint32_t type = k < 6 ? 2 : k == 6 ? 16 : 4;
        uint32_t instance = k < 6 ? (uint32_t)k : k == 6 ? 0 : (uint32_t)k - 7;
        if (filter && !(filter & type)) continue;
        uint64_t p = G(inst); memset(inst, 0, sizeof inst); wr32(p, sizeof inst);
        static const uint8_t suffix[12] = {0xF3,0xC9,0xCF,0x11,0xBF,0xC7,0x44,0x45,0x53,0x54,0,0};
        wr32(p + 4, objs[k].g1); memcpy(PTR(p + 8), suffix, 12);
        wr32(p + 20, objs[k].ofs); wr32(p + 24, type | (instance << 8));
        wr32(p + 28, k < 6 ? 0x100 : 0);
        const char *nm = objs[k].nm;
        for (int i = 0; nm[i]; i++) wr16(p + 32 + 2ull * i, (uint16_t)nm[i]);
        uint64_t a[2] = { p, ref };
        if (!(uint32_t)guest_call(c, cb, 2, a)) break;   // DIENUM_STOP
    }
    RET(DI_OK);
}
static int axis_index(uint32_t g1) {
    switch (g1) {
    case GUID1_XAXIS: return 0; case GUID1_YAXIS: return 1; case GUID1_RXAXIS: return 2;
    case GUID1_RYAXIS: return 3; case GUID1_ZAXIS: return 4; case GUID1_RZAXIS: return 5;
    default: return -1;
    }
}
static int property_axis(Dev *d, uint64_t p) {
    uint32_t obj = rd32(p + 8), how = rd32(p + 12);
    if (how == 0) return -2; // all axes
    if (how == 1) {
        for (int i = 0; i < d->nobj; i++) if (d->obj[i].ofs == obj) return axis_index(d->obj[i].guid1);
    }
    if (how == 2 && (obj & 3)) {
        static const int axes[] = {0, 1, 4, 2, 3, 5};
        unsigned instance = (obj >> 8) & 65535;
        if (instance < 6) return axes[instance];
    }
    return -1;
}
static void d_GetProperty(CPU *c) {
    // DIPROPDWORD: diph {dwSize, dwHeaderSize, dwObj, dwHow} + dwData at +16; DIPROP_BUFFERSIZE is MAKEDIPROP(1)
    if (A1 == 1) { wr32(A2 + 16, THIS_D->buf_cap); RET(DI_OK); return; }
    if (A1 == 4 && THIS_D->kind == DEV_GAMEPAD) {
        int ax = property_axis(THIS_D, A2);
        if (ax == -2) ax = 0;
        if (ax < 0) { RET(DIERR_INVALIDPARAM); return; }
        wr32(A2 + 16, (uint32_t)THIS_D->axmin[ax]); wr32(A2 + 20, (uint32_t)THIS_D->axmax[ax]); RET(DI_OK); return;
    }
    RET(0x80004001u);
}
static void d_SetProperty(CPU *c) {
    if (A1 == 1) { pthread_mutex_lock(&dmu); THIS_D->buf_cap = rd32(A2 + 16); if (THIS_D->buf_cap > 1024) THIS_D->buf_cap = 1024; pthread_mutex_unlock(&dmu); RET(DI_OK); return; }
    if (A1 == 4 && THIS_D->kind == DEV_GAMEPAD) {   // DIPROP_RANGE is the integer 4, not a GUID pointer
        int ax = property_axis(THIS_D, A2);
        int32_t lo = (int32_t)rd32(A2 + 16), hi = (int32_t)rd32(A2 + 20);
        if (ax == -1 || lo >= hi) { RET(DIERR_INVALIDPARAM); return; }
        for (int i = 0; i < 6; i++) if (ax == -2 || ax == i) { THIS_D->axmin[i] = lo; THIS_D->axmax[i] = hi; }
        RET(DI_OK); return;
    }
    RET(0x80004001u);
}
static void set_mouse_capture(int on) {
    static int captured;
    if (on == captured) return;
    captured = on;
    CGAssociateMouseAndMouseCursorPosition(!on);
    cocoa_cursor_visible(!on);
}
static void d_Acquire(CPU *c) {
    Dev *d = THIS_D;
    pthread_mutex_lock(&dmu);
    int was = d->acquired; d->acquired = 1;
    if (!was && d->kind == DEV_MOUSE) { mx = my = mz = 0; }
    pthread_mutex_unlock(&dmu);
    if (d->kind == DEV_MOUSE && d->exclusive) set_mouse_capture(1);
    RET(was ? DI_NOEFFECT : DI_OK);
}
static void d_Unacquire(CPU *c) {
    Dev *d = THIS_D;
    pthread_mutex_lock(&dmu); int was = d->acquired; d->acquired = 0; d->qn = 0; pthread_mutex_unlock(&dmu);
    if (d->kind == DEV_MOUSE && d->exclusive) set_mouse_capture(0);
    RET(was ? DI_OK : DI_NOEFFECT);
}
// GetDeviceState(cbData, data)
static void d_GetDeviceState(CPU *c) {
    Dev *d = THIS_D; uint32_t n = (uint32_t)A1; uint8_t *out = PTR(A2);
    { static int nk, nm, ng; int *cnt = d->kind == DEV_KEYBOARD ? &nk : d->kind == DEV_MOUSE ? &nm : &ng;
      if (*cnt < 3 || (*cnt % 2000) == 0) rt_log("[dinput] GetDeviceState(%s) #%d\n", d->kind == DEV_KEYBOARD ? "kb" : d->kind == DEV_MOUSE ? "mouse" : "pad", *cnt);
      (*cnt)++; }
    if (!d->acquired) { RET(DIERR_NOTACQUIRED); return; }
    pthread_mutex_lock(&dmu);
    memset(out, 0, n);
    if (d->kind == DEV_KEYBOARD) memcpy(out, keys, n < 256 ? n : 256);
    else if (d->kind == DEV_MOUSE) {   // DIMOUSESTATE (16) / DIMOUSESTATE2 (20): lX, lY, lZ, rgbButtons[]
        int32_t v[3] = { mx, my, mz };
        memcpy(out, v, n < 12 ? n : 12);
        if (n > 12) memcpy(out + 12, mbuttons, n - 12 < 8 ? n - 12 : 8);
        mx = my = mz = 0;
    } else {   // DEV_GAMEPAD: fill the objects the game's data format asked for
        int32_t axes[6]; int32_t pov; uint32_t btns;
        pthread_mutex_unlock(&dmu);
        if (!gamepad_di_state(d->pad_slot, axes, &pov, &btns)) { RET(0x80040209u); return; }
        pthread_mutex_lock(&dmu);
        int bi = 0;
        for (int i = 0; i < d->nobj; i++) {
            DObj *o = &d->obj[i];
            if (o->guid1 == GUID1_BUTTON) {
                if (o->ofs + 1 <= n && bi < 32) out[o->ofs] = ((btns >> bi) & 1u) ? 0x80 : 0x00;
                bi++;
            } else if (o->guid1 == GUID1_POV) {
                if (o->ofs + 4 <= n) wr32((uint64_t)(uintptr_t)(out + o->ofs), (uint32_t)pov);
            } else {
                int ax = axis_index(o->guid1);
                if (ax < 0) continue;
                int32_t lo = ax >= 4 ? 0 : -32768, hi = 32767;
                int32_t mn = d->axmin[ax], mx2 = d->axmax[ax];
                if (mx2 <= mn) { mn = lo; mx2 = hi; }
                int32_t v = (int32_t)((int64_t)(axes[ax] - lo) * ((int64_t)mx2 - mn) / (hi - lo) + mn);
                if (o->ofs + 4 <= n) wr32((uint64_t)(uintptr_t)(out + o->ofs), (uint32_t)v);
                else if (o->ofs + 2 <= n) wr16((uint64_t)(uintptr_t)(out + o->ofs), (uint16_t)v);
            }
        }
    }
    pthread_mutex_unlock(&dmu);
    RET(DI_OK);
}
// GetDeviceData(cbObjectData, DIDEVICEOBJECTDATA *rgdod, DWORD *inout, flags)
// DIDEVICEOBJECTDATA (x64): dwOfs +0, dwData +4, dwTimeStamp +8, dwSequence +12, uAppData +16 (24 bytes)
static void d_GetDeviceData(CPU *c) {
    Dev *d = THIS_D; uint32_t sz = (uint32_t)A1; uint64_t out = A2, pn = A3; uint32_t fl = (uint32_t)AN(4);
    if (!d->acquired) { RET(DIERR_NOTACQUIRED); return; }
    if (!d->buf_cap) { RET(DIERR_INVALIDPARAM); return; }
    pthread_mutex_lock(&dmu);
    uint32_t want = rd32(pn), got = 0;
    if (!out) { got = (uint32_t)d->qn < want ? (uint32_t)d->qn : want; if (!(fl & DIGDD_PEEK) && want) { d->qh = (d->qh + (int)got) % 1024; d->qn -= (int)got; } }
    else {
        for (; got < want && (int)got < d->qn; got++) {
            Ev *e = &d->q[(d->qh + (int)got) % 1024]; uint64_t p = out + (uint64_t)got * sz;
            wr32(p, e->ofs); wr32(p + 4, e->data); wr32(p + 8, e->time); wr32(p + 12, e->seq);
            if (sz >= 24) wr64(p + 16, 0);
        }
        if (!(fl & DIGDD_PEEK)) { d->qh = (d->qh + (int)got) % 1024; d->qn -= (int)got; }
    }
    int ov = d->overflow; d->overflow = 0;
    pthread_mutex_unlock(&dmu);
    wr32(pn, got);
    RET(ov ? DI_BUFFEROVERFLOW : DI_OK);
}
// SetDataFormat(DIDATAFORMAT*): dwSize +0, dwObjSize +4, dwFlags +8, dwDataSize +12, dwNumObjs +16, rgodf +24
// DIOBJECTDATAFORMAT (x64): pguid +0, dwOfs +8, dwType +12, dwFlags +16 (24 bytes each)
static void d_SetDataFormat(CPU *c) {
    Dev *d = THIS_D; uint64_t fmt = A1;
    uint32_t dsize = rd32(fmt + 12), nobj = rd32(fmt + 16);
    uint64_t rgodf = rd64(fmt + 24);
    d->data_size = dsize; d->nobj = 0;
    if (nobj > 200) nobj = 200;
    for (uint32_t i = 0; i < nobj && d->nobj < 80; i++) {
        uint64_t o = rgodf + (uint64_t)i * 24;
        uint64_t pg = rd64(o);
        d->obj[d->nobj].guid1 = pg ? rd32(pg) : 0;
        d->obj[d->nobj].ofs = rd32(o + 8);
        d->obj[d->nobj].type = rd32(o + 12);
        d->nobj++;
    }
    for (int i = 0; i < 6; i++) { d->axmin[i] = i >= 4 ? 0 : -32768; d->axmax[i] = 32767; }
    RET(DI_OK);
}
static void d_SetEventNotification(CPU *c) { RET(DI_OK); }
static void d_SetCooperativeLevel(CPU *c) { THIS_D->exclusive = ((uint32_t)A2 & DISCL_EXCLUSIVE) != 0; RET(DI_OK); }
static void d_GetObjectInfo(CPU *c) { RET(DIERR_INVALIDPARAM); }
// GetDeviceInfo(DIDEVICEINSTANCEW*): dwSize +0, guidInstance +4, guidProduct +20, dwDevType +36, tszInstanceName[260] +40
static void wr_guid16(uint64_t p, const uint8_t g[16]) { for (int i = 0; i < 16; i++) wr8(p + i, g[i]); }
static void d_GetDeviceInfo(CPU *c) {
    Dev *d = THIS_D; uint64_t p = A1; uint32_t sz = rd32(p);
    if (sz > 4) memset(PTR(p + 4), 0, sz - 4);
    static const uint8_t inst_kb[16] = {0x61,0x2B,0x1D,0x6F,0xA0,0xD5,0xCF,0x11,0xBF,0xC7,0x44,0x45,0x53,0x54,0x00,0x00};
    static const uint8_t inst_ms[16] = {0x60,0x2B,0x1D,0x6F,0xA0,0xD5,0xCF,0x11,0xBF,0xC7,0x44,0x45,0x53,0x54,0x00,0x00};
    uint8_t gi[16] = {0x70,0x2B,0x1D,0x6F,0xA0,0xD5,0xCF,0x11,0xBF,0xC7,0x44,0x45,0x53,0x54,0x00,0x00};
    gi[15] = (uint8_t)d->pad_slot;
    wr_guid16(p + 4, d->kind == DEV_MOUSE ? inst_ms : d->kind == DEV_KEYBOARD ? inst_kb : gi);
    GamepadInfo info; gamepad_identity(d->pad_slot, NULL, &info);
    wr_guid16(p + 20, d->kind == DEV_GAMEPAD ? info.product : (d->kind == DEV_MOUSE ? inst_ms : inst_kb));
    wr32(p + 36, d->kind == DEV_MOUSE ? 0x112 : d->kind == DEV_KEYBOARD ? 0x413 : (DI8DEVTYPE_GAMEPAD | (1 << 8)));
    char nm[64];
    if (d->kind == DEV_GAMEPAD) snprintf(nm, sizeof nm, "%s", info.name);
    else snprintf(nm, sizeof nm, "%s", d->kind == DEV_MOUSE ? "Mouse" : "Keyboard");
    for (int i = 0; nm[i] && sz >= 40 + 2u * 260; i++) { wr16(p + 40 + 2ull * i, (uint16_t)nm[i]); wr16(p + 560 + 2ull * i, (uint16_t)nm[i]); }
    RET(DI_OK);
}
static void d_Poll(CPU *c) { RET(DI_NOEFFECT); }
static void d_unsupported(CPU *c) { RET(0x80004001u); }   // E_NOTIMPL (effects, action maps)

// ---------------- IDirectInput8 ----------------
// CreateDevice(this, REFGUID, **device, outer): GUID_SysMouse {6F1D2B60-...}, GUID_SysKeyboard {6F1D2B61-...},
// or a game controller GUID {6F1D2B70-...-<slot>} from EnumDevices
static void di_CreateDevice(CPU *c) {
    uint32_t d1 = rd32(A1);
    int kind = d1 == 0x6F1D2B60u ? DEV_MOUSE : d1 == 0x6F1D2B61u ? DEV_KEYBOARD : d1 == 0x6F1D2B70u ? DEV_GAMEPAD : -1;
    if (kind < 0 || ndevs == 8) { rt_log("[dinput] CreateDevice({%08X-...}) not available\n", d1); wr64(A2, 0); RET(DIERR_DEVICENOTREG); return; }
    Dev *d = calloc(1, sizeof *d);
    d->vtbl = G(vt_dev); d->kind = kind; d->refs = 1;
    if (kind == DEV_GAMEPAD) {
        d->pad_slot = rd8(A1 + 15);
        for (int i = 0; i < 6; i++) { d->axmin[i] = i >= 4 ? 0 : -32768; d->axmax[i] = 32767; }
    }
    pthread_mutex_lock(&dmu); devs[ndevs++] = d; pthread_mutex_unlock(&dmu);
    wr64(A2, G(d));
    rt_log("[dinput] %s created\n", kind == DEV_MOUSE ? "mouse" : kind == DEV_KEYBOARD ? "keyboard" : "gamepad");
    RET(DI_OK);
}
// EnumDevices(this, type, callback, ref, flags): keyboard, mouse and the connected game controllers
static void di_EnumDevices(CPU *c) {
    uint32_t type = (uint32_t)A1; uint64_t cb = A2, ref = A3;
    rt_log("[dinput] EnumDevices(type %u, cb 0x%llx)\n", type, (unsigned long long)cb);
    uint8_t inst[1100];
    // keyboard (DI8DEVCLASS_KEYBOARD 3) and mouse (POINTER 2)
    for (int k = 0; k < 2; k++) {
        uint32_t devclass = k == 0 ? 3 : 2, devtype = k == 0 ? 0x413 : 0x112;
        if (type && type != devclass && type != devtype) continue;
        uint64_t p = G(inst); memset(inst, 0, sizeof inst); wr32(p, sizeof inst);
        wr32(p + 4, k ? 0x6F1D2B60u : 0x6F1D2B61u); wr32(p + 8, 0xD5A0u); wr32(p + 12, 0x11CFu);
        wr32(p + 20, k ? 0x6F1D2B60u : 0x6F1D2B61u); wr32(p + 36, devtype);
        const char *nm = k ? "Mouse" : "Keyboard";
        for (int i = 0; nm[i]; i++) { wr16(p + 40 + 2ull * i, (uint16_t)nm[i]); wr16(p + 560 + 2ull * i, (uint16_t)nm[i]); }
        uint64_t a[2] = { p, ref };
        if (!(uint32_t)guest_call(c, cb, 2, a)) { RET(DI_OK); return; }
    }
    // game controllers (DI8DEVCLASS_GAMECTRL 4)
    if (!type || type == DI8DEVCLASS_GAMECTRL || type == 0x14 || type == 0x15 || type == 0x115) {
        GamepadInfo pads[GAMEPAD_SLOTS];
        int npads = gamepad_snapshot(pads);
        for (int i = 0; i < npads; i++) {
            int slot = pads[i].slot;
            if (slot < 0) continue;
            const char *nm = pads[i].name;
            uint64_t p = G(inst); memset(inst, 0, sizeof inst); wr32(p, sizeof inst);
            uint8_t gi[16] = {0x70,0x2B,0x1D,0x6F,0xA0,0xD5,0xCF,0x11,0xBF,0xC7,0x44,0x45,0x53,0x54,0x00,0x00};
            gi[15] = (uint8_t)slot;
            wr_guid16(p + 4, pads[i].instance); wr_guid16(p + 20, pads[i].product);
            wr32(p + 36, DI8DEVTYPE_GAMEPAD | (1 << 8));
            for (int k = 0; nm[k]; k++) { wr16(p + 40 + 2ull * k, (uint16_t)nm[k]); wr16(p + 560 + 2ull * k, (uint16_t)nm[k]); }
            uint64_t a[2] = { p, ref };
            int r = (int)(uint32_t)guest_call(c, cb, 2, a);
            rt_log("[dinput]   gamepad '%s' slot %d offered, callback -> %d\n", nm, slot, r);
            if (!r) break;   // DIENUM_STOP
        }
    }
    RET(DI_OK);
}
static void di_QueryInterface(CPU *c) { wr64(A2, A0); RET(DI_OK); }
static void di_AddRef(CPU *c) { RET((uint32_t)++di_obj[1]); }
static void di_Release(CPU *c) { RET((uint32_t)(di_obj[1] > 1 ? --di_obj[1] : 0)); }
static void di_GetDeviceStatus(CPU *c) {
    uint32_t d1 = rd32(A1);
    if (d1 == 0x6F1D2B70u) {   // a game controller: attached while its slot still has a pad
        int slot = rd8(A1 + 15); RET(gamepad_connected(slot) ? DI_OK : DI_NOTATTACHED); return;
    }
    RET(d1 == 0x6F1D2B60u || d1 == 0x6F1D2B61u ? DI_OK : DI_NOTATTACHED);
}
static void di_ok(CPU *c) { RET(DI_OK); }

static pthread_once_t di_once = PTHREAD_ONCE_INIT;
static void build(void) {
    gfn di[11] = { di_QueryInterface, di_AddRef, di_Release, di_CreateDevice, di_EnumDevices, di_GetDeviceStatus,
                   di_ok, di_ok, d_unsupported, d_unsupported, d_unsupported };
    for (int i = 0; i < 11; i++) vt_di[i] = rt_host_fn(di[i], "IDirectInput8");
    gfn dv[32] = { d_QueryInterface, d_AddRef, d_Release, d_GetCapabilities, d_EnumObjects, d_GetProperty, d_SetProperty,
                   d_Acquire, d_Unacquire, d_GetDeviceState, d_GetDeviceData, d_SetDataFormat, d_SetEventNotification,
                   d_SetCooperativeLevel, d_GetObjectInfo, d_GetDeviceInfo, di_ok, di_ok, d_unsupported, d_unsupported,
                   d_unsupported, d_unsupported, d_unsupported, d_unsupported, d_unsupported, d_Poll, d_unsupported,
                   d_unsupported, d_unsupported, d_unsupported, d_unsupported, d_unsupported };
    for (int i = 0; i < 32; i++) vt_dev[i] = rt_host_fn(dv[i], "IDirectInputDevice8");
    di_obj[0] = G(vt_di); di_obj[1] = 1;
}
// DirectInput8Create(hinst, version, riid, **out, outer)
void I_dinput8_dll_DirectInput8Create(CPU *c) {
    pthread_once(&di_once, build);
    if (!A3) { RET(DIERR_INVALIDPARAM); return; }
    di_obj[1]++;
    wr64(A3, G(di_obj));
    rt_log("[dinput] DirectInput8Create(version 0x%x)\n", (unsigned)A1);
    RET(DI_OK);
}
