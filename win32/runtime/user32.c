// user32 for 32-bit guests: windows exist as records (class, WndProc, rect, props) and messages flow through a
// per-process queue, so the game's window setup and message pump run. A top-level window also gets a Cocoa window
// (cocoa32.m), whose layer the renderer draws into for the HWND the game passes to CreateDevice.
#include "rt32.h"
#include <strings.h>
#include <unistd.h>

typedef struct {
    char name[64];
    uint32_t wndproc, style, icon, cursor;
    int window_extra_bytes;   // cbWndExtra: GetWindowLong/SetWindowLong with an index >= 0
    uint32_t instance, background;
} WClass;
void *rt_cocoa_create_window(uint32_t hwnd, const char *title, int w, int h, int shown);
void rt_cocoa_set_size(uint32_t hwnd, int w, int h);
void rt_cocoa_screen_size(int *w, int *h);
extern uint8_t rt_keys[256];
extern int rt_mouse_x, rt_mouse_y;
typedef struct {
    int used;
    void *layer;
    uint32_t wndproc, style, exstyle;
    uint32_t parent;   // the hwnd CreateWindow was given (a WS_CHILD window's parent)
    int x, y, w, h;
    int visible;
    char title[128];
    struct {
        char key[32];
        uint32_t value;
    } props[16];
    uint32_t userdata;
    pthread_t owner;   // the thread that created it (RT_F_THREAD_MSGQ)
    uint32_t id;   // a child's control ID (CreateWindowEx's menu argument)
    uint32_t instance;
    uint32_t menu;
    char class_name[64];
    uint8_t extra[256];   // the class's window extra bytes
    int extra_bytes;
} Wnd;
static WClass classes[64];
static int nclasses;
static Wnd wnds[64];
#define HWND_OF(i) (0x00010000u + 0x10u * (uint32_t)(i))
static Wnd *wget(uint32_t hwnd) {
    uint32_t i = (hwnd - 0x10000u) / 0x10;
    return (hwnd >= 0x10000u && i < 64 && wnds[i].used) ? &wnds[i] : NULL;
}
// A child window (WS_CHILD) has no Mac window of its own: its pixels are in its top-level ancestor's client area, as
// on Windows, so it presents through that window's layer. Fallout: New Vegas in windowed mode creates its Direct3D
// device on a child of its main window; with no layer for the child, every frame was dropped (a black window).
void *rt_window_layer(uint32_t hwnd) {
    Wnd *window = wget(hwnd);
    for (int depth = 0; window && !window->layer && (window->style & 0x40000000u) && depth < 64; depth++)   // WS_CHILD
        window = wget(window->parent);
    return window ? window->layer : NULL;
}
void rt_window_size(uint32_t hwnd, int *client_width, int *client_height) {
    Wnd *window = wget(hwnd);
    *client_width = window ? window->w : 0;
    *client_height = window ? window->h : 0;
}
int rt_screen_w = 1920;
int rt_screen_h = 1080;

