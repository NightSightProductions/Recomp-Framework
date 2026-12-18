// user32/gdi32 displays: monitors, display modes and gamma, backed by the host's displays (host/display.h).
//
// Every active host display is a monitor. The main display comes first, is primary, and sits at (0,0).
// Coordinates are in pixels: each display's origin (points) is scaled by that display's pixel density.
// Mode changes are accepted but not performed (the game renders into its window at any size).
// Gamma ramps are stored and returned. They are only applied to the real display with RT_GAMMA=1,
// because the host's gamma affects the whole screen, not just the game.
#include "rt.h"
#include <math.h>
#include "host/display.h"
#include <pthread.h>
#include "cocoa.h"

#define HMON_BASE 0x4D4F4E0000000000ull   // fake HMONITOR: base | (index + 1)
#define MAX_DISPLAYS 16
#define RECT_LEFT 0
#define RECT_TOP 4
#define RECT_RIGHT 8
#define RECT_BOTTOM 12
#define MONITORINFO_SIZE_FIELD 0
#define MONITORINFO_MONITOR_RECT 4
#define MONITORINFO_WORK_RECT 20
#define MONITORINFO_FLAGS 36
#define MONITORINFOF_PRIMARY 1

typedef struct {
    uint32_t w;
    uint32_t h;
    uint32_t hz;
} Mode;
typedef struct {
    uint32_t id;
    int32_t x;
    int32_t y;
    uint32_t w;
    uint32_t h;
    uint32_t hz;
    uint32_t native_w;
    uint32_t native_h;
    uint32_t desktop_w;   // native unless RT_DESKTOP
    uint32_t desktop_h;
    Mode *modes;
    int mode_count;
    uint32_t panel_w;   // the panel's native size: no larger mode is offered (0: unknown)
    uint32_t panel_h;
} Disp;   // w,h: the current mode (maybe emulated)
static Disp displays[MAX_DISPLAYS];
static int display_count;
static pthread_once_t disp_once = PTHREAD_ONCE_INIT;

