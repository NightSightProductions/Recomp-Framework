// user32/gdi32: the parts the engine and its MFC startup query before any window exists.
#include "rt.h"

#define PSEUDO_GDI 0x4744490000000000ull   // fake DC/brush/cursor handles
// the kinds of pseudo handle, in the bits above the low byte (or two)
#define GDI_MEMORY_DC 2
#define GDI_SYSCOLOR_BRUSH 0x100
#define GDI_STOCK_OBJECT 0x300
#define GDI_SOLID_BRUSH 0x400
#define GDI_FONT 0x500
#define GDI_PEN 0x600
#define GDI_COMPATIBLE_BITMAP 0x700
#define GDI_DIB_SECTION 0x800
#define GDI_CURSOR 0x10000
#define GDI_ICON 0x20000

#define ERROR_FILE_NOT_FOUND 2
#define ERROR_NOT_ENOUGH_MEMORY 8
#define ERROR_INVALID_PARAMETER 87
#define ERROR_NOT_FOUND 1168
#define ERROR_CONTROL_ID_NOT_FOUND 1421
#define ERROR_RESOURCE_TYPE_NOT_FOUND 1813

// GetSystemMetrics indexes
#define SM_CXSCREEN 0
#define SM_CYSCREEN 1
#define SM_CYCAPTION 4
#define SM_CXBORDER 5
#define SM_CYBORDER 6
#define SM_CXICON 11
#define SM_CYICON 12
#define SM_CXCURSOR 13
#define SM_CYCURSOR 14
#define SM_MOUSEPRESENT 19
#define SM_CXFRAME 32
#define SM_CYFRAME 33
#define SM_CMOUSEBUTTONS 43
#define SM_XVIRTUALSCREEN 76
#define SM_YVIRTUALSCREEN 77
#define SM_CXVIRTUALSCREEN 78
#define SM_CYVIRTUALSCREEN 79
#define SM_CMONITORS 80

// GetDeviceCaps indexes
#define HORZSIZE 4
#define VERTSIZE 6
#define HORZRES 8
#define VERTRES 10
#define BITSPIXEL 12
#define PLANES 14
#define LOGPIXELSX 88
#define LOGPIXELSY 90
#define VREFRESH 116

