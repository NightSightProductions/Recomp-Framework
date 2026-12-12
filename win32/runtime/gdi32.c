// gdi32 for 32-bit guests: device contexts and the objects selected into them (bitmaps, brushes, pens, fonts,
// regions, palettes), with drawing done in software on bitmaps in guest memory.
//
// What draws: memory DCs with a bitmap selected (CreateCompatibleDC + SelectObject). Their pixels are the guest's
// own (a DIB section's bits are guest memory the game also writes), so BitBlt, StretchBlt, the DIB transfers, fills,
// rectangles, lines and SetPixel/GetPixel all work on them. The screen and window DCs have no pixels: the game's
// picture reaches the window through Direct3D, so what is drawn on those is dropped and reading them gives black.
// Fonts keep their LOGFONT and report metrics derived from its height; text is not rasterized yet.
#include "rt32.h"
#include <strings.h>

// ---------------- handles and objects ----------------
// GDI handles are 0x00440000 + 4 * index; GetStockObject's (misc.c) are 0x50000 + the stock object number.
#define GDI_HANDLE_BASE 0x00440000u
#define MAX_GDI_OBJECTS 8192
#define STOCK_OBJECT_BASE 0x50000u
#define STOCK_OBJECT_COUNT 20
#define PAINT_DC 0x40001u   // the DC user32's BeginPaint returns

enum { OBJ_NONE, OBJ_DC, OBJ_BITMAP, OBJ_BRUSH, OBJ_PEN, OBJ_FONT, OBJ_REGION, OBJ_PALETTE };
// the OBJ_* numbers Windows uses (GetObjectType)
static const uint32_t windows_object_type[] = { 0, 3, 7, 2, 1, 6, 8, 5 };

typedef struct {
    int width, height;   // height is positive; top_down says which way the rows go in memory
    int bits_per_pixel;
    int top_down;
    uint32_t stride;   // bytes per row, a multiple of 4 (DIBs) or 2 (CreateBitmap)
    uint32_t bits;   // guest address of the pixels
    int owns_bits;   // allocated here (freed with the bitmap), not the game's
    uint32_t masks[3];   // 16- and 32-bit BI_BITFIELDS: red, green, blue
    uint32_t colors[256];   // the color table (RGBQUAD as 0x00RRGGBB) for 1, 4 and 8 bits per pixel
    int color_count;
} Bitmap;

typedef struct {
    uint32_t color;   // COLORREF: 0x00BBGGRR
    int null;   // NULL_BRUSH / PS_NULL
    int width;
} BrushOrPen;

#define LOGFONT_SIZE_W 92   // LOGFONTW: 28 bytes of numbers, then a 32-character face name
#define LOGFONT_SIZE_A 60
typedef struct {
    int32_t height;   // lfHeight: negative is the character height, positive the cell height
    int32_t width;
    int32_t weight;
    uint8_t italic;
    char face[64];
} Font;

typedef struct {
    int left, top, right, bottom;
} Rect;

typedef struct {
    uint32_t window;   // 0: the screen; a memory DC has none and draws on its bitmap
    int memory;
    uint32_t bitmap, brush, pen, font, palette;
    uint32_t text_color, background_color;
    int background_mode;
    uint32_t text_align;
    int rop2;
    int map_mode;
    int origin_x, origin_y;   // SetWindowOrgEx: logical coordinates of the device origin
    int position_x, position_y;   // MoveToEx / LineTo
    int has_clip;
    Rect clip;   // in device coordinates
    int polygon_fill_mode;
} DeviceContext;

typedef struct {
    uint32_t entries[256];   // PALETTEENTRY as 0x00BBGGRR (peRed in the low byte, like a COLORREF)
    int count;
} Palette;

typedef struct {
    int type;
    union {
        DeviceContext dc;
        Bitmap bitmap;
        BrushOrPen brush;
        Font font;
        Rect region;
        Palette palette;
    };
} GdiObject;

static GdiObject *objects[MAX_GDI_OBJECTS];
static pthread_mutex_t objects_mutex = PTHREAD_MUTEX_INITIALIZER;

static uint32_t new_object(int type) {
    pthread_mutex_lock(&objects_mutex);
    for (int i = 1; i < MAX_GDI_OBJECTS; i++)
        if (!objects[i]) {
            objects[i] = calloc(1, sizeof(GdiObject));
            objects[i]->type = type;
            pthread_mutex_unlock(&objects_mutex);
            return GDI_HANDLE_BASE + 4u * (uint32_t)i;
        }
    pthread_mutex_unlock(&objects_mutex);
    rt_log("[gdi32] out of GDI handles");
    return 0;
}
static GdiObject *object(uint32_t handle, int type) {
    uint32_t index = (handle - GDI_HANDLE_BASE) / 4;
    if (handle < GDI_HANDLE_BASE || index >= MAX_GDI_OBJECTS || (handle & 3))
        return NULL;
    GdiObject *found = objects[index];
    if (!found || (type && found->type != type))
        return NULL;
    return found;
}
static void delete_object(uint32_t handle) {
    uint32_t index = (handle - GDI_HANDLE_BASE) / 4;
    pthread_mutex_lock(&objects_mutex);
    GdiObject *found = objects[index];
    objects[index] = NULL;
    pthread_mutex_unlock(&objects_mutex);
    if (found && found->type == OBJ_BITMAP && found->bitmap.owns_bits)
        gfree(found->bitmap.bits);
    free(found);
}

static DeviceContext *dc_of(uint32_t handle) {
    GdiObject *found = object(handle, OBJ_DC);
    return found ? &found->dc : NULL;
}
static Bitmap *bitmap_of(uint32_t handle) {
    GdiObject *found = object(handle, OBJ_BITMAP);
    return found ? &found->bitmap : NULL;
}
// The bitmap a DC draws on: its selected bitmap if it is a memory DC
static Bitmap *dc_bitmap(DeviceContext *dc) {
    if (!dc || !dc->memory)
        return NULL;
    return bitmap_of(dc->bitmap);
}

// ---------------- stock objects ----------------
enum { WHITE_BRUSH, LTGRAY_BRUSH, GRAY_BRUSH, DKGRAY_BRUSH, BLACK_BRUSH, NULL_BRUSH, WHITE_PEN, BLACK_PEN, NULL_PEN,
       OEM_FIXED_FONT = 10, ANSI_FIXED_FONT, ANSI_VAR_FONT, SYSTEM_FONT, DEVICE_DEFAULT_FONT, DEFAULT_PALETTE,
       SYSTEM_FIXED_FONT, DEFAULT_GUI_FONT, DC_BRUSH, DC_PEN };
static int stock_number(uint32_t handle) {
    if (handle < STOCK_OBJECT_BASE || handle >= STOCK_OBJECT_BASE + STOCK_OBJECT_COUNT)
        return -1;
    return (int)(handle - STOCK_OBJECT_BASE);
}
static int stock_type(int number) {
    if (number <= NULL_BRUSH || number == DC_BRUSH)
        return OBJ_BRUSH;
    if (number <= NULL_PEN || number == DC_PEN)
        return OBJ_PEN;
    if (number == DEFAULT_PALETTE)
        return OBJ_PALETTE;
    return OBJ_FONT;
}
static int handle_type(uint32_t handle) {
    int number = stock_number(handle);
    if (number >= 0)
        return stock_type(number);
    GdiObject *found = object(handle, 0);
    return found ? found->type : OBJ_NONE;
}
// The fill color of a brush, or -1 for none (NULL_BRUSH)
static int64_t brush_color(uint32_t handle) {
    static const uint32_t stock_brushes[] = { 0xFFFFFF, 0xC0C0C0, 0x808080, 0x404040, 0x000000 };
    int number = stock_number(handle);
    if (number >= 0 && number <= BLACK_BRUSH)
        return stock_brushes[number];
    if (number == NULL_BRUSH)
        return -1;
    if (number == DC_BRUSH)
        return 0xFFFFFF;
    GdiObject *found = object(handle, OBJ_BRUSH);
    if (!found || found->brush.null)
        return -1;
    return found->brush.color;
}
static int64_t pen_color(uint32_t handle) {
    int number = stock_number(handle);
    if (number == WHITE_PEN)
        return 0xFFFFFF;
    if (number == BLACK_PEN || number == DC_PEN)
        return 0;
    if (number == NULL_PEN)
        return -1;
    GdiObject *found = object(handle, OBJ_PEN);
    if (!found || found->brush.null)
        return -1;
    return found->brush.color;
}
// The font a handle names: a stock font is the system font, 16 pixels high
static Font font_of(uint32_t handle) {
    GdiObject *found = object(handle, OBJ_FONT);
    if (found)
        return found->font;
    Font system_font = { .height = 16, .weight = 400 };
    snprintf(system_font.face, sizeof system_font.face, "System");
    return system_font;
}

