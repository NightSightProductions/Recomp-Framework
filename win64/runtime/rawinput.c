// Raw Input (user32): RegisterRawInputDevices, GetRawInputData and WM_INPUT. id Tech 7 reads the mouse and keyboard
// this way (DOOM 2016 used DirectInput). The AppKit events that drive DirectInput (dinput.c's di_* hooks, called from
// cocoa.m and window.c) also become WM_INPUT packets, posted to the registered window (or the focused one) of each
// device class the game registered: relative mouse motion, buttons and wheel; keyboard make/break codes.
#include <pthread.h>
#include <string.h>
#include <time.h>
#include <stdlib.h>
#include "rt.h"

void win_from_cocoa(uint64_t h, uint32_t msg, uint64_t wp, uint64_t lp);   // window.c: post to a window's queue
uint64_t win_focus(void);   // window.c: the focused window
void rt_hid_mouse_start(void);   // hidmouse.m: raw counts from IOHID

#define ERROR_INVALID_HANDLE 6
#define ERROR_INVALID_PARAMETER 87
#define ERROR_INSUFFICIENT_BUFFER 122

#define WM_INPUT 0x00FF
#define WM_KEYDOWN 0x0100
#define WM_KEYUP 0x0101
#define RID_INPUT 0x10000003u
#define RID_HEADER 0x10000005u
#define RIDEV_REMOVE 0x1u
#define RIDEV_NOLEGACY 0x30
enum { RIM_TYPEMOUSE = 0, RIM_TYPEKEYBOARD = 1 };
#define GET_RAW_INPUT_DATA_FAILED 0xFFFFFFFFu   // GetRawInputData's (UINT)-1

#define HID_USAGE_PAGE_GENERIC 1
#define HID_USAGE_GENERIC_MOUSE 2
#define HID_USAGE_GENERIC_KEYBOARD 6

// RAWINPUTDEVICE (16 bytes)
#define RAWINPUTDEVICE_usUsagePage 0
#define RAWINPUTDEVICE_usUsage 2
#define RAWINPUTDEVICE_dwFlags 4
#define RAWINPUTDEVICE_hwndTarget 8
#define RAWINPUTDEVICE_SIZE 16

// RAWINPUT (x64): a RAWINPUTHEADER (24 bytes), then the device data (a union of 24 bytes: RAWMOUSE or RAWKEYBOARD)
#define RAWINPUTHEADER_dwType 0
#define RAWINPUTHEADER_dwSize 4
#define RAWINPUTHEADER_hDevice 8
#define RAWINPUTHEADER_wParam 16
#define RAWINPUTHEADER_SIZE 24
#define RAWINPUT_DATA_SIZE 24
#define RAWINPUT_SIZE 48

// RAWMOUSE (ulRawButtons +8 and ulExtraInformation +20 stay 0)
#define RAWMOUSE_usFlags 0
#define RAWMOUSE_usButtonFlags 4
#define RAWMOUSE_usButtonData 6
#define RAWMOUSE_lLastX 12
#define RAWMOUSE_lLastY 16
#define MOUSE_MOVE_RELATIVE 0
#define RI_MOUSE_LEFT_BUTTON_DOWN 0x0001
#define RI_MOUSE_RIGHT_BUTTON_DOWN 0x0004
#define RI_MOUSE_MIDDLE_BUTTON_DOWN 0x0010
#define RI_MOUSE_BUTTON_4_DOWN 0x0040
#define RI_MOUSE_BUTTON_5_DOWN 0x0100
#define RI_MOUSE_WHEEL 0x0400

// RAWKEYBOARD (Reserved +4 and ExtraInformation +12 stay 0)
#define RAWKEYBOARD_MakeCode 0
#define RAWKEYBOARD_Flags 2
#define RAWKEYBOARD_VKey 6
#define RAWKEYBOARD_Message 8
#define RI_KEY_BREAK 1
#define RI_KEY_E0 2