int rt_primary_rect(int32_t rect[4]);   // display.c: current (possibly emulated) primary display mode
static void screen_px(uint32_t *w, uint32_t *h) {
    int32_t rect[4];
    rt_primary_rect(rect);
    *w = (uint32_t)(rect[2] - rect[0]);
    *h = (uint32_t)(rect[3] - rect[1]);
}
void I_user32_dll_GetSystemMetrics(CPU *c) {
    uint32_t w;
    uint32_t h;
    screen_px(&w, &h);
    switch ((int)A0) {
    case SM_CXSCREEN:
    case SM_CXVIRTUALSCREEN:
        RET(w);
        break;
    case SM_CYSCREEN:
    case SM_CYVIRTUALSCREEN:
        RET(h);
        break;
    case SM_XVIRTUALSCREEN:
    case SM_YVIRTUALSCREEN:
        RET(0);
        break;
    case SM_CMONITORS:
        RET(1);
        break;
    case SM_CXBORDER:
    case SM_CYBORDER:
        RET(1);
        break;
    case SM_CYCAPTION:
        RET(23);
        break;
    case SM_CXICON:
    case SM_CYICON:
        RET(32);
        break;
    case SM_CXCURSOR:
    case SM_CYCURSOR:
        RET(32);
        break;
    case SM_CXFRAME:
    case SM_CYFRAME:
        RET(4);
        break;
    case SM_CMOUSEBUTTONS:
        RET(5);
        break;
    case SM_MOUSEPRESENT:
        RET(1);
        break;
    default:
        RET(0);
        break;
    }
}
// A window's DC carries its hwnd (bit 32 set), so SwapBuffers / wglMakeCurrent can find the window (opengl.m)
#define DC_WINDOW 0x100000000ull
void I_user32_dll_GetDC(CPU *c) {
    RET(PSEUDO_GDI | (A0 ? DC_WINDOW | (uint32_t)A0 : 1));
}
void I_user32_dll_GetWindowDC(CPU *c) {
    RET(PSEUDO_GDI | (A0 ? DC_WINDOW | (uint32_t)A0 : 1));
}
uint64_t rt_dc_window(uint64_t dc) {
    return (dc & ~0xFFFFFFFFull) == (PSEUDO_GDI | DC_WINDOW) ? (uint32_t)dc : 0;
}
void I_user32_dll_ReleaseDC(CPU *c) {
    RET(1);
}
void I_gdi32_dll_GetDeviceCaps(CPU *c) {
    uint32_t w;
    uint32_t h;
    screen_px(&w, &h);
    switch ((int)A1) {
    case HORZRES:
        RET(w);
        break;
    case VERTRES:
        RET(h);
        break;
    case BITSPIXEL:
        RET(32);
        break;
    case PLANES:
        RET(1);
        break;
    case LOGPIXELSX:
    case LOGPIXELSY:
        RET(96);
        break;
    case VREFRESH:
        RET(60);
        break;
    case HORZSIZE:   // in mm, at 96 dpi
        RET(w * 254 / 960);
        break;
    case VERTSIZE:
        RET(h * 254 / 960);
        break;
    default:
        RET(0);
        break;
    }
}
void I_user32_dll_GetSysColor(CPU *c) {
    RET(0x00F0F0F0);
}
void I_user32_dll_GetSysColorBrush(CPU *c) {
    RET(PSEUDO_GDI | GDI_SYSCOLOR_BRUSH | (A0 & 0xFF));
}
void I_user32_dll_LoadCursorA(CPU *c) {
    RET(PSEUDO_GDI | GDI_CURSOR | (A1 & 0xFFFF));
}
void I_user32_dll_LoadCursorW(CPU *c) {
    RET(PSEUDO_GDI | GDI_CURSOR | (A1 & 0xFFFF));
}
void I_user32_dll_LoadIconA(CPU *c) {
    RET(PSEUDO_GDI | GDI_ICON | (A1 & 0xFFFF));
}
void I_user32_dll_LoadIconW(CPU *c) {
    RET(PSEUDO_GDI | GDI_ICON | (A1 & 0xFFFF));
}
static uint32_t next_msg = 0xC000;
void I_user32_dll_RegisterWindowMessageA(CPU *c) {
    RET(__atomic_fetch_add(&next_msg, 1, __ATOMIC_SEQ_CST));
}
void I_user32_dll_RegisterWindowMessageW(CPU *c) {
    RET(__atomic_fetch_add(&next_msg, 1, __ATOMIC_SEQ_CST));
}
void I_gdi32_dll_CreateSolidBrush(CPU *c) {
    RET(PSEUDO_GDI | GDI_SOLID_BRUSH | (A0 & 0xFF));
}
void I_gdi32_dll_CreateFontA(CPU *c) {
    RET(PSEUDO_GDI | GDI_FONT);
}
void I_gdi32_dll_SetTextColor(CPU *c) {
    RET(0);
}
void I_gdi32_dll_SetBkColor(CPU *c) {
    RET(0xFFFFFF);
}
// DISPLAY_DEVICEA: cb, DeviceName[32], DeviceString[128], StateFlags, DeviceID[128], DeviceKey[128]
#define DISPLAY_DEVICE_NAME 4
#define DISPLAY_DEVICE_STRING 36
#define DISPLAY_DEVICE_STATE_FLAGS 164
#define DISPLAY_DEVICE_ID 168   // the smallest cb accepted: up to the state flags
// StateFlags of a monitor
#define DISPLAY_DEVICE_ACTIVE 1
#define DISPLAY_DEVICE_ATTACHED 2
// and of an adapter
#define DISPLAY_DEVICE_ATTACHED_TO_DESKTOP 1
#define DISPLAY_DEVICE_PRIMARY_DEVICE 4
// EnumDisplayDevicesA(device, index, DISPLAY_DEVICEA*, flags): one adapter with one monitor
void I_user32_dll_EnumDisplayDevicesA(CPU *c) {
    uint64_t device = A2;
    if ((uint32_t)A1 != 0 || !device) {
        RET(0);
        return;
    }
    uint32_t cb = rd32(device);
    if (cb < DISPLAY_DEVICE_ID) {
        RET(0);
        return;
    }
    memset(PTR(device + DISPLAY_DEVICE_NAME), 0, cb - DISPLAY_DEVICE_NAME);
    const char *name = A0 ? "\\\\.\\DISPLAY1\\Monitor0" : "\\\\.\\DISPLAY1";
    const char *desc = A0 ? "Built-in Display" : "Apple GPU";
    strncpy(PTR(device + DISPLAY_DEVICE_NAME), name, 31);
    strncpy(PTR(device + DISPLAY_DEVICE_STRING), desc, 127);
    wr32(device + DISPLAY_DEVICE_STATE_FLAGS, A0 ? DISPLAY_DEVICE_ACTIVE | DISPLAY_DEVICE_ATTACHED
                                                 : DISPLAY_DEVICE_ATTACHED_TO_DESKTOP | DISPLAY_DEVICE_PRIMARY_DEVICE);
    RET(1);
}
void I_gdi32_dll_GetStockObject(CPU *c) {
    RET(PSEUDO_GDI | GDI_STOCK_OBJECT | (A0 & 0xFF));
}
static void dib_free(uint64_t handle);
void I_gdi32_dll_DeleteDC(CPU *c) {
    RET(1);
}
void I_gdi32_dll_CreateCompatibleDC(CPU *c) {
    RET(PSEUDO_GDI | GDI_MEMORY_DC);
}
void I_gdi32_dll_SelectObject(CPU *c) {
    RET(PSEUDO_GDI | GDI_STOCK_OBJECT);
}
void I_user32_dll_GetKeyboardLayout(CPU *c) {
    RET(0x04090409);
}
void I_user32_dll_GetDoubleClickTime(CPU *c) {
    RET(500);
}