static uint32_t mode_hz(double rate) {
    return rate > 0 ? (uint32_t)(rate + 0.5) : 60;
}
static int mode_cmp(const void *first_arg, const void *second_arg) {
    const Mode *first = first_arg;
    const Mode *second = second_arg;
    if (first->w != second->w)
        return first->w < second->w ? -1 : 1;
    if (first->h != second->h)
        return first->h < second->h ? -1 : 1;
    return first->hz < second->hz ? -1 : first->hz > second->hz;
}
// The game groups resolutions by their exact reduced ratio (w/gcd : h/gcd; x:5 shown as 2x:10, near 16:9 and
// 21:9 snapped). Mac sizes are often a pixel off a simple ratio (1710x1112 is 855:556, not 20:13), which
// left a MacBook's own aspect ratio with a single resolution and odd groups beside it. So every size within
// 0.2% of a simple ratio (denominator up to 16) is moved onto it: 1710x1112 -> 1720x1118 (20:13). The
// emulated modes are scaled to the screen anyway, so the difference is invisible.
static void snap_ratio(uint32_t *w, uint32_t *h) {
    if (!*w || !*h)
        return;
    double ratio = (double)*w / *h;
    for (uint32_t denominator = 1; denominator <= 16; denominator++) {
        uint32_t numerator = (uint32_t)lround(ratio * denominator);
        if (!numerator || fabs((double)numerator / denominator - ratio) / ratio > 0.002)
            continue;
        uint32_t scale = (uint32_t)lround((double)*h / denominator);
        if (scale) {
            *w = scale * numerator;
            *h = scale * denominator;
        }
        return;
    }
}
static void add_mode(Disp *display, uint32_t w, uint32_t h, uint32_t hz) {
    snap_ratio(&w, &h);
    if (h < 480)
        return;   // the game ignores them
    // nothing above the panel's native resolution (macOS lists HiDPI backing sizes, e.g. 6720x3780 on a 4K
    // monitor); the current mode is added separately
    if (display->panel_w && (w > display->panel_w || h > display->panel_h) && !(w == display->w && h == display->h))
        return;
    for (int i = 0; i < display->mode_count; i++)
        if (display->modes[i].w == w && display->modes[i].h == h && display->modes[i].hz == hz)
            return;
    display->modes = realloc(display->modes, sizeof(Mode) * (display->mode_count + 1));
    display->modes[display->mode_count++] = (Mode){ w, h, hz };
}
static void disp_init(void) {
    HostDisplay hosts[MAX_DISPLAYS];
    int count = host_displays(hosts, MAX_DISPLAYS);   // the main display first
    for (int i = 0; i < count; i++) {
        const HostDisplay *host = &hosts[i];
        Disp *display = &displays[display_count];
        display->id = host->id;
        display->w = host->current.pixel_width;
        display->h = host->current.pixel_height;
        display->hz = mode_hz(host->current.refresh_hz);
        snap_ratio(&display->w, &display->h);
        double scale = host->point_width > 0 ? display->w / host->point_width : 1;
        display->x = (int32_t)(host->x * scale);
        display->y = (int32_t)(host->y * scale);
        // the panel's native size: the largest 1x mode (pixels == points); HiDPI backing sizes such as 6720x3780
        // on a 4K monitor are bigger than the panel and are not real resolutions
        display->panel_w = 0;
        display->panel_h = 0;
        for (int j = 0; j < host->mode_count; j++) {
            const HostDisplayMode *mode = &host->modes[j];
            uint32_t w = mode->pixel_width;
            uint32_t h = mode->pixel_height;
            if (w == mode->point_width && h == mode->point_height &&
                (uint64_t)w * h > (uint64_t)display->panel_w * display->panel_h) {
                display->panel_w = w;
                display->panel_h = h;
            }
        }
        if (display->panel_w)
            snap_ratio(&display->panel_w, &display->panel_h);
        for (int j = 0; j < host->mode_count; j++) {
            const HostDisplayMode *mode = &host->modes[j];
            add_mode(display, mode->pixel_width, mode->pixel_height, mode_hz(mode->refresh_hz));
            // the "looks like" size of a HiDPI mode (a MacBook's 1710x1112): only at the screen's own shape and
            // 1280 wide or more, so external monitors don't get odd half-size copies of their modes
            uint32_t looks_like_w = mode->point_width;
            uint32_t looks_like_h = mode->point_height;
            snap_ratio(&looks_like_w, &looks_like_h);
            if (looks_like_w >= 1280 && (uint64_t)looks_like_w * display->h == (uint64_t)looks_like_h * display->w)
                add_mode(display, looks_like_w, looks_like_h, mode_hz(mode->refresh_hz));
        }
        // a ladder of common widths at the screen's own aspect ratio (Windows drivers list these as scaled modes)
        {
            uint32_t gcd = display->w;
            uint32_t rest = display->h;
            while (rest) {
                uint32_t remainder = gcd % rest;
                gcd = rest;
                rest = remainder;
            }
            uint32_t ratio_w = display->w / gcd;
            uint32_t ratio_h = display->h / gcd;
            static const uint32_t widths[] = { 1280, 1440, 1600, 1680, 1920, 2240, 2560, 2880, 3200, 3840, 5120 };
            for (size_t i = 0; ratio_w <= 64 && i < sizeof widths / sizeof *widths; i++) {
                uint32_t multiple = widths[i] / ratio_w;
                if (multiple && multiple * ratio_w <= (display->panel_w ? display->panel_w : display->w))
                    add_mode(display, multiple * ratio_w, multiple * ratio_h, display->hz);
            }
        }
        free(host->modes);
        display->desktop_w = display->w;
        display->native_w = display->w;
        display->desktop_h = display->h;
        display->native_h = display->h;
        add_mode(display, display->w, display->h, display->hz);
        // RT_DESKTOP=WxH: the primary display's desktop is emulated at W x H from the start, so a game in
        // borderless fullscreen renders at W x H and macOS scales the result to the real screen
        unsigned env_w = 0;
        unsigned env_h = 0;
        const char *env = getenv("RT_DESKTOP");
        if (!display_count && env && sscanf(env, "%ux%u", &env_w, &env_h) == 2 && env_w >= 640 && env_h >= 480 &&
            (env_w != display->w || env_h != display->h)) {
            display->w = env_w;
            display->h = env_h;
            display->desktop_w = env_w;
            display->desktop_h = env_h;
            add_mode(display, env_w, env_h, display->hz);
        }
        qsort(display->modes, display->mode_count, sizeof(Mode), mode_cmp);
        rt_log("[display] DISPLAY%d: %ux%u @ %u Hz at (%d,%d)%s, %d modes\n", display_count + 1, display->w, display->h,
               display->hz, display->x, display->y, display_count ? "" : " primary", display->mode_count);
        // RT_LIST_MODES=1: log every display mode of each display
        if (getenv("RT_LIST_MODES"))
            for (int i = 0; i < display->mode_count; i++)
                rt_log("[display]   %ux%u @ %u\n", display->modes[i].w, display->modes[i].h, display->modes[i].hz);
        display_count++;
    }
    if (display_count &&
        (displays[0].desktop_w != displays[0].native_w || displays[0].desktop_h != displays[0].native_h)) {
        rt_log("[display] RT_DESKTOP: desktop %ux%u, scaled to the %ux%u screen\n", displays[0].desktop_w,
               displays[0].desktop_h, displays[0].native_w, displays[0].native_h);
        cocoa_set_virtual_screen((int)displays[0].desktop_w, (int)displays[0].desktop_h);
    }
}
static int disp_count(void) {
    pthread_once(&disp_once, disp_init);
    return display_count;
}
static int mon_index(uint64_t handle) {
    int count = disp_count();
    if ((handle & ~0xFFFFull) != HMON_BASE)
        return -1;
    int i = (int)(handle & 0xFFFF) - 1;
    return i >= 0 && i < count ? i : -1;
}
static uint64_t mon_handle(int i) {
    return HMON_BASE | (uint64_t)(i + 1);
}
static void put_rect(uint64_t rect, const Disp *display) {
    wr32(rect + RECT_LEFT, (uint32_t)display->x);
    wr32(rect + RECT_TOP, (uint32_t)display->y);
    wr32(rect + RECT_RIGHT, (uint32_t)(display->x + (int32_t)display->w));
    wr32(rect + RECT_BOTTOM, (uint32_t)(display->y + (int32_t)display->h));
}

