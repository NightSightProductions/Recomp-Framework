// user32 for 32-bit guests: windows exist as records (class, WndProc, rect, props) and messages flow through a
// per-process queue, so the game's window setup and message pump run. A top-level window also gets a Cocoa window
// (cocoa32.m), whose layer the renderer draws into for the HWND the game passes to CreateDevice.
#include "rt32.h"
#include <strings.h>

typedef struct {
    char name[64];
    uint32_t wndproc, style, icon, cursor;
} WClass;
void *rt_cocoa_create_window(uint32_t hwnd, const char *title, int w, int h);
void rt_cocoa_set_size(uint32_t hwnd, int w, int h);
void rt_cocoa_screen_size(int *w, int *h);
extern uint8_t rt_keys[256];
extern int rt_mouse_x, rt_mouse_y;
typedef struct {
    int used;
    void *layer;
    uint32_t wndproc, style, exstyle;
    int x, y, w, h;
    int visible;
    char title[128];
    struct {
        char key[32];
        uint32_t value;
    } props[16];
    uint32_t userdata;
} Wnd;
static WClass classes[64];
static int nclasses;
static Wnd wnds[64];
#define HWND_OF(i) (0x00010000u + 0x10u * (uint32_t)(i))
static Wnd *wget(uint32_t hwnd) {
    uint32_t i = (hwnd - 0x10000u) / 0x10;
    return (hwnd >= 0x10000u && i < 64 && wnds[i].used) ? &wnds[i] : NULL;
}
void *rt_window_layer(uint32_t hwnd) {
    Wnd *window = wget(hwnd);
    return window ? window->layer : NULL;
}
void rt_window_size(uint32_t hwnd, int *client_width, int *client_height) {
    Wnd *window = wget(hwnd);
    *client_width = window ? window->w : 0;
    *client_height = window ? window->h : 0;
}
int rt_screen_w = 1920;
int rt_screen_h = 1080;

typedef struct {
    uint32_t hwnd, msg, wp, lp;
} Msg;
static Msg queue[256];
static int queue_head;
static int queue_tail;
static pthread_mutex_t queue_mutex = PTHREAD_MUTEX_INITIALIZER;
void rt_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    pthread_mutex_lock(&queue_mutex);
    if ((queue_tail + 1) % 256 != queue_head) {
        queue[queue_tail] = (Msg){ hwnd, msg, wp, lp };
        queue_tail = (queue_tail + 1) % 256;
    }
    pthread_mutex_unlock(&queue_mutex);
}
static int trace_msg = -1;
static uint32_t send(CPU *c, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    Wnd *window = wget(hwnd);
    // RT_TRACE_MSG=1: log every window message sent
    if (trace_msg < 0)
        trace_msg = getenv("RT_TRACE_MSG") != NULL;
    if (trace_msg)
        rt_log("[user32] message 0x%04x wp=0x%x lp=0x%x -> hwnd 0x%x%s", msg, wp, lp, hwnd,
               window && window->wndproc ? "" : " (no window)");
    if (!window || !window->wndproc)
        return 0;
    uint32_t args[4] = { hwnd, msg, wp, lp };
    return guest_call(c, window->wndproc, 4, args);
}

// WNDCLASSEX (32-bit): cbSize +0, style +4, lpfnWndProc +8, ..., lpszClassName +40
#define WNDCLASSEX_STYLE 4
#define WNDCLASSEX_PROC 8
#define WNDCLASSEX_CLASS_NAME 40
static uint32_t register_class(CPU *c, uint32_t wndclass, int wide) {
    if (nclasses >= 64)
        return 0;
    WClass *window_class = &classes[nclasses];
    window_class->style = rd32(wndclass + WNDCLASSEX_STYLE);
    window_class->wndproc = rd32(wndclass + WNDCLASSEX_PROC);
    uint32_t class_name = rd32(wndclass + WNDCLASSEX_CLASS_NAME);
    if (class_name < 0x10000)
        snprintf(window_class->name, sizeof window_class->name, "#%u", class_name);
    else if (wide)
        w_to_utf8(G2H(class_name), window_class->name, sizeof window_class->name);
    else
        snprintf(window_class->name, sizeof window_class->name, "%s", (char *)G2H(class_name));
    if (rt_verbose)
        rt_log("[user32] RegisterClass %s wndproc=0x%x", window_class->name, window_class->wndproc);
    return 0xC000u + (uint32_t)nclasses++;
}
SHIM(user32_RegisterClassExA, 1) {
    return register_class(c, ARG(0), 0);
}
SHIM(user32_RegisterClassExW, 1) {
    return register_class(c, ARG(0), 1);
}