// ---------------- pixels ----------------
// Colors inside: 0x00RRGGBB (like an RGBQUAD as a little-endian word). COLORREF is 0x00BBGGRR.
static uint32_t colorref_to_rgb(uint32_t colorref) {
    return ((colorref & 0xFF) << 16) | (colorref & 0xFF00) | ((colorref >> 16) & 0xFF);
}
static uint32_t rgb_to_colorref(uint32_t rgb) {
    return colorref_to_rgb(rgb);   // the same swap of the outer bytes
}

static uint32_t row_address(const Bitmap *bitmap, int y) {
    int row = bitmap->top_down ? y : bitmap->height - 1 - y;
    return bitmap->bits + (uint32_t)row * bitmap->stride;
}
// The position of the lowest set bit of a mask, and how many bits it has
static void mask_shift(uint32_t mask, int *shift, int *bits) {
    *shift = mask ? __builtin_ctz(mask) : 0;
    *bits = mask ? __builtin_popcount(mask) : 0;
}
static uint32_t from_masked(uint32_t value, uint32_t mask) {
    int shift;
    int bits;
    mask_shift(mask, &shift, &bits);
    if (!bits)
        return 0;
    uint32_t component = (value & mask) >> shift;
    return bits >= 8 ? component >> (bits - 8) : (component << (8 - bits)) | (component >> (2 * bits - 8 > 0 ? 2 * bits - 8 : 0));
}
static uint32_t to_masked(uint32_t component, uint32_t mask) {
    int shift;
    int bits;
    mask_shift(mask, &shift, &bits);
    if (!bits)
        return 0;
    uint32_t scaled = bits >= 8 ? component << (bits - 8) : component >> (8 - bits);
    return (scaled << shift) & mask;
}
static int nearest_color_index(const Bitmap *bitmap, uint32_t rgb) {
    int best = 0;
    int best_distance = 1 << 30;
    for (int i = 0; i < bitmap->color_count; i++) {
        uint32_t entry = bitmap->colors[i];
        int dr = (int)((entry >> 16) & 0xFF) - (int)((rgb >> 16) & 0xFF);
        int dg = (int)((entry >> 8) & 0xFF) - (int)((rgb >> 8) & 0xFF);
        int db = (int)(entry & 0xFF) - (int)(rgb & 0xFF);
        int distance = dr * dr + dg * dg + db * db;
        if (distance < best_distance) {
            best_distance = distance;
            best = i;
        }
    }
    return best;
}

static uint32_t get_pixel(const Bitmap *bitmap, int x, int y) {
    uint32_t row = row_address(bitmap, y);
    switch (bitmap->bits_per_pixel) {
    case 1:
        return bitmap->colors[(rd8(row + (uint32_t)x / 8) >> (7 - x % 8)) & 1];
    case 4:
        return bitmap->colors[(rd8(row + (uint32_t)x / 2) >> (x % 2 ? 0 : 4)) & 15];
    case 8:
        return bitmap->colors[rd8(row + (uint32_t)x)];
    case 16: {
        uint32_t value = rd16(row + 2 * (uint32_t)x);
        return (from_masked(value, bitmap->masks[0]) << 16) | (from_masked(value, bitmap->masks[1]) << 8) |
               from_masked(value, bitmap->masks[2]);
    }
    case 24: {
        uint32_t pixel = row + 3 * (uint32_t)x;
        return ((uint32_t)rd8(pixel + 2) << 16) | ((uint32_t)rd8(pixel + 1) << 8) | rd8(pixel);
    }
    default: {
        uint32_t value = rd32(row + 4 * (uint32_t)x);
        if (!bitmap->masks[0])
            return value & 0xFFFFFF;
        return (from_masked(value, bitmap->masks[0]) << 16) | (from_masked(value, bitmap->masks[1]) << 8) |
               from_masked(value, bitmap->masks[2]);
    }
    }
}
static void set_pixel(Bitmap *bitmap, int x, int y, uint32_t rgb) {
    uint32_t row = row_address(bitmap, y);
    switch (bitmap->bits_per_pixel) {
    case 1: {
        uint32_t address = row + (uint32_t)x / 8;
        uint8_t bit = (uint8_t)(0x80 >> (x % 8));
        uint8_t byte = rd8(address);
        wr8(address, nearest_color_index(bitmap, rgb) ? byte | bit : byte & ~bit);
        break;
    }
    case 4: {
        uint32_t address = row + (uint32_t)x / 2;
        uint8_t byte = rd8(address);
        uint8_t index = (uint8_t)nearest_color_index(bitmap, rgb);
        wr8(address, x % 2 ? (byte & 0xF0) | index : (byte & 0x0F) | (index << 4));
        break;
    }
    case 8:
        wr8(row + (uint32_t)x, (uint8_t)nearest_color_index(bitmap, rgb));
        break;
    case 16:
        wr16(row + 2 * (uint32_t)x,
             (uint16_t)(to_masked((rgb >> 16) & 0xFF, bitmap->masks[0]) | to_masked((rgb >> 8) & 0xFF, bitmap->masks[1]) |
                        to_masked(rgb & 0xFF, bitmap->masks[2])));
        break;
    case 24: {
        uint32_t pixel = row + 3 * (uint32_t)x;
        wr8(pixel, (uint8_t)rgb);
        wr8(pixel + 1, (uint8_t)(rgb >> 8));
        wr8(pixel + 2, (uint8_t)(rgb >> 16));
        break;
    }
    default:
        if (!bitmap->masks[0])
            wr32(row + 4 * (uint32_t)x, rgb & 0xFFFFFF);
        else
            wr32(row + 4 * (uint32_t)x, to_masked((rgb >> 16) & 0xFF, bitmap->masks[0]) |
                                            to_masked((rgb >> 8) & 0xFF, bitmap->masks[1]) |
                                            to_masked(rgb & 0xFF, bitmap->masks[2]));
        break;
    }
}

// The device rectangle a DC may draw in: its bitmap, cut by its clip rectangle
static Rect drawable_area(const DeviceContext *dc, const Bitmap *bitmap) {
    Rect area = { 0, 0, bitmap->width, bitmap->height };
    if (dc->has_clip) {
        area.left = dc->clip.left > area.left ? dc->clip.left : area.left;
        area.top = dc->clip.top > area.top ? dc->clip.top : area.top;
        area.right = dc->clip.right < area.right ? dc->clip.right : area.right;
        area.bottom = dc->clip.bottom < area.bottom ? dc->clip.bottom : area.bottom;
    }
    return area;
}
static void fill_rect(DeviceContext *dc, int left, int top, int right, int bottom, uint32_t rgb) {
    Bitmap *bitmap = dc_bitmap(dc);
    if (!bitmap)
        return;
    Rect area = drawable_area(dc, bitmap);
    left -= dc->origin_x;
    right -= dc->origin_x;
    top -= dc->origin_y;
    bottom -= dc->origin_y;
    for (int y = top > area.top ? top : area.top; y < bottom && y < area.bottom; y++)
        for (int x = left > area.left ? left : area.left; x < right && x < area.right; x++)
            set_pixel(bitmap, x, y, rgb);
}
static void plot(DeviceContext *dc, int x, int y, uint32_t rgb) {
    Bitmap *bitmap = dc_bitmap(dc);
    if (!bitmap)
        return;
    x -= dc->origin_x;
    y -= dc->origin_y;
    Rect area = drawable_area(dc, bitmap);
    if (x >= area.left && x < area.right && y >= area.top && y < area.bottom)
        set_pixel(bitmap, x, y, rgb);
}
// A line from (x0, y0) up to but not including (x1, y1), as LineTo draws it
static void draw_line(DeviceContext *dc, int x0, int y0, int x1, int y1, uint32_t rgb) {
    int dx = abs(x1 - x0);
    int dy = -abs(y1 - y0);
    int step_x = x0 < x1 ? 1 : -1;
    int step_y = y0 < y1 ? 1 : -1;
    int error = dx + dy;
    while (x0 != x1 || y0 != y1) {
        plot(dc, x0, y0, rgb);
        int doubled = 2 * error;
        if (doubled >= dy) {
            error += dy;
            x0 += step_x;
        }
        if (doubled <= dx) {
            error += dx;
            y0 += step_y;
        }
    }
}