// primary display rect in pixels (window.c)
int rt_primary_rect(int32_t rect[4]) {
    if (!disp_count()) {
        rect[0] = 0;
        rect[1] = 0;
        rect[2] = 1920;
        rect[3] = 1080;
        return 0;
    }
    rect[0] = displays[0].x;
    rect[1] = displays[0].y;
    rect[2] = displays[0].x + (int32_t)displays[0].w;
    rect[3] = displays[0].y + (int32_t)displays[0].h;
    return 1;
}

// ---------------- monitors ----------------
// EnumDisplayMonitors(hdc, clip, callback(HMONITOR, HDC, RECT*, LPARAM), lparam)
void I_user32_dll_EnumDisplayMonitors(CPU *c) {
    uint64_t hdc = A0;
    uint64_t callback = A2;
    uint64_t data = A3;
    int count = disp_count();
    for (int i = 0; i < count; i++) {
        int32_t rect[4];
        put_rect(G(rect), &displays[i]);
        uint64_t args[4] = { mon_handle(i), hdc, G(rect), data };
        if (!(uint32_t)guest_call(c, callback, 4, args))
            break;
    }
    RET(1);
}
// GetMonitorInfo(hmon, MONITORINFO[EX]*): cbSize +0, rcMonitor +4, rcWork +20, dwFlags +36, szDevice +40 (EX)
static void monitor_info(CPU *c, int wide) {
    int i = mon_index(A0);
    uint64_t info = A1;
    if (i < 0) {   // ERROR_INVALID_MONITOR_HANDLE
        set_last_error(1461);
        RET(0);
        return;
    }
    uint32_t size = rd32(info + MONITORINFO_SIZE_FIELD);
    put_rect(info + MONITORINFO_MONITOR_RECT, &displays[i]);
    put_rect(info + MONITORINFO_WORK_RECT, &displays[i]);
    wr32(info + MONITORINFO_FLAGS, i == 0 ? MONITORINFOF_PRIMARY : 0);
    char name[32];
    snprintf(name, sizeof name, "\\\\.\\DISPLAY%d", i + 1);
    if (!wide && size >= 72)
        strlcpy(PTR(info + 40), name, 32);
    if (wide && size >= 104) {
        uint16_t *name_w16 = utf8_to_w16(name);
        memcpy(PTR(info + 40), name_w16, (w16len(name_w16) + 1) * 2);
        free(name_w16);
    }
    RET(1);
}
void I_user32_dll_GetMonitorInfoA(CPU *c) {
    monitor_info(c, 0);
}
void I_user32_dll_GetMonitorInfoW(CPU *c) {
    monitor_info(c, 1);
}
// flags: MONITOR_DEFAULTTONULL 0, MONITOR_DEFAULTTOPRIMARY 1, MONITOR_DEFAULTTONEAREST 2
static uint64_t monitor_at(int32_t x, int32_t y, uint32_t flags) {
    int count = disp_count();
    int best = 0;
    int64_t best_distance = INT64_MAX;
    for (int i = 0; i < count; i++) {
        const Disp *display = &displays[i];
        int64_t dx = x < display->x                          ? display->x - x
                     : x >= display->x + (int32_t)display->w ? x - (display->x + (int32_t)display->w - 1)
                                                             : 0;
        int64_t dy = y < display->y                          ? display->y - y
                     : y >= display->y + (int32_t)display->h ? y - (display->y + (int32_t)display->h - 1)
                                                             : 0;
        if (!dx && !dy)
            return mon_handle(i);
        if (dx * dx + dy * dy < best_distance) {
            best_distance = dx * dx + dy * dy;
            best = i;
        }
    }
    return flags == 0 || !count ? 0 : flags == 2 ? mon_handle(best) : mon_handle(0);
}
// MonitorFromPoint(POINT by value: x in the low dword, y in the high dword, flags)
void I_user32_dll_MonitorFromPoint(CPU *c) {
    RET(monitor_at((int32_t)A0, (int32_t)(A0 >> 32), (uint32_t)A1));
}
void I_user32_dll_MonitorFromRect(CPU *c) {
    uint64_t rect = A0;
    int32_t left = (int32_t)rd32(rect + RECT_LEFT);
    int32_t top = (int32_t)rd32(rect + RECT_TOP);
    int32_t right = (int32_t)rd32(rect + RECT_RIGHT);
    int32_t bottom = (int32_t)rd32(rect + RECT_BOTTOM);
    RET(monitor_at(left + (right - left) / 2, top + (bottom - top) / 2, (uint32_t)A1));
}
// No real windows yet: every window is on the primary display.
void I_user32_dll_MonitorFromWindow(CPU *c) {
    RET(disp_count() ? mon_handle(0) : 0);
}