// the hDevice values reported (one mouse, one keyboard)
#define HDEVICE_MOUSE 0x52490001ull
#define HDEVICE_KEYBOARD 0x52490002ull

#define NS_PER_MS 1000000ull
#define NS_PER_SECOND 1000000000ull

// What the game registered, per device class
enum { DEVICE_MOUSE = 0, DEVICE_KEYBOARD = 1 };
static struct {
    int on;
    uint64_t hwnd;
    uint32_t flags;
} registered[2];

// packets in flight: a ring; the HRAWINPUT is the slot index tagged, valid until the ring wraps (1024 packets later)
#define PACKET_SLOTS 1024
static uint8_t packets[PACKET_SLOTS][RAWINPUT_SIZE];
static uint32_t next_packet;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
#define HRAW_TAG 0x5241570000000000ull   // 'RAW' in the top bytes
#define HRAW_SLOT_MASK 0xFFFF

// RegisterRawInputDevices(RAWINPUTDEVICE *devices, count, cbSize)
void I_user32_dll_RegisterRawInputDevices(CPU *c) {
    uint64_t entry = A0;
    uint32_t count = (uint32_t)A1;
    uint32_t entry_size = (uint32_t)A2;
    if (entry_size < RAWINPUTDEVICE_SIZE) {
        set_last_error(ERROR_INVALID_PARAMETER);
        RET(0);
        return;
    }
    for (uint32_t i = 0; i < count; i++, entry += entry_size) {
        uint16_t page = rd16(entry + RAWINPUTDEVICE_usUsagePage);
        uint16_t usage = rd16(entry + RAWINPUTDEVICE_usUsage);
        uint32_t flags = rd32(entry + RAWINPUTDEVICE_dwFlags);
        uint64_t hwnd = rd64(entry + RAWINPUTDEVICE_hwndTarget);
        int device = page == HID_USAGE_PAGE_GENERIC && usage == HID_USAGE_GENERIC_MOUSE      ? DEVICE_MOUSE
                     : page == HID_USAGE_PAGE_GENERIC && usage == HID_USAGE_GENERIC_KEYBOARD ? DEVICE_KEYBOARD
                                                                                             : -1;
        rt_log("[rawinput] register page %u usage %u flags 0x%x hwnd 0x%llx%s\n", page, usage, flags,
               (unsigned long long)hwnd, device < 0 ? " (not a mouse or keyboard: ignored)" : "");
        if (device < 0)
            continue;
        registered[device].on = !(flags & RIDEV_REMOVE);
        registered[device].hwnd = hwnd;
        registered[device].flags = flags;
        if (device == DEVICE_MOUSE && registered[device].on)
            rt_hid_mouse_start();
    }
    RET(1);
}

// Mouse motion is coalesced: while the last motion packet is still unread (its WM_INPUT waiting in the queue), new
// motion is added into it instead of posting another message. A mouse reports at up to 1000 Hz (more with separate
// X/Y events); one WM_INPUT per event backs up the window queue, so the motion arrives late and keys wait behind it.
#define PENDING_MOTION_GIVEN_UP_NS (100 * NS_PER_MS)   // a motion packet never read within 100 ms is given up on
static int pending_motion_slot = -1;   // slot of the unread motion-only packet, or -1
static uint64_t pending_motion_posted_ns;   // when it was posted
static uint64_t now_ns(void);
// RT_CURSOR_TRACE counters
static long motion_packets_posted;
static long motion_packets_read;
// when each packet was posted (its age when the game reads it)
#define POSTED_TIME_SLOTS 4096
static uint64_t slot_posted_ns[POSTED_TIME_SLOTS];