// ---------------- device contexts ----------------
static void dc_defaults(DeviceContext *dc) {
    dc->brush = STOCK_OBJECT_BASE + WHITE_BRUSH;
    dc->pen = STOCK_OBJECT_BASE + BLACK_PEN;
    dc->font = STOCK_OBJECT_BASE + SYSTEM_FONT;
    dc->palette = STOCK_OBJECT_BASE + DEFAULT_PALETTE;
    dc->text_color = 0;
    dc->background_color = 0xFFFFFF;
    dc->background_mode = 2;   // OPAQUE
    dc->rop2 = 13;   // R2_COPYPEN
    dc->map_mode = 1;   // MM_TEXT
    dc->polygon_fill_mode = 1;   // ALTERNATE
}
// A DC for a window, or the screen (window 0): user32's GetDC and GetWindowDC
uint32_t rt_gdi_window_dc(uint32_t window) {
    uint32_t handle = new_object(OBJ_DC);
    DeviceContext *dc = dc_of(handle);
    dc_defaults(dc);
    dc->window = window;
    return handle;
}
// user32's ReleaseDC
int rt_gdi_release_dc(uint32_t handle) {
    DeviceContext *dc = dc_of(handle);
    if (!dc || dc->memory)
        return 0;
    delete_object(handle);
    return 1;
}

// A 1x1 monochrome bitmap: what a new memory DC has selected, as on Windows
static uint32_t default_bitmap(void) {
    static uint32_t handle;
    if (!handle) {
        handle = new_object(OBJ_BITMAP);
        Bitmap *bitmap = bitmap_of(handle);
        bitmap->width = 1;
        bitmap->height = 1;
        bitmap->bits_per_pixel = 1;
        bitmap->stride = 2;
        bitmap->bits = gcalloc(1, 4);
        bitmap->owns_bits = 1;
        bitmap->colors[0] = 0;
        bitmap->colors[1] = 0xFFFFFF;
        bitmap->color_count = 2;
    }
    return handle;
}

SHIM(gdi32_CreateCompatibleDC, 1) {
    uint32_t handle = new_object(OBJ_DC);
    DeviceContext *dc = dc_of(handle);
    dc_defaults(dc);
    dc->memory = 1;
    dc->bitmap = default_bitmap();
    return handle;
}
SHIM(gdi32_DeleteDC, 1) {
    if (!dc_of(ARG(0)))
        return 0;
    delete_object(ARG(0));
    return 1;
}

// GetDeviceCaps: a 32-bit true-color display at 96 DPI, the size of the screen
extern int rt_screen_w, rt_screen_h;
void rt_cocoa_screen_size(int *w, int *h);
SHIM(gdi32_GetDeviceCaps, 2) {
    enum { DRIVERVERSION = 0, TECHNOLOGY = 2, HORZSIZE = 4, VERTSIZE = 6, HORZRES = 8, VERTRES = 10, BITSPIXEL = 12,
           PLANES = 14, NUMBRUSHES = 16, NUMPENS = 18, NUMFONTS = 22, NUMCOLORS = 24, RASTERCAPS = 38, LOGPIXELSX = 88,
           LOGPIXELSY = 90, SIZEPALETTE = 104, NUMRESERVED = 106, COLORRES = 108, VREFRESH = 116, DESKTOPVERTRES = 117,
           DESKTOPHORZRES = 118 };
    DeviceContext *dc = dc_of(ARG(0));
    Bitmap *bitmap = dc_bitmap(dc);
    static int screen_known;
    if (!screen_known) {
        rt_update_screen_size();
        screen_known = 1;
    }
    switch (ARG(1)) {
    case DRIVERVERSION:
        return 0x4000;
    case TECHNOLOGY:
        return 1;   // DT_RASDISPLAY
    case HORZSIZE:
        return (uint32_t)(rt_screen_w * 254 / 960);   // millimetres at 96 DPI
    case VERTSIZE:
        return (uint32_t)(rt_screen_h * 254 / 960);
    case HORZRES:
    case DESKTOPHORZRES:
        return (uint32_t)(bitmap ? bitmap->width : rt_screen_w);
    case VERTRES:
    case DESKTOPVERTRES:
        return (uint32_t)(bitmap ? bitmap->height : rt_screen_h);
    case BITSPIXEL:
        return (uint32_t)(bitmap ? bitmap->bits_per_pixel : 32);
    case PLANES:
        return 1;
    case NUMBRUSHES:
    case NUMPENS:
    case NUMCOLORS:
        return 0xFFFFFFFFu;   // -1: more than a palette
    case NUMFONTS:
        return 0;
    case RASTERCAPS:
        return 0x0001 | 0x0008 | 0x0080 | 0x0100 | 0x0200 | 0x0800;   // BITBLT BITMAP64 DI_BITMAP DIBTODEV BIGFONT STRETCHBLT
    case LOGPIXELSX:
    case LOGPIXELSY:
        return 96;
    case SIZEPALETTE:
    case NUMRESERVED:
        return 0;
    case COLORRES:
        return 24;
    case VREFRESH:
        return 60;
    default:
        return 0;
    }
}

// SelectObject: the object it replaces, or 0. A region selected sets the clip rectangle (and returns SIMPLEREGION).
SHIM(gdi32_SelectObject, 2) {
    DeviceContext *dc = dc_of(ARG(0));
    uint32_t handle = ARG(1);
    if (!dc)
        return ARG(0) == PAINT_DC ? handle : 0;
    uint32_t previous = 0;
    switch (handle_type(handle)) {
    case OBJ_BITMAP:
        if (!dc->memory)
            return 0;
        previous = dc->bitmap;
        dc->bitmap = handle;
        return previous;
    case OBJ_BRUSH:
        previous = dc->brush;
        dc->brush = handle;
        return previous;
    case OBJ_PEN:
        previous = dc->pen;
        dc->pen = handle;
        return previous;
    case OBJ_FONT:
        previous = dc->font;
        dc->font = handle;
        return previous;
    case OBJ_REGION: {
        GdiObject *region = object(handle, OBJ_REGION);
        dc->has_clip = 1;
        dc->clip.left = region->region.left;
        dc->clip.top = region->region.top;
        dc->clip.right = region->region.right;
        dc->clip.bottom = region->region.bottom;
        return 2;   // SIMPLEREGION
    }
    default:
        return 0;
    }
}
SHIM(gdi32_DeleteObject, 1) {
    uint32_t handle = ARG(0);
    if (stock_number(handle) >= 0)
        return 1;
    GdiObject *found = object(handle, 0);
    if (!found || found->type == OBJ_DC)
        return 0;
    delete_object(handle);
    return 1;
}
SHIM(gdi32_GdiFlush, 0) {
    return 1;
}

// ---------------- bitmaps ----------------
// BITMAPINFOHEADER (40 bytes), then the masks (BI_BITFIELDS) or the color table
#define BIH_SIZE 0
#define BIH_WIDTH 4
#define BIH_HEIGHT 8
#define BIH_BIT_COUNT 14
#define BIH_COMPRESSION 16
#define BIH_COLORS_USED 32
#define BI_RGB 0
#define BI_BITFIELDS 3
#define DIB_RGB_COLORS 0
#define DIB_PAL_COLORS 1

static uint32_t dib_stride(int width, int bits_per_pixel) {
    return (uint32_t)(((width * bits_per_pixel + 31) / 32) * 4);
}
static int color_table_size(uint32_t info) {
    int bits_per_pixel = rd16(info + BIH_BIT_COUNT);
    uint32_t colors_used = rd32(info + BIH_COLORS_USED);
    if (bits_per_pixel > 8)
        return 0;
    return colors_used ? (int)colors_used : 1 << bits_per_pixel;
}
// The masks and the color table a BITMAPINFO describes, into a bitmap's format
static void read_dib_format(Bitmap *bitmap, uint32_t info, uint32_t usage, DeviceContext *dc) {
    uint32_t header_size = rd32(info + BIH_SIZE);
    bitmap->bits_per_pixel = rd16(info + BIH_BIT_COUNT);
    uint32_t compression = rd32(info + BIH_COMPRESSION);
    if (bitmap->bits_per_pixel == 16) {
        bitmap->masks[0] = 0x7C00;   // 5-5-5 unless the header gives masks
        bitmap->masks[1] = 0x03E0;
        bitmap->masks[2] = 0x001F;
    }
    if (compression == BI_BITFIELDS) {
        uint32_t masks = info + (header_size >= 52 ? 40 : header_size);   // V4/V5 headers hold them inside
        bitmap->masks[0] = rd32(masks);
        bitmap->masks[1] = rd32(masks + 4);
        bitmap->masks[2] = rd32(masks + 8);
    }
    bitmap->color_count = color_table_size(info);
    uint32_t table = info + header_size;
    for (int i = 0; i < bitmap->color_count && i < 256; i++) {
        if (usage == DIB_PAL_COLORS) {
            GdiObject *palette = dc ? object(dc->palette, OBJ_PALETTE) : NULL;
            uint16_t index = rd16(table + 2 * (uint32_t)i);
            bitmap->colors[i] = palette ? colorref_to_rgb(palette->palette.entries[index & 255]) : 0;
        } else
            bitmap->colors[i] = rd32(table + 4 * (uint32_t)i) & 0xFFFFFF;
    }
}
static Bitmap dib_view(uint32_t info, uint32_t bits, uint32_t usage, DeviceContext *dc) {
    Bitmap view = { 0 };
    int32_t height = (int32_t)rd32(info + BIH_HEIGHT);
    view.width = (int32_t)rd32(info + BIH_WIDTH);
    view.height = height < 0 ? -height : height;
    view.top_down = height < 0;
    read_dib_format(&view, info, usage, dc);
    view.stride = dib_stride(view.width, view.bits_per_pixel);
    view.bits = bits;
    return view;
}

