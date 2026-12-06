// Raw Input (user32): RegisterRawInputDevices, GetRawInputData and WM_INPUT. id Tech 7 reads the mouse and keyboard this
// way (DOOM 2016 used DirectInput). The AppKit events that drive DirectInput (dinput.c's di_* hooks, called from cocoa.m
// and window.c) also become WM_INPUT packets, posted to the registered window (or the focused one) of each device
// class the game registered: relative mouse motion, buttons and wheel; keyboard make/break codes.
#include <pthread.h>
#include <string.h>
#include <time.h>
#include <stdlib.h>
#include "rt.h"

void win_from_cocoa(uint64_t h, uint32_t msg, uint64_t wp, uint64_t lp);   // window.c: post to a window's queue
uint64_t win_focus(void);                                                   // window.c: the focused window

#define WM_INPUT 0x00FF
#define RID_INPUT 0x10000003u
#define RID_HEADER 0x10000005u
#define RIDEV_REMOVE 0x1u
enum { RIM_TYPEMOUSE = 0, RIM_TYPEKEYBOARD = 1 };
// RAWINPUT (x64): header {dwType +0, dwSize +4, hDevice +8, wParam +16} (24 bytes), then the device data (the union
// is 24 bytes: RAWMOUSE {usFlags +0, usButtonFlags +4, usButtonData +6, ulRawButtons +8, lLastX +12, lLastY +16,
// ulExtraInformation +20}; RAWKEYBOARD {MakeCode +0, Flags +2, Reserved +4, VKey +6, Message +8, ExtraInformation +12})
#define HDR 24
#define RAWINPUT_SIZE 48
#define DEV_MOUSE 0x52490001ull      // the hDevice values reported (one mouse, one keyboard)
#define DEV_KEYBOARD 0x52490002ull

static struct { int on; uint64_t hwnd; uint32_t flags; } reg[2];   // [0] mouse (page 1 usage 2), [1] keyboard (usage 6)
// packets in flight: a ring; the HRAWINPUT is the slot index tagged, valid until the ring wraps (1024 packets later)
#define NPKT 1024
static uint8_t pkt[NPKT][RAWINPUT_SIZE];
static uint32_t pkt_next;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
#define HRAW_TAG 0x5241570000000000ull   // 'RAW' in the top bytes

// RegisterRawInputDevices(RAWINPUTDEVICE *devs, n, cbSize): RAWINPUTDEVICE {usUsagePage +0, usUsage +2, dwFlags +4,
// hwndTarget +8} (16 bytes)
void I_user32_dll_RegisterRawInputDevices(CPU *c) {
    uint64_t d = A0; uint32_t n = (uint32_t)A1, sz = (uint32_t)A2;
    if (sz < 16) { set_last_error(87); RET(0); return; }
    for (uint32_t i = 0; i < n; i++, d += sz) {
        uint16_t page = rd16(d), usage = rd16(d + 2); uint32_t flags = rd32(d + 4); uint64_t hwnd = rd64(d + 8);
        int k = page == 1 && usage == 2 ? 0 : page == 1 && usage == 6 ? 1 : -1;
        rt_log("[rawinput] register page %u usage %u flags 0x%x hwnd 0x%llx%s\n", page, usage, flags, (unsigned long long)hwnd,
               k < 0 ? " (not a mouse or keyboard: ignored)" : "");
        if (k < 0) continue;
        reg[k].on = !(flags & RIDEV_REMOVE); reg[k].hwnd = hwnd; reg[k].flags = flags;
        if (k == 0 && reg[k].on) { void rt_hid_mouse_start(void); rt_hid_mouse_start(); }
    }
    RET(1);
}