// always on, one line every 10 s: how long mouse packets waited for the game, and how long the event pump was away
#define STATS_PERIOD_NS (10 * NS_PER_SECOND)
#define SLOW_NS (25 * NS_PER_MS)   // a packet or event that waited longer than this counts as slow
static uint64_t stats_period_start_ns;
static uint64_t stats_longest_wait_ns;
static uint64_t stats_longest_pump_gap_ns;
static uint64_t stats_last_pump_ns;
static long stats_packets_read;
static long stats_slow_packets;
static long stats_stale_packets;
static long stats_pump_runs;
// from cocoa.m, per mouse-motion event: how old the event was when the app got it (its system timestamp against
// now), the time since the motion event before it, and its size in points. A "jump" is an event that follows a
// silence of 30 ms or more and carries 30 points or more: motion that was held back somewhere and came in one piece.
#define JUMP_MIN_SILENCE_NS (30 * NS_PER_MS)
#define JUMP_MAX_SILENCE_NS NS_PER_SECOND
#define JUMP_MIN_POINTS 30
static uint64_t stats_oldest_event_ns;
static uint64_t stats_biggest_jump_silence_ns;
static long stats_events;
static long stats_slow_events;
static long stats_jumps;
static int stats_biggest_jump_points;

void rt_input_event(uint64_t age_ns, uint64_t gap_ns, int points) {
    pthread_mutex_lock(&lock);
    stats_events++;
    if (age_ns > stats_oldest_event_ns)
        stats_oldest_event_ns = age_ns;
    if (age_ns > SLOW_NS)
        stats_slow_events++;
    if (gap_ns >= JUMP_MIN_SILENCE_NS && gap_ns < JUMP_MAX_SILENCE_NS && points >= JUMP_MIN_POINTS) {
        stats_jumps++;
        if (points > stats_biggest_jump_points) {
            stats_biggest_jump_points = points;
            stats_biggest_jump_silence_ns = gap_ns;
        }
    }
    pthread_mutex_unlock(&lock);
}

void rt_input_pump_mark(void) {
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    uint64_t now = (uint64_t)time.tv_sec * 1000000000ull + (uint64_t)time.tv_nsec;
    pthread_mutex_lock(&lock);
    if (stats_last_pump_ns && now - stats_last_pump_ns > stats_longest_pump_gap_ns)
        stats_longest_pump_gap_ns = now - stats_last_pump_ns;
    stats_last_pump_ns = now;
    stats_pump_runs++;
    pthread_mutex_unlock(&lock);
}

// Queue one packet (`data`: a RAWMOUSE or RAWKEYBOARD of `size` bytes) and post its WM_INPUT, if the game registered
// the device.
static void send(int device, uint32_t type, const void *data, size_t size) {
    if (!registered[device].on)
        return;
    uint64_t hwnd = registered[device].hwnd ? registered[device].hwnd : win_focus();
    if (!hwnd)
        return;
    int motion_only = 0;
    if (device == DEVICE_MOUSE) {
        uint16_t button_flags;
        memcpy(&button_flags, (const uint8_t *)data + RAWMOUSE_usButtonFlags, 2);
        motion_only = button_flags == 0;
    }
    pthread_mutex_lock(&lock);
    if (device == DEVICE_MOUSE) {
        if (motion_only && pending_motion_slot >= 0 &&
            now_ns() - pending_motion_posted_ns < PENDING_MOTION_GIVEN_UP_NS) {
            uint8_t *pending = packets[pending_motion_slot] + RAWINPUTHEADER_SIZE;
            int32_t x;
            int32_t y;
            int32_t added_x;
            int32_t added_y;
            memcpy(&x, pending + RAWMOUSE_lLastX, 4);
            memcpy(&y, pending + RAWMOUSE_lLastY, 4);
            memcpy(&added_x, (const uint8_t *)data + RAWMOUSE_lLastX, 4);
            memcpy(&added_y, (const uint8_t *)data + RAWMOUSE_lLastY, 4);
            x += added_x;
            y += added_y;
            memcpy(pending + RAWMOUSE_lLastX, &x, 4);
            memcpy(pending + RAWMOUSE_lLastY, &y, 4);
            pthread_mutex_unlock(&lock);
            return;
        }
        if (motion_only && pending_motion_slot >= 0)
            stats_stale_packets++;   // (the earlier packet sat unread for 100 ms)
        // a button / wheel packet: later motion goes after it, not into the earlier packet
        pending_motion_slot = -1;
    }
    uint32_t slot = next_packet++ % PACKET_SLOTS;
    uint8_t *packet = packets[slot];
    memset(packet, 0, RAWINPUT_SIZE);
    uint32_t packet_size = RAWINPUT_SIZE;
    uint64_t hdevice = device ? HDEVICE_KEYBOARD : HDEVICE_MOUSE;
    uint64_t wparam = 0;   // RIM_INPUT: the app is in front
    memcpy(packet + RAWINPUTHEADER_dwType, &type, 4);
    memcpy(packet + RAWINPUTHEADER_dwSize, &packet_size, 4);
    memcpy(packet + RAWINPUTHEADER_hDevice, &hdevice, 8);
    memcpy(packet + RAWINPUTHEADER_wParam, &wparam, 8);
    memcpy(packet + RAWINPUTHEADER_SIZE, data, size);
    slot_posted_ns[slot % POSTED_TIME_SLOTS] = now_ns();
    if (motion_only) {
        pending_motion_slot = (int)slot;
        pending_motion_posted_ns = now_ns();
        motion_packets_posted++;
    }
    pthread_mutex_unlock(&lock);
    win_from_cocoa(hwnd, WM_INPUT, 0, HRAW_TAG | slot);
}