// (hdc, BITMAPINFO, usage, out bits, section, offset): the pixels are guest memory the game writes directly
SHIM(gdi32_CreateDIBSection, 6) {
    uint32_t info = ARG(1);
    uint32_t handle = new_object(OBJ_BITMAP);
    Bitmap *bitmap = bitmap_of(handle);
    *bitmap = dib_view(info, 0, ARG(2), dc_of(ARG(0)));
    bitmap->bits = gcalloc(1, bitmap->stride * (uint32_t)bitmap->height + 4);
    bitmap->owns_bits = 1;
    if (ARG(3))
        wr32(ARG(3), bitmap->bits);
    return handle;
}
// A bitmap "compatible with the screen": 32 bits per pixel, bottom-up like a DIB
static uint32_t new_bitmap(int width, int height, int bits_per_pixel) {
    uint32_t handle = new_object(OBJ_BITMAP);
    Bitmap *bitmap = bitmap_of(handle);
    bitmap->width = width > 0 ? width : 1;
    bitmap->height = height > 0 ? height : 1;
    bitmap->bits_per_pixel = bits_per_pixel;
    bitmap->stride = dib_stride(bitmap->width, bits_per_pixel);
    bitmap->bits = gcalloc(1, bitmap->stride * (uint32_t)bitmap->height + 4);
    bitmap->owns_bits = 1;
    if (bits_per_pixel == 1) {
        bitmap->colors[1] = 0xFFFFFF;
        bitmap->color_count = 2;
    }
    return handle;
}
SHIM(gdi32_CreateCompatibleBitmap, 3) {
    Bitmap *selected = dc_bitmap(dc_of(ARG(0)));
    int bits_per_pixel = selected ? selected->bits_per_pixel : 32;
    if (bits_per_pixel < 8)
        bits_per_pixel = selected && selected->width == 1 && selected->height == 1 ? 1 : 32;
    return new_bitmap((int32_t)ARG(1), (int32_t)ARG(2), bits_per_pixel);
}
// (width, height, planes, bits per pixel, bits): a device-dependent bitmap, rows padded to 2 bytes and top-down
SHIM(gdi32_CreateBitmap, 5) {
    int bits_per_pixel = (int)(ARG(2) * ARG(3));
    uint32_t handle = new_bitmap((int32_t)ARG(0), (int32_t)ARG(1), bits_per_pixel);
    Bitmap *bitmap = bitmap_of(handle);
    bitmap->top_down = 1;
    if (ARG(4)) {
        uint32_t source_stride = (uint32_t)(((bitmap->width * bits_per_pixel + 15) / 16) * 2);
        for (int y = 0; y < bitmap->height; y++)
            memcpy(G2H(bitmap->bits + (uint32_t)y * bitmap->stride), G2H(ARG(4) + (uint32_t)y * source_stride),
                   source_stride);
    }
    return handle;
}

// Copies rows between a DIB in guest memory and a bitmap, converting the pixels. to_bitmap: from the DIB.
// start_scan/lines count rows from the bottom of the DIB, as SetDIBits and GetDIBits do.
static int transfer_dib(Bitmap *bitmap, Bitmap *dib, int start_scan, int lines, int to_bitmap) {
    int copied = 0;
    for (int line = 0; line < lines; line++) {
        int dib_y = dib->height - 1 - (start_scan + line);   // row from the top
        if (dib_y < 0 || dib_y >= dib->height || dib_y >= bitmap->height)
            continue;
        int width = dib->width < bitmap->width ? dib->width : bitmap->width;
        for (int x = 0; x < width; x++) {
            if (to_bitmap)
                set_pixel(bitmap, x, dib_y, get_pixel(dib, x, dib_y));
            else
                set_pixel(dib, x, dib_y, get_pixel(bitmap, x, dib_y));
        }
        copied++;
    }
    return copied;
}
// (hdc, bitmap, start, lines, bits, BITMAPINFO, usage)
SHIM(gdi32_SetDIBits, 7) {
    Bitmap *bitmap = bitmap_of(ARG(1));
    if (!bitmap)
        return 0;
    Bitmap dib = dib_view(ARG(5), ARG(4), ARG(6), dc_of(ARG(0)));
    return (uint32_t)transfer_dib(bitmap, &dib, (int)ARG(2), (int)ARG(3), 1);
}
// (hdc, bitmap, start, lines, bits, BITMAPINFO, usage). Without bits it fills in the BITMAPINFO.
SHIM(gdi32_GetDIBits, 7) {
    Bitmap *bitmap = bitmap_of(ARG(1));
    uint32_t info = ARG(5);
    if (!bitmap)
        return 0;
    if (!ARG(4)) {
        if (!rd16(info + BIH_BIT_COUNT)) {
            wr32(info + BIH_WIDTH, (uint32_t)bitmap->width);
            wr32(info + BIH_HEIGHT, (uint32_t)bitmap->height);
            wr16(info + 12, 1);   // planes
            wr16(info + BIH_BIT_COUNT, (uint16_t)bitmap->bits_per_pixel);
            wr32(info + BIH_COMPRESSION, BI_RGB);
            wr32(info + 20, bitmap->stride * (uint32_t)bitmap->height);   // biSizeImage
        }
        return 1;
    }
    Bitmap dib = dib_view(info, ARG(4), ARG(6), dc_of(ARG(0)));
    if (dib.bits_per_pixel <= 8 && bitmap->bits_per_pixel <= 8) {
        uint32_t table = info + rd32(info + BIH_SIZE);
        for (int i = 0; i < bitmap->color_count; i++)
            wr32(table + 4 * (uint32_t)i, bitmap->colors[i]);
        memcpy(dib.colors, bitmap->colors, sizeof dib.colors);
        dib.color_count = bitmap->color_count;
    }
    return (uint32_t)transfer_dib(bitmap, &dib, (int)ARG(2), (int)ARG(3), 0);
}
// (hdc, start, count, RGBQUAD colors): the color table of the DIB section selected into a memory DC
SHIM(gdi32_SetDIBColorTable, 4) {
    Bitmap *bitmap = dc_bitmap(dc_of(ARG(0)));
    if (!bitmap)
        return 0;
    uint32_t count = 0;
    for (uint32_t i = ARG(1); i < 256 && count < ARG(2); i++, count++)
        bitmap->colors[i] = rd32(ARG(3) + 4 * count) & 0xFFFFFF;
    return count;
}

// ---------------- transfers ----------------
#define SRCCOPY 0x00CC0020u
#define SRCPAINT 0x00EE0086u
#define SRCAND 0x008800C6u
#define SRCINVERT 0x00660046u
#define NOTSRCCOPY 0x00330008u
#define PATCOPY 0x00F00021u
#define BLACKNESS 0x00000042u
#define WHITENESS 0x00FF0062u
#define DSTINVERT 0x00550009u

static uint32_t apply_rop(uint32_t rop, uint32_t source, uint32_t destination, uint32_t pattern) {
    switch (rop) {
    case SRCPAINT:
        return source | destination;
    case SRCAND:
        return source & destination;
    case SRCINVERT:
        return source ^ destination;
    case NOTSRCCOPY:
        return ~source & 0xFFFFFF;
    case PATCOPY:
        return pattern;
    case BLACKNESS:
        return 0;
    case WHITENESS:
        return 0xFFFFFF;
    case DSTINVERT:
        return ~destination & 0xFFFFFF;
    default:
        return source;
    }
}
static int rop_uses_source(uint32_t rop) {
    return rop != PATCOPY && rop != BLACKNESS && rop != WHITENESS && rop != DSTINVERT;
}