// Mouse motion is coalesced: while the last motion packet is still unread (its WM_INPUT waiting in the queue), new
// motion is added into it instead of posting another message. A mouse reports at up to 1000 Hz (more with separate
// X/Y events); one WM_INPUT per event backs up the window queue, so the motion arrives late and keys wait behind it.
static int pend_slot = -1;          // slot of the unread motion-only packet, or -1
static uint64_t pend_ns;            // when it was posted (a packet never read within 100 ms is given up on)
static uint64_t now_ns(void);
static long n_posted, n_read;   // RT_CURSOR_TRACE counters
static uint64_t slot_ns[4096];  // when each packet was posted (its age when the game reads it)
// always on, one line every 10 s: how long mouse packets waited for the game, and how long the event pump was away
static uint64_t st_t0, st_maxage, st_pumpgap, st_pump_last; static long st_n, st_slow, st_stale, st_pumps;
// from cocoa.m, per mouse-motion event: how old the event was when the app got it (its system timestamp against
// now), the time since the motion event before it, and its size in points. A "jump" is an event that follows a
// silence of 30 ms or more and carries 30 points or more: motion that was held back somewhere and came in one piece.
static uint64_t st_evage, st_jgap; static long st_ev, st_evslow, st_jumps; static int st_jmag;
void rt_input_event(uint64_t age_ns, uint64_t gap_ns, int mag) {
    pthread_mutex_lock(&mu);
    st_ev++; if (age_ns > st_evage) st_evage = age_ns; if (age_ns > 25000000ull) st_evslow++;
    if (gap_ns >= 30000000ull && gap_ns < 1000000000ull && mag >= 30) { st_jumps++; if (mag > st_jmag) { st_jmag = mag; st_jgap = gap_ns; } }
    pthread_mutex_unlock(&mu);
}
void rt_input_pump_mark(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); uint64_t n = (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
    pthread_mutex_lock(&mu);
    if (st_pump_last && n - st_pump_last > st_pumpgap) st_pumpgap = n - st_pump_last;
    st_pump_last = n; st_pumps++;
    pthread_mutex_unlock(&mu);
}
static void send(int k, uint32_t type, const void *data, size_t n) {
    if (!reg[k].on) return;
    uint64_t h = reg[k].hwnd ? reg[k].hwnd : win_focus();
    if (!h) return;
    int motion_only = 0;
    if (k == 0) { uint16_t bf; memcpy(&bf, (const uint8_t *)data + 4, 2); motion_only = bf == 0; }
    pthread_mutex_lock(&mu);
    if (k == 0) {
        if (motion_only && pend_slot >= 0 && now_ns() - pend_ns < 100000000ull) {
            uint8_t *q = pkt[pend_slot] + HDR; int32_t x, y, ax, ay;
            memcpy(&x, q + 12, 4); memcpy(&y, q + 16, 4); memcpy(&ax, (const uint8_t *)data + 12, 4); memcpy(&ay, (const uint8_t *)data + 16, 4);
            x += ax; y += ay; memcpy(q + 12, &x, 4); memcpy(q + 16, &y, 4);
            pthread_mutex_unlock(&mu);
            return;
        }
        if (motion_only && pend_slot >= 0) st_stale++;   // (the earlier packet sat unread for 100 ms)
        pend_slot = -1;   // a button / wheel packet: later motion goes after it, not into the earlier packet
    }
    uint32_t slot = pkt_next++ % NPKT;
    uint8_t *p = pkt[slot];
    memset(p, 0, RAWINPUT_SIZE);
    uint32_t sz = RAWINPUT_SIZE; uint64_t dev = k ? DEV_KEYBOARD : DEV_MOUSE, wp = 0;   // RIM_INPUT: the app is in front
    memcpy(p, &type, 4); memcpy(p + 4, &sz, 4); memcpy(p + 8, &dev, 8); memcpy(p + 16, &wp, 8);
    memcpy(p + HDR, data, n);
    slot_ns[slot % 4096] = now_ns();
    if (motion_only) { pend_slot = (int)slot; pend_ns = now_ns(); n_posted++; }
    pthread_mutex_unlock(&mu);
    win_from_cocoa(h, WM_INPUT, 0, HRAW_TAG | slot);
}

// mouse: relative motion, button transitions (RI_MOUSE_* flags), wheel
static void mouse(uint16_t bflags, int16_t bdata, int32_t dx, int32_t dy) {
    uint8_t m[24] = {0};
    uint16_t usflags = 0;   // MOUSE_MOVE_RELATIVE
    memcpy(m, &usflags, 2); memcpy(m + 4, &bflags, 2); memcpy(m + 6, &bdata, 2); memcpy(m + 12, &dx, 4); memcpy(m + 16, &dy, 4);
    send(0, RIM_TYPEMOUSE, m, sizeof m);
}
// RIDEV_NOLEGACY (0x30) on the mouse: Windows sends no WM_MOUSEMOVE / button / wheel messages for it (cocoa.m checks)
int rt_raw_mouse_nolegacy(void) { return reg[0].on && (reg[0].flags & 0x30) == 0x30; }
// motion: IOHID counts (hidmouse.m) when the device reports them, else the event deltas (cocoa.m / dinput.c);
// the deltas are dropped while counts keep arriving, so the motion isn't sent twice
static _Atomic uint64_t counts_ns;
static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static void motion(int dx, int dy) {
    static int trace = -1; static long sx, sy, n;
    if (trace < 0) trace = getenv("RT_CURSOR_TRACE") != NULL;
    if (trace && (sx += dx, sy += dy, ++n % 50 == 0)) rt_log("[rawinput] %ld moves, total %ld,%ld; %ld WM_INPUT posted, %ld read\n", n, sx, sy, n_posted, n_read);
    mouse(0, 0, dx, dy);
}
void rt_raw_mouse_counts(int dx, int dy) { counts_ns = now_ns(); if (dx || dy) motion(dx, dy); }
void rt_raw_mouse_move(int dx, int dy) {
    if (!dx && !dy) return;
    if (now_ns() - counts_ns < 250000000ull) return;   // a counting mouse is moving: it is the source
    motion(dx, dy);
}
int rt_raw_mouse_registered(void) { return reg[0].on; }
void rt_raw_mouse_wheel(int dz) { mouse(0x0400, (int16_t)dz, 0, 0); }   // RI_MOUSE_WHEEL, usButtonData = delta
// b: 0 left, 1 right, 2 middle, 3 button 4, 4 button 5 (DirectInput's order)
void rt_raw_mouse_button(int b, int down) {
    static const uint16_t dn[5] = {0x0001, 0x0004, 0x0010, 0x0040, 0x0100};   // RI_MOUSE_*_DOWN; *_UP is twice that
    if (b < 0 || b > 4) return;
    mouse(down ? dn[b] : (uint16_t)(dn[b] << 1), 0, 0, 0);
}
// keyboard: set-1 scancode, E0 prefix, Windows virtual key
void rt_raw_key(uint32_t scan, int ext, uint32_t vk, int down) {
    uint8_t m[24] = {0};
    uint16_t make = (uint16_t)scan, flags = (uint16_t)((down ? 0 : 1) | (ext ? 2 : 0)), vkey = (uint16_t)vk;   // RI_KEY_BREAK, RI_KEY_E0
    uint32_t msg = down ? 0x0100 : 0x0101;   // WM_KEYDOWN / WM_KEYUP
    memcpy(m, &make, 2); memcpy(m + 2, &flags, 2); memcpy(m + 6, &vkey, 2); memcpy(m + 8, &msg, 4);
    send(1, RIM_TYPEKEYBOARD, m, sizeof m);
}