// ---------------- display configuration (CCD: QueryDisplayConfig) ----------------
// Each monitor is one active path: a source (the desktop's part, mode index 2i) shown on a target (the panel, mode
// index 2i + 1), all on one adapter. The source's GDI name is the monitor's szDevice (GetMonitorInfo), which is how a
// game matches the paths to its monitors (one that finds no match can refuse to start).
#define CCD_ERROR_SUCCESS 0
#define CCD_ERROR_NOT_SUPPORTED 50
#define CCD_ERROR_INVALID_PARAMETER 87
#define CCD_ERROR_INSUFFICIENT_BUFFER 122
#define CCD_ADAPTER_LUID 0x5245434Full   // the one adapter's LUID ("RECO")
#define CCD_TARGET_ID_BASE 0x100
#define CCD_PATH_SIZE 72
#define CCD_MODE_SIZE 64
#define CCD_PATH_ACTIVE 1
#define CCD_PATH_SUPPORT_VIRTUAL_MODE 8
#define CCD_VIRTUAL_MODE_AWARE 0x10   // QDC_VIRTUAL_MODE_AWARE: 16-bit mode indices
#define CCD_INDEX_INVALID 0xffffu
#define CCD_MODE_SOURCE 1
#define CCD_MODE_TARGET 2
#define CCD_OUTPUT_INTERNAL 0x80000000u   // DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL
#define CCD_SCALING_IDENTITY 1
#define CCD_ROTATION_IDENTITY 1
#define CCD_SCANLINE_PROGRESSIVE 1
#define CCD_PIXEL_FORMAT_32BPP 4
// DisplayConfigGetDeviceInfo request types
#define CCD_GET_SOURCE_NAME 1
#define CCD_GET_TARGET_NAME 2
#define CCD_GET_ADAPTER_NAME 4
#define CCD_GET_ADVANCED_COLOR_INFO 9
#define CCD_GET_SDR_WHITE_LEVEL 11
// DISPLAYCONFIG_DEVICE_INFO_HEADER: type +0, size +4, adapterId +8, id +16; the request's fields follow at +20
#define CCD_HEADER_SIZE 20