// Copies (and scales, nearest neighbour) a rectangle of one bitmap into another. A negative size mirrors.
static void blit(DeviceContext *dc, int dx, int dy, int dw, int dh, const Bitmap *source, int sx, int sy, int sw, int sh,
                 uint32_t rop) {
    Bitmap *destination = dc_bitmap(dc);
    if (!destination || !dw || !dh)
        return;
    dx -= dc->origin_x;
    dy -= dc->origin_y;
    Rect area = drawable_area(dc, destination);
    int64_t pattern_color = brush_color(dc->brush);
    uint32_t pattern = pattern_color < 0 ? 0 : colorref_to_rgb((uint32_t)pattern_color);
    int width = abs(dw);
    int height = abs(dh);
    for (int row = 0; row < height; row++) {
        int y = dy + (dh < 0 ? -row - 1 : row);
        if (y < area.top || y >= area.bottom)
            continue;
        int source_y = sy + (int)((int64_t)row * sh / dh);
        if (dh < 0)
            source_y = sy + (int)((int64_t)row * sh / height);
        for (int column = 0; column < width; column++) {
            int x = dx + (dw < 0 ? -column - 1 : column);
            if (x < area.left || x >= area.right)
                continue;
            uint32_t source_pixel = 0;
            if (source && rop_uses_source(rop)) {
                int source_x = sx + (int)((int64_t)column * abs(sw) / width);
                if (sw < 0)
                    source_x = sx - 1 - (int)((int64_t)column * abs(sw) / width);
                if (source_x < 0 || source_x >= source->width || source_y < 0 || source_y >= source->height)
                    continue;
                source_pixel = get_pixel(source, source_x, source_y);
            }
            uint32_t destination_pixel = rop == SRCCOPY ? 0 : get_pixel(destination, x, y);
            set_pixel(destination, x, y, apply_rop(rop, source_pixel, destination_pixel, pattern));
        }
    }
}
// (dest dc, x, y, width, height, source dc, x, y, rop)
SHIM(gdi32_BitBlt, 9) {
    DeviceContext *source_dc = dc_of(ARG(5));
    Bitmap *source = dc_bitmap(source_dc);
    int source_x = (int32_t)ARG(6) - (source_dc ? source_dc->origin_x : 0);
    int source_y = (int32_t)ARG(7) - (source_dc ? source_dc->origin_y : 0);
    blit(dc_of(ARG(0)), (int32_t)ARG(1), (int32_t)ARG(2), (int32_t)ARG(3), (int32_t)ARG(4), source, source_x, source_y,
         (int32_t)ARG(3), (int32_t)ARG(4), ARG(8));
    return 1;
}
// (dest dc, x, y, width, height, source dc, x, y, width, height, rop)
SHIM(gdi32_StretchBlt, 11) {
    DeviceContext *source_dc = dc_of(ARG(5));
    Bitmap *source = dc_bitmap(source_dc);
    int source_x = (int32_t)ARG(6) - (source_dc ? source_dc->origin_x : 0);
    int source_y = (int32_t)ARG(7) - (source_dc ? source_dc->origin_y : 0);
    blit(dc_of(ARG(0)), (int32_t)ARG(1), (int32_t)ARG(2), (int32_t)ARG(3), (int32_t)ARG(4), source, source_x, source_y,
         (int32_t)ARG(8), (int32_t)ARG(9), ARG(10));
    return 1;
}
// (dc, x, y, width, height, source x, y, width, height, bits, BITMAPINFO, usage, rop): source rows counted from the
// top of the picture (y), whichever way the DIB is stored
SHIM(gdi32_StretchDIBits, 13) {
    DeviceContext *dc = dc_of(ARG(0));
    Bitmap dib = dib_view(ARG(10), ARG(9), ARG(11), dc);
    int source_y = (int32_t)ARG(6);
    int source_height = (int32_t)ARG(8);
    if (!dib.top_down)   // bottom-up: the source rectangle's y is counted from the bottom row
        source_y = dib.height - source_y - source_height;
    blit(dc, (int32_t)ARG(1), (int32_t)ARG(2), (int32_t)ARG(3), (int32_t)ARG(4), &dib, (int32_t)ARG(5), source_y,
         (int32_t)ARG(7), source_height, ARG(12));
    return (uint32_t)abs(source_height);
}

// ---------------- brushes, pens, fills and lines ----------------
static uint32_t new_brush(uint32_t color, int null, int width) {
    uint32_t handle = new_object(OBJ_BRUSH);
    GdiObject *brush = object(handle, OBJ_BRUSH);
    brush->brush.color = color & 0xFFFFFF;
    brush->brush.null = null;
    brush->brush.width = width;
    return handle;
}
SHIM(gdi32_CreateSolidBrush, 1) {
    return new_brush(ARG(0), 0, 0);
}
// (style, color): drawn as the solid color
SHIM(gdi32_CreateHatchBrush, 2) {
    return new_brush(ARG(1), 0, 0);
}
#define PS_NULL 5
SHIM(gdi32_CreatePen, 3) {
    uint32_t handle = new_object(OBJ_PEN);
    GdiObject *pen = object(handle, OBJ_PEN);
    pen->brush.color = ARG(2) & 0xFFFFFF;
    pen->brush.null = (ARG(0) & 0xF) == PS_NULL;
    pen->brush.width = (int)ARG(1);
    return handle;
}
// user32's FillRect: (dc, RECT, brush); a brush handle below 32 is a system color + 1
uint32_t rt_sys_color(int index);
void rt_gdi_fill_rect(uint32_t hdc, uint32_t rect, uint32_t brush) {
    DeviceContext *dc = dc_of(hdc);
    if (!dc)
        return;
    int64_t color = brush > 0 && brush <= 31 ? rt_sys_color((int)brush - 1) : brush_color(brush);
    if (color < 0)
        return;
    fill_rect(dc, (int32_t)rd32(rect), (int32_t)rd32(rect + 4), (int32_t)rd32(rect + 8), (int32_t)rd32(rect + 12),
              colorref_to_rgb((uint32_t)color));
}
// (dc, left, top, right, bottom): filled with the brush, outlined with the pen
SHIM(gdi32_Rectangle, 5) {
    DeviceContext *dc = dc_of(ARG(0));
    if (!dc)
        return 1;
    int left = (int32_t)ARG(1);
    int top = (int32_t)ARG(2);
    int right = (int32_t)ARG(3);
    int bottom = (int32_t)ARG(4);
    int64_t fill = brush_color(dc->brush);
    if (fill >= 0)
        fill_rect(dc, left, top, right, bottom, colorref_to_rgb((uint32_t)fill));
    int64_t outline = pen_color(dc->pen);
    if (outline >= 0) {
        uint32_t rgb = colorref_to_rgb((uint32_t)outline);
        draw_line(dc, left, top, right - 1, top, rgb);
        draw_line(dc, right - 1, top, right - 1, bottom - 1, rgb);
        draw_line(dc, right - 1, bottom - 1, left, bottom - 1, rgb);
        draw_line(dc, left, bottom - 1, left, top, rgb);
    }
    return 1;
}
// (dc, left, top, right, bottom): the ellipse's bounding box filled with the brush, inside the ellipse only
SHIM(gdi32_Ellipse, 5) {
    DeviceContext *dc = dc_of(ARG(0));
    if (!dc)
        return 1;
    int left = (int32_t)ARG(1);
    int top = (int32_t)ARG(2);
    int right = (int32_t)ARG(3);
    int bottom = (int32_t)ARG(4);
    int64_t fill = brush_color(dc->brush);
    double center_x = (left + right - 1) / 2.0;
    double center_y = (top + bottom - 1) / 2.0;
    double radius_x = (right - left) / 2.0;
    double radius_y = (bottom - top) / 2.0;
    if (fill < 0 || radius_x <= 0 || radius_y <= 0)
        return 1;
    for (int y = top; y < bottom; y++)
        for (int x = left; x < right; x++) {
            double nx = (x - center_x) / radius_x;
            double ny = (y - center_y) / radius_y;
            if (nx * nx + ny * ny <= 1.0)
                plot(dc, x, y, colorref_to_rgb((uint32_t)fill));
        }
    return 1;
}
// MoveToEx (dc, x, y, previous POINT)
SHIM(gdi32_MoveToEx, 4) {
    DeviceContext *dc = dc_of(ARG(0));
    if (!dc)
        return 1;
    if (ARG(3)) {
        wr32(ARG(3), (uint32_t)dc->position_x);
        wr32(ARG(3) + 4, (uint32_t)dc->position_y);
    }
    dc->position_x = (int32_t)ARG(1);
    dc->position_y = (int32_t)ARG(2);
    return 1;
}
SHIM(gdi32_LineTo, 3) {
    DeviceContext *dc = dc_of(ARG(0));
    if (!dc)
        return 1;
    int64_t color = pen_color(dc->pen);
    if (color >= 0)
        draw_line(dc, dc->position_x, dc->position_y, (int32_t)ARG(1), (int32_t)ARG(2), colorref_to_rgb((uint32_t)color));
    dc->position_x = (int32_t)ARG(1);
    dc->position_y = (int32_t)ARG(2);
    return 1;
}
// (dc, POINT array, count): the outline only (the fill is not drawn)
static void draw_polyline(DeviceContext *dc, uint32_t points, int count, int closed) {
    int64_t color = pen_color(dc->pen);
    if (color < 0 || count < 2)
        return;
    uint32_t rgb = colorref_to_rgb((uint32_t)color);
    for (int i = 0; i + 1 < count; i++)
        draw_line(dc, (int32_t)rd32(points + 8 * (uint32_t)i), (int32_t)rd32(points + 8 * (uint32_t)i + 4),
                  (int32_t)rd32(points + 8 * (uint32_t)i + 8), (int32_t)rd32(points + 8 * (uint32_t)i + 12), rgb);
    if (closed)
        draw_line(dc, (int32_t)rd32(points + 8 * (uint32_t)(count - 1)), (int32_t)rd32(points + 8 * (uint32_t)(count - 1) + 4),
                  (int32_t)rd32(points), (int32_t)rd32(points + 4), rgb);
}
SHIM(gdi32_Polyline, 3) {
    DeviceContext *dc = dc_of(ARG(0));
    if (dc)
        draw_polyline(dc, ARG(1), (int)ARG(2), 0);
    return 1;
}
SHIM(gdi32_Polygon, 3) {
    DeviceContext *dc = dc_of(ARG(0));
    if (dc)
        draw_polyline(dc, ARG(1), (int)ARG(2), 1);
    return 1;
}
#define CLR_INVALID 0xFFFFFFFFu
SHIM(gdi32_SetPixel, 4) {
    DeviceContext *dc = dc_of(ARG(0));
    if (!dc_bitmap(dc))
        return CLR_INVALID;
    plot(dc, (int32_t)ARG(1), (int32_t)ARG(2), colorref_to_rgb(ARG(3)));
    return ARG(3) & 0xFFFFFF;
}
SHIM(gdi32_GetPixel, 3) {
    DeviceContext *dc = dc_of(ARG(0));
    Bitmap *bitmap = dc_bitmap(dc);
    if (!bitmap)
        return dc ? 0 : CLR_INVALID;
    int x = (int32_t)ARG(1) - dc->origin_x;
    int y = (int32_t)ARG(2) - dc->origin_y;
    if (x < 0 || y < 0 || x >= bitmap->width || y >= bitmap->height)
        return CLR_INVALID;
    return rgb_to_colorref(get_pixel(bitmap, x, y));
}