#define CW_USEDEFAULT 0x80000000u
#define WS_CHILD 0x40000000u
#define WM_CREATE 0x0001
#define WM_NCCREATE 0x0081
// CREATESTRUCT (32-bit)
#define CREATESTRUCT_PARAMS 0
#define CREATESTRUCT_INSTANCE 4
#define CREATESTRUCT_MENU 8
#define CREATESTRUCT_PARENT 12
#define CREATESTRUCT_CY 16
#define CREATESTRUCT_CX 20
#define CREATESTRUCT_Y 24
#define CREATESTRUCT_X 28
#define CREATESTRUCT_STYLE 32
#define CREATESTRUCT_NAME 36
#define CREATESTRUCT_CLASS 40
#define CREATESTRUCT_EX_STYLE 44
#define CREATESTRUCT_SIZE 48
static uint32_t create_window(CPU *c, int wide) {
    uint32_t ex_style = ARG(0);
    uint32_t class_arg = ARG(1);   // a class name, or an atom from RegisterClassEx
    uint32_t title = ARG(2);
    uint32_t style = ARG(3);
    char class_name[64] = "";
    char title_text[128] = "";
    if (class_arg < 0x10000)
        snprintf(class_name, sizeof class_name, "#%u", class_arg);
    else if (wide)
        w_to_utf8(G2H(class_arg), class_name, sizeof class_name);
    else
        snprintf(class_name, sizeof class_name, "%s", (char *)G2H(class_arg));
    if (title) {
        if (wide)
            w_to_utf8(G2H(title), title_text, sizeof title_text);
        else
            snprintf(title_text, sizeof title_text, "%s", (char *)G2H(title));
    }
    WClass *window_class = NULL;
    for (int i = 0; i < nclasses; i++)
        if (!strcasecmp(classes[i].name, class_name) ||
            (class_arg >= 0xC000u && class_arg < 0xC040u && (uint32_t)i == class_arg - 0xC000u))
            window_class = &classes[i];
    int i = 1;
    while (i < 64 && wnds[i].used)
        i++;
    if (i == 64)
        return 0;
    Wnd *window = &wnds[i];
    memset(window, 0, sizeof *window);
    window->used = 1;
    window->exstyle = ex_style;
    window->style = style;
    window->wndproc = window_class ? window_class->wndproc : 0;
    window->x = (int32_t)ARG(4);
    window->y = (int32_t)ARG(5);
    window->w = (int32_t)ARG(6);
    window->h = (int32_t)ARG(7);
    if (window->w <= 0 || (uint32_t)window->w == CW_USEDEFAULT)
        window->w = 1280;
    if (window->h <= 0 || (uint32_t)window->h == CW_USEDEFAULT)
        window->h = 720;
    snprintf(window->title, sizeof window->title, "%s", title_text);
    uint32_t hwnd = HWND_OF(i);
    rt_log("[user32] CreateWindow \"%s\" class %s %dx%d -> 0x%x", title_text, class_name, window->w, window->h, hwnd);
    if (!(style & WS_CHILD)) {   // top-level
        extern uint64_t rt_last_surface_hwnd;
        window->layer = rt_cocoa_create_window(hwnd, title_text, window->w, window->h);
        rt_last_surface_hwnd = hwnd;
    }
    uint32_t create_struct = gcalloc(1, CREATESTRUCT_SIZE);
    wr32(create_struct + CREATESTRUCT_PARAMS, ARG(11));
    wr32(create_struct + CREATESTRUCT_INSTANCE, ARG(9));
    wr32(create_struct + CREATESTRUCT_MENU, ARG(10));
    wr32(create_struct + CREATESTRUCT_PARENT, ARG(8));
    wr32(create_struct + CREATESTRUCT_CY, (uint32_t)window->h);
    wr32(create_struct + CREATESTRUCT_CX, (uint32_t)window->w);
    wr32(create_struct + CREATESTRUCT_Y, (uint32_t)window->y);
    wr32(create_struct + CREATESTRUCT_X, (uint32_t)window->x);
    wr32(create_struct + CREATESTRUCT_STYLE, style);
    wr32(create_struct + CREATESTRUCT_NAME, title);
    wr32(create_struct + CREATESTRUCT_CLASS, class_arg);
    wr32(create_struct + CREATESTRUCT_EX_STYLE, ex_style);
    send(c, hwnd, WM_NCCREATE, 0, create_struct);
    send(c, hwnd, WM_CREATE, 0, create_struct);
    gfree(create_struct);
    return hwnd;
}
SHIM(user32_CreateWindowExA, 12) {
    return create_window(c, 0);
}
SHIM(user32_CreateWindowExW, 12) {
    return create_window(c, 1);
}
SHIM(user32_DestroyWindow, 1) {
    rt_log("[user32] DestroyWindow(0x%x) from 0x%x", ARG(0), rd32(c->esp));
    Wnd *window = wget(ARG(0));
    if (window) {
        send(c, ARG(0), 0x0002, 0, 0);
        window->used = 0;
    }
    return 1;
}
SHIM(user32_ShowWindow, 2) {
    Wnd *window = wget(ARG(0));
    int was = window && window->visible;
    if (window)
        window->visible = ARG(1) != 0;
    return (uint32_t)was;
}
SHIM(user32_UpdateWindow, 1) {
    return 1;
}
SHIM(user32_DefWindowProcA, 4) {
    return ARG(1) == 0x0081 ? 1 : 0;
}
SHIM(user32_DefWindowProcW, 4) {
    return ARG(1) == 0x0081 ? 1 : 0;
}
SHIM(user32_SetWindowLongA, 3) {
    Wnd *window = wget(ARG(0));
    if (!window)
        return 0;
    int32_t i = (int32_t)ARG(1);
    uint32_t value = ARG(2);
    uint32_t old = 0;
    if (i == -4) {
        old = window->wndproc;
        window->wndproc = value;
    } else if (i == -16) {
        old = window->style;
        window->style = value;
    } else if (i == -20) {
        old = window->exstyle;
        window->exstyle = value;
    } else if (i == -21) {
        old = window->userdata;
        window->userdata = value;
    }
    return old;
}
SHIM(user32_SetPropA, 3) {
    Wnd *window = wget(ARG(0));
    if (!window)
        return 0;
    char key[32];
    if (ARG(1) < 0x10000)
        snprintf(key, sizeof key, "#%u", ARG(1));
    else
        snprintf(key, sizeof key, "%s", STR(1));
    for (int i = 0; i < 16; i++)
        if (!strcmp(window->props[i].key, key) || !window->props[i].key[0]) {
            snprintf(window->props[i].key, 32, "%s", key);
            window->props[i].value = ARG(2);
            return 1;
        }
    return 0;
}
SHIM(user32_GetPropA, 2) {
    Wnd *window = wget(ARG(0));
    if (!window)
        return 0;
    char key[32];
    if (ARG(1) < 0x10000)
        snprintf(key, sizeof key, "#%u", ARG(1));
    else
        snprintf(key, sizeof key, "%s", STR(1));
    for (int i = 0; i < 16; i++)
        if (!strcmp(window->props[i].key, key))
            return window->props[i].value;
    return 0;
}
SHIM(user32_RemovePropA, 2) {
    Wnd *window = wget(ARG(0));
    if (!window)
        return 0;
    char key[32];
    if (ARG(1) < 0x10000)
        snprintf(key, sizeof key, "#%u", ARG(1));
    else
        snprintf(key, sizeof key, "%s", STR(1));
    for (int i = 0; i < 16; i++)
        if (!strcmp(window->props[i].key, key)) {
            uint32_t value = window->props[i].value;
            window->props[i].key[0] = 0;
            return value;
        }
    return 0;
}
#define RECT_LEFT 0
#define RECT_TOP 4
#define RECT_RIGHT 8
#define RECT_BOTTOM 12
#define POINT_X 0
#define POINT_Y 4
static void wr_rect(uint32_t rect, int left, int top, int right, int bottom) {
    wr32(rect + RECT_LEFT, (uint32_t)left);
    wr32(rect + RECT_TOP, (uint32_t)top);
    wr32(rect + RECT_RIGHT, (uint32_t)right);
    wr32(rect + RECT_BOTTOM, (uint32_t)bottom);
}
SHIM(user32_GetWindowRect, 2) {
    Wnd *window = wget(ARG(0));
    if (!window)
        return 0;
    wr_rect(ARG(1), window->x, window->y, window->x + window->w, window->y + window->h);
    return 1;
}
SHIM(user32_GetClientRect, 2) {
    Wnd *window = wget(ARG(0));
    if (!window)
        return 0;
    wr_rect(ARG(1), 0, 0, window->w, window->h);
    return 1;
}
SHIM(user32_AdjustWindowRect, 3) {
    return 1;
}
SHIM(user32_SetWindowPos, 7) {
    Wnd *window = wget(ARG(0));
    if (!window)
        return 0;
    uint32_t flags = ARG(6);
    if (!(flags & 2)) {
        window->x = (int32_t)ARG(2);
        window->y = (int32_t)ARG(3);
    }
    if (!(flags & 1)) {
        window->w = (int32_t)ARG(4);
        window->h = (int32_t)ARG(5);
        if (window->layer)
            rt_cocoa_set_size(ARG(0), window->w, window->h);
    }
    return 1;
}
SHIM(user32_GetSystemMetrics, 1) {
    static int once;
    if (!once++)
        rt_cocoa_screen_size(&rt_screen_w, &rt_screen_h);
    switch (ARG(0)) {
    case 0:
    case 16:
    case 78:
        return (uint32_t)rt_screen_w;
    case 1:
    case 17:
    case 79:
        return (uint32_t)rt_screen_h;
    default:
        return 0;
    }
}
SHIM(user32_SystemParametersInfoA, 4) {
    if (ARG(0) == 0x30 && ARG(2)) {   // SPI_GETWORKAREA
        wr_rect(ARG(2), 0, 0, rt_screen_w, rt_screen_h);
        return 1;
    }
    return 1;
}
// MSG (32-bit): hwnd +0, message +4, wParam +8, lParam +12, time +16, pt +20
#define MSG_HWND 0
#define MSG_MESSAGE 4
#define MSG_WPARAM 8
#define MSG_LPARAM 12
#define MSG_TIME 16
#define MSG_PT_X 20
#define MSG_PT_Y 24
#define PM_REMOVE 1
SHIM(user32_PeekMessageA, 5) {
    uint32_t msg_addr = ARG(0);
    uint32_t remove = ARG(4) & PM_REMOVE;
    pthread_mutex_lock(&queue_mutex);
    if (queue_head == queue_tail) {
        pthread_mutex_unlock(&queue_mutex);
        return 0;
    }
    Msg message = queue[queue_head];
    if (remove)
        queue_head = (queue_head + 1) % 256;
    pthread_mutex_unlock(&queue_mutex);
    wr32(msg_addr + MSG_HWND, message.hwnd);
    wr32(msg_addr + MSG_MESSAGE, message.msg);
    wr32(msg_addr + MSG_WPARAM, message.wp);
    wr32(msg_addr + MSG_LPARAM, message.lp);
    wr32(msg_addr + MSG_TIME, 0);
    wr32(msg_addr + MSG_PT_X, 0);
    wr32(msg_addr + MSG_PT_Y, 0);
    return 1;
}
SHIM(user32_TranslateMessage, 1) {
    return 0;
}
SHIM(user32_DispatchMessageW, 1) {
    uint32_t msg_addr = ARG(0);
    return send(c, rd32(msg_addr + MSG_HWND), rd32(msg_addr + MSG_MESSAGE), rd32(msg_addr + MSG_WPARAM),
                rd32(msg_addr + MSG_LPARAM));
}
SHIM(user32_SendMessageA, 4) {
    if (trace_msg > 0)
        rt_log("[user32] SendMessageA(0x%x) from 0x%x", ARG(1), rd32(c->esp));
    return send(c, ARG(0), ARG(1), ARG(2), ARG(3));
}
SHIM(user32_SendMessageW, 4) {
    if (trace_msg > 0)
        rt_log("[user32] SendMessageW(0x%x) from 0x%x", ARG(1), rd32(c->esp));
    return send(c, ARG(0), ARG(1), ARG(2), ARG(3));
}
volatile int rt_quitting;   // the game asked to quit (rt32.c: lenient about its teardown)
SHIM(user32_PostQuitMessage, 1) {
    rt_quitting = 1;
    rt_log("[user32] PostQuitMessage(%d) from 0x%x", (int)ARG(0), rd32(c->esp));
    rt_post_message(0, 0x0012, ARG(0), 0);
    return 0;
}
SHIM(user32_GetForegroundWindow, 0) {
    for (int i = 1; i < 64; i++)
        if (wnds[i].used)
            return HWND_OF(i);
    return 0;
}
SHIM(user32_FindWindowW, 2) {
    return 0;
}
SHIM(user32_IsIconic, 1) {
    return 0;
}
SHIM(user32_GetWindowThreadProcessId, 2) {
    if (ARG(1))
        wr32(ARG(1), 0x10);
    return 0x100;
}
SHIM(user32_LoadIconA, 2) {
    return 0x20001;
}
SHIM(user32_LoadIconW, 2) {
    return 0x20001;
}
SHIM(user32_LoadCursorA, 2) {
    return 0x20002;
}
SHIM(user32_LoadAcceleratorsA, 2) {
    return 0x20003;
}
SHIM(user32_SetCursor, 1) {   // returns the previous cursor; NULL hides it
    void rt_cocoa_set_cursor_null(int null);
    static uint32_t current_cursor = 0x10001;
    uint32_t prev = current_cursor;
    current_cursor = ARG(0);
    static int logged;
    if (logged < 2 && (current_cursor == 0) != (prev == 0)) {
        logged++;
        rt_log("[user32] SetCursor(%s)", current_cursor ? "cursor" : "NULL: hidden");
    }
    rt_cocoa_set_cursor_null(current_cursor == 0);
    return prev;
}
int rt_cocoa_show_cursor(int show);
SHIM(user32_ShowCursor, 1) {
    return (uint32_t)rt_cocoa_show_cursor(ARG(0) != 0);
}
SHIM(user32_ClipCursor, 1) {
    return 1;
}
SHIM(user32_GetCursorPos, 1) {
    wr32(ARG(0) + POINT_X, (uint32_t)rt_mouse_x);
    wr32(ARG(0) + POINT_Y, (uint32_t)rt_mouse_y);
    return 1;
}
SHIM(user32_ScreenToClient, 2) {
    return 1;
}
SHIM(user32_ClientToScreen, 2) {
    return 1;
}
SHIM(user32_GetAsyncKeyState, 1) {
    return rt_keys[ARG(0) & 0xFF] ? 0x8000u : 0;
}
SHIM(user32_RegisterHotKey, 4) {
    return 1;
}
SHIM(user32_UnregisterHotKey, 2) {
    return 1;
}
SHIM(user32_GetSystemMenu, 2) {
    return 0x30001;
}
SHIM(user32_DeleteMenu, 3) {
    return 1;
}
SHIM(user32_EnableMenuItem, 3) {
    return 0;
}
SHIM(user32_BeginPaint, 2) {
    memset(G2H(ARG(1)), 0, 64);
    return 0x40001;
}
SHIM(user32_EndPaint, 2) {
    return 1;
}
SHIM(user32_MessageBoxA, 4) {
    rt_log("[user32] MessageBox \"%s\": %s", STR(2) ? STR(2) : "", STR(1) ? STR(1) : "");
    return 1;
}
SHIM(user32_EmptyClipboard, 0) {
    return 1;
}
SHIM(user32_SetClipboardData, 2) {
    return ARG(1);
}
SHIM(user32_CloseClipboard, 0) {
    return 1;
}