// ---------------- clipboard: text, on the Mac pasteboard ----------------
// CF_TEXT is UTF-8 (the ANSI code page this runtime reports is 65001), CF_UNICODETEXT UTF-16. A handle from
// GetClipboardData belongs to the clipboard (the next call frees it), as on Windows.
#define CF_TEXT 1
#define CF_UNICODETEXT 13
#include "host/clipboard.h"
void *rt_heap_alloc(size_t size, int zero);   // kernel32.c
void rt_heap_free(void *block);
void I_user32_dll_OpenClipboard(CPU *c) {
    RET(1);
}
void I_user32_dll_CloseClipboard(CPU *c) {
    RET(1);
}
void I_user32_dll_EmptyClipboard(CPU *c) {
    host_clipboard_clear();
    RET(1);
}
// SetClipboardData(format, hMem): hMem is GlobalAlloc memory (GlobalLock returns the same address)
void I_user32_dll_SetClipboardData(CPU *c) {
    uint32_t format = (uint32_t)A0;
    uint64_t mem = A1;
    if (!mem) {
        RET(0);
        return;
    }
    if (format == CF_TEXT)
        host_clipboard_set_text(PTR(mem));
    else if (format == CF_UNICODETEXT) {
        char *utf8 = w16_to_utf8(PTR(mem));
        host_clipboard_set_text(utf8);
        free(utf8);
    } else {   // only text formats
        set_last_error(ERROR_NOT_FOUND);
        RET(0);
        return;
    }
    RET(mem);
}
void I_user32_dll_GetClipboardData(CPU *c) {
    static void *last;
    uint32_t format = (uint32_t)A0;
    if (format != CF_TEXT && format != CF_UNICODETEXT) {
        RET(0);
        return;
    }
    char *utf8 = host_clipboard_text();
    if (!utf8) {
        RET(0);
        return;
    }
    if (last) {
        rt_heap_free(last);
        last = NULL;
    }
    if (format == CF_TEXT) {
        size_t size = strlen(utf8) + 1;
        last = rt_heap_alloc(size, 0);
        if (last)
            memcpy(last, utf8, size);
    } else {
        uint16_t *utf16 = utf8_to_w16(utf8);
        size_t size = (w16len(utf16) + 1) * 2;
        last = rt_heap_alloc(size, 0);
        if (last)
            memcpy(last, utf16, size);
        free(utf16);
    }
    free(utf8);
    RET(G(last));
}
void I_user32_dll_IsClipboardFormatAvailable(CPU *c) {
    uint32_t format = (uint32_t)A0;
    char *utf8 = (format == CF_TEXT || format == CF_UNICODETEXT) ? host_clipboard_text() : NULL;
    RET(utf8 != NULL);
    free(utf8);
}

// ---------------- dialog boxes: none ----------------
// Dialog templates are Win32 resources this runtime doesn't render; a dialog fails as it would without its template
// (-1, ERROR_RESOURCE_TYPE_NOT_FOUND), so the game takes its no-dialog path.
void I_user32_dll_DialogBoxParamA(CPU *c) {
    static int calls;
    if (calls++ < 3)
        rt_log("[user32] DialogBoxParam: dialog resources are not supported; failing\n");
    set_last_error(ERROR_RESOURCE_TYPE_NOT_FOUND);
    RET((uint64_t)-1);
}
void I_user32_dll_DialogBoxParamW(CPU *c) {
    I_user32_dll_DialogBoxParamA(c);
}
void I_user32_dll_EndDialog(CPU *c) {
    RET(1);
}
void I_user32_dll_GetDlgItemTextA(CPU *c) {
    if (A2 && (uint32_t)A3)
        wr8(A2, 0);
    set_last_error(ERROR_CONTROL_ID_NOT_FOUND);
    RET(0);
}
void I_user32_dll_SetDlgItemTextA(CPU *c) {
    set_last_error(ERROR_CONTROL_ID_NOT_FOUND);
    RET(0);
}