// ---------------- DC attributes ----------------
// Each setter returns the previous value; on an unknown DC, 0 (CLR_INVALID for colors)
#define DC_ATTRIBUTE_SETTER(name, field, invalid)                                                                      \
    SHIM(gdi32_##name, 2) {                                                                                            \
        DeviceContext *dc = dc_of(ARG(0));                                                                             \
        if (!dc)                                                                                                       \
            return invalid;                                                                                            \
        uint32_t previous = (uint32_t)dc->field;                                                                       \
        dc->field = ARG(1);                                                                                            \
        return previous;                                                                                               \
    }
DC_ATTRIBUTE_SETTER(SetTextColor, text_color, CLR_INVALID)
DC_ATTRIBUTE_SETTER(SetBkColor, background_color, CLR_INVALID)
DC_ATTRIBUTE_SETTER(SetBkMode, background_mode, 0)
DC_ATTRIBUTE_SETTER(SetTextAlign, text_align, 0xFFFFFFFFu)
DC_ATTRIBUTE_SETTER(SetROP2, rop2, 0)
DC_ATTRIBUTE_SETTER(SetMapMode, map_mode, 0)
DC_ATTRIBUTE_SETTER(SetPolyFillMode, polygon_fill_mode, 0)
SHIM(gdi32_GetTextAlign, 1) {
    DeviceContext *dc = dc_of(ARG(0));
    return dc ? dc->text_align : 0;
}
// (dc, x, y, previous POINT)
SHIM(gdi32_SetWindowOrgEx, 4) {
    DeviceContext *dc = dc_of(ARG(0));
    if (!dc)
        return 1;
    if (ARG(3)) {
        wr32(ARG(3), (uint32_t)dc->origin_x);
        wr32(ARG(3) + 4, (uint32_t)dc->origin_y);
    }
    dc->origin_x = (int32_t)ARG(1);
    dc->origin_y = (int32_t)ARG(2);
    return 1;
}
// MM_TEXT with a window origin: logical = device + origin
static void convert_points(uint32_t hdc, uint32_t points, int count, int sign) {
    DeviceContext *dc = dc_of(hdc);
    if (!dc)
        return;
    for (int i = 0; i < count; i++) {
        uint32_t point = points + 8 * (uint32_t)i;
        wr32(point, (uint32_t)((int32_t)rd32(point) + sign * dc->origin_x));
        wr32(point + 4, (uint32_t)((int32_t)rd32(point + 4) + sign * dc->origin_y));
    }
}
SHIM(gdi32_DPtoLP, 3) {
    convert_points(ARG(0), ARG(1), (int)ARG(2), 1);
    return 1;
}
SHIM(gdi32_LPtoDP, 3) {
    convert_points(ARG(0), ARG(1), (int)ARG(2), -1);
    return 1;
}

// ---------------- clipping and regions ----------------
#define NULLREGION 1
#define SIMPLEREGION 2
#define ERROR_REGION 0
SHIM(gdi32_CreateRectRgn, 4) {
    uint32_t handle = new_object(OBJ_REGION);
    GdiObject *region = object(handle, OBJ_REGION);
    region->region.left = (int32_t)ARG(0);
    region->region.top = (int32_t)ARG(1);
    region->region.right = (int32_t)ARG(2);
    region->region.bottom = (int32_t)ARG(3);
    return handle;
}
// (dc, region): 0 removes the clip
SHIM(gdi32_SelectClipRgn, 2) {
    DeviceContext *dc = dc_of(ARG(0));
    if (!dc)
        return ERROR_REGION;
    GdiObject *region = object(ARG(1), OBJ_REGION);
    if (!region) {
        dc->has_clip = 0;
        return SIMPLEREGION;
    }
    dc->has_clip = 1;
    dc->clip.left = region->region.left;
    dc->clip.top = region->region.top;
    dc->clip.right = region->region.right;
    dc->clip.bottom = region->region.bottom;
    return SIMPLEREGION;
}
// (dc, region): 1 and the clip copied into the region, or 0 when the DC has none
SHIM(gdi32_GetClipRgn, 2) {
    DeviceContext *dc = dc_of(ARG(0));
    GdiObject *region = object(ARG(1), OBJ_REGION);
    if (!dc || !dc->has_clip || !region)
        return 0;
    region->region.left = dc->clip.left;
    region->region.top = dc->clip.top;
    region->region.right = dc->clip.right;
    region->region.bottom = dc->clip.bottom;
    return 1;
}
// The area that can be drawn: the clip, else the bitmap or the screen
SHIM(gdi32_GetClipBox, 2) {
    DeviceContext *dc = dc_of(ARG(0));
    Bitmap *bitmap = dc_bitmap(dc);
    Rect box = { 0, 0, bitmap ? bitmap->width : rt_screen_w, bitmap ? bitmap->height : rt_screen_h };
    if (dc && dc->has_clip)
        box = dc->clip;
    if (dc) {
        box.left += dc->origin_x;
        box.right += dc->origin_x;
        box.top += dc->origin_y;
        box.bottom += dc->origin_y;
    }
    wr32(ARG(1), (uint32_t)box.left);
    wr32(ARG(1) + 4, (uint32_t)box.top);
    wr32(ARG(1) + 8, (uint32_t)box.right);
    wr32(ARG(1) + 12, (uint32_t)box.bottom);
    return SIMPLEREGION;
}
// (dc, left, top, right, bottom): the clip becomes its intersection with the rectangle
SHIM(gdi32_IntersectClipRect, 5) {
    DeviceContext *dc = dc_of(ARG(0));
    if (!dc)
        return ERROR_REGION;
    Rect cut = { (int32_t)ARG(1) - dc->origin_x, (int32_t)ARG(2) - dc->origin_y, (int32_t)ARG(3) - dc->origin_x,
                 (int32_t)ARG(4) - dc->origin_y };
    if (!dc->has_clip) {
        dc->has_clip = 1;
        dc->clip = cut;
    } else {
        dc->clip.left = cut.left > dc->clip.left ? cut.left : dc->clip.left;
        dc->clip.top = cut.top > dc->clip.top ? cut.top : dc->clip.top;
        dc->clip.right = cut.right < dc->clip.right ? cut.right : dc->clip.right;
        dc->clip.bottom = cut.bottom < dc->clip.bottom ? cut.bottom : dc->clip.bottom;
    }
    return dc->clip.left < dc->clip.right && dc->clip.top < dc->clip.bottom ? SIMPLEREGION : NULLREGION;
}
// A rectangle taken out of the clip: kept as a rectangle, which only works when it cuts off a whole side
SHIM(gdi32_ExcludeClipRect, 5) {
    return SIMPLEREGION;
}