// mouse: relative motion, button transitions (RI_MOUSE_* flags), wheel
static void send_mouse(uint16_t button_flags, int16_t button_data, int32_t dx, int32_t dy) {
    uint8_t raw_mouse[RAWINPUT_DATA_SIZE] = { 0 };
    uint16_t flags = MOUSE_MOVE_RELATIVE;
    memcpy(raw_mouse + RAWMOUSE_usFlags, &flags, 2);
    memcpy(raw_mouse + RAWMOUSE_usButtonFlags, &button_flags, 2);
    memcpy(raw_mouse + RAWMOUSE_usButtonData, &button_data, 2);
    memcpy(raw_mouse + RAWMOUSE_lLastX, &dx, 4);
    memcpy(raw_mouse + RAWMOUSE_lLastY, &dy, 4);
    send(DEVICE_MOUSE, RIM_TYPEMOUSE, raw_mouse, sizeof raw_mouse);
}

// RIDEV_NOLEGACY on the mouse: Windows sends no WM_MOUSEMOVE / button / wheel messages for it (cocoa.m checks)
int rt_raw_mouse_nolegacy(void) {
    return registered[DEVICE_MOUSE].on && (registered[DEVICE_MOUSE].flags & RIDEV_NOLEGACY) == RIDEV_NOLEGACY;
}

// motion: IOHID counts (hidmouse.m) when the device reports them, else the event deltas (cocoa.m / dinput.c);
// the deltas are dropped while counts keep arriving, so the motion isn't sent twice
#define COUNTS_RECENT_NS (250 * NS_PER_MS)
static _Atomic uint64_t last_counts_ns;

static uint64_t now_ns(void) {
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (uint64_t)time.tv_sec * 1000000000ull + (uint64_t)time.tv_nsec;
}

static void motion(int dx, int dy) {
    static int trace = -1;
    static long total_x;
    static long total_y;
    static long moves;
    if (trace < 0)
        trace = getenv("RT_CURSOR_TRACE") != NULL;
    if (trace) {
        total_x += dx;
        total_y += dy;
        moves++;
        if (moves % 50 == 0)
            rt_log("[rawinput] %ld moves, total %ld,%ld; %ld WM_INPUT posted, %ld read\n", moves, total_x, total_y,
                   motion_packets_posted, motion_packets_read);
    }
    send_mouse(0, 0, dx, dy);
}