// GetDisplayConfigBufferSizes(flags, *paths, *modes)
void I_user32_dll_GetDisplayConfigBufferSizes(CPU *c) {
    if (!A1 || !A2) {
        RET(CCD_ERROR_INVALID_PARAMETER);
        return;
    }
    int count = disp_count();
    wr32(A1, (uint32_t)count);
    wr32(A2, (uint32_t)count * 2);
    RET(CCD_ERROR_SUCCESS);
}
// With QDC_VIRTUAL_MODE_AWARE a mode index is the high 16 bits (sourceModeInfoIdx, targetModeInfoIdx); the low
// halves (cloneGroupId, desktopModeInfoIdx) are left invalid.
static uint32_t mode_index(uint32_t index, int virtual_aware) {
    return virtual_aware ? index << 16 | CCD_INDEX_INVALID : index;
}
static void put_path(uint64_t path, int i, const Disp *display, int virtual_aware) {
    memset(PTR(path), 0, CCD_PATH_SIZE);
    wr64(path + 0, CCD_ADAPTER_LUID);   // sourceInfo
    wr32(path + 8, (uint32_t)i);
    wr32(path + 12, mode_index((uint32_t)(2 * i), virtual_aware));
    wr64(path + 20, CCD_ADAPTER_LUID);   // targetInfo
    wr32(path + 28, CCD_TARGET_ID_BASE + (uint32_t)i);
    wr32(path + 32, mode_index((uint32_t)(2 * i + 1), virtual_aware));
    wr32(path + 36, CCD_OUTPUT_INTERNAL);
    wr32(path + 40, CCD_ROTATION_IDENTITY);
    wr32(path + 44, CCD_SCALING_IDENTITY);
    wr32(path + 48, display->hz);   // refreshRate: hz / 1
    wr32(path + 52, 1);
    wr32(path + 56, CCD_SCANLINE_PROGRESSIVE);
    wr32(path + 60, 1);   // targetAvailable
    wr32(path + 68, CCD_PATH_ACTIVE | (virtual_aware ? CCD_PATH_SUPPORT_VIRTUAL_MODE : 0));
}
static void put_modes(uint64_t source, uint64_t target, int i, const Disp *display) {
    memset(PTR(source), 0, 2 * CCD_MODE_SIZE);
    wr32(source + 0, CCD_MODE_SOURCE);
    wr32(source + 4, (uint32_t)i);
    wr64(source + 8, CCD_ADAPTER_LUID);
    wr32(source + 16, display->w);
    wr32(source + 20, display->h);
    wr32(source + 24, CCD_PIXEL_FORMAT_32BPP);
    wr32(source + 28, (uint32_t)display->x);
    wr32(source + 32, (uint32_t)display->y);
    wr32(target + 0, CCD_MODE_TARGET);
    wr32(target + 4, CCD_TARGET_ID_BASE + (uint32_t)i);
    wr64(target + 8, CCD_ADAPTER_LUID);
    wr64(target + 16, (uint64_t)display->w * display->h * display->hz);   // pixelRate
    wr32(target + 24, display->h * display->hz);   // hSyncFreq: lines per second / 1
    wr32(target + 28, 1);
    wr32(target + 32, display->hz);   // vSyncFreq
    wr32(target + 36, 1);
    wr32(target + 40, display->w);   // activeSize
    wr32(target + 44, display->h);
    wr32(target + 48, display->w);   // totalSize
    wr32(target + 52, display->h);
    wr32(target + 60, CCD_SCANLINE_PROGRESSIVE);
}
// QueryDisplayConfig(flags, *pathCount, paths, *modeCount, modes, *topology)
void I_user32_dll_QueryDisplayConfig(CPU *c) {
    uint64_t path_count = A1;
    uint64_t paths = A2;
    uint64_t mode_count = A3;
    uint64_t modes = AN(4);
    uint64_t topology = AN(5);
    if (!path_count || !mode_count || !paths || !modes) {
        RET(CCD_ERROR_INVALID_PARAMETER);
        return;
    }
    int count = disp_count();
    if (rd32(path_count) < (uint32_t)count || rd32(mode_count) < (uint32_t)count * 2) {
        RET(CCD_ERROR_INSUFFICIENT_BUFFER);
        return;
    }
    for (int i = 0; i < count; i++) {
        put_path(paths + (uint64_t)i * CCD_PATH_SIZE, i, &displays[i], (A0 & CCD_VIRTUAL_MODE_AWARE) != 0);
        put_modes(modes + (uint64_t)(2 * i) * CCD_MODE_SIZE, modes + (uint64_t)(2 * i + 1) * CCD_MODE_SIZE, i,
                  &displays[i]);
    }
    wr32(path_count, (uint32_t)count);
    wr32(mode_count, (uint32_t)count * 2);
    if (topology)
        wr32(topology, 1);   // DISPLAYCONFIG_TOPOLOGY_INTERNAL
    RET(CCD_ERROR_SUCCESS);
}
static void put_w16(uint64_t out, size_t capacity, const char *text) {
    uint16_t *wide = utf8_to_w16(text);
    size_t length = w16len(wide);
    if (length >= capacity)
        length = capacity - 1;
    memcpy(PTR(out), wide, length * 2);
    wr16(out + length * 2, 0);
    free(wide);
}
// DisplayConfigGetDeviceInfo(DISPLAYCONFIG_DEVICE_INFO_HEADER *): the names, and SDR output (no advanced color)
void I_user32_dll_DisplayConfigGetDeviceInfo(CPU *c) {
    uint64_t request = A0;
    uint32_t type = rd32(request + 0);
    uint32_t id = rd32(request + 16);
    int count = disp_count();
    int index = id >= CCD_TARGET_ID_BASE ? (int)(id - CCD_TARGET_ID_BASE) : (int)id;
    char name[64];
    switch (type) {
    case CCD_GET_SOURCE_NAME:   // viewGdiDeviceName[32]
        if (index < 0 || index >= count)
            break;
        snprintf(name, sizeof name, "\\\\.\\DISPLAY%d", index + 1);
        put_w16(request + CCD_HEADER_SIZE, 32, name);
        RET(CCD_ERROR_SUCCESS);
        return;
    case CCD_GET_TARGET_NAME:   // flags, outputTechnology, edid ids, connector, friendly name[64] +36, path[128] +164
        if (index < 0 || index >= count)
            break;
        memset(PTR(request + CCD_HEADER_SIZE), 0, 420 - CCD_HEADER_SIZE);
        wr32(request + 24, CCD_OUTPUT_INTERNAL);
        snprintf(name, sizeof name, index == 0 ? "Built-in Display" : "Display %d", index + 1);
        put_w16(request + 36, 64, name);
        snprintf(name, sizeof name, "\\\\?\\DISPLAY#MAC%04d#", index + 1);
        put_w16(request + 164, 128, name);
        RET(CCD_ERROR_SUCCESS);
        return;
    case CCD_GET_ADAPTER_NAME:   // adapterDevicePath[128]
        put_w16(request + CCD_HEADER_SIZE, 128, "\\\\?\\PCI#VEN_106B&DEV_0001#");
        RET(CCD_ERROR_SUCCESS);
        return;
    case CCD_GET_ADVANCED_COLOR_INFO:   // value: supported/enabled bits; colorEncoding; bitsPerColorChannel
        wr32(request + 20, 0);
        wr32(request + 24, 0);   // RGB
        wr32(request + 28, 8);
        RET(CCD_ERROR_SUCCESS);
        return;
    case CCD_GET_SDR_WHITE_LEVEL:   // SDRWhiteLevel: 1000 = 80 nits
        wr32(request + 20, 1000);
        RET(CCD_ERROR_SUCCESS);
        return;
    default:
        RET(CCD_ERROR_NOT_SUPPORTED);
        return;
    }
    RET(CCD_ERROR_INVALID_PARAMETER);
}