// ---------------- palettes ----------------
// LOGPALETTE: version (2 bytes), count (2), then PALETTEENTRY {red, green, blue, flags}
SHIM(gdi32_CreatePalette, 1) {
    uint32_t handle = new_object(OBJ_PALETTE);
    GdiObject *palette = object(handle, OBJ_PALETTE);
    int count = rd16(ARG(0) + 2);
    palette->palette.count = count < 256 ? count : 256;
    for (int i = 0; i < palette->palette.count; i++)
        palette->palette.entries[i] = rd32(ARG(0) + 4 + 4 * (uint32_t)i);
    return handle;
}
// A 6x6x6 color cube with grays: the colors a halftone palette spreads over
SHIM(gdi32_CreateHalftonePalette, 1) {
    uint32_t handle = new_object(OBJ_PALETTE);
    GdiObject *palette = object(handle, OBJ_PALETTE);
    int count = 0;
    for (int red = 0; red < 6; red++)
        for (int green = 0; green < 6; green++)
            for (int blue = 0; blue < 6; blue++)
                palette->palette.entries[count++] = (uint32_t)(red * 51) | ((uint32_t)(green * 51) << 8) |
                                                    ((uint32_t)(blue * 51) << 16);
    while (count < 256) {
        uint32_t gray = (uint32_t)((count - 216) * 255 / 39);
        palette->palette.entries[count++] = gray | (gray << 8) | (gray << 16);
    }
    palette->palette.count = 256;
    return handle;
}
SHIM(gdi32_SelectPalette, 3) {
    DeviceContext *dc = dc_of(ARG(0));
    if (!dc)
        return 0;
    uint32_t previous = dc->palette;
    dc->palette = ARG(1);
    return previous;
}
SHIM(gdi32_RealizePalette, 1) {
    return 0;
}
// (palette, start, count, entries): how many were copied
SHIM(gdi32_GetPaletteEntries, 4) {
    GdiObject *palette = object(ARG(0), OBJ_PALETTE);
    if (!palette)
        return 0;
    if (!ARG(3))
        return (uint32_t)palette->palette.count;
    uint32_t copied = 0;
    for (uint32_t i = ARG(1); (int)i < palette->palette.count && copied < ARG(2); i++, copied++)
        wr32(ARG(3) + 4 * copied, palette->palette.entries[i]);
    return copied;
}
// A true-color display has no system palette: none is copied
SHIM(gdi32_GetSystemPaletteEntries, 4) {
    return 0;
}
SHIM(gdi32_GetNearestPaletteIndex, 2) {
    GdiObject *palette = object(ARG(0), OBJ_PALETTE);
    if (!palette || !palette->palette.count)
        return 0;
    Bitmap lookup = { .color_count = palette->palette.count };
    for (int i = 0; i < palette->palette.count; i++)
        lookup.colors[i] = colorref_to_rgb(palette->palette.entries[i]);
    return (uint32_t)nearest_color_index(&lookup, colorref_to_rgb(ARG(1)));
}

// ---------------- GetObject ----------------
// BITMAP (24 bytes): type, width, height, width bytes, planes, bits per pixel, bits; DIBSECTION adds the header
static uint32_t get_bitmap_object(Bitmap *bitmap, uint32_t size, uint32_t out) {
    if (!out)
        return 24;
    if (size < 24)
        return 0;
    wr32(out, 0);
    wr32(out + 4, (uint32_t)bitmap->width);
    wr32(out + 8, (uint32_t)bitmap->height);
    wr32(out + 12, bitmap->stride);
    wr16(out + 16, 1);
    wr16(out + 18, (uint16_t)bitmap->bits_per_pixel);
    wr32(out + 20, bitmap->owns_bits ? bitmap->bits : 0);
    if (size < 84)
        return 24;
    uint32_t header = out + 24;   // DIBSECTION: BITMAPINFOHEADER, masks, section, offset
    memset(G2H(header), 0, 60);
    wr32(header, 40);
    wr32(header + 4, (uint32_t)bitmap->width);
    wr32(header + 8, (uint32_t)(bitmap->top_down ? -bitmap->height : bitmap->height));
    wr16(header + 12, 1);
    wr16(header + 14, (uint16_t)bitmap->bits_per_pixel);
    wr32(header + 20, bitmap->stride * (uint32_t)bitmap->height);
    wr32(header + 40, bitmap->masks[0]);
    wr32(header + 44, bitmap->masks[1]);
    wr32(header + 48, bitmap->masks[2]);
    return 84;
}
static void write_logfont(const Font *font, uint32_t out, int wide) {
    memset(G2H(out), 0, wide ? LOGFONT_SIZE_W : LOGFONT_SIZE_A);
    wr32(out, (uint32_t)font->height);
    wr32(out + 4, (uint32_t)font->width);
    wr32(out + 16, (uint32_t)font->weight);
    wr8(out + 20, font->italic);
    if (wide)
        utf8_to_w(font->face, (uint16_t *)G2H(out + 28), 32);
    else
        snprintf((char *)G2H(out + 28), 32, "%s", font->face);
}
static uint32_t get_object(uint32_t handle, uint32_t size, uint32_t out, int wide) {
    switch (handle_type(handle)) {
    case OBJ_BITMAP:
        return get_bitmap_object(bitmap_of(handle), size, out);
    case OBJ_FONT: {
        uint32_t needed = wide ? LOGFONT_SIZE_W : LOGFONT_SIZE_A;
        if (out && size >= needed) {
            Font font = font_of(handle);
            write_logfont(&font, out, wide);
        }
        return needed;
    }
    case OBJ_BRUSH: {   // LOGBRUSH: style, color, hatch
        if (out && size >= 12) {
            int64_t color = brush_color(handle);
            wr32(out, color < 0 ? 1 : 0);   // BS_NULL or BS_SOLID
            wr32(out + 4, color < 0 ? 0 : (uint32_t)color);
            wr32(out + 8, 0);
        }
        return 12;
    }
    case OBJ_PEN: {   // LOGPEN: style, width POINT, color
        if (out && size >= 16) {
            int64_t color = pen_color(handle);
            wr32(out, color < 0 ? PS_NULL : 0);
            wr32(out + 4, 1);
            wr32(out + 8, 0);
            wr32(out + 12, color < 0 ? 0 : (uint32_t)color);
        }
        return 16;
    }
    case OBJ_PALETTE: {
        GdiObject *palette = object(handle, OBJ_PALETTE);
        if (out && size >= 2)
            wr16(out, (uint16_t)(palette ? palette->palette.count : 0));
        return 2;
    }
    default:
        return 0;
    }
}
SHIM(gdi32_GetObjectA, 3) {
    return get_object(ARG(0), ARG(1), ARG(2), 0);
}
SHIM(gdi32_GetObjectW, 3) {
    return get_object(ARG(0), ARG(1), ARG(2), 1);
}

// ---------------- fonts and text ----------------
static uint32_t create_font(uint32_t logfont, int wide) {
    uint32_t handle = new_object(OBJ_FONT);
    GdiObject *found = object(handle, OBJ_FONT);
    Font *font = &found->font;
    font->height = (int32_t)rd32(logfont);
    font->width = (int32_t)rd32(logfont + 4);
    font->weight = (int32_t)rd32(logfont + 16);
    font->italic = rd8(logfont + 20);
    if (wide)
        w_to_utf8((const uint16_t *)G2H(logfont + 28), font->face, sizeof font->face);
    else
        snprintf(font->face, sizeof font->face, "%.32s", (const char *)G2H(logfont + 28));
    return handle;
}
SHIM(gdi32_CreateFontIndirectA, 1) {
    return create_font(ARG(0), 0);
}
SHIM(gdi32_CreateFontIndirectW, 1) {
    return create_font(ARG(0), 1);
}