// One queue, but a message belongs to the thread that created its window (as on Windows: a game's splash-screen
// thread and its main thread each pump their own messages); a message with no window goes to `to`, or to any
// thread when that is NULL.
typedef struct {
    uint32_t hwnd, msg, wp, lp;
    pthread_t to;
} Msg;
static Msg queue[256];
static int queue_count;
static pthread_mutex_t queue_mutex = PTHREAD_MUTEX_INITIALIZER;
static void post_to(pthread_t to, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    Wnd *window = wget(hwnd);
    if (!(rt_game.features & RT_F_THREAD_MSGQ))
        to = NULL;   // off: one queue, any thread takes any message
    else if (window)
        to = window->owner;
    pthread_mutex_lock(&queue_mutex);
    if (queue_count < 256)
        queue[queue_count++] = (Msg){ hwnd, msg, wp, lp, to };
    pthread_mutex_unlock(&queue_mutex);
}
void rt_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    post_to(NULL, hwnd, msg, wp, lp);
}
// RT_TRACE_MOUSE=1: log the mouse messages the game takes (the first 30 moves, every button and wheel message)
static void trace_mouse_message(const Msg *message) {
    static int trace = -1;
    if (trace < 0)
        trace = getenv("RT_TRACE_MOUSE") != NULL;
    if (!trace || message->msg < 0x0200 || message->msg > 0x020A)   // WM_MOUSEFIRST .. WM_MOUSEWHEEL
        return;
    static int logged;
    if (logged++ < 30 || message->msg != 0x0200)
        rt_log("[user32] mouse msg 0x%x to 0x%x at %d,%d", message->msg, message->hwnd, (int)(message->lp & 0xFFFF),
               (int)(message->lp >> 16));
}
static int queue_take_posted(Msg *out, int remove) {   // the calling thread's oldest posted message
    pthread_t me = pthread_self();
    int got = 0;
    pthread_mutex_lock(&queue_mutex);
    for (int i = 0; i < queue_count; i++)
        if (!queue[i].to || pthread_equal(queue[i].to, me)) {
            *out = queue[i];
            got = 1;
            if (remove) {
                memmove(&queue[i], &queue[i + 1], (size_t)(queue_count - i - 1) * sizeof(Msg));
                queue_count--;
                trace_mouse_message(out);
            }
            break;
        }
    pthread_mutex_unlock(&queue_mutex);
    return got;
}
static int queue_take(Msg *out, int remove);   // posted messages, then due timers (below)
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
#define WNDCLASSEX_WINDOW_EXTRA 16
#define WNDCLASSEX_INSTANCE 20
#define WNDCLASSEX_BACKGROUND 32
static uint32_t register_class(CPU *c, uint32_t wndclass, int wide) {
    if (nclasses >= 64)
        return 0;
    WClass *window_class = &classes[nclasses];
    window_class->style = rd32(wndclass + WNDCLASSEX_STYLE);
    window_class->wndproc = rd32(wndclass + WNDCLASSEX_PROC);
    window_class->window_extra_bytes = (int)rd32(wndclass + WNDCLASSEX_WINDOW_EXTRA);
    window_class->instance = rd32(wndclass + WNDCLASSEX_INSTANCE);
    window_class->background = rd32(wndclass + WNDCLASSEX_BACKGROUND);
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
    window->owner = pthread_self();
    window->exstyle = ex_style;
    window->style = style;
    window->parent = ARG(8);
    window->wndproc = window_class ? window_class->wndproc : 0;
    window->id = (style & WS_CHILD) ? ARG(10) : 0;
    window->menu = (style & WS_CHILD) ? 0 : ARG(10);
    window->instance = ARG(9);
    snprintf(window->class_name, sizeof window->class_name, "%s", window_class ? window_class->name : class_name);
    window->extra_bytes = window_class ? window_class->window_extra_bytes : 0;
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
    rt_log("[user32] CreateWindow \"%s\" class %s %dx%d style 0x%x parent 0x%x -> 0x%x", title_text, class_name,
           window->w, window->h, style, window->parent, hwnd);
    if (!(style & WS_CHILD)) {   // top-level
        extern uint64_t rt_last_surface_hwnd;
        // RT_F2_HIDDEN_WINDOWS: shown now only if made with WS_VISIBLE (0x10000000), else when ShowWindow says
        int shown = !(rt_game.features2 & RT_F2_HIDDEN_WINDOWS) || (style & 0x10000000u);
        window->layer = rt_cocoa_create_window(hwnd, title_text, window->w, window->h, shown);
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
void rt_cocoa_set_visible(uint32_t hwnd, int visible);   // cocoa32.m: orders the window out (or back in)
void rt_cocoa_close_window(uint32_t hwnd);   // cocoa32.m: closes it; the game's main window becomes key
static void drop_messages(uint32_t hwnd) {
    pthread_mutex_lock(&queue_mutex);
    int kept = 0;
    for (int i = 0; i < queue_count; i++)
        if (queue[i].hwnd != hwnd)
            queue[kept++] = queue[i];
    queue_count = kept;
    pthread_mutex_unlock(&queue_mutex);
}
SHIM(user32_DestroyWindow, 1) {
    rt_log("[user32] DestroyWindow(0x%x) from 0x%x", ARG(0), rd32(c->esp));
    Wnd *window = wget(ARG(0));
    if (window) {
        send(c, ARG(0), 0x0002, 0, 0);
        window->used = 0;
        rt_cocoa_close_window(ARG(0));
        drop_messages(ARG(0));
    }
    return 1;
}
SHIM(user32_ShowWindow, 2) {   // SW_HIDE (0) orders the Mac window out; any other command shows it
    Wnd *window = wget(ARG(0));
    int was = window && window->visible;
    if (window) {
        int visible = ARG(1) != 0;
        int mac_window_follows = (rt_game.features & RT_F_THREAD_MSGQ) || (rt_game.features2 & RT_F2_HIDDEN_WINDOWS);
        if (visible != window->visible && mac_window_follows)
            rt_cocoa_set_visible(ARG(0), visible);
        window->visible = visible;
    }
    return (uint32_t)was;
}
// a thread ended: Windows destroys the windows it created (a splash-screen thread's window goes away with it)
void rt_user32_thread_exit(void) {
    if (!(rt_game.features & RT_F_THREAD_MSGQ))
        return;
    pthread_t me = pthread_self();
    for (int i = 0; i < 64; i++)
        if (wnds[i].used && pthread_equal(wnds[i].owner, me)) {
            uint32_t hwnd = HWND_OF(i);
            rt_log("[user32] window 0x%x closed with the thread that made it", hwnd);
            wnds[i].used = 0;
            rt_cocoa_close_window(hwnd);
            drop_messages(hwnd);
        }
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
// the client size the game believes its window has (mouse coordinates are in it, whatever the back buffer's size)
void rt_wnd_set_client_size(uint32_t hwnd, int client_width, int client_height) {
    Wnd *window = wget(hwnd);
    if (window && client_width > 0 && client_height > 0) {
        window->x = 0;
        window->y = 0;
        window->w = client_width;
        window->h = client_height;
    }
}
int rt_wnd_client_size(uint32_t hwnd, int *client_width, int *client_height) {
    Wnd *window = wget(hwnd);
    if (!window || window->w <= 0 || window->h <= 0)
        return 0;
    *client_width = window->w;
    *client_height = window->h;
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
        rt_update_screen_size();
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
static void write_msg(uint32_t msg_addr, const Msg *message) {
    wr32(msg_addr + MSG_HWND, message->hwnd);
    wr32(msg_addr + MSG_MESSAGE, message->msg);
    wr32(msg_addr + MSG_WPARAM, message->wp);
    wr32(msg_addr + MSG_LPARAM, message->lp);
    wr32(msg_addr + MSG_TIME, 0);
    wr32(msg_addr + MSG_PT_X, 0);
    wr32(msg_addr + MSG_PT_Y, 0);
}
SHIM(user32_PeekMessageA, 5) {
    uint32_t msg_addr = ARG(0);
    uint32_t remove = ARG(4) & PM_REMOVE;
    Msg message;
    if (!queue_take(&message, (int)remove))
        return 0;
    write_msg(msg_addr, &message);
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
    // WM_QUIT for the calling thread; the game itself is quitting when that thread owns the first (game) window
    if (!wnds[0].used || pthread_equal(wnds[0].owner, pthread_self()))
        rt_quitting = 1;
    rt_log("[user32] PostQuitMessage(%d) from 0x%x%s", (int)ARG(0), rd32(c->esp),
           rt_quitting ? "" : " (a helper thread's window)");
    post_to(pthread_self(), 0, 0x0012, ARG(0), 0);
    return 0;
}
static uint32_t first_wnd(void);
SHIM(user32_GetForegroundWindow, 0) {
    return first_wnd();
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
static uint32_t current_cursor = 0x10001;   // SetCursor's current cursor (GetCursorInfo reports it)
SHIM(user32_SetCursor, 1) {   // returns the previous cursor; NULL hides it
    void rt_cocoa_set_cursor_null(int null);
    uint32_t prev = current_cursor;
    current_cursor = ARG(0);
    static int logged;
    if ((logged < 2 || getenv("RT_TRACE_KEYS")) && (current_cursor == 0) != (prev == 0)) {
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
// RT_TRACE_KEYS=1 also logs the mouse clip and capture
static int trace_input(void) {
    static int enabled = -1;
    if (enabled < 0)
        enabled = getenv("RT_TRACE_KEYS") != NULL;
    return enabled;
}
SHIM(user32_ClipCursor, 1) {
    if (trace_input()) {
        uint32_t rect = ARG(0);
        if (rect)
            rt_log("[user32] ClipCursor %d,%d-%d,%d", (int)rd32(rect + RECT_LEFT), (int)rd32(rect + RECT_TOP),
                   (int)rd32(rect + RECT_RIGHT), (int)rd32(rect + RECT_BOTTOM));
        else
            rt_log("[user32] ClipCursor off");
    }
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

// ---------------- batch 4 (Blacklight: Retribution): wide-character and display/keyboard user32 ----------------
void I_user32_PeekMessageA(CPU *);
void I_user32_SystemParametersInfoA(CPU *);
void I_user32_SetWindowLongA(CPU *);
// same arguments as the A versions: run those
void I_user32_PeekMessageW(CPU *c) {
    I_user32_PeekMessageA(c);
}
void I_user32_SystemParametersInfoW(CPU *c) {
    I_user32_SystemParametersInfoA(c);
}
void I_user32_SetWindowLongW(CPU *c) {
    I_user32_SetWindowLongA(c);
}
SHIM(user32_GetWindowLongW, 2) {
    Wnd *window = wget(ARG(0));
    if (!window)
        return 0;
    switch ((int32_t)ARG(1)) {
    case -4:
        return window->wndproc;
    case -16:
        return window->style;
    case -20:
        return window->exstyle;
    case -21:
        return window->userdata;
    default:
        return 0;
    }
}
SHIM(user32_GetMessageW, 4) {   // blocks until a message arrives; 0 for WM_QUIT
    uint32_t msg_addr = ARG(0);
    for (;;) {
        Msg message;
        if (queue_take(&message, 1)) {
            write_msg(msg_addr, &message);
            return message.msg == 0x0012 ? 0 : 1;
        }
        usleep(1000);
    }
}
SHIM(user32_PostMessageW, 4) {
    rt_post_message(ARG(0), ARG(1), ARG(2), ARG(3));
    return 1;
}
SHIM(user32_PostThreadMessageW, 4) {
    rt_post_message(0, ARG(1), ARG(2), ARG(3));
    return 1;
}
SHIM(user32_CallWindowProcW, 5) {
    uint32_t args[4] = { ARG(1), ARG(2), ARG(3), ARG(4) };
    return ARG(0) ? guest_call(c, ARG(0), 4, args) : 0;
}
// WNDCLASS (32-bit): style +0, lpfnWndProc +4, ..., lpszClassName +36
#define WNDCLASS_STYLE 0
#define WNDCLASS_PROC 4
#define WNDCLASS_CLASS_NAME 36
// RegisterClass(WNDCLASS): copied into the WNDCLASSEX layout register_class reads
static uint32_t register_class_from_wndclass(CPU *c, uint32_t wndclass, int wide) {
    uint32_t wndclass_ex = gcalloc(1, 48);
    wr32(wndclass_ex, 48);   // cbSize
    wr32(wndclass_ex + WNDCLASSEX_STYLE, rd32(wndclass + WNDCLASS_STYLE));
    wr32(wndclass_ex + WNDCLASSEX_PROC, rd32(wndclass + WNDCLASS_PROC));
    wr32(wndclass_ex + WNDCLASSEX_CLASS_NAME, rd32(wndclass + WNDCLASS_CLASS_NAME));
    uint32_t atom = register_class(c, wndclass_ex, wide);
    gfree(wndclass_ex);
    return atom;
}
SHIM(user32_RegisterClassW, 1) {   // WNDCLASSW -> the WNDCLASSEX layout register_class reads
    return register_class_from_wndclass(c, ARG(0), 1);
}
SHIM(user32_UnregisterClassW, 2) {
    return 1;
}
SHIM(user32_AdjustWindowRectEx, 4) {   // no frame: client rect = window rect
    return 1;
}
SHIM(user32_SetWindowTextW, 2) {
    Wnd *window = wget(ARG(0));
    if (window && ARG(1))
        w_to_utf8(WSTR(1), window->title, sizeof window->title);
    return 1;
}
SHIM(user32_GetWindowInfo, 2) {
    Wnd *window = wget(ARG(0));
    uint32_t p = ARG(1);
    if (!window || !p)
        return 0;
    memset(G2H(p), 0, 60);
    wr32(p, 60);
    wr_rect(p + 4, window->x, window->y, window->x + window->w, window->y + window->h);
    wr_rect(p + 20, window->x, window->y, window->x + window->w, window->y + window->h);
    wr32(p + 36, window->style);
    wr32(p + 40, window->exstyle);
    wr32(p + 44, 1);
    return 1;
}
SHIM(user32_GetWindowPlacement, 2) {
    Wnd *window = wget(ARG(0));
    uint32_t p = ARG(1);
    if (!window || !p)
        return 0;
    memset(G2H(p), 0, 44);
    wr32(p, 44);
    wr32(p + 8, 1);   // SW_SHOWNORMAL
    wr_rect(p + 28, window->x, window->y, window->x + window->w, window->y + window->h);
    return 1;
}
SHIM(user32_SetWindowPlacement, 2) {
    return 1;
}
SHIM(user32_InvalidateRect, 3) {
    return 1;
}
SHIM(user32_MapWindowPoints, 4) {
    return 0;
}
WEAK_SHIM(user32_GetDC, 1) {
    return 0x40002;
}
WEAK_SHIM(user32_ReleaseDC, 2) {
    return 1;
}
// monitors and display modes: the Mac's main screen
static void screen(void) {
    static int once;
    if (!once++)
        rt_update_screen_size();
}
SHIM(user32_MonitorFromWindow, 2) {
    return 0x50001;
}
SHIM(user32_GetMonitorInfoW, 2) {   // MONITORINFO(EXW): rcMonitor, rcWork, primary flag, device name
    screen();
    uint32_t p = ARG(1);
    uint32_t cb = rd32(p);
    wr_rect(p + 4, 0, 0, rt_screen_w, rt_screen_h);
    wr_rect(p + 20, 0, 0, rt_screen_w, rt_screen_h);
    wr32(p + 36, 1);
    if (cb >= 104) {
        uint16_t device_name[32];
        utf8_to_w("\\\\.\\DISPLAY1", device_name, 32);
        memcpy(G2H(p + 40), device_name, 64);
    }
    return 1;
}
static const int modes[][2] = { { 1280, 720 },  { 1280, 800 },  { 1366, 768 },  { 1440, 900 },
                                { 1600, 900 },  { 1680, 1050 }, { 1920, 1080 }, { 1920, 1200 },
                                { 2560, 1440 }, { 2560, 1600 }, { 3840, 2160 } };
// EnumDisplaySettingsW(device, mode index, DEVMODEW): common modes up to the screen, then the screen
SHIM(user32_EnumDisplaySettingsW, 3) {
    screen();
    uint32_t p = ARG(2);
    int32_t i = (int32_t)ARG(1);
    int width;
    int height;
    if (i < 0) {
        width = rt_screen_w;
        height = rt_screen_h;
    } else {
        int k = 0;
        int found = 0;
        for (unsigned j = 0; j < sizeof modes / sizeof modes[0]; j++)
            if (modes[j][0] <= rt_screen_w && modes[j][1] <= rt_screen_h &&
                !(modes[j][0] == rt_screen_w && modes[j][1] == rt_screen_h)) {
                if (k++ == i) {
                    width = modes[j][0];
                    height = modes[j][1];
                    found = 1;
                    break;
                }
            }
        if (!found) {
            if (i == k) {
                width = rt_screen_w;
                height = rt_screen_h;
            } else
                return 0;
        }
    }
    memset(G2H(p + 64), 0, 156);
    wr16(p + 68, 220);
    wr32(p + 72, 0x5C0000);   // dmSize; fields: bpp, width, height, frequency
    wr32(p + 168, 32);
    wr32(p + 172, (uint32_t)width);
    wr32(p + 176, (uint32_t)height);
    wr32(p + 184, 60);
    return 1;
}
SHIM(user32_ChangeDisplaySettingsW, 2) {   // DISP_CHANGE_SUCCESSFUL: the game stays in a window
    return 0;
}
SHIM(user32_EnumDisplayDevicesW, 4) {   // DISPLAY_DEVICEW: one adapter, attached and primary
    if (ARG(0) || ARG(1) != 0)
        return 0;
    uint32_t p = ARG(2);
    memset(G2H(p + 4), 0, 836);
    uint16_t wide[128];
    utf8_to_w("\\\\.\\DISPLAY1", wide, 128);
    memcpy(G2H(p + 4), wide, 64);
    utf8_to_w("Apple GPU", wide, 128);
    memcpy(G2H(p + 68), wide, 256);
    wr32(p + 324, 0x5);
    return 1;
}
// focus, capture, activation: the first window has them all. With RT_F2_HIDDEN_WINDOWS that is the first window on
// screen: a hidden one is never the active window (Unreal takes keys only while its viewport is)
static uint32_t first_wnd(void) {
    if (rt_game.features2 & RT_F2_HIDDEN_WINDOWS)
        for (int i = 1; i < 64; i++)
            if (wnds[i].used && wnds[i].visible)
                return HWND_OF(i);
    for (int i = 1; i < 64; i++)
        if (wnds[i].used)
            return HWND_OF(i);
    return 0;
}
// SetFocus's window: with RT_F2_INPUT_ROUTING the keyboard goes there (a game's frame inside its main window), and
// GetFocus says so; without it, the first window is answered as before
static uint32_t focus_window;
SHIM(user32_GetFocus, 0) {
    if ((rt_game.features2 & RT_F2_INPUT_ROUTING) && focus_window)
        return focus_window;
    return first_wnd();
}
SHIM(user32_SetFocus, 1) {
    uint32_t previous = first_wnd();
    if ((rt_game.features2 & RT_F2_INPUT_ROUTING) && focus_window)
        previous = focus_window;
    focus_window = ARG(0);
    return previous;
}
SHIM(user32_GetActiveWindow, 0) {
    return first_wnd();
}
SHIM(user32_SetActiveWindow, 1) {
    return first_wnd();
}
SHIM(user32_SetForegroundWindow, 1) {
    return 1;
}
SHIM(user32_GetTopWindow, 1) {
    return 0;
}
// GetWindow(hwnd, cmd): no window has an owner, child or sibling (Fallout 3 asks before showing its window)
SHIM(user32_GetWindow, 2) {
    return 0;
}
static uint32_t capture;
SHIM(user32_GetCapture, 0) {
    return capture;
}
SHIM(user32_SetCapture, 1) {
    uint32_t previous = capture;
    capture = ARG(0);
    if (trace_input() && previous != capture)
        rt_log("[user32] SetCapture %x", capture);
    return previous;
}
// While the game has hidden the cursor and the mouse is grabbed (play), a ReleaseCapture is ignored: BLR releases the
// mouse on every button-up and, taking it back on the next press, flushes its DirectInput mouse, losing that press
// (about half of all shots never fired). With the capture kept, the next press finds it captured already: no flush.
int rt_cocoa_mouse_grabbed(void);
// the grab ended (focus went elsewhere): Windows drops capture then
void rt_user32_capture_lost(void) {
    capture = 0;
}
SHIM(user32_ReleaseCapture, 0) {
    if (capture && (rt_game.features & RT_F_KEEP_CAPTURE) && rt_cocoa_mouse_grabbed())
        return 1;
    if (trace_input() && capture)
        rt_log("[user32] ReleaseCapture");
    capture = 0;
    return 1;
}
// cursor
SHIM(user32_SetCursorPos, 2) {   // GetCursorPos reads it back (screen = client here)
    rt_mouse_x = (int)ARG(0);
    rt_mouse_y = (int)ARG(1);
    return 1;
}
// CURSORINFO: showing only while the ShowCursor count is >= 0, and the SetCursor cursor (NULL when hidden that way).
// Unreal Engine 3 asks this whether its cursor is up: "always showing" made BLR treat play as a menu, releasing the
// mouse on every button release and throwing away the next click as it took the mouse back.
int rt_cocoa_cursor_count(void);
SHIM(user32_GetCursorInfo, 1) {
    uint32_t p = ARG(0);
    wr32(p + 4, rt_cocoa_cursor_count() >= 0 ? 1 : 0);
    wr32(p + 8, current_cursor);
    wr32(p + 12, (uint32_t)rt_mouse_x);
    wr32(p + 16, (uint32_t)rt_mouse_y);
    return 1;
}
SHIM(user32_GetClipCursor, 1) {
    screen();
    wr_rect(ARG(0), 0, 0, rt_screen_w, rt_screen_h);
    return 1;
}
SHIM(user32_LoadCursorW, 2) {
    return 0x20002;
}
SHIM(user32_LoadImageW, 6) {
    return 0x20004;
}
// keyboard: US layout
SHIM(user32_GetKeyState, 1) {
    return rt_keys[ARG(0) & 0xFF] ? 0xFF80u : 0;
}
SHIM(user32_GetKeyboardState, 1) {
    for (int i = 0; i < 256; i++)
        wr8(ARG(0) + (uint32_t)i, rt_keys[i] ? 0x80 : 0);
    return 1;
}
// VK -> set-1 scan code for the keys games name
static const uint8_t vk_scan[256] = {
    [0x08] = 0x0E, [0x09] = 0x0F, [0x0D] = 0x1C, [0x10] = 0x2A, [0x11] = 0x1D, [0x12] = 0x38, [0x13] = 0x45,
    [0x14] = 0x3A, [0x1B] = 0x01, [0x20] = 0x39, [0x21] = 0x49, [0x22] = 0x51, [0x23] = 0x4F, [0x24] = 0x47,
    [0x25] = 0x4B, [0x26] = 0x48, [0x27] = 0x4D, [0x28] = 0x50, [0x2D] = 0x52, [0x2E] = 0x53, ['0'] = 0x0B,
    ['1'] = 0x02,  ['2'] = 0x03,  ['3'] = 0x04,  ['4'] = 0x05,  ['5'] = 0x06,  ['6'] = 0x07,  ['7'] = 0x08,
    ['8'] = 0x09,  ['9'] = 0x0A,  ['A'] = 0x1E,  ['B'] = 0x30,  ['C'] = 0x2E,  ['D'] = 0x20,  ['E'] = 0x12,
    ['F'] = 0x21,  ['G'] = 0x22,  ['H'] = 0x23,  ['I'] = 0x17,  ['J'] = 0x24,  ['K'] = 0x25,  ['L'] = 0x26,
    ['M'] = 0x32,  ['N'] = 0x31,  ['O'] = 0x18,  ['P'] = 0x19,  ['Q'] = 0x10,  ['R'] = 0x13,  ['S'] = 0x1F,
    ['T'] = 0x14,  ['U'] = 0x16,  ['V'] = 0x2F,  ['W'] = 0x11,  ['X'] = 0x2D,  ['Y'] = 0x15,  ['Z'] = 0x2C,
    [0x70] = 0x3B, [0x71] = 0x3C, [0x72] = 0x3D, [0x73] = 0x3E, [0x74] = 0x3F, [0x75] = 0x40, [0x76] = 0x41,
    [0x77] = 0x42, [0x78] = 0x43, [0x79] = 0x44, [0x7A] = 0x57, [0x7B] = 0x58, [0xA0] = 0x2A, [0xA1] = 0x36,
    [0xA2] = 0x1D, [0xA3] = 0x1D, [0xBA] = 0x27, [0xBB] = 0x0D, [0xBC] = 0x33, [0xBD] = 0x0C, [0xBE] = 0x34,
    [0xBF] = 0x35, [0xC0] = 0x29, [0xDB] = 0x1A, [0xDC] = 0x2B, [0xDD] = 0x1B, [0xDE] = 0x28,
};
static uint32_t vk_char(uint32_t vk, int shift) {
    static const char unshifted[] = ";=,-./`";
    static const char shifted[] = ":+<_>?~";
    static const uint8_t oem[] = { 0xBA, 0xBB, 0xBC, 0xBD, 0xBE, 0xBF, 0xC0 };
    if (vk >= 'A' && vk <= 'Z')
        return shift ? vk : vk + 32;
    if (vk >= '0' && vk <= '9')
        return shift ? (uint32_t)")!@#$%^&*("[vk - '0'] : vk;
    if (vk == 0x20)
        return ' ';
    for (int i = 0; i < 7; i++)
        if (vk == oem[i])
            return (uint32_t)(shift ? shifted[i] : unshifted[i]);
    if (vk == 0xDB)
        return shift ? '{' : '[';
    if (vk == 0xDC)
        return shift ? '|' : '\\';
    if (vk == 0xDD)
        return shift ? '}' : ']';
    if (vk == 0xDE)
        return shift ? '"' : '\'';
    return 0;
}
SHIM(user32_MapVirtualKeyW, 2) {   // MAPVK_VK_TO_VSC 0, VSC_TO_VK 1, VK_TO_CHAR 2, VSC_TO_VK_EX 3
    uint32_t code = ARG(0);
    uint32_t type = ARG(1);
    if (type == 0)
        return vk_scan[code & 0xFF];
    if (type == 3)
        switch (code & 0xFF) {   // left/right-distinguishing virtual keys: LSHIFT RSHIFT LCONTROL LMENU
        case 0x2A:
            return 0xA0;
        case 0x36:
            return 0xA1;
        case 0x1D:
            return 0xA2;
        case 0x38:
            return 0xA4;
        }
    if (type == 1 || type == 3) {
        for (int i = 1; i < 256; i++)
            if (vk_scan[i] == (code & 0xFF))
                return (uint32_t)i;
        return 0;
    }
    if (type == 2) {
        uint32_t ch = vk_char(code, 0);
        return ch >= 'a' && ch <= 'z' ? ch - 32 : ch;
    }
    return 0;
}
SHIM(user32_ToUnicodeEx, 7) {   // (vk, scan, keystate[256], buf, cch, flags, layout)
    int shift = ARG(2) && ((rd8(ARG(2) + 0x10) & 0x80) || (rd8(ARG(2) + 0xA0) & 0x80) || (rd8(ARG(2) + 0xA1) & 0x80));
    uint32_t ch = vk_char(ARG(0), shift);
    if (!ch || !ARG(3) || !ARG(4))
        return 0;
    wr16(ARG(3), (uint16_t)ch);
    return 1;
}
SHIM(user32_GetKeyboardLayout, 1) {
    return 0x04090409u;
}
SHIM(user32_ActivateKeyboardLayout, 2) {
    return 0x04090409u;
}
SHIM(user32_GetKeyboardLayoutList, 2) {
    if (ARG(0) && ARG(1))
        wr32(ARG(1), 0x04090409u);
    return 1;
}
SHIM(user32_GetKeyboardLayoutNameA, 1) {
    memcpy(G2H(ARG(0)), "00000409", 9);
    return 1;
}
SHIM(user32_SendInput, 3) {
    return 0;
}
// hooks, devices, clipboard, dialogs
SHIM(user32_SetWindowsHookExW, 4) {
    return 0x60001;
}
SHIM(user32_UnhookWindowsHookEx, 1) {
    return 1;
}
SHIM(user32_CallNextHookEx, 4) {
    return 0;
}
SHIM(user32_RegisterDeviceNotificationW, 3) {
    return 0x70001;
}
SHIM(user32_UnregisterDeviceNotification, 1) {
    return 1;
}
SHIM(user32_OpenClipboard, 1) {
    return 1;
}
SHIM(user32_GetClipboardData, 1) {
    return 0;
}
SHIM(user32_MessageBoxW, 4) {   // logged; answers OK / Yes
    char caption[256] = "";
    char text[1024] = "";
    if (ARG(2))
        w_to_utf8(WSTR(2), caption, sizeof caption);
    if (ARG(1))
        w_to_utf8(WSTR(1), text, sizeof text);
    rt_log("[user32] MessageBox \"%s\": %s", caption, text);
    uint32_t type = ARG(3) & 0xF;
    return (type == 3 || type == 4) ? 6 : 1;
}
SHIM(user32_DialogBoxParamW, 5) {
    rt_log("[user32] DialogBoxParam (resource 0x%x): not shown", ARG(1));
    return 0;
}
SHIM(user32_EndDialog, 2) {
    return 1;
}
SHIM(user32_GetDlgItem, 2) {
    return 0;
}
SHIM(user32_SetDlgItemTextW, 3) {
    return 1;
}
SHIM(user32_ShowOwnedPopups, 2) {
    return 1;
}
SHIM(user32_SetRectEmpty, 1) {
    memset(G2H(ARG(0)), 0, 16);
    return 1;
}
SHIM(user32_DrawStateW, 10) {
    return 1;
}

// ---- more of user32 (Fallout: New Vegas registers its window class and dispatches its messages with the A calls) ----
SHIM(user32_RegisterClassA, 1) {   // WNDCLASSA -> the WNDCLASSEX layout register_class reads
    return register_class_from_wndclass(c, ARG(0), 0);
}
SHIM(user32_DispatchMessageA, 1) {
    uint32_t msg_addr = ARG(0);
    return send(c, rd32(msg_addr + MSG_HWND), rd32(msg_addr + MSG_MESSAGE), rd32(msg_addr + MSG_WPARAM),
                rd32(msg_addr + MSG_LPARAM));
}
SHIM(user32_SetWindowTextA, 2) {
    Wnd *window = wget(ARG(0));
    if (window && ARG(1))
        snprintf(window->title, sizeof window->title, "%s", STR(1));
    return 1;
}
SHIM(user32_GetWindowTextA, 3) {
    Wnd *window = wget(ARG(0));
    if (!window || !ARG(1) || !ARG(2))
        return 0;
    snprintf((char *)G2H(ARG(1)), ARG(2), "%s", window->title);
    return (uint32_t)strlen((char *)G2H(ARG(1)));
}
SHIM(user32_GetWindowLongA, 2) {
    Wnd *window = wget(ARG(0));
    if (!window)
        return 0;
    switch ((int32_t)ARG(1)) {
    case -4:
        return window->wndproc;
    case -16:
        return window->style;
    case -20:
        return window->exstyle;
    case -21:
        return window->userdata;
    default:
        return 0;
    }
}
SHIM(user32_GetClassLongA, 2) {
    return 0;
}
SHIM(user32_GetClassNameA, 3) {
    if (ARG(1) && ARG(2))
        wr8(ARG(1), 0);
    return 0;
}
SHIM(user32_FindWindowA, 2) {   // no other instance running
    return 0;
}
SHIM(user32_EnumChildWindows, 3) {
    return 0;
}
SHIM(user32_GetDoubleClickTime, 0) {
    return 500;
}
SHIM(user32_SwapMouseButton, 1) {   // the buttons were not swapped
    return 0;
}
SHIM(user32_SetWindowsHookExA, 4) {
    return 0x60001;
}
SHIM(user32_EnumDisplayDevicesA, 4) {   // DISPLAY_DEVICEA: one adapter, attached and primary
    if (ARG(0) || ARG(1) != 0)
        return 0;
    uint32_t p = ARG(2);
    memset(G2H(p + 4), 0, 420);
    snprintf((char *)G2H(p + 4), 32, "\\\\.\\DISPLAY1");
    snprintf((char *)G2H(p + 36), 128, "Apple GPU");
    wr32(p + 164, 0x5);   // DISPLAY_DEVICE_ATTACHED_TO_DESKTOP | DISPLAY_DEVICE_PRIMARY_DEVICE
    return 1;
}

// ======== the desktop API of a windowed game: added for games that use more of user32 (Clickteam Fusion's runtime)
// Nothing above changes for a game that doesn't call these.

#include "host/time.h"
#include <unistd.h>
#include <ctype.h>

#define WM_DESTROY 0x0002
#define WM_SETTEXT 0x000C
#define WM_QUIT 0x0012
#define WM_TIMER 0x0113
#define WM_LBUTTONDOWN 0x0201
#define WM_LBUTTONUP 0x0202
#define WM_RBUTTONDOWN 0x0204
#define WM_RBUTTONUP 0x0205
#define WM_MBUTTONDOWN 0x0207
#define WM_MBUTTONUP 0x0208
#define ERROR_INVALID_WINDOW_HANDLE 1400
// The display's size: the Mac's screen, or the fixed size a game asks for (rt_game.display_width and height), for a
// game made for one resolution that sizes its window and its fullscreen frame from the screen
void rt_update_screen_size(void) {
    if (rt_game.display_width && rt_game.display_height) {
        rt_screen_w = rt_game.display_width;
        rt_screen_h = rt_game.display_height;
        return;
    }
    rt_cocoa_screen_size(&rt_screen_w, &rt_screen_h);
}
#define DESKTOP_WINDOW HWND_OF(0)

static Wnd *window_or_desktop(uint32_t hwnd) {
    if (hwnd == DESKTOP_WINDOW && !wnds[0].used) {
        wnds[0].used = 1;
        wnds[0].visible = 1;
        wnds[0].w = rt_screen_w;
        wnds[0].h = rt_screen_h;
        snprintf(wnds[0].class_name, sizeof wnds[0].class_name, "#32769");
    }
    return wget(hwnd);
}

// ---------------- classes ----------------
// WNDCLASS (no cbSize) -> WNDCLASSEX, for register_class
#define WNDCLASSEX_SIZE 48
static uint32_t register_plain_class(CPU *c, uint32_t wndclass, int wide) {
    uint32_t extended = gcalloc(1, WNDCLASSEX_SIZE);
    wr32(extended, WNDCLASSEX_SIZE);
    memcpy(G2H(extended + 4), G2H(wndclass), 40);   // style ... class name: the same fields, 4 bytes later
    uint32_t atom = register_class(c, extended, wide);
    gfree(extended);
    return atom;
}
static uint32_t class_name(uint32_t hwnd, uint32_t buffer, uint32_t size, int wide) {
    Wnd *window = window_or_desktop(hwnd);
    if (!window || !size)
        return 0;
    if (wide) {
        uint16_t name[64];
        utf8_to_w(window->class_name, name, 64);
        uint32_t length = (uint32_t)w_len(name) < size - 1 ? (uint32_t)w_len(name) : size - 1;
        memcpy(G2H(buffer), name, 2 * length);
        wr16(buffer + 2 * length, 0);
        return length;
    }
    snprintf((char *)G2H(buffer), size, "%s", window->class_name);
    return (uint32_t)strlen((char *)G2H(buffer));
}
SHIM(user32_GetClassNameW, 3) {
    return class_name(ARG(0), ARG(1), ARG(2), 1);
}

// ---------------- window data ----------------
#define GWL_WNDPROC (-4)
#define GWL_HINSTANCE (-6)
#define GWL_HWNDPARENT (-8)
#define GWL_ID (-12)
#define GWL_STYLE (-16)
#define GWL_EXSTYLE (-20)
#define GWL_USERDATA (-21)
static uint32_t *window_long(Wnd *window, int32_t index) {
    switch (index) {
    case GWL_WNDPROC:
        return &window->wndproc;
    case GWL_HINSTANCE:
        return &window->instance;
    case GWL_HWNDPARENT:
        return &window->parent;
    case GWL_ID:
        return &window->id;
    case GWL_STYLE:
        return &window->style;
    case GWL_EXSTYLE:
        return &window->exstyle;
    case GWL_USERDATA:
        return &window->userdata;
    default:
        if (index >= 0 && index + 4 <= window->extra_bytes && index + 4 <= (int)sizeof window->extra)
            return (uint32_t *)(window->extra + index);
        return NULL;
    }
}
static uint32_t get_window_long(uint32_t hwnd, int32_t index) {
    Wnd *window = window_or_desktop(hwnd);
    uint32_t *field = window ? window_long(window, index) : NULL;
    if (!field) {
        LAST_ERROR = ERROR_INVALID_WINDOW_HANDLE;
        return 0;
    }
    return *field;
}

// properties by a UTF-16 name or an atom
static void wide_prop_key(uint32_t name, char *key, size_t size) {
    if (name < 0x10000)
        snprintf(key, size, "#%u", name);
    else
        w_to_utf8(G2H(name), key, size);
}
SHIM(user32_SetPropW, 3) {
    Wnd *window = wget(ARG(0));
    if (!window)
        return 0;
    char key[32];
    wide_prop_key(ARG(1), key, sizeof key);
    for (int i = 0; i < 16; i++)
        if (!strcmp(window->props[i].key, key) || !window->props[i].key[0]) {
            snprintf(window->props[i].key, 32, "%s", key);
            window->props[i].value = ARG(2);
            return 1;
        }
    return 0;
}
SHIM(user32_GetPropW, 2) {
    Wnd *window = wget(ARG(0));
    if (!window)
        return 0;
    char key[32];
    wide_prop_key(ARG(1), key, sizeof key);
    for (int i = 0; i < 16; i++)
        if (!strcmp(window->props[i].key, key))
            return window->props[i].value;
    return 0;
}
SHIM(user32_RemovePropW, 2) {
    Wnd *window = wget(ARG(0));
    if (!window)
        return 0;
    char key[32];
    wide_prop_key(ARG(1), key, sizeof key);
    for (int i = 0; i < 16; i++)
        if (!strcmp(window->props[i].key, key)) {
            window->props[i].key[0] = 0;
            return window->props[i].value;
        }
    return 0;
}
void rt_cocoa_set_title(uint32_t hwnd, const char *title);

// ---------------- the window tree ----------------
#define GW_HWNDFIRST 0
#define GW_HWNDNEXT 2
#define GW_HWNDPREV 3
#define GW_OWNER 4
#define GW_CHILD 5
#define WS_POPUP 0x80000000u
SHIM(user32_GetDesktopWindow, 0) {
    window_or_desktop(DESKTOP_WINDOW);
    return DESKTOP_WINDOW;
}
static uint32_t parent_of(uint32_t hwnd) {
    Wnd *window = wget(hwnd);
    if (!window || !window->parent)
        return 0;
    return window->parent;
}
SHIM(user32_GetParent, 1) {
    Wnd *window = wget(ARG(0));
    if (!window)
        return 0;
    // a child's parent, or a popup's owner
    if (window->style & WS_CHILD || window->style & WS_POPUP)
        return window->parent;
    return 0;
}
// The windows with this parent (0: top-level windows), in creation order
static uint32_t next_sibling(uint32_t parent, int after_index) {
    for (int i = after_index + 1; i < 64; i++)
        if (wnds[i].used && (wnds[i].style & WS_CHILD ? wnds[i].parent : 0) == parent)
            return HWND_OF(i);
    return 0;
}
static int window_index(uint32_t hwnd) {
    return (int)((hwnd - 0x10000u) / 0x10);
}
SHIM(user32_IsWindow, 1) {
    return window_or_desktop(ARG(0)) != NULL;
}
SHIM(user32_IsWindowVisible, 1) {
    Wnd *window = window_or_desktop(ARG(0));
    for (int depth = 0; window && depth < 64; depth++) {
        if (!window->visible)
            return 0;
        if (!(window->style & WS_CHILD) || !window->parent)
            return 1;
        window = wget(window->parent);
    }
    return 0;
}
SHIM(user32_IsZoomed, 1) {
    return 0;
}


// WINDOWPLACEMENT: length, flags, showCmd, ptMinPosition, ptMaxPosition, rcNormalPosition
#define SW_SHOWNORMAL 1
// DeferWindowPos: each move is done at once, the "deferred" handle is a token
#define DEFER_HANDLE 0x60010u
SHIM(user32_BeginDeferWindowPos, 1) {
    return DEFER_HANDLE;
}
SHIM(user32_DeferWindowPos, 8) {
    uint32_t args[7] = { ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), ARG(7) };
    guest_call(c, rt_host_fn(I_user32_SetWindowPos, "SetWindowPos"), 7, args);
    return ARG(0);
}
SHIM(user32_EndDeferWindowPos, 1) {
    return 1;
}
SHIM(user32_SetScrollPos, 4) {
    return 0;
}
SHIM(user32_SetScrollRange, 5) {
    return 1;
}

// ---------------- rectangles ----------------
static void read_rect(uint32_t rect, int *left, int *top, int *right, int *bottom) {
    *left = (int32_t)rd32(rect + RECT_LEFT);
    *top = (int32_t)rd32(rect + RECT_TOP);
    *right = (int32_t)rd32(rect + RECT_RIGHT);
    *bottom = (int32_t)rd32(rect + RECT_BOTTOM);
}
SHIM(user32_SetRect, 5) {
    wr_rect(ARG(0), (int32_t)ARG(1), (int32_t)ARG(2), (int32_t)ARG(3), (int32_t)ARG(4));
    return 1;
}
SHIM(user32_CopyRect, 2) {
    memcpy(G2H(ARG(0)), G2H(ARG(1)), 16);
    return 1;
}
SHIM(user32_OffsetRect, 3) {
    int left, top, right, bottom;
    read_rect(ARG(0), &left, &top, &right, &bottom);
    int dx = (int32_t)ARG(1);
    int dy = (int32_t)ARG(2);
    wr_rect(ARG(0), left + dx, top + dy, right + dx, bottom + dy);
    return 1;
}
SHIM(user32_IntersectRect, 3) {
    int l1, t1, r1, b1, l2, t2, r2, b2;
    read_rect(ARG(1), &l1, &t1, &r1, &b1);
    read_rect(ARG(2), &l2, &t2, &r2, &b2);
    int left = l1 > l2 ? l1 : l2;
    int top = t1 > t2 ? t1 : t2;
    int right = r1 < r2 ? r1 : r2;
    int bottom = b1 < b2 ? b1 : b2;
    if (left >= right || top >= bottom) {
        wr_rect(ARG(0), 0, 0, 0, 0);
        return 0;
    }
    wr_rect(ARG(0), left, top, right, bottom);
    return 1;
}
SHIM(user32_UnionRect, 3) {
    int l1, t1, r1, b1, l2, t2, r2, b2;
    read_rect(ARG(1), &l1, &t1, &r1, &b1);
    read_rect(ARG(2), &l2, &t2, &r2, &b2);
    int first_empty = l1 >= r1 || t1 >= b1;
    int second_empty = l2 >= r2 || t2 >= b2;
    if (first_empty && second_empty) {
        wr_rect(ARG(0), 0, 0, 0, 0);
        return 0;
    }
    if (first_empty)
        wr_rect(ARG(0), l2, t2, r2, b2);
    else if (second_empty)
        wr_rect(ARG(0), l1, t1, r1, b1);
    else
        wr_rect(ARG(0), l1 < l2 ? l1 : l2, t1 < t2 ? t1 : t2, r1 > r2 ? r1 : r2, b1 > b2 ? b1 : b2);
    return 1;
}
// (rect, POINT by value: x, y)
SHIM(user32_PtInRect, 3) {
    int left, top, right, bottom;
    read_rect(ARG(0), &left, &top, &right, &bottom);
    int x = (int32_t)ARG(1);
    int y = (int32_t)ARG(2);
    return x >= left && x < right && y >= top && y < bottom;
}

// ---------------- painting ----------------
SHIM(user32_DrawFocusRect, 2) {
    return 1;
}
SHIM(user32_DrawEdge, 4) {
    return 1;
}
SHIM(user32_RedrawWindow, 4) {
    return 1;
}
SHIM(user32_GetUpdateRect, 3) {
    if (ARG(1))
        wr_rect(ARG(1), 0, 0, 0, 0);
    return 0;
}
SHIM(user32_LockWindowUpdate, 1) {
    return 1;
}

// The standard Windows 7 system colors (GetSysColor), as COLORREFs
uint32_t rt_sys_color(int index) {
    static const uint32_t colors[31] = {
        0xC8D0D4, 0x985800, 0x6A240A, 0x808080, 0xF0F0F0, 0xFFFFFF, 0x000000, 0x000000, 0x000000, 0xFFFFFF,
        0xB4B4B4, 0xF4F7FC, 0xABABAB, 0xFF9933, 0xFFFFFF, 0xF0F0F0, 0xA0A0A0, 0x6D6D6D, 0x000000, 0x000000,
        0xFFFFFF, 0x696969, 0xE3E3E3, 0x000000, 0xE1FFFF, 0x000000, 0xCC6600, 0xEAD1B9, 0xF2E4D7, 0xFF9933,
        0xF0F0F0 };
    if (index < 0 || index >= 31)
        return 0;
    return colors[index];
}
SHIM(user32_GetSysColor, 1) {
    return rt_sys_color((int)ARG(0));
}

// ---------------- messages ----------------
// Timers (SetTimer): when the queue is empty, a due timer becomes a WM_TIMER, as on Windows (low priority, at most one
// pending per timer)
typedef struct {
    int used;
    uint32_t hwnd, id, procedure;
    uint64_t interval_ns, due_ns;
} Timer;
static Timer timers[64];
static pthread_mutex_t timer_mutex = PTHREAD_MUTEX_INITIALIZER;
// (hwnd, id, milliseconds, procedure): the timer's ID (a new one when there is no window)
SHIM(user32_SetTimer, 4) {
    static uint32_t next_id = 0x7F00;
    pthread_mutex_lock(&timer_mutex);
    int slot = -1;
    for (int i = 0; i < 64; i++)
        if (timers[i].used && timers[i].hwnd == ARG(0) && ARG(0) && timers[i].id == ARG(1))
            slot = i;
    for (int i = 0; i < 64 && slot < 0; i++)
        if (!timers[i].used)
            slot = i;
    if (slot < 0) {
        pthread_mutex_unlock(&timer_mutex);
        return 0;
    }
    Timer *timer = &timers[slot];
    timer->used = 1;
    timer->hwnd = ARG(0);
    timer->id = ARG(0) ? ARG(1) : next_id++;
    timer->procedure = ARG(3);
    uint32_t milliseconds = ARG(2) < 10 ? 10 : ARG(2);   // USER_TIMER_MINIMUM
    timer->interval_ns = (uint64_t)milliseconds * 1000000ull;
    timer->due_ns = host_uptime_ns() + timer->interval_ns;
    uint32_t id = timer->id;
    pthread_mutex_unlock(&timer_mutex);
    return id;
}
SHIM(user32_KillTimer, 2) {
    pthread_mutex_lock(&timer_mutex);
    int found = 0;
    for (int i = 0; i < 64; i++)
        if (timers[i].used && timers[i].hwnd == ARG(0) && timers[i].id == ARG(1)) {
            timers[i].used = 0;
            found = 1;
        }
    pthread_mutex_unlock(&timer_mutex);
    return (uint32_t)found;
}
// A due timer's WM_TIMER, its next time set. 0 when none is due.
static int due_timer(Msg *message) {
    uint64_t now = host_uptime_ns();
    int found = 0;
    pthread_mutex_lock(&timer_mutex);
    for (int i = 0; i < 64 && !found; i++)
        if (timers[i].used && timers[i].due_ns <= now) {
            *message = (Msg){ timers[i].hwnd, WM_TIMER, timers[i].id, timers[i].procedure };
            timers[i].due_ns = now + timers[i].interval_ns;
            found = 1;
        }
    pthread_mutex_unlock(&timer_mutex);
    return found;
}
// How long until the next timer is due, in nanoseconds (UINT64_MAX: no timers)
static uint64_t time_to_next_timer(void) {
    uint64_t now = host_uptime_ns();
    uint64_t soonest = UINT64_MAX;
    pthread_mutex_lock(&timer_mutex);
    for (int i = 0; i < 64; i++)
        if (timers[i].used) {
            uint64_t wait = timers[i].due_ns > now ? timers[i].due_ns - now : 0;
            if (wait < soonest)
                soonest = wait;
        }
    pthread_mutex_unlock(&timer_mutex);
    return soonest;
}


// The next message: the queue's, else a due timer's. remove: take it off the queue.
// ---- input routing: the host posts keyboard and mouse messages to its top-level window; Windows delivers them to the
// focus window and to the window under the cursor ----
#define WM_KEYFIRST 0x0100
#define WM_KEYLAST 0x0109
#define WM_MOUSEFIRST 0x0200
#define WM_MOUSELAST 0x020E
#define WM_MOUSEWHEEL 0x020A
#define WS_VISIBLE 0x10000000u
static int is_descendant(uint32_t hwnd, uint32_t ancestor) {
    Wnd *window = wget(hwnd);
    for (int depth = 0; window && depth < 64; depth++) {
        if (!(window->style & WS_CHILD))
            return 0;
        if (window->parent == ancestor)
            return 1;
        window = wget(window->parent);
    }
    return 0;
}
static int is_shown(const Wnd *window) {
    return window->visible || (window->style & WS_VISIBLE);
}
// The deepest shown child of `hwnd` at a point of its client area; the point comes back in that child's client area
static uint32_t child_at(uint32_t hwnd, int *x, int *y) {
    for (int depth = 0; depth < 64; depth++) {
        uint32_t found = 0;
        for (int i = 1; i < 64 && !found; i++) {
            Wnd *child = &wnds[i];
            if (child->used && (child->style & WS_CHILD) && child->parent == hwnd && is_shown(child) &&
                *x >= child->x && *x < child->x + child->w && *y >= child->y && *y < child->y + child->h)
                found = HWND_OF(i);
        }
        if (!found)
            return hwnd;
        Wnd *child = wget(found);
        *x -= child->x;
        *y -= child->y;
        hwnd = found;
    }
    return hwnd;
}
// A point of `from`'s client area in `to`'s client area, through their common top-level window
static void client_to_client(uint32_t from, uint32_t to, int *x, int *y) {
    Wnd *window = wget(from);
    for (int depth = 0; window && (window->style & WS_CHILD) && depth < 64; depth++) {
        *x += window->x;
        *y += window->y;
        window = wget(window->parent);
    }
    window = wget(to);
    for (int depth = 0; window && (window->style & WS_CHILD) && depth < 64; depth++) {
        *x -= window->x;
        *y -= window->y;
        window = wget(window->parent);
    }
}
static void route_input(Msg *message) {
    if (message->msg >= WM_KEYFIRST && message->msg <= WM_KEYLAST) {
        if (focus_window && is_descendant(focus_window, message->hwnd))
            message->hwnd = focus_window;
        return;
    }
    // the wheel's position is in screen coordinates, and Windows sends it to the focus window
    if (message->msg == WM_MOUSEWHEEL) {
        if (focus_window && is_descendant(focus_window, message->hwnd))
            message->hwnd = focus_window;
        return;
    }
    if (message->msg < WM_MOUSEFIRST || message->msg > WM_MOUSELAST)
        return;
    int x = (int16_t)(message->lp & 0xFFFF);
    int y = (int16_t)(message->lp >> 16);
    uint32_t target;
    if (capture && (capture == message->hwnd || is_descendant(capture, message->hwnd))) {
        target = capture;
        client_to_client(message->hwnd, target, &x, &y);
    } else
        target = child_at(message->hwnd, &x, &y);
    if (target == message->hwnd)
        return;
    message->hwnd = target;
    message->lp = (uint32_t)(x & 0xFFFF) | ((uint32_t)(y & 0xFFFF) << 16);
}
// The calling thread's next message: a posted one (delivered to the window Windows would give it, with
// RT_F2_INPUT_ROUTING), else a due timer's WM_TIMER
static int queue_take(Msg *message, int remove) {
    if (queue_take_posted(message, remove)) {
        if (rt_game.features2 & RT_F2_INPUT_ROUTING)
            route_input(message);
        return 1;
    }
    return due_timer(message);
}
static void write_message(uint32_t msg_addr, const Msg *message) {
    wr32(msg_addr + MSG_HWND, message->hwnd);
    wr32(msg_addr + MSG_MESSAGE, message->msg);
    wr32(msg_addr + MSG_WPARAM, message->wp);
    wr32(msg_addr + MSG_LPARAM, message->lp);
    wr32(msg_addr + MSG_TIME, (uint32_t)(host_uptime_ns() / 1000000));
    wr32(msg_addr + MSG_PT_X, (uint32_t)rt_mouse_x);
    wr32(msg_addr + MSG_PT_Y, (uint32_t)rt_mouse_y);
}
SHIM(user32_GetInputState, 0) {
    pthread_mutex_lock(&queue_mutex);
    int pending = queue_count > 0;
    pthread_mutex_unlock(&queue_mutex);
    return (uint32_t)pending;
}
// DispatchMessage: a WM_TIMER with a procedure goes to it, everything else to the window's procedure
static uint32_t dispatch(CPU *c, uint32_t msg_addr) {
    uint32_t hwnd = rd32(msg_addr + MSG_HWND);
    uint32_t msg = rd32(msg_addr + MSG_MESSAGE);
    uint32_t wp = rd32(msg_addr + MSG_WPARAM);
    uint32_t lp = rd32(msg_addr + MSG_LPARAM);
    if (msg == WM_TIMER && lp) {
        uint32_t args[4] = { hwnd, msg, wp, (uint32_t)(host_uptime_ns() / 1000000) };
        return guest_call(c, lp, 4, args);
    }
    return send(c, hwnd, msg, wp, lp);
}
SHIM(user32_PostMessageA, 4) {
    rt_post_message(ARG(0), ARG(1), ARG(2), ARG(3));
    return 1;
}
// MDI frames and children aren't emulated: they handle messages like any window
SHIM(user32_DefFrameProcA, 5) {
    return ARG(2) == WM_NCCREATE ? 1 : 0;
}
SHIM(user32_DefFrameProcW, 5) {
    return ARG(2) == WM_NCCREATE ? 1 : 0;
}
SHIM(user32_DefMDIChildProcA, 4) {
    return ARG(1) == WM_NCCREATE ? 1 : 0;
}
SHIM(user32_DefMDIChildProcW, 4) {
    return ARG(1) == WM_NCCREATE ? 1 : 0;
}
SHIM(user32_TranslateMDISysAccel, 2) {
    return 0;
}
SHIM(user32_IsDialogMessageW, 2) {
    return 0;
}
void I_kernel32_WaitForMultipleObjects(CPU *c);
#define WAIT_TIMEOUT 0x102
#define INFINITE 0xFFFFFFFFu
// (count, handles, wait all, milliseconds, wake mask): an object, or WAIT_OBJECT_0 + count when a message is waiting
SHIM(user32_MsgWaitForMultipleObjects, 5) {
    uint32_t count = ARG(0);
    uint32_t milliseconds = ARG(3);
    uint64_t deadline = host_uptime_ns() + (uint64_t)milliseconds * 1000000ull;
    for (;;) {
        if (count) {
            uint32_t args[4] = { count, ARG(1), ARG(2), 0 };
            uint32_t result = guest_call(c, rt_host_fn(I_kernel32_WaitForMultipleObjects, "WaitForMultipleObjects"), 4, args);
            if (result != WAIT_TIMEOUT)
                return result;
        }
        Msg message;
        if (queue_take(&message, 0))
            return count;
        if (milliseconds != INFINITE && host_uptime_ns() >= deadline)
            return WAIT_TIMEOUT;
        usleep(1000);
    }
}

// ---------------- the keyboard ----------------
#define VK_LBUTTON 1
#define VK_RBUTTON 2
#define VK_MBUTTON 4
// MapVirtualKey: virtual key <-> scan code (set 1, US layout) and virtual key -> character
#define MAPVK_VK_TO_VSC 0
#define MAPVK_VSC_TO_VK 1
#define MAPVK_VK_TO_CHAR 2
static const struct {
    uint8_t vk, scan;
} scan_codes[] = {
    { 0x1B, 0x01 }, { '1', 0x02 }, { '2', 0x03 }, { '3', 0x04 }, { '4', 0x05 }, { '5', 0x06 }, { '6', 0x07 },
    { '7', 0x08 }, { '8', 0x09 }, { '9', 0x0A }, { '0', 0x0B }, { 0x08, 0x0E }, { 0x09, 0x0F }, { 'Q', 0x10 },
    { 'W', 0x11 }, { 'E', 0x12 }, { 'R', 0x13 }, { 'T', 0x14 }, { 'Y', 0x15 }, { 'U', 0x16 }, { 'I', 0x17 },
    { 'O', 0x18 }, { 'P', 0x19 }, { 0x0D, 0x1C }, { 0x11, 0x1D }, { 'A', 0x1E }, { 'S', 0x1F }, { 'D', 0x20 },
    { 'F', 0x21 }, { 'G', 0x22 }, { 'H', 0x23 }, { 'J', 0x24 }, { 'K', 0x25 }, { 'L', 0x26 }, { 0x10, 0x2A },
    { 'Z', 0x2C }, { 'X', 0x2D }, { 'C', 0x2E }, { 'V', 0x2F }, { 'B', 0x30 }, { 'N', 0x31 }, { 'M', 0x32 },
    { 0x12, 0x38 }, { 0x20, 0x39 }, { 0x14, 0x3A }, { 0x70, 0x3B }, { 0x71, 0x3C }, { 0x72, 0x3D }, { 0x73, 0x3E },
    { 0x74, 0x3F }, { 0x75, 0x40 }, { 0x76, 0x41 }, { 0x77, 0x42 }, { 0x78, 0x43 }, { 0x79, 0x44 }, { 0x26, 0x48 },
    { 0x25, 0x4B }, { 0x27, 0x4D }, { 0x28, 0x50 }, { 0x7A, 0x57 }, { 0x7B, 0x58 },
};

// ---------------- menus ----------------
// Menus are handles with no items: the game's window has no menu bar on macOS
#define MENU_HANDLE_BASE 0x30100u
static uint32_t new_menu(void) {
    static uint32_t next = MENU_HANDLE_BASE;
    return __atomic_fetch_add(&next, 1, __ATOMIC_SEQ_CST);
}
SHIM(user32_LoadMenuA, 2) {
    return new_menu();
}
SHIM(user32_LoadMenuW, 2) {
    return new_menu();
}
SHIM(user32_LoadMenuIndirectW, 1) {
    return new_menu();
}
SHIM(user32_DestroyMenu, 1) {
    return 1;
}
SHIM(user32_GetMenu, 1) {
    Wnd *window = wget(ARG(0));
    return window ? window->menu : 0;
}
SHIM(user32_SetMenu, 2) {
    Wnd *window = wget(ARG(0));
    if (!window)
        return 0;
    window->menu = ARG(1);
    return 1;
}
SHIM(user32_DrawMenuBar, 1) {
    return 1;
}
SHIM(user32_GetSubMenu, 2) {
    return 0;
}
SHIM(user32_GetMenuItemCount, 1) {
    return 0;
}
SHIM(user32_GetMenuItemID, 2) {
    return 0xFFFFFFFFu;
}
SHIM(user32_GetMenuState, 3) {
    return 0xFFFFFFFFu;   // no such item
}
SHIM(user32_GetMenuStringW, 5) {
    if (ARG(2) && ARG(3))
        wr16(ARG(2), 0);
    return 0;
}
SHIM(user32_CheckMenuItem, 3) {
    return 0xFFFFFFFFu;
}
SHIM(user32_ModifyMenuW, 5) {
    return 1;
}

// ---------------- dialogs ----------------
// Dialog boxes aren't emulated: they fail as if their template were missing, and say so in the log
#define DIALOG_FAILED 0xFFFFFFFFu
static uint32_t refuse_dialog(CPU *c, const char *function) {
    rt_log("[user32] %s from 0x%x: dialog boxes aren't supported", function, rd32(c->esp));
    return DIALOG_FAILED;
}
SHIM(user32_DialogBoxParamA, 5) {
    return refuse_dialog(c, "DialogBoxParamA");
}
SHIM(user32_DialogBoxIndirectParamA, 5) {
    return refuse_dialog(c, "DialogBoxIndirectParamA");
}
SHIM(user32_DialogBoxIndirectParamW, 5) {
    return refuse_dialog(c, "DialogBoxIndirectParamW");
}
SHIM(user32_CreateDialogParamA, 5) {
    refuse_dialog(c, "CreateDialogParamA");
    return 0;
}
SHIM(user32_CreateDialogParamW, 5) {
    refuse_dialog(c, "CreateDialogParamW");
    return 0;
}
SHIM(user32_CreateDialogIndirectParamA, 5) {
    refuse_dialog(c, "CreateDialogIndirectParamA");
    return 0;
}
SHIM(user32_CreateDialogIndirectParamW, 5) {
    refuse_dialog(c, "CreateDialogIndirectParamW");
    return 0;
}
SHIM(user32_GetDlgItemInt, 4) {
    if (ARG(2))
        wr32(ARG(2), 0);
    return 0;
}
SHIM(user32_SetDlgItemInt, 4) {
    return 0;
}
SHIM(user32_GetDlgItemTextW, 4) {
    if (ARG(3))
        wr16(ARG(2), 0);
    return 0;
}
SHIM(user32_SetDlgItemTextA, 3) {
    return 0;
}
SHIM(user32_SendDlgItemMessageW, 5) {
    return 0;
}
SHIM(user32_CheckDlgButton, 3) {
    return 0;
}
SHIM(user32_CheckRadioButton, 4) {
    return 0;
}
SHIM(user32_IsDlgButtonChecked, 2) {
    return 0;
}
// A message box is logged and answered with its first button (IDOK, IDYES, IDABORT...)
static uint32_t first_button(uint32_t type) {
    static const uint32_t answers[] = { 1, 1, 3, 6, 6, 4, 2 };   // MB_OK OKCANCEL ABORTRETRYIGNORE YESNOCANCEL YESNO RETRYCANCEL CANCELTRYCONTINUE
    uint32_t buttons = type & 0xF;
    return buttons < 7 ? answers[buttons] : 1;
}

SHIM(user32_IsClipboardFormatAvailable, 1) {
    return 0;
}
SHIM(user32_CreateIconIndirect, 1) {
    return 0x20005;
}
SHIM(user32_DestroyIcon, 1) {
    return 1;
}

// ---------------- the display ----------------
#define MONITOR_HANDLE 0x70001u
// MONITORINFO(EX): size, monitor RECT, work RECT, flags, then (EX) the device name
#define MONITORINFOF_PRIMARY 1
#define MONITORINFOEX_SIZE 104
// EnumDisplaySettingsA: common modes, all 32 bits per pixel at 60 Hz, then the screen's own (also the current one)
#define ENUM_CURRENT_SETTINGS 0xFFFFFFFFu
#define DEVMODEA_SIZE 156
#define DM_BITSPERPEL 0x40000
#define DM_PELSWIDTH 0x80000
#define DM_PELSHEIGHT 0x100000
#define DM_DISPLAYFREQUENCY 0x400000
static void write_display_mode(uint32_t devmode, int width, int height) {
    memset(G2H(devmode), 0, DEVMODEA_SIZE);
    wr16(devmode + 36, DEVMODEA_SIZE);   // dmSize
    wr32(devmode + 40, DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY);
    wr32(devmode + 104, 32);
    wr32(devmode + 108, (uint32_t)width);
    wr32(devmode + 112, (uint32_t)height);
    wr32(devmode + 120, 60);
}
SHIM(user32_EnumDisplaySettingsA, 3) {
    static const int modes[][2] = { { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1280, 720 }, { 1280, 1024 },
                                    { 1600, 900 }, { 1920, 1080 } };
    int mode_count = (int)(sizeof modes / sizeof modes[0]);
    rt_update_screen_size();
    uint32_t number = ARG(1);
    if (number == ENUM_CURRENT_SETTINGS || number == (uint32_t)mode_count) {
        write_display_mode(ARG(2), rt_screen_w, rt_screen_h);
        return 1;
    }
    if (number > (uint32_t)mode_count)
        return 0;
    write_display_mode(ARG(2), modes[number][0], modes[number][1]);
    return 1;
}
// The display mode never changes: a fullscreen game fills the screen at its own size
SHIM(user32_ChangeDisplaySettingsA, 2) {
    return 0;   // DISP_CHANGE_SUCCESSFUL
}

// ---------------- strings ----------------
SHIM(user32_OemToCharA, 2) {
    if (ARG(0) != ARG(1))
        strcpy((char *)G2H(ARG(1)), STR(0));
    return 1;
}
SHIM(user32_SetLastErrorEx, 2) {
    LAST_ERROR = ARG(0);
    return 0;
}

// wsprintf: the C runtime's printf conversions that Windows supports (no floating point), arguments from the stack
static size_t format_number(char *out, size_t size, char conversion, uint32_t value, const char *flags, int width,
                            int precision) {
    char format[32];
    snprintf(format, sizeof format, "%%%s%s%s%c", flags, width >= 0 ? "*" : "", precision >= 0 ? ".*" : "", conversion);
    int32_t signed_value = (int32_t)value;
    if (width >= 0 && precision >= 0)
        return (size_t)snprintf(out, size, format, width, precision, conversion == 'd' || conversion == 'i' ? signed_value : (int32_t)value);
    if (width >= 0)
        return (size_t)snprintf(out, size, format, width, conversion == 'd' || conversion == 'i' ? signed_value : (int32_t)value);
    if (precision >= 0)
        return (size_t)snprintf(out, size, format, precision, conversion == 'd' || conversion == 'i' ? signed_value : (int32_t)value);
    return (size_t)snprintf(out, size, format, conversion == 'd' || conversion == 'i' ? signed_value : (int32_t)value);
}
// Formats into a UTF-8 host string; %s is the call's own width (narrow for A, wide for W), %S the other
static void windows_format(CPU *c, const char *format, int first_argument, int wide, char *out, size_t size) {
    size_t used = 0;
    int argument = first_argument;
    for (const char *cursor = format; *cursor && used + 1 < size; cursor++) {
        if (*cursor != '%') {
            out[used++] = *cursor;
            continue;
        }
        cursor++;
        if (*cursor == '%') {
            out[used++] = '%';
            continue;
        }
        char flags[8] = "";
        size_t flag_count = 0;
        while (strchr("-+ #0", *cursor) && *cursor && flag_count + 1 < sizeof flags)
            flags[flag_count++] = *cursor++;
        int width = -1;
        if (isdigit((unsigned char)*cursor)) {
            width = 0;
            while (isdigit((unsigned char)*cursor))
                width = width * 10 + (*cursor++ - '0');
        }
        int precision = -1;
        if (*cursor == '.') {
            cursor++;
            precision = 0;
            while (isdigit((unsigned char)*cursor))
                precision = precision * 10 + (*cursor++ - '0');
        }
        int wide_string = wide;
        while (*cursor == 'l' || *cursor == 'h' || *cursor == 'w') {
            if (*cursor == 'h')
                wide_string = 0;
            else if (*cursor == 'w' || *cursor == 'l')
                wide_string = *cursor == 'w' ? 1 : wide_string;
            cursor++;
        }
        if (!*cursor)
            break;
        char conversion = *cursor;
        uint32_t value = ARG(argument);
        argument++;
        char piece[1024];
        piece[0] = 0;
        switch (conversion) {
        case 'd':
        case 'i':
        case 'u':
        case 'x':
        case 'X':
            format_number(piece, sizeof piece, conversion, value, flags, width, precision);
            break;
        case 'c':
        case 'C':
            snprintf(piece, sizeof piece, "%c", (char)value);
            break;
        case 's':
        case 'S': {
            int string_is_wide = conversion == 'S' ? !wide_string : wide_string;
            char text[1024];
            if (!value)
                snprintf(text, sizeof text, "(null)");
            else if (string_is_wide)
                w_to_utf8(G2H(value), text, sizeof text);
            else
                snprintf(text, sizeof text, "%s", (const char *)G2H(value));
            snprintf(piece, sizeof piece, flags[0] == '-' ? "%-*.*s" : "%*.*s", width < 0 ? 0 : width,
                     precision < 0 ? (int)sizeof text : precision, text);
            break;
        }
        default:
            snprintf(piece, sizeof piece, "%%%c", conversion);
            argument--;
            break;
        }
        for (const char *p = piece; *p && used + 1 < size; p++)
            out[used++] = *p;
    }
    out[used] = 0;
}
// (buffer, format, ...): cdecl; the length written
#define WSPRINTF_MAX 1024
CSHIM(user32_wsprintfA) {
    char text[WSPRINTF_MAX * 4];
    windows_format(c, STR(1), 2, 0, text, sizeof text);
    size_t length = strlen(text) < WSPRINTF_MAX - 1 ? strlen(text) : WSPRINTF_MAX - 1;
    memcpy(G2H(ARG(0)), text, length);
    wr8(ARG(0) + (uint32_t)length, 0);
    return (uint32_t)length;
}
CSHIM(user32_wsprintfW) {
    char format[WSPRINTF_MAX * 4];
    char text[WSPRINTF_MAX * 4];
    uint16_t wide[WSPRINTF_MAX];
    w_to_utf8(WSTR(1), format, sizeof format);
    windows_format(c, format, 2, 1, text, sizeof text);
    utf8_to_w(text, wide, WSPRINTF_MAX);
    size_t length = w_len(wide);
    memcpy(G2H(ARG(0)), wide, 2 * (length + 1));
    return (uint32_t)length;
}

// ---------------- batch 4 (BioShock Remastered) ----------------
void I_user32_ToUnicodeEx(CPU *); void I_user32_SetWindowPos(CPU *); void I_user32_EnumDisplaySettingsW(CPU *);
SHIM(user32_FindWindowExA, 4) {   // no other windows to find, as FindWindowA
    return 0;
}
SHIM(user32_FindWindowExW, 4) {
    return 0;
}
SHIM(user32_CallWindowProcA, 5) {
    uint32_t args[4] = { ARG(1), ARG(2), ARG(3), ARG(4) };
    return ARG(0) ? guest_call(c, ARG(0), 4, args) : 0;
}
// (device, mode, DEVMODEW *, flags): as EnumDisplaySettingsW
SHIM(user32_EnumDisplaySettingsExW, 4) {
    uint32_t args[3] = { ARG(0), ARG(1), ARG(2) };
    return rt_call_shim(c, I_user32_EnumDisplaySettingsW, 3, args);
}
SHIM(user32_ChangeDisplaySettingsExW, 5) {   // DISP_CHANGE_SUCCESSFUL: the game stays in a window
    return 0;
}
// (dc, clip, callback, data): the one monitor (MonitorFromWindow's handle), its rectangle, until the callback stops
SHIM(user32_EnumDisplayMonitors, 4) {
    screen();
    uint32_t rect = gmalloc(16);
    wr_rect(rect, 0, 0, rt_screen_w, rt_screen_h);
    uint32_t args[4] = { 0x50001, 0, rect, ARG(3) };
    if (ARG(2))
        guest_call(c, ARG(2), 4, args);
    gfree(rect);
    return 1;
}
// (window, x, y, width, height, repaint): SetWindowPos with SWP_NOZORDER | SWP_NOACTIVATE
SHIM(user32_MoveWindow, 6) {
    uint32_t args[7] = { ARG(0), 0, ARG(1), ARG(2), ARG(3), ARG(4), 0x14 };
    return rt_call_shim(c, I_user32_SetWindowPos, 7, args);
}
// registered messages: the same number for the same name, from 0xC000 as on Windows
static uint32_t register_message(const char *name) {
    static char names[64][64];
    static int count;
    static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mutex);
    int i = 0;
    while (i < count && strcasecmp(names[i], name))
        i++;
    if (i == count && count < 64)
        snprintf(names[count++], sizeof names[0], "%s", name);
    pthread_mutex_unlock(&mutex);
    return 0xC000u + (uint32_t)i;
}
SHIM(user32_RegisterWindowMessageA, 1) {
    return register_message(STR(0));
}
SHIM(user32_RegisterWindowMessageW, 1) {
    char name[64];
    w_to_utf8(WSTR(0), name, sizeof name);
    return register_message(name);
}
// (window, message, wparam, lparam, flags, timeout, result *): sent at once, so it never times out
SHIM(user32_SendMessageTimeoutW, 7) {
    uint32_t result = send(c, ARG(0), ARG(1), ARG(2), ARG(3));
    if (ARG(6))
        wr32(ARG(6), result);
    return 1;
}
// (vk, scan, key state, buffer, size, flags): as ToUnicodeEx with the current layout
SHIM(user32_ToUnicode, 6) {
    uint32_t args[7] = { ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), 0 };
    return rt_call_shim(c, I_user32_ToUnicodeEx, 7, args);
}
// (lparam, buffer, size): the key's name, as a key-binding screen shows it; lparam bits 16-23 are the scan code,
// bit 24 the extended flag
SHIM(user32_GetKeyNameTextW, 3) {
    uint32_t scan = (ARG(0) >> 16) & 0xFF;
    int extended = (ARG(0) >> 24) & 1;
    uint32_t vk = 0;
    for (int i = 1; i < 256 && !vk; i++)
        if (vk_scan[i] == scan)
            vk = (uint32_t)i;
    static const struct { uint8_t scan; const char *name, *extended_name; } names[] = {
        { 0x01, "Esc", NULL }, { 0x0E, "Backspace", NULL }, { 0x0F, "Tab", NULL }, { 0x1C, "Enter", "Num Enter" },
        { 0x1D, "Ctrl", "Right Ctrl" }, { 0x2A, "Shift", NULL }, { 0x36, "Right Shift", NULL },
        { 0x38, "Alt", "Right Alt" }, { 0x39, "Space", NULL }, { 0x3A, "Caps Lock", NULL },
        { 0x47, "Num 7", "Home" }, { 0x48, "Num 8", "Up" }, { 0x49, "Num 9", "Page Up" }, { 0x4B, "Num 4", "Left" },
        { 0x4D, "Num 6", "Right" }, { 0x4F, "Num 1", "End" }, { 0x50, "Num 2", "Down" },
        { 0x51, "Num 3", "Page Down" }, { 0x52, "Num 0", "Insert" }, { 0x53, "Num Del", "Delete" },
    };
    char name[32] = "";
    for (size_t i = 0; i < sizeof names / sizeof names[0] && !name[0]; i++)
        if (names[i].scan == scan)
            snprintf(name, sizeof name, "%s", extended && names[i].extended_name ? names[i].extended_name : names[i].name);
    if (!name[0] && scan >= 0x3B && scan <= 0x44)
        snprintf(name, sizeof name, "F%u", scan - 0x3B + 1);
    if (!name[0] && (scan == 0x57 || scan == 0x58))
        snprintf(name, sizeof name, "F%u", scan - 0x57 + 11);
    if (!name[0] && vk) {
        uint32_t ch = vk_char(vk, 0);
        if (ch > ' ' && ch < 0x7F)
            snprintf(name, sizeof name, "%c", ch >= 'a' && ch <= 'z' ? (char)(ch - 32) : (char)ch);
    }
    uint16_t wide[32];
    utf8_to_w(name, wide, 32);
    uint32_t length = (uint32_t)w_len(wide);
    if (!ARG(1) || !ARG(2))
        return 0;
    if (length >= ARG(2))
        length = ARG(2) - 1;
    memcpy(G2H(ARG(1)), wide, 2 * length);
    wr16(ARG(1) + 2 * length, 0);
    return length;
}
// Raw input isn't available: registering fails, so a game reads the mouse and keyboard from window messages or
// DirectInput instead
#define ERROR_CALL_NOT_IMPLEMENTED 120
SHIM(user32_RegisterRawInputDevices, 3) {
    LAST_ERROR = ERROR_CALL_NOT_IMPLEMENTED;
    return 0;
}
SHIM(user32_GetRawInputDeviceList, 3) {   // (list, count *, size): no devices
    if (ARG(1))
        wr32(ARG(1), 0);
    return 0;
}
SHIM(user32_GetRawInputData, 5) {
    return 0xFFFFFFFFu;
}
SHIM(user32_GetRawInputDeviceInfoA, 4) {
    return 0xFFFFFFFFu;
}
SHIM(user32_GetMessageTime, 0) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)((uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000);
}
SHIM(user32_WaitMessage, 0) {   // a short sleep: the caller looks at its queue again
    usleep(1000);
    return 1;
}
// windows' class information, menus, icons, layering, focus and drawing that the game's window doesn't use: they
// report success without doing anything, or nothing found
SHIM(user32_GetClassInfoExA, 3) { LAST_ERROR = 1411; return 0; }   // ERROR_CLASS_DOES_NOT_EXIST
SHIM(user32_GetClassInfoExW, 3) { LAST_ERROR = 1411; return 0; }
SHIM(user32_GetClassLongW, 2) { return 0; }
SHIM(user32_SetClassLongA, 3) { return 0; }
SHIM(user32_SetClassLongW, 3) { return 0; }
SHIM(user32_GetDlgCtrlID, 1) { return 0; }
SHIM(user32_GetIconInfo, 2) { return 0; }
SHIM(user32_DrawIcon, 4) { return 1; }
SHIM(user32_DrawTextA, 5) { return 0; }
SHIM(user32_DrawTextW, 5) { return 0; }
SHIM(user32_DrawTextExA, 6) { return 0; }
SHIM(user32_GetSysColorBrush, 1) { return 0x30010u + (ARG(0) & 0x1F); }
SHIM(user32_CreatePopupMenu, 0) { return 0x60001; }
SHIM(user32_AppendMenuW, 4) { return 1; }
SHIM(user32_InsertMenuItemA, 4) { return 1; }
SHIM(user32_GetMenuItemInfoA, 4) { return 0; }
SHIM(user32_GetMenuItemInfoW, 4) { return 0; }
SHIM(user32_SetMenuItemInfoA, 4) { return 1; }
SHIM(user32_SetMenuItemInfoW, 4) { return 1; }
SHIM(user32_TrackPopupMenu, 7) { return 0; }
SHIM(user32_GetLayeredWindowAttributes, 4) { return 0; }
SHIM(user32_SetLayeredWindowAttributes, 4) { return 1; }
SHIM(user32_EnableWindow, 2) { return 0; }   // it was enabled
SHIM(user32_IsWindowEnabled, 1) { return 1; }
SHIM(user32_BringWindowToTop, 1) { return 1; }
SHIM(user32_SetParent, 2) { return 0; }
SHIM(user32_AttachThreadInput, 3) { return 1; }
SHIM(user32_FlashWindow, 2) { return 0; }
SHIM(user32_MessageBeep, 1) { return 1; }
SHIM(user32_TrackMouseEvent, 1) { return 1; }
SHIM(user32_ValidateRect, 2) { return 1; }
SHIM(user32_WindowFromPoint, 2) { return 0; }   // POINT by value: two stack slots
SHIM(user32_SetKeyboardState, 1) { return 1; }
SHIM(user32_keybd_event, 4) { return 0; }
SHIM(user32_MonitorFromPoint, 3) {   // (POINT by value: two slots, flags): the one monitor
    return 0x50001;
}
SHIM(user32_CharLowerBuffA, 2) {   // (text, length): in place, ASCII
    for (uint32_t k = 0; k < ARG(1); k++)
        wr8(ARG(0) + k, (uint8_t)tolower(rd8(ARG(0) + k)));
    return ARG(1);
}