// ---------------- GDI: objects, DIB sections, pixels ----------------
// There is no GDI surface to draw on: drawing calls succeed without effect. DIB sections are real memory (games fill
// them and read them back), kept in a small table so GetDIBits finds them.
void I_gdi32_dll_CreatePen(CPU *c) {
    RET(PSEUDO_GDI | GDI_PEN);
}
void I_gdi32_dll_CreateCompatibleBitmap(CPU *c) {
    RET(PSEUDO_GDI | GDI_COMPATIBLE_BITMAP);
}
void I_gdi32_dll_SetStretchBltMode(CPU *c) {   // the previous mode: BLACKONWHITE
    RET(1);
}
void I_gdi32_dll_StretchBlt(CPU *c) {
    RET(1);
}
void I_gdi32_dll_GetPixel(CPU *c) {
    RET(0);
}
void I_gdi32_dll_SetPixel(CPU *c) {   // SetPixel(hdc, x, y, color) returns the color set
    RET((uint32_t)A3);
}
// GetTextCharsetInfo(hdc, FONTSIGNATURE*, flags): ANSI_CHARSET, an empty signature
void I_gdi32_dll_GetTextCharsetInfo(CPU *c) {
    if (A1)
        memset(PTR(A1), 0, 24);
    RET(0);
}
// EnumFontFamiliesA(hdc, family, proc, lparam): no fonts to enumerate; the callback is not called
void I_gdi32_dll_EnumFontFamiliesA(CPU *c) {
    RET(1);
}
#include <pthread.h>
typedef struct {
    uint64_t handle;
    void *bits;
    int32_t w;
    int32_t h;
    uint16_t bpp;
    uint32_t stride;
} Dib;
#define MAX_DIB_SECTIONS 64   // a DIB section's handle holds its index in the low 6 bits
static Dib dibs[MAX_DIB_SECTIONS];
static pthread_mutex_t dib_mutex = PTHREAD_MUTEX_INITIALIZER;
static void dib_free(uint64_t handle) {   // DeleteObject of a DIB section frees its memory
    if ((handle & ~0xFFull) != (PSEUDO_GDI | GDI_DIB_SECTION))
        return;
    pthread_mutex_lock(&dib_mutex);
    Dib *dib = &dibs[handle & 0x3F];
    if (dib->handle == handle) {
        free(dib->bits);
        memset(dib, 0, sizeof *dib);
    }
    pthread_mutex_unlock(&dib_mutex);
}
// BITMAPINFOHEADER
#define BIH_SIZE 0
#define BIH_WIDTH 4
#define BIH_HEIGHT 8   // negative: top-down
#define BIH_PLANES 12
#define BIH_BIT_COUNT 14
#define BIH_COMPRESSION 16
#define BIH_SIZE_IMAGE 20
#define BITMAPINFOHEADER_SIZE 40
// CreateDIBSection(hdc, BITMAPINFO*, usage, void **bits, section, offset)
void I_gdi32_dll_CreateDIBSection(CPU *c) {
    uint64_t bmi = A1;
    uint64_t out = A3;
    int32_t w = (int32_t)rd32(bmi + BIH_WIDTH);
    int32_t h = (int32_t)rd32(bmi + BIH_HEIGHT);
    uint16_t bpp = rd16(bmi + BIH_BIT_COUNT);
    if (w <= 0 || !h || !bpp || bpp > 32) {
        set_last_error(ERROR_INVALID_PARAMETER);
        RET(0);
        return;
    }
    uint32_t stride = ((uint32_t)w * bpp + 31) / 32 * 4;
    uint64_t size = (uint64_t)stride * (uint32_t)(h < 0 ? -h : h);
    pthread_mutex_lock(&dib_mutex);
    int i = 0;
    while (i < MAX_DIB_SECTIONS && dibs[i].handle)
        i++;
    if (i == MAX_DIB_SECTIONS) {
        pthread_mutex_unlock(&dib_mutex);
        set_last_error(ERROR_NOT_ENOUGH_MEMORY);
        RET(0);
        return;
    }
    void *bits = calloc(1, size ? size : 1);
    dibs[i] = (Dib){ PSEUDO_GDI | GDI_DIB_SECTION | (uint64_t)i, bits, w, h, bpp, stride };
    pthread_mutex_unlock(&dib_mutex);
    if (out)
        wr64(out, G(bits));
    RET(dibs[i].handle);
}
// GetDIBits(hdc, bitmap, start, lines, bits, BITMAPINFO*, usage): a DIB section's rows, or its header when bits is
// NULL; other bitmaps read as black
void I_gdi32_dll_GetDIBits(CPU *c) {
    uint64_t hbm = A1;
    uint64_t bits = AN(4);
    uint64_t bmi = AN(5);
    uint32_t start = (uint32_t)A2;
    uint32_t lines = (uint32_t)A3;
    pthread_mutex_lock(&dib_mutex);
    Dib *dib = NULL;
    for (int i = 0; i < MAX_DIB_SECTIONS; i++)
        if (dibs[i].handle && dibs[i].handle == hbm)
            dib = &dibs[i];
    if (!dib) {
        pthread_mutex_unlock(&dib_mutex);
        if (bits && bmi) {
            int32_t w = (int32_t)rd32(bmi + BIH_WIDTH);
            uint16_t bpp = rd16(bmi + BIH_BIT_COUNT);
            memset(PTR(bits), 0, (size_t)(((uint32_t)(w > 0 ? w : 0) * bpp + 31) / 32 * 4) * lines);
        }
        RET(lines);
        return;
    }
    if (!bits) {   // fill in the header
        wr32(bmi + BIH_SIZE, BITMAPINFOHEADER_SIZE);
        wr32(bmi + BIH_WIDTH, (uint32_t)dib->w);
        wr32(bmi + BIH_HEIGHT, (uint32_t)dib->h);
        wr16(bmi + BIH_PLANES, 1);
        wr16(bmi + BIH_BIT_COUNT, dib->bpp);
        wr32(bmi + BIH_COMPRESSION, 0);   // BI_RGB
        wr32(bmi + BIH_SIZE_IMAGE, dib->stride * (uint32_t)(dib->h < 0 ? -dib->h : dib->h));
        pthread_mutex_unlock(&dib_mutex);
        RET(1);
        return;
    }
    uint32_t rows = (uint32_t)(dib->h < 0 ? -dib->h : dib->h);
    if (start >= rows) {
        pthread_mutex_unlock(&dib_mutex);
        RET(0);
        return;
    }
    if (lines > rows - start)
        lines = rows - start;
    memcpy(PTR(bits), (uint8_t *)dib->bits + (size_t)start * dib->stride, (size_t)lines * dib->stride);
    pthread_mutex_unlock(&dib_mutex);
    RET(lines);
}