// Metrics of the DC's font: a character height from lfHeight, an average width half of it
typedef struct {
    int height, ascent, descent, average_width, max_width;
} FontMetrics;
static FontMetrics font_metrics(uint32_t hdc) {
    DeviceContext *dc = dc_of(hdc);
    Font font = font_of(dc ? dc->font : 0);
    int height = font.height < 0 ? -font.height : font.height;
    if (!height)
        height = 16;
    FontMetrics metrics;
    metrics.height = height;
    metrics.ascent = height * 4 / 5;
    metrics.descent = height - metrics.ascent;
    metrics.average_width = font.width ? abs(font.width) : (height + 1) / 2;
    metrics.max_width = metrics.average_width * 2;
    return metrics;
}
// TEXTMETRIC: the A and W forms differ in the four character fields (bytes or WCHARs)
static void write_text_metrics(uint32_t hdc, uint32_t out, int wide) {
    FontMetrics metrics = font_metrics(hdc);
    DeviceContext *dc = dc_of(hdc);
    Font font = font_of(dc ? dc->font : 0);
    memset(G2H(out), 0, wide ? 60 : 56);
    wr32(out, (uint32_t)metrics.height);
    wr32(out + 4, (uint32_t)metrics.ascent);
    wr32(out + 8, (uint32_t)metrics.descent);
    wr32(out + 20, (uint32_t)metrics.average_width);
    wr32(out + 24, (uint32_t)metrics.max_width);
    wr32(out + 28, (uint32_t)font.weight);
    wr32(out + 36, 96);   // digitized aspect x
    wr32(out + 40, 96);
    uint32_t characters = out + 44;
    if (wide) {
        wr16(characters, 0x20);   // first, last, default, break character
        wr16(characters + 2, 0xFFFC);
        wr16(characters + 4, 0x1F);
        wr16(characters + 6, 0x20);
        wr8(characters + 8, font.italic);
        wr8(characters + 11, 0x06);   // pitch and family: TMPF_VECTOR | TMPF_TRUETYPE
    } else {
        wr8(characters, 0x20);
        wr8(characters + 1, 0xFF);
        wr8(characters + 2, 0x1F);
        wr8(characters + 3, 0x20);
        wr8(characters + 4, font.italic);
        wr8(characters + 7, 0x06);
    }
}
SHIM(gdi32_GetTextMetricsA, 2) {
    write_text_metrics(ARG(0), ARG(1), 0);
    return 1;
}
SHIM(gdi32_GetTextMetricsW, 2) {
    write_text_metrics(ARG(0), ARG(1), 1);
    return 1;
}
// The size of a run of characters
void rt_gdi_text_extent(uint32_t hdc, int count, int *width, int *height) {
    FontMetrics metrics = font_metrics(hdc);
    *width = count * metrics.average_width;
    *height = metrics.height;
}
// (dc, string, count, SIZE)
SHIM(gdi32_GetTextExtentPointW, 4) {
    int width;
    int height;
    rt_gdi_text_extent(ARG(0), (int)ARG(2), &width, &height);
    wr32(ARG(3), (uint32_t)width);
    wr32(ARG(3) + 4, (uint32_t)height);
    return 1;
}
// (dc, first, last, widths)
SHIM(gdi32_GetCharWidthW, 4) {
    FontMetrics metrics = font_metrics(ARG(0));
    for (uint32_t character = ARG(1); character <= ARG(2); character++)
        wr32(ARG(3) + 4 * (character - ARG(1)), (uint32_t)metrics.average_width);
    return 1;
}
// GCP_RESULTS: size, out string, order, dx, caret positions, classes, glyphs, glyph count, max fit
static uint32_t character_placement(uint32_t hdc, int count, uint32_t results) {
    FontMetrics metrics = font_metrics(hdc);
    if (results) {
        uint32_t dx = rd32(results + 12);
        uint32_t caret = rd32(results + 16);
        for (int i = 0; i < count; i++) {
            if (dx)
                wr32(dx + 4 * (uint32_t)i, (uint32_t)metrics.average_width);
            if (caret)
                wr32(caret + 4 * (uint32_t)i, (uint32_t)(i * metrics.average_width));
        }
        wr32(results + 28, (uint32_t)count);
        wr32(results + 32, (uint32_t)count);
    }
    return ((uint32_t)metrics.height << 16) | (uint32_t)(count * metrics.average_width);
}
SHIM(gdi32_GetCharacterPlacementA, 6) {
    return character_placement(ARG(0), (int)ARG(2), ARG(4));
}
SHIM(gdi32_GetCharacterPlacementW, 6) {
    return character_placement(ARG(0), (int)ARG(2), ARG(4));
}
SHIM(gdi32_GetFontLanguageInfo, 1) {
    return 0;
}
#define GDI_ERROR 0xFFFFFFFFu
// Glyph outlines aren't available (no font rasterizer yet)
SHIM(gdi32_GetGlyphOutlineA, 7) {
    return GDI_ERROR;
}
// Text output keeps the DC's state as Windows does; the glyphs themselves aren't drawn yet
SHIM(gdi32_TextOutW, 5) {
    return 1;
}
SHIM(gdi32_ExtTextOutA, 8) {
    return 1;
}
SHIM(gdi32_ExtTextOutW, 8) {
    return 1;
}

// ---------------- user32's drawing ----------------
// a RECT in guest memory
static void read_guest_rect(uint32_t rect, int *left, int *top, int *right, int *bottom) {
    *left = (int32_t)rd32(rect);
    *top = (int32_t)rd32(rect + 4);
    *right = (int32_t)rd32(rect + 8);
    *bottom = (int32_t)rd32(rect + 12);
}
static void write_guest_rect(uint32_t rect, int left, int top, int right, int bottom) {
    wr32(rect, (uint32_t)left);
    wr32(rect + 4, (uint32_t)top);
    wr32(rect + 8, (uint32_t)right);
    wr32(rect + 12, (uint32_t)bottom);
}
SHIM(user32_GetDC, 1) {
    return rt_gdi_window_dc(ARG(0));
}
SHIM(user32_ReleaseDC, 2) {
    return (uint32_t)rt_gdi_release_dc(ARG(1));
}
SHIM(user32_GetWindowDC, 1) {
    return rt_gdi_window_dc(ARG(0));
}
SHIM(user32_FillRect, 3) {
    rt_gdi_fill_rect(ARG(0), ARG(1), ARG(2));
    return 1;
}
SHIM(user32_InvertRect, 2) {
    return 1;
}
// DrawText: the text's height; with DT_CALCRECT the rectangle is resized to fit the text (one line)
#define DT_CALCRECT 0x400
static uint32_t draw_text(uint32_t dc, int count, uint32_t rect, uint32_t format) {
    int width;
    int height;
    rt_gdi_text_extent(dc, count, &width, &height);
    if (format & DT_CALCRECT) {
        int left, top, right, bottom;
        read_guest_rect(rect, &left, &top, &right, &bottom);
        write_guest_rect(rect, left, top, left + width, top + height);
    }
    return (uint32_t)height;
}
// the length of a string argument: -1 means up to the terminator
static int text_length(uint32_t text, int32_t length, int wide) {
    if (length >= 0)
        return length;
    if (wide)
        return (int)w_len(G2H(text));
    return (int)strlen(G2H(text));
}
SHIM(user32_DrawTextA, 5) {
    return draw_text(ARG(0), text_length(ARG(1), (int32_t)ARG(2), 0), ARG(3), ARG(4));
}
SHIM(user32_DrawTextW, 5) {
    return draw_text(ARG(0), text_length(ARG(1), (int32_t)ARG(2), 1), ARG(3), ARG(4));
}
SHIM(user32_DrawTextExA, 6) {
    return draw_text(ARG(0), text_length(ARG(1), (int32_t)ARG(2), 0), ARG(3), ARG(4));
}
SHIM(user32_DrawTextExW, 6) {
    return draw_text(ARG(0), text_length(ARG(1), (int32_t)ARG(2), 1), ARG(3), ARG(4));
}
// (dc, text, count, tab count, tab stops): height << 16 | width
SHIM(user32_GetTabbedTextExtentW, 5) {
    int width;
    int height;
    rt_gdi_text_extent(ARG(0), (int)ARG(2), &width, &height);
    return ((uint32_t)height << 16) | ((uint32_t)width & 0xFFFF);
}