// ---------------- the monitors, for the rest of the runtime ----------------
// What the user32 calls above tell the game, for a part of the runtime that has to tell it the same (the
// Direct3D 11 bridge: a DXGI output is a monitor).

// The monitors' handles, the primary one first; 0 past the last.
uint64_t rt_monitor_handle(int index) {
    return index >= 0 && index < disp_count() ? mon_handle(index) : 0;
}

// The monitor's place in that list, or -1 when the handle is no monitor.
int rt_monitor_index(uint64_t monitor) {
    return mon_index(monitor);
}

// The monitor on the desktop, in pixels: left, top, right, bottom.
int rt_monitor_rect(uint64_t monitor, int32_t rect[4]) {
    int index = mon_index(monitor);
    if (index < 0)
        return 0;
    const Disp *display = &displays[index];
    rect[0] = display->x;
    rect[1] = display->y;
    rect[2] = display->x + (int32_t)display->w;
    rect[3] = display->y + (int32_t)display->h;
    return 1;
}

// The monitor's mode `number`, counted from 0 as EnumDisplaySettings counts them, or its current one for -1.
int rt_monitor_mode(uint64_t monitor, int number, uint32_t *width, uint32_t *height, uint32_t *hertz) {
    int index = mon_index(monitor);
    if (index < 0)
        return 0;
    const Disp *display = &displays[index];
    Mode mode;
    if (number == -1)
        mode = (Mode){ display->w, display->h, display->hz };
    else if (number >= 0 && number < display->mode_count)
        mode = display->modes[number];
    else
        return 0;
    *width = mode.w;
    *height = mode.h;
    *hertz = mode.hz;
    return 1;
}

// ---------------- display modes ----------------
// DEVMODE offsets differ between the A (156 bytes) and W (220 bytes) layouts.
typedef struct {
    uint32_t spec;
    uint32_t size;
    uint32_t fields;
    uint32_t pos;
    uint32_t orient;
    uint32_t fixed;
    uint32_t logpix;
    uint32_t bpp;
    uint32_t w;
    uint32_t h;
    uint32_t flags;
    uint32_t freq;
    uint32_t total;
    uint32_t namelen;
} DevmodeLayout;
#define DM_DRIVER_EXTRA_AFTER_SIZE 2   // dmDriverExtra is the WORD after dmSize
static const DevmodeLayout DM_A = { 32, 36, 40, 44, 52, 56, 102, 104, 108, 112, 116, 120, 156, 32 };
static const DevmodeLayout DM_W = { 64, 68, 72, 76, 84, 88, 166, 168, 172, 176, 180, 184, 220, 64 };
#define DM_FIELDS (0x80u | 0x40000u | 0x80000u | 0x100000u | 0x200000u | 0x400000u)   // orientation, bpp, w, h, flags, freq
#define DM_POSITION 0x20u   // as on Windows, only the current and registry modes have a desktop position