// GetRawInputData(hRawInput, command, pData, *pcbSize, cbSizeHeader) -> bytes copied, or (UINT)-1
void I_user32_dll_GetRawInputData(CPU *c) {
    uint64_t h = A0, out = A2, psize = A3; uint32_t cmd = (uint32_t)A1, hdr = (uint32_t)AN(4);
    if ((h & ~0xFFFFull) != HRAW_TAG || (h & 0xFFFF) >= NPKT || hdr != HDR || !psize) { set_last_error(6); RET(0xFFFFFFFFu); return; }
    uint32_t n = cmd == RID_HEADER ? HDR : cmd == RID_INPUT ? RAWINPUT_SIZE : 0;
    if (!n) { set_last_error(87); RET(0xFFFFFFFFu); return; }
    if (!out) { wr32(psize, n); RET(0); return; }
    if (rd32(psize) < n) { set_last_error(122); RET(0xFFFFFFFFu); return; }   // ERROR_INSUFFICIENT_BUFFER
    pthread_mutex_lock(&mu);
    memcpy(PTR(out), pkt[h & 0xFFFF], n);
    if (cmd == RID_INPUT && (int)(h & 0xFFFF) == pend_slot) pend_slot = -1, n_read++;   // read: later motion starts a new packet
    if (cmd == RID_INPUT) {
        uint32_t ty; memcpy(&ty, pkt[h & 0xFFFF], 4);
        if (ty != RIM_TYPEKEYBOARD) {
            uint64_t nw = now_ns(), age = nw - slot_ns[(h & 0xFFFF) % 4096];
            st_n++; if (age > st_maxage) st_maxage = age; if (age > 25000000ull) st_slow++;
            if (!st_t0) st_t0 = nw;
            if (nw - st_t0 > 10000000000ull) {
                rt_log("[rawinput] 10 s: %ld mouse packets read (%.0f/s), longest wait %.1f ms, %ld waited over 25 ms, %ld left unread for 100 ms; event pump ran %ld times, longest gap %.1f ms\n",
                       st_n, st_n / ((nw - st_t0) / 1e9), st_maxage / 1e6, st_slow, st_stale, st_pumps, st_pumpgap / 1e6);
                rt_log("[rawinput] 10 s: %ld motion events from macOS, oldest on arrival %.1f ms, %ld over 25 ms; %ld jumps (biggest %d points after %.0f ms of silence)\n",
                       st_ev, st_evage / 1e6, st_evslow, st_jumps, st_jmag, st_jgap / 1e6);
                st_ev = st_evslow = st_jumps = 0; st_evage = st_jgap = 0; st_jmag = 0;
                st_t0 = nw; st_n = st_slow = st_stale = st_pumps = 0; st_maxage = st_pumpgap = 0;
            }
        }
    }
    static int lat = -1; if (lat < 0) lat = getenv("RT_INPUT_LATENCY") != NULL;
    if (lat && cmd == RID_INPUT) {
        static double sum[2], mx[2]; static long cnt[2];
        uint32_t type; memcpy(&type, pkt[h & 0xFFFF], 4); int k = type == RIM_TYPEKEYBOARD;
        double age = (now_ns() - slot_ns[(h & 0xFFFF) % 4096]) / 1e6;
        sum[k] += age; if (age > mx[k]) mx[k] = age;
        if (++cnt[k] % (k ? 20 : 300) == 0) { rt_log("[rawinput] %s packet age when read: %.1f ms avg, %.1f max\n", k ? "key" : "mouse", sum[k] / (k ? 20 : 300), mx[k]); sum[k] = mx[k] = 0; }
    }
    pthread_mutex_unlock(&mu);
    RET(n);
}