void rt_raw_mouse_counts(int dx, int dy) {
    last_counts_ns = now_ns();
    if (dx || dy)
        motion(dx, dy);
}

void rt_raw_mouse_move(int dx, int dy) {
    if (!dx && !dy)
        return;
    if (now_ns() - last_counts_ns < COUNTS_RECENT_NS)
        return;   // a counting mouse is moving: it is the source
    motion(dx, dy);
}

int rt_raw_mouse_registered(void) {
    return registered[DEVICE_MOUSE].on;
}

// usButtonData = the wheel delta
void rt_raw_mouse_wheel(int dz) {
    send_mouse(RI_MOUSE_WHEEL, (int16_t)dz, 0, 0);
}

// button: 0 left, 1 right, 2 middle, 3 button 4, 4 button 5 (DirectInput's order)
void rt_raw_mouse_button(int button, int down) {
    // each button's RI_MOUSE_*_UP flag is twice its *_DOWN flag
    static const uint16_t down_flags[5] = { RI_MOUSE_LEFT_BUTTON_DOWN, RI_MOUSE_RIGHT_BUTTON_DOWN,
                                            RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_BUTTON_4_DOWN,
                                            RI_MOUSE_BUTTON_5_DOWN };
    if (button < 0 || button > 4)
        return;
    send_mouse(down ? down_flags[button] : (uint16_t)(down_flags[button] << 1), 0, 0, 0);
}

// keyboard: set-1 scancode, E0 prefix, Windows virtual key
void rt_raw_key(uint32_t scan, int ext, uint32_t vk, int down) {
    uint8_t raw_keyboard[RAWINPUT_DATA_SIZE] = { 0 };
    uint16_t make_code = (uint16_t)scan;
    uint16_t flags = (uint16_t)((down ? 0 : RI_KEY_BREAK) | (ext ? RI_KEY_E0 : 0));
    uint16_t vkey = (uint16_t)vk;
    uint32_t message = down ? WM_KEYDOWN : WM_KEYUP;
    memcpy(raw_keyboard + RAWKEYBOARD_MakeCode, &make_code, 2);
    memcpy(raw_keyboard + RAWKEYBOARD_Flags, &flags, 2);
    memcpy(raw_keyboard + RAWKEYBOARD_VKey, &vkey, 2);
    memcpy(raw_keyboard + RAWKEYBOARD_Message, &message, 4);
    send(DEVICE_KEYBOARD, RIM_TYPEKEYBOARD, raw_keyboard, sizeof raw_keyboard);
}

// RT_INPUT_LATENCY: the average packet age is logged every this many packets read
#define LATENCY_LOG_EVERY_KEYS 20
#define LATENCY_LOG_EVERY_MOUSE_PACKETS 300