static int disp_from_name(uint64_t name, int wide) {
    if (!name)
        return 0;
    char *text = wide ? w16_to_utf8(PTR(name)) : strdup(PTR(name));
    size_t length = strlen(text);
    int number = 0;
    int place_value = 1;
    while (length && text[length - 1] >= '0' && text[length - 1] <= '9') {
        number += (text[length - 1] - '0') * place_value;
        place_value *= 10;
        length--;
    }
    free(text);
    return number > 0 ? number - 1 : 0;
}
// EnumDisplaySettings[Ex](device, mode, DEVMODE*[, flags]): mode -1 current, -2 registry, else an index
static void enum_settings(CPU *c, int wide) {
    const DevmodeLayout *layout = wide ? &DM_W : &DM_A;
    int index = disp_from_name(A0, wide);
    uint32_t mode_number = (uint32_t)A1;
    uint64_t devmode = A2;
    if (index >= disp_count() || !devmode) {
        RET(0);
        return;
    }
    const Disp *display = &displays[index];
    Mode mode;
    if (mode_number == 0xFFFFFFFFu || mode_number == 0xFFFFFFFEu)
        mode = (Mode){ display->w, display->h, display->hz };
    else if (mode_number < (uint32_t)display->mode_count)
        mode = display->modes[mode_number];
    else {
        RET(0);
        return;
    }
    uint32_t size = rd16(devmode + layout->size);
    uint32_t extra = rd16(devmode + layout->size + DM_DRIVER_EXTRA_AFTER_SIZE);
    if (size < layout->fields + 4 || size > layout->total)
        size = layout->total;
    memset(PTR(devmode), 0, size);
    char name[32];
    snprintf(name, sizeof name, "\\\\.\\DISPLAY%d", index + 1);
    if (wide) {
        uint16_t *name_w16 = utf8_to_w16(name);
        memcpy(PTR(devmode), name_w16, (w16len(name_w16) + 1) * 2);
        free(name_w16);
    } else
        strlcpy(PTR(devmode), name, 32);
    wr16(devmode + layout->spec, 0x0401);
    wr16(devmode + layout->size, (uint16_t)size);
    wr16(devmode + layout->size + DM_DRIVER_EXTRA_AFTER_SIZE, (uint16_t)extra);
    int positioned = mode_number == 0xFFFFFFFFu || mode_number == 0xFFFFFFFEu;
    wr32(devmode + layout->fields, DM_FIELDS | (positioned ? DM_POSITION : 0));
#define PUT32(off, v)                                                                                                  \
    do {                                                                                                               \
        if ((off) + 4 <= size)                                                                                         \
            wr32(devmode + (off), (uint32_t)(v));                                                                      \
    } while (0)
    if (positioned) {
        PUT32(layout->pos, display->x);
        PUT32(layout->pos + 4, display->y);
    }
    PUT32(layout->bpp, 32);
    PUT32(layout->w, mode.w);
    PUT32(layout->h, mode.h);
    PUT32(layout->freq, mode.hz);
    if (layout->logpix + 2 <= size)
        wr16(devmode + layout->logpix, 96);
#undef PUT32
    RET(1);
}
void I_user32_dll_EnumDisplaySettingsA(CPU *c) {
    enum_settings(c, 0);
}
void I_user32_dll_EnumDisplaySettingsW(CPU *c) {
    enum_settings(c, 1);
}
void I_user32_dll_EnumDisplaySettingsExA(CPU *c) {
    enum_settings(c, 0);
}
void I_user32_dll_EnumDisplaySettingsExW(CPU *c) {
    enum_settings(c, 1);
}
// ChangeDisplaySettings[Ex]: the primary display's mode is emulated, never really switched. Afterwards the
// game sees the requested size everywhere (metrics, monitor rects, current mode) and cocoa.c scales that
// mode onto the real screen. A NULL DEVMODE (or the native size) restores the native mode.
static void change_settings(uint64_t devmode, int wide, uint32_t flags) {
    const DevmodeLayout *layout = wide ? &DM_W : &DM_A;
    if (!disp_count())
        return;
    Disp *display = &displays[0];
    uint32_t w = display->desktop_w;
    uint32_t h = display->desktop_h;
    if (devmode && (rd32(devmode + layout->fields) & 0x180000u) == 0x180000u) {   // DM_PELSWIDTH | DM_PELSHEIGHT
        w = rd32(devmode + layout->w);
        h = rd32(devmode + layout->h);
    }
    if (flags & 2)
        return;   // CDS_TEST
    if (!w || !h) {
        w = display->desktop_w;
        h = display->desktop_h;
    }
    if (w == display->w && h == display->h)
        return;
    display->w = w;
    display->h = h;
    int native = w == display->native_w && h == display->native_h;
    rt_log("[display] display mode %ux%u%s\n", w, h, native ? " (native)" : " (emulated: scaled to the screen)");
    cocoa_set_virtual_screen(native ? 0 : (int)w, native ? 0 : (int)h);
    win_relayout();
}
// For a renderer that stands in for a swap chain: exclusive fullscreen at w x h is that display mode (a D3D swap
// chain switches it without ChangeDisplaySettings); 0 x 0 is the desktop mode again.
void display_set_mode(uint32_t w, uint32_t h) {
    if (!disp_count())
        return;
    Disp *display = &displays[0];
    if (!w || !h) {
        w = display->desktop_w;
        h = display->desktop_h;
    }
    if (w == display->w && h == display->h)
        return;
    display->w = w;
    display->h = h;
    int native = w == display->native_w && h == display->native_h;
    rt_log("[display] display mode %ux%u%s (swap chain)\n", w, h,
           native ? " (native)" : " (emulated: scaled to the screen)");
    cocoa_set_virtual_screen(native ? 0 : (int)w, native ? 0 : (int)h);
    win_relayout();
}
// The desktop itself at w x h (0 x 0: the screen's own size): for a game that runs borderless at the desktop's size
// and renders at that size whatever resolution is chosen in it. The mode in use follows.
void display_set_desktop(uint32_t w, uint32_t h) {
    if (!disp_count())
        return;
    Disp *display = &displays[0];
    if (!w || !h) {
        w = display->native_w;
        h = display->native_h;
    }
    if (w == display->desktop_w && h == display->desktop_h && w == display->w && h == display->h)
        return;
    display->w = w;
    display->desktop_w = w;
    display->h = h;
    display->desktop_h = h;
    int native = w == display->native_w && h == display->native_h;
    rt_log("[display] desktop %ux%u%s\n", w, h, native ? " (native)" : " (emulated: scaled to the screen)");
    cocoa_set_virtual_screen(native ? 0 : (int)w, native ? 0 : (int)h);
    win_relayout();
}
// sizes of the primary display: [0],[1] the desktop's, [2],[3] the screen's own
void display_sizes(uint32_t sizes[4]) {
    sizes[0] = 0;
    sizes[1] = 0;
    sizes[2] = 0;
    sizes[3] = 0;
    if (!disp_count())
        return;
    sizes[0] = displays[0].desktop_w;
    sizes[1] = displays[0].desktop_h;
    sizes[2] = displays[0].native_w;
    sizes[3] = displays[0].native_h;
}
// A fullscreen game switching to windowed mode only restyles its window (Windows drops a CDS_FULLSCREEN mode
// on its own then): when a top-level window gets a title bar while a mode is emulated, go back to the
// desktop mode, so a windowed 1280x720 game is a 1280x720 window on the real screen, not the whole screen.
void display_restore_desktop(void) {
    if (!disp_count())
        return;
    Disp *display = &displays[0];
    if (display->w == display->desktop_w && display->h == display->desktop_h)
        return;
    rt_log("[display] titled window: back to the desktop mode %ux%u\n", display->desktop_w, display->desktop_h);
    display->w = display->desktop_w;
    display->h = display->desktop_h;
    int native = display->desktop_w == display->native_w && display->desktop_h == display->native_h;
    cocoa_set_virtual_screen(native ? 0 : (int)display->desktop_w, native ? 0 : (int)display->desktop_h);
    win_relayout();
}
// ChangeDisplaySettingsEx(device, DEVMODE*, hwnd, flags, lparam) / ChangeDisplaySettings(DEVMODE*, flags)
void I_user32_dll_ChangeDisplaySettingsExA(CPU *c) {
    change_settings(A1, 0, (uint32_t)A3);
    RET(0);
}
void I_user32_dll_ChangeDisplaySettingsExW(CPU *c) {
    change_settings(A1, 1, (uint32_t)A3);
    RET(0);
}
void I_user32_dll_ChangeDisplaySettingsA(CPU *c) {
    change_settings(A0, 0, (uint32_t)A1);
    RET(0);
}
void I_user32_dll_ChangeDisplaySettingsW(CPU *c) {
    change_settings(A0, 1, (uint32_t)A1);
    RET(0);
}