// RegisterClipboardFormatA(name): a format number from 0xC000 up, the same one for the same name (case-insensitive)
void I_user32_dll_RegisterClipboardFormatA(CPU *c) {
    static char names[64][64];
    static int count;
    static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    const char *name = A0 ? (const char *)PTR(A0) : "";
    if (!*name) {
        set_last_error(ERROR_INVALID_PARAMETER);
        RET(0);
        return;
    }
    pthread_mutex_lock(&mutex);
    int i = 0;
    while (i < count && strcasecmp(names[i], name))
        i++;
    if (i == count && count < 64)
        snprintf(names[count++], 64, "%s", name);
    pthread_mutex_unlock(&mutex);
    RET(i < 64 ? 0xC000 + i : 0);
}
// Fonts: one pretend 16-pixel proportional font. Nothing is drawn with GDI text, but games size things by it.
void I_gdi32_dll_CreateFontIndirectA(CPU *c) {
    RET(A0 ? PSEUDO_GDI | GDI_FONT : 0);
}
// TEXTMETRICA
#define TM_HEIGHT 0
#define TM_ASCENT 4
#define TM_DESCENT 8
#define TM_AVE_CHAR_WIDTH 20
#define TM_MAX_CHAR_WIDTH 24
#define TM_WEIGHT 28
#define TM_DIGITIZED_ASPECT_X 36
#define TM_DIGITIZED_ASPECT_Y 40
#define TM_FIRST_CHAR 44
#define TM_LAST_CHAR 45
#define TM_DEFAULT_CHAR 46
#define TM_BREAK_CHAR 47
#define TM_PITCH_AND_FAMILY 51
#define TEXTMETRICA_SIZE 56
#define FW_NORMAL 400
#define TMPF_VECTOR 0x02
#define TMPF_TRUETYPE 0x04
// GetTextMetricsA(hdc, TEXTMETRICA*)
void I_gdi32_dll_GetTextMetricsA(CPU *c) {
    uint64_t metrics = A1;
    if (!metrics) {
        RET(0);
        return;
    }
    memset(PTR(metrics), 0, TEXTMETRICA_SIZE);
    wr32(metrics + TM_HEIGHT, 16);
    wr32(metrics + TM_ASCENT, 13);
    wr32(metrics + TM_DESCENT, 3);
    wr32(metrics + TM_AVE_CHAR_WIDTH, 7);
    wr32(metrics + TM_MAX_CHAR_WIDTH, 14);
    wr32(metrics + TM_WEIGHT, FW_NORMAL);
    wr32(metrics + TM_DIGITIZED_ASPECT_X, 96);
    wr32(metrics + TM_DIGITIZED_ASPECT_Y, 96);
    wr8(metrics + TM_FIRST_CHAR, 32);
    wr8(metrics + TM_LAST_CHAR, 255);
    wr8(metrics + TM_DEFAULT_CHAR, '?');
    wr8(metrics + TM_BREAK_CHAR, ' ');
    wr8(metrics + TM_PITCH_AND_FAMILY, TMPF_VECTOR | TMPF_TRUETYPE);   // TMPF_FIXED_PITCH left clear
    RET(1);
}
// BITMAP, and DIBSECTION (a BITMAP, then its BITMAPINFOHEADER)
#define BITMAP_WIDTH 4
#define BITMAP_HEIGHT 8
#define BITMAP_WIDTH_BYTES 12
#define BITMAP_PLANES 16
#define BITMAP_BITS_PIXEL 18
#define BITMAP_BITS 24
#define BITMAP_SIZE 32
#define DIBSECTION_HEADER 32
#define DIBSECTION_SIZE 104
// LOGFONTA
#define LOGFONT_HEIGHT 0
#define LOGFONT_WEIGHT 16
#define LOGFONT_FACE_NAME 28
#define LOGFONTA_SIZE 60
// GetObjectA(handle, size, buffer): a DIB section's BITMAP or DIBSECTION, or a font's LOGFONTA; with no buffer, the
// size it would write
void I_gdi32_dll_GetObjectA(CPU *c) {
    uint64_t handle = A0;
    uint64_t buffer = A2;
    int32_t size = (int32_t)A1;
    if ((handle & ~0xFFull) == (PSEUDO_GDI | GDI_DIB_SECTION)) {
        pthread_mutex_lock(&dib_mutex);
        Dib dib = dibs[handle & 0x3F];
        pthread_mutex_unlock(&dib_mutex);
        if (dib.handle != handle) {
            RET(0);
            return;
        }
        int32_t length = size >= DIBSECTION_SIZE ? DIBSECTION_SIZE : BITMAP_SIZE;
        if (!buffer) {
            RET(DIBSECTION_SIZE);
            return;
        }
        if (size < BITMAP_SIZE) {
            RET(0);
            return;
        }
        uint8_t out[DIBSECTION_SIZE] = { 0 };
        int32_t rows = dib.h < 0 ? -dib.h : dib.h;
        memcpy(out + BITMAP_WIDTH, &dib.w, 4);
        memcpy(out + BITMAP_HEIGHT, &rows, 4);
        memcpy(out + BITMAP_WIDTH_BYTES, &dib.stride, 4);
        uint16_t one = 1;
        memcpy(out + BITMAP_PLANES, &one, 2);
        memcpy(out + BITMAP_BITS_PIXEL, &dib.bpp, 2);
        uint64_t bits = G(dib.bits);
        memcpy(out + BITMAP_BITS, &bits, 8);
        if (length == DIBSECTION_SIZE) {   // DIBSECTION.dsBmih
            uint8_t *header = out + DIBSECTION_HEADER;
            uint32_t header_size = BITMAPINFOHEADER_SIZE;
            uint32_t image_size = dib.stride * (uint32_t)rows;
            memcpy(header + BIH_SIZE, &header_size, 4);
            memcpy(header + BIH_WIDTH, &dib.w, 4);
            memcpy(header + BIH_HEIGHT, &dib.h, 4);
            memcpy(header + BIH_PLANES, &one, 2);
            memcpy(header + BIH_BIT_COUNT, &dib.bpp, 2);
            memcpy(header + BIH_SIZE_IMAGE, &image_size, 4);
        }
        memcpy(PTR(buffer), out, (size_t)length);
        RET(length);
        return;
    }
    if ((handle & ~0xFFull) == (PSEUDO_GDI | GDI_FONT)) {
        if (!buffer) {
            RET(LOGFONTA_SIZE);
            return;
        }
        if (size < LOGFONTA_SIZE) {
            RET(0);
            return;
        }
        memset(PTR(buffer), 0, LOGFONTA_SIZE);
        wr32(buffer + LOGFONT_HEIGHT, (uint32_t)-16);   // negative: the character height, not the cell's
        wr32(buffer + LOGFONT_WEIGHT, FW_NORMAL);
        memcpy(PTR(buffer + LOGFONT_FACE_NAME), "Arial", 6);
        RET(LOGFONTA_SIZE);
        return;
    }
    RET(0);
}