// GetRawInputData(hRawInput, command, pData, *pcbSize, cbSizeHeader) -> bytes copied, or (UINT)-1
void I_user32_dll_GetRawInputData(CPU *c) {
    uint64_t handle = A0;
    uint64_t out = A2;
    uint64_t size_inout = A3;
    uint32_t command = (uint32_t)A1;
    uint32_t header_size = (uint32_t)AN(4);
    if ((handle & ~0xFFFFull) != HRAW_TAG || (handle & HRAW_SLOT_MASK) >= PACKET_SLOTS ||
        header_size != RAWINPUTHEADER_SIZE || !size_inout) {
        set_last_error(ERROR_INVALID_HANDLE);
        RET(GET_RAW_INPUT_DATA_FAILED);
        return;
    }
    uint32_t size = command == RID_HEADER ? RAWINPUTHEADER_SIZE : command == RID_INPUT ? RAWINPUT_SIZE : 0;
    if (!size) {
        set_last_error(ERROR_INVALID_PARAMETER);
        RET(GET_RAW_INPUT_DATA_FAILED);
        return;
    }
    if (!out) {
        wr32(size_inout, size);
        RET(0);
        return;
    }
    if (rd32(size_inout) < size) {
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        RET(GET_RAW_INPUT_DATA_FAILED);
        return;
    }
    pthread_mutex_lock(&lock);
    memcpy(PTR(out), packets[handle & HRAW_SLOT_MASK], size);
    if (command == RID_INPUT && (int)(handle & HRAW_SLOT_MASK) == pending_motion_slot) {
        // read: later motion starts a new packet
        pending_motion_slot = -1;
        motion_packets_read++;
    }
    if (command == RID_INPUT) {
        uint32_t type;
        memcpy(&type, packets[handle & HRAW_SLOT_MASK], 4);
        if (type != RIM_TYPEKEYBOARD) {
            uint64_t now = now_ns();
            uint64_t age = now - slot_posted_ns[(handle & HRAW_SLOT_MASK) % POSTED_TIME_SLOTS];
            stats_packets_read++;
            if (age > stats_longest_wait_ns)
                stats_longest_wait_ns = age;
            if (age > SLOW_NS)
                stats_slow_packets++;
            if (!stats_period_start_ns)
                stats_period_start_ns = now;
            if (now - stats_period_start_ns > STATS_PERIOD_NS) {
                rt_log("[rawinput] 10 s: %ld mouse packets read (%.0f/s), longest wait %.1f ms, %ld waited over 25 "
                       "ms, %ld left unread for 100 ms; event pump ran %ld times, longest gap %.1f ms\n",
                       stats_packets_read, stats_packets_read / ((now - stats_period_start_ns) / 1e9),
                       stats_longest_wait_ns / 1e6, stats_slow_packets, stats_stale_packets, stats_pump_runs,
                       stats_longest_pump_gap_ns / 1e6);
                rt_log("[rawinput] 10 s: %ld motion events from macOS, oldest on arrival %.1f ms, %ld over 25 ms; "
                       "%ld jumps (biggest %d points after %.0f ms of silence)\n",
                       stats_events, stats_oldest_event_ns / 1e6, stats_slow_events, stats_jumps,
                       stats_biggest_jump_points, stats_biggest_jump_silence_ns / 1e6);
                stats_jumps = 0;
                stats_slow_events = 0;
                stats_events = 0;
                stats_biggest_jump_silence_ns = 0;
                stats_oldest_event_ns = 0;
                stats_biggest_jump_points = 0;
                stats_period_start_ns = now;
                stats_pump_runs = 0;
                stats_stale_packets = 0;
                stats_slow_packets = 0;
                stats_packets_read = 0;
                stats_longest_pump_gap_ns = 0;
                stats_longest_wait_ns = 0;
            }
        }
    }
    static int latency_trace = -1;
    if (latency_trace < 0)
        latency_trace = getenv("RT_INPUT_LATENCY") != NULL;
    if (latency_trace && command == RID_INPUT) {
        // per device: [0] mouse, [1] keyboard
        static double age_sum[2];
        static double age_max[2];
        static long packets_read[2];
        uint32_t type;
        memcpy(&type, packets[handle & HRAW_SLOT_MASK], 4);
        int device = type == RIM_TYPEKEYBOARD;
        double age = (now_ns() - slot_posted_ns[(handle & HRAW_SLOT_MASK) % POSTED_TIME_SLOTS]) / 1e6;
        age_sum[device] += age;
        if (age > age_max[device])
            age_max[device] = age;
        if (++packets_read[device] % (device ? LATENCY_LOG_EVERY_KEYS : LATENCY_LOG_EVERY_MOUSE_PACKETS) == 0) {
            rt_log("[rawinput] %s packet age when read: %.1f ms avg, %.1f max\n", device ? "key" : "mouse",
                   age_sum[device] / (device ? LATENCY_LOG_EVERY_KEYS : LATENCY_LOG_EVERY_MOUSE_PACKETS),
                   age_max[device]);
            age_max[device] = 0;
            age_sum[device] = 0;
        }
    }
    pthread_mutex_unlock(&lock);
    RET(size);
}