// ---------------- gamma ----------------
static uint16_t gamma_ramp[3][256];
static int gamma_set;
static pthread_mutex_t gamma_mutex = PTHREAD_MUTEX_INITIALIZER;
// GetDeviceGammaRamp(hdc, WORD ramp[3][256])
void I_gdi32_dll_GetDeviceGammaRamp(CPU *c) {
    pthread_mutex_lock(&gamma_mutex);
    if (!gamma_set)
        for (int ch = 0; ch < 3; ch++)
            for (int i = 0; i < 256; i++)
                gamma_ramp[ch][i] = (uint16_t)(i * 257);
    memcpy(PTR(A1), gamma_ramp, sizeof gamma_ramp);
    pthread_mutex_unlock(&gamma_mutex);
    RET(1);
}
void I_gdi32_dll_SetDeviceGammaRamp(CPU *c) {
    pthread_mutex_lock(&gamma_mutex);
    memcpy(gamma_ramp, PTR(A1), sizeof gamma_ramp);
    gamma_set = 1;
    const char *apply = getenv("RT_GAMMA");
    if (apply && *apply == '1' && disp_count()) {
        float ramp[3][256];
        for (int ch = 0; ch < 3; ch++)
            for (int i = 0; i < 256; i++)
                ramp[ch][i] = gamma_ramp[ch][i] / 65535.0f;
        host_display_set_gamma(displays[0].id, 256, ramp[0], ramp[1],
                               ramp[2]);   // restored by the host when the process exits
    }
    pthread_mutex_unlock(&gamma_mutex);
    RET(1);
}