// ---------------- bitmaps and custom cursors ----------------
// UE4 builds its hardware cursors from PNGs: CreateBitmap(32-bit BGRA colour + 1-bit mask) -> CreateIconIndirect.
#include "cocoa.h"
#include <pthread.h>
typedef struct {
    uint32_t w;
    uint32_t h;
    uint32_t bpp;
    uint8_t *bits;
} Bmp;
#define MAX_GDI_OBJECTS 256
#define H_BITMAP (PSEUDO_GDI | 0x1000000)
#define H_CURSOR (PSEUDO_GDI | 0x2000000)
static Bmp *bitmaps[MAX_GDI_OBJECTS];
static void *cursors[MAX_GDI_OBJECTS];
static pthread_mutex_t gdi_mutex = PTHREAD_MUTEX_INITIALIZER;
static int slot_of(uint64_t handle, uint64_t kind) {
    return (handle & ~0xFFFFFFull) == kind && (handle & 0xFFFFFF) < MAX_GDI_OBJECTS ? (int)(handle & 0xFFFFFF) : -1;
}
// CreateBitmap(width, height, planes, bitsPerPixel, bits): rows are WORD-aligned, top row first
void I_gdi32_dll_CreateBitmap(CPU *c) {
    uint32_t w = (uint32_t)A0;
    uint32_t h = (uint32_t)A1;
    uint32_t planes = (uint32_t)A2;
    uint32_t bpp = (uint32_t)A3;
    uint64_t bits = AN(4);
    if (!w || !h || w > 4096 || h > 4096 || planes != 1 || !bpp || bpp > 32) {
        RET(0);
        return;
    }
    size_t stride = ((size_t)w * bpp + 15) / 16 * 2;
    Bmp *bitmap = calloc(1, sizeof *bitmap);
    bitmap->w = w;
    bitmap->h = h;
    bitmap->bpp = bpp;
    bitmap->bits = calloc(stride, h);
    if (bits)
        memcpy(bitmap->bits, PTR(bits), stride * h);
    pthread_mutex_lock(&gdi_mutex);
    int i = 0;
    while (i < MAX_GDI_OBJECTS && bitmaps[i])
        i++;
    if (i < MAX_GDI_OBJECTS)
        bitmaps[i] = bitmap;
    pthread_mutex_unlock(&gdi_mutex);
    if (i == MAX_GDI_OBJECTS) {
        free(bitmap->bits);
        free(bitmap);
        RET(0);
        return;
    }
    RET(H_BITMAP | (uint64_t)i);
}
// Regions: rectangles only. UE4 hit-tests the cursor against its window with CreateRectRgn + PtInRegion
// (FWindowsWindow::IsPointInWindow); without them no point is ever inside the window, so menus ignore the mouse.
#define H_REGION (PSEUDO_GDI | 0x3000000)
static int32_t (*regions)[4];
static uint8_t rgn_used[MAX_GDI_OBJECTS];
static uint64_t new_rgn(int32_t left, int32_t top, int32_t right, int32_t bottom) {
    pthread_mutex_lock(&gdi_mutex);
    if (!regions)
        regions = calloc(MAX_GDI_OBJECTS, sizeof *regions);
    int i = 0;
    while (i < MAX_GDI_OBJECTS && rgn_used[i])
        i++;
    if (i < MAX_GDI_OBJECTS) {
        rgn_used[i] = 1;
        regions[i][0] = left;
        regions[i][1] = top;
        regions[i][2] = right;
        regions[i][3] = bottom;
    }
    pthread_mutex_unlock(&gdi_mutex);
    return i < MAX_GDI_OBJECTS ? H_REGION | (uint64_t)i : 0;
}
void I_gdi32_dll_CreateRectRgn(CPU *c) {
    RET(new_rgn((int32_t)A0, (int32_t)A1, (int32_t)A2, (int32_t)A3));
}
void I_gdi32_dll_CreateRoundRectRgn(CPU *c) {   // corners ignored
    RET(new_rgn((int32_t)A0, (int32_t)A1, (int32_t)A2, (int32_t)A3));
}
// PtInRegion(rgn, x, y): the rectangle includes its left/top edge, not its right/bottom
void I_gdi32_dll_PtInRegion(CPU *c) {
    int i = slot_of(A0, H_REGION);
    int32_t x = (int32_t)A1;
    int32_t y = (int32_t)A2;
    int32_t rect[4] = { 0 };
    int found = 0;
    pthread_mutex_lock(&gdi_mutex);
    if (i >= 0 && rgn_used[i]) {
        memcpy(rect, regions[i], sizeof rect);
        found = 1;
    }
    pthread_mutex_unlock(&gdi_mutex);
    RET(found && x >= rect[0] && x < rect[2] && y >= rect[1] && y < rect[3]);
}
void I_gdi32_dll_DeleteObject(CPU *c) {
    dib_free(A0);   // a DIB section (CreateDIBSection)
    int i = slot_of(A0, H_BITMAP);
    if (i >= 0) {
        pthread_mutex_lock(&gdi_mutex);
        Bmp *bitmap = bitmaps[i];
        bitmaps[i] = NULL;
        pthread_mutex_unlock(&gdi_mutex);
        if (bitmap) {
            free(bitmap->bits);
            free(bitmap);
        }
    }
    i = slot_of(A0, H_REGION);
    if (i >= 0) {
        pthread_mutex_lock(&gdi_mutex);
        rgn_used[i] = 0;
        pthread_mutex_unlock(&gdi_mutex);
    }
    RET(1);
}
// ICONINFO: fIcon, xHotspot, yHotspot, hbmMask, hbmColor
#define ICONINFO_HOTSPOT_X 4
#define ICONINFO_HOTSPOT_Y 8
#define ICONINFO_COLOR 24
// CreateIconIndirect(ICONINFO*)
void I_user32_dll_CreateIconIndirect(CPU *c) {
    uint64_t icon_info = A0;
    if (!icon_info) {
        RET(0);
        return;
    }
    uint32_t hotspot_x = rd32(icon_info + ICONINFO_HOTSPOT_X);
    uint32_t hotspot_y = rd32(icon_info + ICONINFO_HOTSPOT_Y);
    int color_slot = slot_of(rd64(icon_info + ICONINFO_COLOR), H_BITMAP);
    pthread_mutex_lock(&gdi_mutex);
    Bmp *bitmap = color_slot >= 0 ? bitmaps[color_slot] : NULL;
    pthread_mutex_unlock(&gdi_mutex);
    if (!bitmap || bitmap->bpp != 32) {
        rt_log("[user32] CreateIconIndirect: only 32-bit colour cursors are supported\n");
        RET(0);
        return;
    }
    void *cursor = cocoa_cursor_new(bitmap->bits, (int)bitmap->w, (int)bitmap->h, (int)hotspot_x, (int)hotspot_y);
    if (!cursor) {
        RET(0);
        return;
    }
    pthread_mutex_lock(&gdi_mutex);
    int i = 0;
    while (i < MAX_GDI_OBJECTS && cursors[i])
        i++;
    if (i < MAX_GDI_OBJECTS)
        cursors[i] = cursor;
    pthread_mutex_unlock(&gdi_mutex);
    if (i == MAX_GDI_OBJECTS) {
        cocoa_cursor_free(cursor);
        RET(0);
        return;
    }
    RET(H_CURSOR | (uint64_t)i);
}
static void destroy_cursor(CPU *c) {
    int i = slot_of(A0, H_CURSOR);
    if (i >= 0) {
        pthread_mutex_lock(&gdi_mutex);
        void *cursor = cursors[i];
        cursors[i] = NULL;
        pthread_mutex_unlock(&gdi_mutex);
        cocoa_cursor_free(cursor);
    }
    RET(1);
}
void I_user32_dll_DestroyCursor(CPU *c) {
    destroy_cursor(c);
}
void I_user32_dll_DestroyIcon(CPU *c) {
    destroy_cursor(c);
}
// the AppKit cursor behind a cursor handle: a custom one, or NULL (system arrow) for LoadCursor's
void *rt_cursor_native(uint64_t handle) {
    int i = slot_of(handle, H_CURSOR);
    if (i < 0)
        return NULL;
    pthread_mutex_lock(&gdi_mutex);
    void *cursor = cursors[i];
    pthread_mutex_unlock(&gdi_mutex);
    return cursor;
}
// .cur/.ani files are not supported: UE4 then falls back to its PNG cursors (CreateIconIndirect above)
void I_user32_dll_LoadCursorFromFileW(CPU *c) {
    set_last_error(ERROR_FILE_NOT_FOUND);
    RET(0);
}
void I_user32_dll_LoadCursorFromFileA(CPU *c) {
    set_last_error(ERROR_FILE_NOT_FOUND);
    RET(0);
}
