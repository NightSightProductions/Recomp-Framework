// user32 windowing: window classes, HWNDs, per-thread message queues, window procedures, geometry,
// focus, cursor and keyboard state. Top-level windows are host windows (cocoa.c); child and message-only
// windows exist only here. Coordinates are pixels, Windows-style (top-left of the primary display).
//
// AppKit events become posted messages during PeekMessage/GetMessage on the main thread.
// Messages the system sends synchronously on Windows (WM_SIZE, WM_ACTIVATE...) are posted instead.
// TranslateMessage is a no-op: WM_CHAR/WM_SYSCHAR are posted right after their WM_KEYDOWN.
#include "rt.h"
#include "host/time.h"
#include "cocoa.h"
#include "game.h"
#include <pthread.h>
#include <unistd.h>
#include <strings.h>
#include <time.h>

enum {
    WM_CREATE = 1,
    WM_DESTROY = 2,
    WM_MOVE = 3,
    WM_SIZE = 5,
    WM_ACTIVATE = 6,
    WM_SETFOCUS = 7,
    WM_KILLFOCUS = 8,
    WM_SETTEXT = 0xC,
    WM_GETTEXT = 0xD,
    WM_GETTEXTLENGTH = 0xE,
    WM_PAINT = 0xF,
    WM_CLOSE = 0x10,
    WM_QUIT = 0x12,
    WM_ERASEBKGND = 0x14,
    WM_SHOWWINDOW = 0x18,
    WM_ACTIVATEAPP = 0x1C,
    WM_SETCURSOR = 0x20,
    WM_MOUSEACTIVATE = 0x21,
    WM_NCCREATE = 0x81,
    WM_NCDESTROY = 0x82,
    WM_NCHITTEST = 0x84,
    WM_NCACTIVATE = 0x86,
    WM_KEYDOWN = 0x100,
    WM_KEYUP = 0x101,
    WM_CHAR = 0x102,
    WM_SYSKEYDOWN = 0x104,
    WM_SYSKEYUP = 0x105,
    WM_SYSCHAR = 0x106,
    WM_SYSCOMMAND = 0x112,
    WM_TIMER = 0x113,
    WM_MOUSEMOVE = 0x200,
};
#define WS_POPUP 0x80000000u
#define WS_CHILD 0x40000000u
#define WS_MINIMIZE 0x20000000u
#define WS_VISIBLE 0x10000000u
#define WS_DISABLED 0x08000000u
#define WS_MAXIMIZE 0x01000000u
#define WS_CAPTION 0x00C00000u
#define WS_THICKFRAME 0x00040000u
#define WS_MINIMIZEBOX 0x00020000u
#define CW_USEDEFAULT ((int32_t)0x80000000)
#define DESKTOP_HWND 0x10010ull
#define HWND_MESSAGE ((uint64_t)-3)
#define HWND_BROADCAST 0xFFFFull
#define HWND_BASE 0x100000ull
#define MAX_WINDOWS 4096

// ShowWindow commands
enum {
    SW_HIDE = 0,
    SW_SHOWNORMAL = 1,
    SW_SHOWMINIMIZED = 2,
    SW_SHOWMAXIMIZED = 3,
    SW_SHOWNOACTIVATE = 4,
    SW_SHOW = 5,
    SW_MINIMIZE = 6,
    SW_SHOWMINNOACTIVE = 7,
    SW_SHOWNA = 8,
    SW_RESTORE = 9,
};
// SetWindowPos flags
enum {
    SWP_NOSIZE = 0x1,
    SWP_NOMOVE = 0x2,
    SWP_NOZORDER = 0x4,
    SWP_NOACTIVATE = 0x10,
    SWP_FRAMECHANGED = 0x20,
    SWP_SHOWWINDOW = 0x40,
    SWP_HIDEWINDOW = 0x80,
};
enum {
    ERROR_INVALID_WINDOW_HANDLE = 1400,
    ERROR_CANNOT_FIND_WND_CLASS = 1407,
    ERROR_CLASS_ALREADY_EXISTS = 1410,
    ERROR_CLASS_DOES_NOT_EXIST = 1411,
    ERROR_INVALID_INDEX = 1413,
};

// A message parameter holding two 16-bit values (sizes, positions): low in bits 0-15, high in bits 16-31.
static inline uint64_t make_param(int32_t low, int32_t high) {
    return (uint64_t)(uint16_t)low | (uint64_t)(uint16_t)high << 16;
}

int rt_primary_rect(int32_t rect[4]);   // display.c
void rt_raw_key(uint32_t scan, int extended, uint32_t vk, int down);   // rawinput.c

// ---------------- classes ----------------
typedef struct WClass {
    char *name;
    uint16_t atom;
    uint32_t style;
    uint64_t proc;
    uint64_t inst;
    uint64_t icon;
    uint64_t cursor;
    uint64_t brush;
    uint64_t menu;
    uint64_t iconsm;
    int32_t cls_extra;
    int32_t wnd_extra;
    uint8_t *extra;
    int unicode;
} WClass;
static WClass *classes[512];
static int nclasses;
static pthread_mutex_t windows_mutex = PTHREAD_MUTEX_INITIALIZER;

static char *str_arg(uint64_t address, int wide) {
    return wide ? w16_to_utf8(PTR(address)) : strdup(PTR(address));
}
static WClass *builtin_class(uint64_t name, int wide);
// class name argument: string, or an atom in the low word
static WClass *class_find(uint64_t name, int wide) {
    WClass *found = NULL;
    pthread_mutex_lock(&windows_mutex);
    if (name && name < 0x10000) {
        for (int i = 0; i < nclasses; i++)
            if (classes[i]->atom == (uint16_t)name)
                found = classes[i];
    } else if (name) {
        char *name_utf8 = str_arg(name, wide);
        for (int i = 0; i < nclasses; i++)
            if (!strcasecmp(classes[i]->name, name_utf8))
                found = classes[i];
        free(name_utf8);
    }
    pthread_mutex_unlock(&windows_mutex);
    if (!found && name >= 0x10000)
        found = builtin_class(name, wide);
    return found;
}
// WNDCLASS: style +0, proc +8, cls_extra +16, wnd_extra +20, inst +24, icon +32, cursor +40, brush +48, menu +56,
// name +64
// WNDCLASSEX: cbSize +0, style +4, then the same from +8, iconsm +72
#define WNDCLASS_STYLE 0
#define WNDCLASSEX_STYLE 4
#define WNDCLASS_PROC 8
#define WNDCLASS_CLS_EXTRA 16
#define WNDCLASS_WND_EXTRA 20
#define WNDCLASS_INSTANCE 24
#define WNDCLASS_ICON 32
#define WNDCLASS_CURSOR 40
#define WNDCLASS_BRUSH 48
#define WNDCLASS_MENU 56
#define WNDCLASS_NAME 64
#define WNDCLASSEX_ICON_SMALL 72
static uint16_t register_class(uint64_t wndclass, int is_ex, int wide) {
    uint64_t name = rd64(wndclass + WNDCLASS_NAME);
    if (class_find(name, wide)) {
        set_last_error(ERROR_CLASS_ALREADY_EXISTS);
        return 0;
    }
    WClass *cls = calloc(1, sizeof *cls);
    cls->style = rd32(wndclass + (is_ex ? WNDCLASSEX_STYLE : WNDCLASS_STYLE));
    cls->proc = rd64(wndclass + WNDCLASS_PROC);
    cls->cls_extra = (int32_t)rd32(wndclass + WNDCLASS_CLS_EXTRA);
    cls->wnd_extra = (int32_t)rd32(wndclass + WNDCLASS_WND_EXTRA);
    cls->inst = rd64(wndclass + WNDCLASS_INSTANCE);
    cls->icon = rd64(wndclass + WNDCLASS_ICON);
    cls->cursor = rd64(wndclass + WNDCLASS_CURSOR);
    cls->brush = rd64(wndclass + WNDCLASS_BRUSH);
    cls->menu = rd64(wndclass + WNDCLASS_MENU);
    cls->iconsm = is_ex ? rd64(wndclass + WNDCLASSEX_ICON_SMALL) : 0;
    cls->unicode = wide;
    if (cls->cls_extra > 0)
        cls->extra = calloc(1, (size_t)cls->cls_extra);
    char buf[16];
    if (name < 0x10000) {
        snprintf(buf, sizeof buf, "#%u", (unsigned)name);
        cls->name = strdup(buf);
    } else
        cls->name = str_arg(name, wide);
    pthread_mutex_lock(&windows_mutex);
    cls->atom = (uint16_t)(0xC000 + nclasses);
    if (nclasses < 512)
        classes[nclasses++] = cls;
    pthread_mutex_unlock(&windows_mutex);
    return cls->atom;
}
// System control classes (the console window's edit box and buttons): plain windows run by DefWindowProc.
static WClass *builtin_class(uint64_t name, int wide) {
    // clang-format off
    static const char *const system_classes[] = {
        "edit", "button", "static", "listbox", "combobox", "scrollbar", "richedit20a", "richedit20w",
        "msctls_progress32",
    };
    // clang-format on
    char *name_utf8 = str_arg(name, wide);
    WClass *cls = NULL;
    for (size_t i = 0; i < sizeof system_classes / sizeof *system_classes; i++)
        if (!strcasecmp(name_utf8, system_classes[i])) {
            extern void I_user32_dll_DefWindowProcW(CPU *);
            cls = calloc(1, sizeof *cls);
            cls->name = strdup(system_classes[i]);
            cls->proc = rt_host_fn(I_user32_dll_DefWindowProcW, "user32.dll!DefWindowProcW");
            cls->unicode = 1;
            pthread_mutex_lock(&windows_mutex);
            cls->atom = (uint16_t)(0xC000 + nclasses);
            if (nclasses < 512)
                classes[nclasses++] = cls;
            pthread_mutex_unlock(&windows_mutex);
            break;
        }
    free(name_utf8);
    return cls;
}
void I_user32_dll_RegisterClassA(CPU *c) {
    RET(register_class(A0, 0, 0));
}
void I_user32_dll_RegisterClassW(CPU *c) {
    RET(register_class(A0, 0, 1));
}
void I_user32_dll_RegisterClassExA(CPU *c) {
    RET(register_class(A0, 1, 0));
}
void I_user32_dll_RegisterClassExW(CPU *c) {
    RET(register_class(A0, 1, 1));
}
void I_user32_dll_UnregisterClassA(CPU *c) {
    RET(1);
}
void I_user32_dll_UnregisterClassW(CPU *c) {
    RET(1);
}
static void fill_class(uint64_t wndclass, WClass *cls, int is_ex) {
    if (is_ex)
        wr32(wndclass + WNDCLASSEX_STYLE, cls->style);
    else
        wr32(wndclass + WNDCLASS_STYLE, cls->style);
    wr64(wndclass + WNDCLASS_PROC, cls->proc);
    wr32(wndclass + WNDCLASS_CLS_EXTRA, (uint32_t)cls->cls_extra);
    wr32(wndclass + WNDCLASS_WND_EXTRA, (uint32_t)cls->wnd_extra);
    wr64(wndclass + WNDCLASS_INSTANCE, cls->inst);
    wr64(wndclass + WNDCLASS_ICON, cls->icon);
    wr64(wndclass + WNDCLASS_CURSOR, cls->cursor);
    wr64(wndclass + WNDCLASS_BRUSH, cls->brush);
    wr64(wndclass + WNDCLASS_MENU, cls->menu);
    wr64(wndclass + WNDCLASS_NAME, cls->atom);
    if (is_ex)
        wr64(wndclass + WNDCLASSEX_ICON_SMALL, cls->iconsm);
}
// GetClassInfo[Ex](inst, name, WNDCLASS*)
static void class_info(CPU *c, int is_ex, int wide) {
    WClass *cls = class_find(A1, wide);
    if (!cls) {
        set_last_error(ERROR_CLASS_DOES_NOT_EXIST);
        RET(0);
        return;
    }
    fill_class(A2, cls, is_ex);
    RET(cls->atom);
}
void I_user32_dll_GetClassInfoA(CPU *c) {
    class_info(c, 0, 0);
}
void I_user32_dll_GetClassInfoW(CPU *c) {
    class_info(c, 0, 1);
}
void I_user32_dll_GetClassInfoExA(CPU *c) {
    class_info(c, 1, 0);
}
void I_user32_dll_GetClassInfoExW(CPU *c) {
    class_info(c, 1, 1);
}

// ---------------- windows ----------------
typedef struct {
    char *name;
    uint64_t atom;
    uint64_t value;
} Prop;
typedef struct Win {
    uint64_t hwnd;
    WClass *cls;
    uint64_t proc;
    uint64_t parent;
    uint64_t owner;
    uint64_t id;
    uint64_t inst;
    uint64_t userdata;
    uint32_t style;
    uint32_t exstyle;
    uint32_t tid;
    int unicode;
    int enabled;
    int visible;
    // client rect: screen pixels (top-level), parent client (child)
    int32_t x;
    int32_t y;
    int32_t cw;
    int32_t ch;
    uint8_t *extra;
    char *title;
    void *ns;
    Prop props[16];
    int nprops;
} Win;
static Win *wins[MAX_WINDOWS];
#ifdef RT_DXMT_GAMEPAD_RESCAN
// DXMT never creates a Vulkan surface. Remember its window separately, under windows_mutex.
static uint64_t gamepad_hwnd;
static int gamepad_pending;
#endif
static uint64_t g_active;
static uint64_t g_focus;
static uint64_t g_capture;
static uint64_t g_cursor;

static Win *win_get(uint64_t hwnd) {
    if (hwnd < HWND_BASE || (hwnd - HWND_BASE) % 16)
        return NULL;
    uint64_t slot = (hwnd - HWND_BASE) / 16;
    return slot < MAX_WINDOWS ? wins[slot] : NULL;
}
static int titled(uint32_t style) {
    return (style & WS_CAPTION) == WS_CAPTION;
}
static int toplevel(const Win *win) {
    return !(win->style & WS_CHILD);
}
static void insets(const Win *win, int *left, int *top, int *right, int *bottom) {
    if (win && !toplevel(win)) {
        *bottom = 0;
        *right = 0;
        *top = 0;
        *left = 0;
        return;
    }
    cocoa_frame_insets(titled(win ? win->style : WS_CAPTION), !!((win ? win->style : 0) & WS_THICKFRAME), left, top,
                       right, bottom);
}
// refresh the cached client rect of a top-level window from AppKit
static void sync_rect(Win *win) {
    if (win && win->ns)
        cocoa_window_get_client(win->ns, &win->x, &win->y, &win->cw, &win->ch);
}
static void client_origin(Win *win, int32_t *x, int32_t *y) {   // client top-left in screen pixels
    *x = 0;
    *y = 0;
    for (int depth = 0; win && depth < 32; depth++) {
        if (toplevel(win)) {
            sync_rect(win);
            *x += win->x;
            *y += win->y;
            return;
        }
        *x += win->x;
        *y += win->y;
        win = win_get(win->parent);
    }
}

// call a window procedure with the caller's CPU
static uint64_t call_proc(CPU *c, uint64_t proc, uint64_t hwnd, uint32_t msg, uint64_t wparam, uint64_t lparam) {
    if (!proc)
        return 0;
    uint64_t args[4] = { hwnd, msg, wparam, lparam };
    return guest_call(c, proc, 4, args);
}
static uint64_t send_msg(CPU *c, uint64_t hwnd, uint32_t msg, uint64_t wparam, uint64_t lparam) {
    Win *win = win_get(hwnd);
    return win ? call_proc(c, win->proc, hwnd, msg, wparam, lparam) : 0;
}

// ---------------- message queues ----------------
typedef struct {
    uint64_t hwnd;
    uint32_t msg;
    uint64_t wparam;
    uint64_t lparam;
    uint32_t time;
    int32_t x;
    int32_t y;
} QMsg;
typedef struct {
    uint32_t tid;
    QMsg *messages;
    int count;
    int capacity;
    int quit;
    uint32_t quit_code;
} Queue;
static Queue *queues[512];
static int nqueues;
static pthread_mutex_t queues_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t queues_cond = PTHREAD_COND_INITIALIZER;
static uint32_t last_time;
static int32_t last_x;
static int32_t last_y;
static uint32_t main_tid;   // thread that owns the AppKit windows

static uint32_t now_ms(void) {
    return (uint32_t)(host_uptime_ns() / 1000000);
}
static Queue *queue_for(uint32_t tid) {   // queues_mutex held
    for (int i = 0; i < nqueues; i++)
        if (queues[i]->tid == tid)
            return queues[i];
    if (nqueues == 512)
        return queues[0];
    Queue *queue = calloc(1, sizeof *queue);
    queue->tid = tid;
    queues[nqueues++] = queue;
    return queue;
}
static void post(uint32_t tid, uint64_t hwnd, uint32_t msg, uint64_t wparam, uint64_t lparam) {
    int x = 0;
    int y = 0;
    if (cocoa_active())
        cocoa_cursor_pos(&x, &y);
    pthread_mutex_lock(&queues_mutex);
    Queue *queue = queue_for(tid);
    if (msg == WM_MOUSEMOVE && queue->count && queue->messages[queue->count - 1].msg == WM_MOUSEMOVE &&
        queue->messages[queue->count - 1].hwnd == hwnd)
        queue->count--;   // coalesce
    if (queue->count == queue->capacity) {
        queue->capacity = queue->capacity ? queue->capacity * 2 : 64;
        queue->messages = realloc(queue->messages, sizeof(QMsg) * (size_t)queue->capacity);
    }
    queue->messages[queue->count++] = (QMsg){ hwnd, msg, wparam, lparam, now_ms(), x, y };
    pthread_cond_broadcast(&queues_cond);
    pthread_mutex_unlock(&queues_mutex);
}
static uint32_t owner_tid(uint64_t hwnd) {
    Win *win = win_get(hwnd);
    return win ? win->tid : main_tid;
}
static int is_descendant(uint64_t hwnd, uint64_t ancestor) {
    for (int depth = 0; depth < 32; depth++) {
        Win *win = win_get(hwnd);
        if (!win || !(win->style & WS_CHILD))
            return 0;
        hwnd = win->parent;
        if (hwnd == ancestor)
            return 1;
    }
    return 0;
}

// ---------------- timers ----------------
typedef struct {
    uint64_t hwnd;
    uint64_t id;
    uint64_t proc;
    uint32_t ms;
    uint32_t tid;
    uint64_t next;
    int used;
} Timer;
static Timer timers[128];
static uint64_t next_timer_id = 0x7E00;
// SetTimer(hwnd, id, ms, proc)
void I_user32_dll_SetTimer(CPU *c) {
    uint64_t hwnd = A0;
    uint64_t id = A1;
    uint32_t ms = (uint32_t)A2 < 10 ? 10 : (uint32_t)A2;
    pthread_mutex_lock(&queues_mutex);
    if (!hwnd)
        id = next_timer_id++;
    int slot = -1;
    for (int i = 0; i < 128; i++)
        if (timers[i].used && timers[i].hwnd == hwnd && timers[i].id == id)
            slot = i;
    for (int i = 0; slot < 0 && i < 128; i++)
        if (!timers[i].used)
            slot = i;
    if (slot >= 0)
        timers[slot] = (Timer){ hwnd, id, A3, ms, hwnd ? owner_tid(hwnd) : rt_thread_id(), now_ms() + ms, 1 };
    pthread_mutex_unlock(&queues_mutex);
    RET(slot >= 0 ? (id ? id : 1) : 0);
}
void I_user32_dll_KillTimer(CPU *c) {
    int killed = 0;
    pthread_mutex_lock(&queues_mutex);
    for (int i = 0; i < 128; i++)
        if (timers[i].used && timers[i].hwnd == A0 && timers[i].id == A1) {
            timers[i].used = 0;
            killed = 1;
        }
    pthread_mutex_unlock(&queues_mutex);
    RET(killed);
}

// MSG: hwnd +0, message +8, wParam +16, lParam +24, time +32, pt +36, lPrivate +44
#define MSG_HWND 0
#define MSG_MESSAGE 8
#define MSG_MESSAGE_PADDING 12
#define MSG_WPARAM 16
#define MSG_LPARAM 24
#define MSG_TIME 32
#define MSG_PT_X 36
#define MSG_PT_Y 40
#define MSG_PRIVATE 44
#define MSG_SIZE 48
static void put_msg(uint64_t msg_ptr, const QMsg *message) {
    wr64(msg_ptr + MSG_HWND, message->hwnd);
    wr32(msg_ptr + MSG_MESSAGE, message->msg);
    wr32(msg_ptr + MSG_MESSAGE_PADDING, 0);
    wr64(msg_ptr + MSG_WPARAM, message->wparam);
    wr64(msg_ptr + MSG_LPARAM, message->lparam);
    wr32(msg_ptr + MSG_TIME, message->time);
    wr32(msg_ptr + MSG_PT_X, (uint32_t)message->x);
    wr32(msg_ptr + MSG_PT_Y, (uint32_t)message->y);
    wr32(msg_ptr + MSG_PRIVATE, 0);
    last_time = message->time;
    last_x = message->x;
    last_y = message->y;
}
static int peek(uint64_t msg_ptr, uint64_t hwnd_filter, uint32_t min_msg, uint32_t max_msg, int remove) {
    uint32_t tid = rt_thread_id();
    if (cocoa_is_main_thread())
        cocoa_pump(0);
    pthread_mutex_lock(&queues_mutex);
    Queue *queue = queue_for(tid);
    for (int i = 0; i < queue->count; i++) {
        QMsg *entry = &queue->messages[i];
        if (hwnd_filter == (uint64_t)-1
                ? entry->hwnd != 0
                : hwnd_filter && entry->hwnd != hwnd_filter && !is_descendant(entry->hwnd, hwnd_filter))
            continue;
        if ((min_msg || max_msg) && (entry->msg < min_msg || entry->msg > max_msg))
            continue;
        QMsg got = *entry;
        if (remove) {
            memmove(entry, entry + 1, sizeof(QMsg) * (size_t)(queue->count - i - 1));
            queue->count--;
        }
        pthread_mutex_unlock(&queues_mutex);
        put_msg(msg_ptr, &got);
        return 1;
    }
    if (queue->quit && (!(min_msg || max_msg) || (WM_QUIT >= min_msg && WM_QUIT <= max_msg))) {
        QMsg quit_msg = { 0, WM_QUIT, queue->quit_code, 0, now_ms(), 0, 0 };
        if (remove)
            queue->quit = 0;
        pthread_mutex_unlock(&queues_mutex);
        put_msg(msg_ptr, &quit_msg);
        return 1;
    }
    uint64_t now = now_ms();
    for (int i = 0; i < 128; i++) {
        Timer *timer = &timers[i];
        if (!timer->used || timer->tid != tid || now < timer->next)
            continue;
        if (hwnd_filter && hwnd_filter != (uint64_t)-1 && timer->hwnd != hwnd_filter)
            continue;
        if ((min_msg || max_msg) && (WM_TIMER < min_msg || WM_TIMER > max_msg))
            continue;
        if (remove)
            timer->next = now + timer->ms;
        QMsg timer_msg = { timer->hwnd, WM_TIMER, timer->id, timer->proc, (uint32_t)now, 0, 0 };
        pthread_mutex_unlock(&queues_mutex);
        put_msg(msg_ptr, &timer_msg);
        return 1;
    }
    pthread_mutex_unlock(&queues_mutex);
    return 0;
}
static void wait_input(void) {
    if (cocoa_is_main_thread() && cocoa_active()) {
        cocoa_pump(10);
        return;
    }
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 10000000;
    if (until.tv_nsec >= 1000000000) {
        until.tv_sec++;
        until.tv_nsec -= 1000000000;
    }
    pthread_mutex_lock(&queues_mutex);
    pthread_cond_timedwait(&queues_cond, &queues_mutex, &until);
    pthread_mutex_unlock(&queues_mutex);
}
// PeekMessage(msg, hwnd, min, max, flags: PM_REMOVE 1)
void I_user32_dll_PeekMessageA(CPU *c) {
    RET(peek(A0, A1, (uint32_t)A2, (uint32_t)A3, (uint32_t)AN(4) & 1));
}
void I_user32_dll_PeekMessageW(CPU *c) {
    I_user32_dll_PeekMessageA(c);
}
// GetMessage(msg, hwnd, min, max): 0 on WM_QUIT
void I_user32_dll_GetMessageA(CPU *c) {
    uint64_t msg_ptr = A0;
    uint64_t hwnd = A1;
    uint32_t min_msg = (uint32_t)A2;
    uint32_t max_msg = (uint32_t)A3;
    while (!peek(msg_ptr, hwnd, min_msg, max_msg, 1))
        wait_input();
    RET(rd32(msg_ptr + MSG_MESSAGE) != WM_QUIT);
}
void I_user32_dll_GetMessageW(CPU *c) {
    I_user32_dll_GetMessageA(c);
}
void I_user32_dll_WaitMessage(CPU *c) {
    uint8_t msg[MSG_SIZE];
    if (!peek(G(msg), 0, 0, 0, 0))
        wait_input();
    RET(1);
}
void I_user32_dll_TranslateMessage(CPU *c) {
    uint32_t message = rd32(A0 + MSG_MESSAGE);
    RET(message == WM_KEYDOWN || message == WM_SYSKEYDOWN);
}
void I_user32_dll_DispatchMessageA(CPU *c) {
    uint64_t msg_ptr = A0;
    uint64_t hwnd = rd64(msg_ptr + MSG_HWND);
    uint64_t wparam = rd64(msg_ptr + MSG_WPARAM);
    uint64_t lparam = rd64(msg_ptr + MSG_LPARAM);
    uint32_t msg = rd32(msg_ptr + MSG_MESSAGE);
    if (msg == WM_TIMER && lparam) {
        uint64_t args[4] = { hwnd, WM_TIMER, wparam, now_ms() };
        RET(guest_call(c, lparam, 4, args));
        return;
    }
    RET(send_msg(c, hwnd, msg, wparam, lparam));
}
void I_user32_dll_DispatchMessageW(CPU *c) {
    I_user32_dll_DispatchMessageA(c);
}
void I_user32_dll_GetMessageTime(CPU *c) {
    RET(last_time);
}
void I_user32_dll_GetMessagePos(CPU *c) {
    RET((uint32_t)(uint16_t)last_x | (uint32_t)(uint16_t)last_y << 16);
}
void I_user32_dll_PostQuitMessage(CPU *c) {
    pthread_mutex_lock(&queues_mutex);
    Queue *queue = queue_for(rt_thread_id());
    queue->quit = 1;
    queue->quit_code = (uint32_t)A0;
    pthread_cond_broadcast(&queues_cond);
    pthread_mutex_unlock(&queues_mutex);
}
static void post_shim(CPU *c) {
    uint64_t hwnd = A0;
    if (hwnd == HWND_BROADCAST) {
        for (int i = 0; i < MAX_WINDOWS; i++)
            if (wins[i] && toplevel(wins[i]))
                post(wins[i]->tid, wins[i]->hwnd, (uint32_t)A1, A2, A3);
        RET(1);
        return;
    }
    if (hwnd && !win_get(hwnd)) {
        set_last_error(ERROR_INVALID_WINDOW_HANDLE);
        RET(0);
        return;
    }
    post(hwnd ? owner_tid(hwnd) : rt_thread_id(), hwnd, (uint32_t)A1, A2, A3);
    RET(1);
}
void I_user32_dll_PostMessageA(CPU *c) {
    post_shim(c);
}
void I_user32_dll_PostMessageW(CPU *c) {
    post_shim(c);
}
void I_user32_dll_PostThreadMessageA(CPU *c) {
    post((uint32_t)A0, 0, (uint32_t)A1, A2, A3);
    RET(1);
}
void I_user32_dll_PostThreadMessageW(CPU *c) {
    post((uint32_t)A0, 0, (uint32_t)A1, A2, A3);
    RET(1);
}
static void send_shim(CPU *c) {
    uint64_t hwnd = A0;
    uint64_t wparam = A2;
    uint64_t lparam = A3;
    uint32_t msg = (uint32_t)A1;
    if (hwnd == HWND_BROADCAST) {
        for (int i = 0; i < MAX_WINDOWS; i++)
            if (wins[i] && toplevel(wins[i]))
                send_msg(c, wins[i]->hwnd, msg, wparam, lparam);
        RET(0);
        return;
    }
    RET(send_msg(c, hwnd, msg, wparam, lparam));
}
void I_user32_dll_SendMessageA(CPU *c) {
    send_shim(c);
}
void I_user32_dll_SendMessageW(CPU *c) {
    send_shim(c);
}
// CallWindowProc(prev, hwnd, msg, wp, lp)
void I_user32_dll_CallWindowProcA(CPU *c) {
    uint64_t prev_proc = A0;
    RET(call_proc(c, prev_proc, A1, (uint32_t)A2, A3, AN(4)));
}
void I_user32_dll_CallWindowProcW(CPU *c) {
    I_user32_dll_CallWindowProcA(c);
}

// messages from AppKit (main thread, inside cocoa_pump)
void win_from_cocoa(uint64_t hwnd, uint32_t msg, uint64_t wparam, uint64_t lparam) {
    if (!hwnd) {   // application-wide: every top-level window
        for (int i = 0; i < MAX_WINDOWS; i++)
            if (wins[i] && toplevel(wins[i]))
                post(wins[i]->tid, wins[i]->hwnd, msg, wparam, lparam);
        return;
    }
    Win *win = win_get(hwnd);
    if (!win)
        return;
    if (msg == WM_ACTIVATE) {
        if (wparam) {
            g_focus = hwnd;
            g_active = hwnd;
        } else if (g_active == hwnd) {
            g_focus = 0;
            g_active = 0;
        }
    }
    if (msg == WM_SIZE || msg == WM_MOVE)
        sync_rect(win);
    post(win->tid, hwnd, msg, wparam, lparam);
}

// ---------------- DefWindowProc ----------------
void *rt_cursor_native(uint64_t hwnd);   // user32.c
static void apply_cursor(uint64_t hwnd);
static void destroy_window(CPU *c, uint64_t hwnd);
struct Win;
static void apply_show(CPU *c, struct Win *win, int cmd);
static uint64_t def_proc(CPU *c, uint64_t hwnd, uint32_t msg, uint64_t wparam, uint64_t lparam, int wide) {
    Win *win = win_get(hwnd);
    switch (msg) {
    case WM_NCCREATE:
        return 1;
    case WM_CLOSE:
        destroy_window(c, hwnd);
        return 0;
    case WM_SYSCOMMAND:
        switch (wparam & 0xFFF0) {
        case 0xF060:
            send_msg(c, hwnd, WM_CLOSE, 0, 0);
            return 0;   // SC_CLOSE
        case 0xF020:
            if (win && win->ns)
                cocoa_window_minimize(win->ns, 1);
            return 0;   // SC_MINIMIZE
        case 0xF030:
            if (win && win->ns)
                cocoa_window_zoom(win->ns, 1);
            return 0;   // SC_MAXIMIZE
        case 0xF120:
            if (win && win->ns) {
                cocoa_window_minimize(win->ns, 0);
                cocoa_window_zoom(win->ns, 0);
            }
            return 0;   // SC_RESTORE
        default:
            return 0;
        }
    case WM_SYSKEYDOWN:
        if (wparam == 0x73 && (lparam & (1u << 29)))
            send_msg(c, hwnd, WM_SYSCOMMAND, 0xF060, 0);
        return 0;   // Alt+F4
    case WM_NCHITTEST:
        return 1;   // HTCLIENT
    // over the client area, Windows puts the class cursor back (if the class has one) on every mouse move:
    // a game that hid the cursor with SetCursor(NULL) and leaves WM_SETCURSOR to DefWindowProc gets it back
    case WM_SETCURSOR:
        if (rt_game.win32_cursors && (lparam & 0xFFFF) == 1 && win && win->cls && win->cls->cursor)
            apply_cursor(win->cls->cursor);
        return 0;
    case WM_NCACTIVATE:
        return 1;
    case WM_MOUSEACTIVATE:
        return 1;   // MA_ACTIVATE
    case WM_ERASEBKGND:
        return 1;
    case WM_GETTEXTLENGTH:
        return win && win->title ? strlen(win->title) : 0;
    case WM_GETTEXT: {
        if (!win || !wparam)
            return 0;
        const char *title = win->title ? win->title : "";
        if (wide) {
            uint16_t *wide_title = utf8_to_w16(title);
            size_t length = w16len(wide_title);
            if (length >= wparam)
                length = wparam - 1;
            memcpy(PTR(lparam), wide_title, length * 2);
            wr16(lparam + length * 2, 0);
            free(wide_title);
            return length;
        }
        size_t length = strlen(title);
        if (length >= wparam)
            length = wparam - 1;
        memcpy(PTR(lparam), title, length);
        wr8(lparam + length, 0);
        return length;
    }
    case WM_SETTEXT:
        if (win) {
            free(win->title);
            win->title = lparam ? str_arg(lparam, wide) : strdup("");
            if (win->ns)
                cocoa_window_set_title(win->ns, win->title);
        }
        return 1;
    default:
        return 0;
    }
}
void I_user32_dll_DefWindowProcA(CPU *c) {
    RET(def_proc(c, A0, (uint32_t)A1, A2, A3, 0));
}
void I_user32_dll_DefWindowProcW(CPU *c) {
    RET(def_proc(c, A0, (uint32_t)A1, A2, A3, 1));
}
// CREATESTRUCT (sent with WM_NCCREATE / WM_CREATE)
#define CREATESTRUCT_PARAMS 0
#define CREATESTRUCT_INSTANCE 8
#define CREATESTRUCT_MENU 16
#define CREATESTRUCT_PARENT 24
#define CREATESTRUCT_CY 32
#define CREATESTRUCT_CX 36
#define CREATESTRUCT_Y 40
#define CREATESTRUCT_X 44
#define CREATESTRUCT_STYLE 48
#define CREATESTRUCT_NAME 56
#define CREATESTRUCT_CLASS 64
#define CREATESTRUCT_EX_STYLE 72
#define CREATESTRUCT_SIZE 80

// ---------------- create / destroy ----------------
// CreateWindowEx(exstyle, class, title, style, x, y, w, h, parent, menu, inst, param)
static void create_window(CPU *c, int wide) {
    uint32_t ex_style = (uint32_t)A0;
    uint32_t style = (uint32_t)A3;
    uint64_t clsname = A1;
    uint64_t title = A2;
    int32_t x = (int32_t)AN(4);
    int32_t y = (int32_t)AN(5);
    int32_t outer_width = (int32_t)AN(6);
    int32_t outer_height = (int32_t)AN(7);
    uint64_t parent = AN(8);
    uint64_t menu = AN(9);
    uint64_t inst = AN(10);
    uint64_t param = AN(11);
    WClass *cls = class_find(clsname, wide);
    if (!cls) {
        char *name = clsname >= 0x10000 ? str_arg(clsname, wide) : strdup("#atom");
        rt_log("[user32] CreateWindowEx: unknown class \"%s\"\n", name);
        free(name);
        set_last_error(ERROR_CANNOT_FIND_WND_CLASS);
        RET(0);
        return;   // ERROR_CANNOT_FIND_WND_CLASS
    }
    if (parent == HWND_MESSAGE) {   // message-only window
        parent = 0;
        style |= WS_CHILD;
        style &= ~WS_VISIBLE;
    }
    Win *win = calloc(1, sizeof *win);
    win->cls = cls;
    win->proc = cls->proc;
    win->style = style;
    win->exstyle = ex_style;
    win->inst = inst;
    win->unicode = wide;
    win->enabled = !(style & WS_DISABLED);
    win->tid = rt_thread_id();
    if (style & WS_CHILD) {
        win->parent = parent;
        win->id = menu;
    } else
        win->owner = parent;
    win->title = title ? str_arg(title, wide) : strdup("");
    if (cls->wnd_extra > 0)
        win->extra = calloc(1, (size_t)cls->wnd_extra);
    pthread_mutex_lock(&windows_mutex);
    int slot = -1;
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (!wins[i]) {
            slot = i;
            break;
        }
    if (slot >= 0) {
        win->hwnd = HWND_BASE + 16ull * (uint64_t)slot;
        wins[slot] = win;
    }
    pthread_mutex_unlock(&windows_mutex);
    if (slot < 0) {
        free(win);
        RET(0);
        return;
    }
    uint64_t hwnd = win->hwnd;

    // geometry: the caller gives the outer window rect; the client is that minus the frame
    int32_t screen[4];
    rt_primary_rect(screen);
    int left;
    int top;
    int right;
    int bottom;
    insets(win, &left, &top, &right, &bottom);
    if (outer_width == CW_USEDEFAULT || outer_width <= 0) {
        outer_width = 1280 + left + right;
        outer_height = 720 + top + bottom;
    }
    if (x == CW_USEDEFAULT) {
        x = screen[0] + (screen[2] - screen[0] - outer_width) / 2;
        y = screen[1] + (screen[3] - screen[1] - outer_height) / 2;
    }
    win->x = x + left;
    win->y = y + top;
    win->cw = outer_width - left - right;
    win->ch = outer_height - top - bottom;
    if (win->cw < 1)
        win->cw = 1;
    if (win->ch < 1)
        win->ch = 1;
    if (toplevel(win)) {
        if (!main_tid)
            main_tid = win->tid;
        if (!cocoa_is_main_thread())
            rt_log("[user32] warning: window created on thread %u, not the main thread; AppKit calls wait for the main "
                   "thread\n",
                   win->tid);
        win->ns = cocoa_window_new(hwnd, win->x, win->y, win->cw, win->ch, titled(style), !!(style & WS_THICKFRAME),
                                   !!(style & WS_MINIMIZEBOX), win->title);
    }
    rt_log("[user32] CreateWindowEx(\"%s\", \"%s\", style 0x%x, ex 0x%x) -> 0x%llx, client %dx%d at (%d,%d)%s\n",
           cls->name, win->title, style, ex_style, (unsigned long long)hwnd, win->cw, win->ch, win->x, win->y,
           win->ns ? "" : " (no NSWindow)");

    uint8_t create_struct[CREATESTRUCT_SIZE];
    uint64_t create_struct_ptr = G(create_struct);
    wr64(create_struct_ptr + CREATESTRUCT_PARAMS, param);
    wr64(create_struct_ptr + CREATESTRUCT_INSTANCE, inst);
    wr64(create_struct_ptr + CREATESTRUCT_MENU, menu);
    wr64(create_struct_ptr + CREATESTRUCT_PARENT, parent);
    wr32(create_struct_ptr + CREATESTRUCT_CY, (uint32_t)outer_height);
    wr32(create_struct_ptr + CREATESTRUCT_CX, (uint32_t)outer_width);
    wr32(create_struct_ptr + CREATESTRUCT_Y, (uint32_t)y);
    wr32(create_struct_ptr + CREATESTRUCT_X, (uint32_t)x);
    wr32(create_struct_ptr + CREATESTRUCT_STYLE, style);
    wr64(create_struct_ptr + CREATESTRUCT_NAME, title);
    wr64(create_struct_ptr + CREATESTRUCT_CLASS, clsname);
    wr32(create_struct_ptr + CREATESTRUCT_EX_STYLE, ex_style);
    if (!send_msg(c, hwnd, WM_NCCREATE, 0, create_struct_ptr)) {
        rt_log("[user32] WM_NCCREATE refused\n");
        destroy_window(c, hwnd);
        RET(0);
        return;
    }
    if ((int32_t)send_msg(c, hwnd, WM_CREATE, 0, create_struct_ptr) == -1) {
        rt_log("[user32] WM_CREATE refused\n");
        destroy_window(c, hwnd);
        RET(0);
        return;
    }
    if (!win_get(hwnd)) {
        RET(0);
        return;
    }
    send_msg(c, hwnd, WM_SIZE, 0, make_param(win->cw, win->ch));
    send_msg(c, hwnd, WM_MOVE, 0, make_param(win->x, win->y));
    if (style & WS_VISIBLE) {
        win->style &= ~WS_VISIBLE;
        apply_show(c, win,
                   (style & WS_MAXIMIZE)   ? SW_SHOWMAXIMIZED
                   : (style & WS_MINIMIZE) ? SW_SHOWMINIMIZED
                                           : SW_SHOWNORMAL);
    }
    RET(hwnd);
}
void I_user32_dll_CreateWindowExA(CPU *c) {
    create_window(c, 0);
}
void I_user32_dll_CreateWindowExW(CPU *c) {
    create_window(c, 1);
}

static void destroy_window(CPU *c, uint64_t hwnd) {
    Win *win = win_get(hwnd);
    if (!win)
        return;
    for (int i = 0; i < MAX_WINDOWS; i++)   // children and owned windows first
        if (wins[i] && (wins[i]->parent == hwnd || wins[i]->owner == hwnd))
            destroy_window(c, wins[i]->hwnd);
    send_msg(c, hwnd, WM_DESTROY, 0, 0);
    send_msg(c, hwnd, WM_NCDESTROY, 0, 0);
    pthread_mutex_lock(&windows_mutex);
#ifdef RT_DXMT_GAMEPAD_RESCAN
    if (gamepad_hwnd == hwnd)
        gamepad_hwnd = 0;
#endif
    wins[(hwnd - HWND_BASE) / 16] = NULL;
    pthread_mutex_unlock(&windows_mutex);
    pthread_mutex_lock(&queues_mutex);
    for (int i = 0; i < 128; i++)
        if (timers[i].used && timers[i].hwnd == hwnd)
            timers[i].used = 0;
    pthread_mutex_unlock(&queues_mutex);
    if (g_active == hwnd)
        g_active = 0;
    if (g_focus == hwnd)
        g_focus = 0;
    if (g_capture == hwnd)
        g_capture = 0;
    if (win->ns)
        cocoa_window_free(win->ns);
    for (int i = 0; i < win->nprops; i++)
        free(win->props[i].name);
    free(win->title);
    free(win->extra);
    free(win);
}
void I_user32_dll_DestroyWindow(CPU *c) {
    if (!win_get(A0)) {
        set_last_error(ERROR_INVALID_WINDOW_HANDLE);
        RET(0);
        return;
    }
    destroy_window(c, A0);
    RET(1);
}

// after a display mode change: put every top-level window back at its guest rect under the new mapping
void win_relayout(void) {
    for (int i = 0; i < MAX_WINDOWS; i++) {
        Win *win = wins[i];
        if (win && win->ns && toplevel(win))
            cocoa_window_set_client(win->ns, win->x, win->y, win->cw, win->ch);
    }
}

#ifdef RT_DXMT_GAMEPAD_RESCAN
// A change before the first drawable needs one rescan even if the game stopped polling XInput.
// Copy the destination while locked, then post without holding the window lock.
static void gamepad_rescan(uint64_t drawable) {
    pthread_mutex_lock(&windows_mutex);
    if (drawable)
        gamepad_hwnd = drawable;
    else
        gamepad_pending = 1;
    Win *win = win_get(gamepad_hwnd);
    int notify = win && gamepad_pending;
    uint32_t tid = notify ? win->tid : 0;
    uint64_t hwnd = gamepad_hwnd;
    if (notify)
        gamepad_pending = 0;
    pthread_mutex_unlock(&windows_mutex);
    if (notify)
        post(tid, hwnd, 0x0219, 0x0007, 0);   // WM_DEVICECHANGE, DBT_DEVNODES_CHANGED
}

void win_gamepad_change(void) {
    gamepad_rescan(0);
}
#endif

// metal layer for vkCreateWin32SurfaceKHR (overrides the weak default in vulkan.c)
void *rt_window_metal_layer(uint64_t hwnd) {
    Win *win = win_get(hwnd);
    while (win && !toplevel(win))
        win = win_get(win->parent);
    void *layer = win && win->ns ? cocoa_window_layer(win->ns) : NULL;
#ifdef RT_DXMT_GAMEPAD_RESCAN
    if (layer)
        gamepad_rescan(win->hwnd);
#endif
    return layer;
}

// client size in pixels of the top-level window that contains hwnd (for the GL drawable, opengl.m)
int rt_window_client_size(uint64_t hwnd, int *cw, int *ch) {
    Win *win = win_get(hwnd);
    if (!win)
        return 0;
    *cw = win->cw;
    *ch = win->ch;
    return 1;
}

// ---------------- show / position ----------------
static void apply_show(CPU *c, struct Win *win, int cmd) {
    if (toplevel(win))
        rt_log("[user32] ShowWindow(0x%llx \"%s\", %d)\n", (unsigned long long)win->hwnd, win->title, cmd);
    int show = cmd != SW_HIDE;
    int activate = cmd != SW_SHOWNOACTIVATE && cmd != SW_SHOWMINNOACTIVE && cmd != SW_SHOWNA && cmd != SW_HIDE;
    int was_visible = !!(win->style & WS_VISIBLE);
    if (show != was_visible)
        send_msg(c, win->hwnd, WM_SHOWWINDOW, show, 0);
    if (show)
        win->style |= WS_VISIBLE;
    else
        win->style &= ~WS_VISIBLE;
    if (!win->ns)
        return;
    if (cmd == SW_SHOWMINIMIZED || cmd == SW_MINIMIZE || cmd == SW_SHOWMINNOACTIVE) {
        cocoa_window_show(win->ns, 1, 0);
        cocoa_window_minimize(win->ns, 1);
        return;
    }
    cocoa_window_show(win->ns, show, activate);
    if (cmd == SW_SHOWMAXIMIZED)
        cocoa_window_zoom(win->ns, 1);
    if (cmd == SW_RESTORE || cmd == SW_SHOWNORMAL)
        cocoa_window_minimize(win->ns, 0);
    if (show && activate) {
        g_focus = win->hwnd;
        g_active = win->hwnd;
    }
}
// ShowWindow(hwnd, cmd) -> was visible
void I_user32_dll_ShowWindow(CPU *c) {
    Win *win = win_get(A0);
    if (!win) {
        RET(0);
        return;
    }
    int was_visible = !!(win->style & WS_VISIBLE);
    apply_show(c, win, (int)A1);
    RET(was_visible);
}
void I_user32_dll_UpdateWindow(CPU *c) {
    RET(win_get(A0) != NULL);
}
// SetWindowPos(hwnd, after, x, y, cx, cy, flags): outer window rect
static int set_window_pos(CPU *c, uint64_t hwnd, uint64_t after, int32_t x, int32_t y, int32_t cx, int32_t cy,
                          uint32_t flags) {
    Win *win = win_get(hwnd);
    if (!win) {
        set_last_error(ERROR_INVALID_WINDOW_HANDLE);
        return 0;
    }
    if (toplevel(win))
        rt_log("[user32] SetWindowPos(0x%llx, after %lld, %d,%d %dx%d, flags 0x%x)\n", (unsigned long long)hwnd,
               (long long)after, x, y, cx, cy, flags);
    int left;
    int top;
    int right;
    int bottom;
    insets(win, &left, &top, &right, &bottom);
    int sized = !(flags & SWP_NOSIZE);
    if ((flags & SWP_FRAMECHANGED) || (rt_game.restyle_on_resize && sized)) {
        insets(win, &left, &top, &right, &bottom);
        if (win->ns)
            cocoa_window_set_style(win->ns, titled(win->style), !!(win->style & WS_THICKFRAME),
                                   !!(win->style & WS_MINIMIZEBOX));
    }
    sync_rect(win);
    int32_t new_x = (flags & SWP_NOMOVE) ? win->x : x + left;
    int32_t new_y = (flags & SWP_NOMOVE) ? win->y : y + top;
    int32_t new_width = (flags & SWP_NOSIZE) ? win->cw : cx - left - right;
    int32_t new_height = (flags & SWP_NOSIZE) ? win->ch : cy - top - bottom;
    if (!toplevel(win)) {
        win->x = new_x;
        win->y = new_y;
        win->cw = new_width;
        win->ch = new_height;
    } else if (win->ns && (!(flags & SWP_NOSIZE) || !(flags & SWP_NOMOVE) || (flags & SWP_FRAMECHANGED))) {
        int32_t old_x = win->x;
        int32_t old_y = win->y;
        int32_t old_width = win->cw;
        int32_t old_height = win->ch;
        cocoa_window_set_client(win->ns, new_x, new_y, new_width > 0 ? new_width : 1, new_height > 0 ? new_height : 1);
        // The new rect, now, as Windows reports it from inside SetWindowPos: Cocoa's resize notification never
        // comes when the Mac window keeps its size, e.g. a fullscreen window going from one emulated display
        // mode to another of the same aspect (it covers the screen either way; only the scale changes)
        sync_rect(win);
        if (win->cw != old_width || win->ch != old_height)
            send_msg(c, win->hwnd, WM_SIZE, 0, make_param(win->cw, win->ch));
        if (win->x != old_x || win->y != old_y)
            send_msg(c, win->hwnd, WM_MOVE, 0, make_param(win->x, win->y));
    }
    if (!toplevel(win) && !(flags & SWP_NOSIZE))
        send_msg(c, win->hwnd, WM_SIZE, 0, make_param(new_width, new_height));
    int to_top = after == 0 || after == (uint64_t)-1;   // HWND_TOP, HWND_TOPMOST
    if (flags & SWP_SHOWWINDOW)
        apply_show(c, win, (flags & SWP_NOACTIVATE) ? SW_SHOWNA : SW_SHOW);
    else if (flags & SWP_HIDEWINDOW)
        apply_show(c, win, SW_HIDE);
    // moved to the top: a visible window is brought forward and activated
    else if (!(flags & SWP_NOZORDER) && win->ns && to_top && (win->style & WS_VISIBLE) && !(flags & SWP_NOACTIVATE))
        cocoa_window_activate(win->ns);
    return 1;
}
void I_user32_dll_SetWindowPos(CPU *c) {
    RET(set_window_pos(c, A0, A1, (int32_t)A2, (int32_t)A3, (int32_t)AN(4), (int32_t)AN(5), (uint32_t)AN(6)));
}
// MoveWindow(hwnd, x, y, w, h, repaint)
void I_user32_dll_MoveWindow(CPU *c) {
    RET(set_window_pos(c, A0, 0, (int32_t)A1, (int32_t)A2, (int32_t)A3, (int32_t)AN(4), SWP_NOZORDER | SWP_NOACTIVATE));
}
#define RECT_LEFT 0
#define RECT_TOP 4
#define RECT_RIGHT 8
#define RECT_BOTTOM 12
#define POINT_X 0
#define POINT_Y 4
#define POINT_SIZE 8
static void put_rect(uint64_t rect, int32_t left, int32_t top, int32_t right, int32_t bottom) {
    wr32(rect + RECT_LEFT, (uint32_t)left);
    wr32(rect + RECT_TOP, (uint32_t)top);
    wr32(rect + RECT_RIGHT, (uint32_t)right);
    wr32(rect + RECT_BOTTOM, (uint32_t)bottom);
}
void I_user32_dll_GetClientRect(CPU *c) {
    if (A0 == DESKTOP_HWND) {
        int32_t screen[4];
        rt_primary_rect(screen);
        put_rect(A1, 0, 0, screen[2] - screen[0], screen[3] - screen[1]);
        RET(1);
        return;
    }
    Win *win = win_get(A0);
    if (!win) {
        set_last_error(ERROR_INVALID_WINDOW_HANDLE);
        RET(0);
        return;
    }
    sync_rect(win);
    put_rect(A1, 0, 0, win->cw, win->ch);
    RET(1);
}
void I_user32_dll_GetWindowRect(CPU *c) {
    if (A0 == DESKTOP_HWND) {
        int32_t screen[4];
        rt_primary_rect(screen);
        put_rect(A1, screen[0], screen[1], screen[2], screen[3]);
        RET(1);
        return;
    }
    Win *win = win_get(A0);
    if (!win) {
        set_last_error(ERROR_INVALID_WINDOW_HANDLE);
        RET(0);
        return;
    }
    int32_t x;
    int32_t y;
    client_origin(win, &x, &y);
    int left;
    int top;
    int right;
    int bottom;
    insets(win, &left, &top, &right, &bottom);
    put_rect(A1, x - left, y - top, x + win->cw + right, y + win->ch + bottom);
    RET(1);
}
// AdjustWindowRect[Ex](rect, style, menu[, exstyle])
static void adjust(uint64_t rect, uint32_t style) {
    if (style & WS_CHILD)
        return;
    int left;
    int top;
    int right;
    int bottom;
    cocoa_frame_insets(titled(style), !!(style & WS_THICKFRAME), &left, &top, &right, &bottom);
    put_rect(rect, (int32_t)rd32(rect + RECT_LEFT) - left, (int32_t)rd32(rect + RECT_TOP) - top,
             (int32_t)rd32(rect + RECT_RIGHT) + right, (int32_t)rd32(rect + RECT_BOTTOM) + bottom);
}
void I_user32_dll_AdjustWindowRect(CPU *c) {
    adjust(A0, (uint32_t)A1);
    RET(1);
}
void I_user32_dll_AdjustWindowRectEx(CPU *c) {
    adjust(A0, (uint32_t)A1);
    RET(1);
}
void I_user32_dll_ClientToScreen(CPU *c) {
    Win *win = win_get(A0);
    int32_t x = 0;
    int32_t y = 0;
    if (win)
        client_origin(win, &x, &y);
    wr32(A1 + POINT_X, rd32(A1 + POINT_X) + (uint32_t)x);
    wr32(A1 + POINT_Y, rd32(A1 + POINT_Y) + (uint32_t)y);
    RET(A0 == DESKTOP_HWND || win);
}
void I_user32_dll_ScreenToClient(CPU *c) {
    Win *win = win_get(A0);
    int32_t x = 0;
    int32_t y = 0;
    if (win)
        client_origin(win, &x, &y);
    wr32(A1 + POINT_X, rd32(A1 + POINT_X) - (uint32_t)x);
    wr32(A1 + POINT_Y, rd32(A1 + POINT_Y) - (uint32_t)y);
    RET(A0 == DESKTOP_HWND || win);
}
// MapWindowPoints(from, to, points, n) -> packed (dx, dy)
void I_user32_dll_MapWindowPoints(CPU *c) {
    int32_t from_x = 0;
    int32_t from_y = 0;
    int32_t to_x = 0;
    int32_t to_y = 0;
    Win *from = win_get(A0);
    Win *to = win_get(A1);
    if (from)
        client_origin(from, &from_x, &from_y);
    if (to)
        client_origin(to, &to_x, &to_y);
    int32_t dx = from_x - to_x;
    int32_t dy = from_y - to_y;
    for (uint32_t i = 0; i < (uint32_t)A3; i++) {
        uint64_t point = A2 + POINT_SIZE * (uint64_t)i;
        wr32(point + POINT_X, rd32(point + POINT_X) + (uint32_t)dx);
        wr32(point + POINT_Y, rd32(point + POINT_Y) + (uint32_t)dy);
    }
    RET((uint32_t)(uint16_t)dx | (uint32_t)(uint16_t)dy << 16);
}
// WINDOWPLACEMENT: length +0, flags +4, showCmd +8, ptMin +12, ptMax +20, rcNormal +28
#define PLACEMENT_FLAGS 4
#define PLACEMENT_SHOW_CMD 8
#define PLACEMENT_NORMAL_RECT 28
#define PLACEMENT_SIZE 44
void I_user32_dll_GetWindowPlacement(CPU *c) {
    Win *win = win_get(A0);
    if (!win) {
        RET(0);
        return;
    }
    int minimized = 0;
    int zoomed = 0;
    int visible = !!(win->style & WS_VISIBLE);
    if (win->ns)
        cocoa_window_state(win->ns, &minimized, &zoomed, &visible);
    uint64_t placement = A1;
    memset(PTR(placement + PLACEMENT_FLAGS), 0, PLACEMENT_SIZE - PLACEMENT_FLAGS);
    // showCmd describes the restored state, not visibility: SW_SHOWNORMAL even while hidden (UE4 hides, reads, then
    // restores the placement)
    uint32_t show_cmd = SW_SHOWNORMAL;
    if (minimized)
        show_cmd = SW_SHOWMINIMIZED;
    else if (zoomed)
        show_cmd = SW_SHOWMAXIMIZED;
    wr32(placement + PLACEMENT_SHOW_CMD, show_cmd);
    int32_t x;
    int32_t y;
    client_origin(win, &x, &y);
    int left;
    int top;
    int right;
    int bottom;
    insets(win, &left, &top, &right, &bottom);
    put_rect(placement + PLACEMENT_NORMAL_RECT, x - left, y - top, x + win->cw + right, y + win->ch + bottom);
    RET(1);
}
// GetWindowInfo(hwnd, WINDOWINFO*): rcWindow, rcClient, style, exstyle, status (1 = active), border sizes, atom,
// version.
// UE4 reads it before every window-mode change; an unfilled struct put the window off screen.
#define WINDOWINFO_WINDOW_RECT 4
#define WINDOWINFO_CLIENT_RECT 20
#define WINDOWINFO_STYLE 36
#define WINDOWINFO_EX_STYLE 40
#define WINDOWINFO_STATUS 44
#define WINDOWINFO_X_BORDERS 48
#define WINDOWINFO_Y_BORDERS 52
#define WINDOWINFO_ATOM 56
#define WINDOWINFO_VERSION 58
#define WINDOWINFO_SIZE 60
#define WS_ACTIVECAPTION 1
void I_user32_dll_GetWindowInfo(CPU *c) {
    Win *win = win_get(A0);
    uint64_t info = A1;
    if (!win || !info || rd32(info) < WINDOWINFO_SIZE) {
        set_last_error(ERROR_INVALID_WINDOW_HANDLE);
        RET(0);
        return;
    }
    sync_rect(win);
    int left;
    int top;
    int right;
    int bottom;
    insets(win, &left, &top, &right, &bottom);
    int32_t client_x = win->x;
    int32_t client_y = win->y;
    // a child: its client rect from the parent's client to the screen
    for (Win *ancestor = win; ancestor && !toplevel(ancestor);) {
        ancestor = win_get(ancestor->parent);
        if (ancestor) {
            client_x += ancestor->x;
            client_y += ancestor->y;
        }
    }
    wr32(info + WINDOWINFO_WINDOW_RECT + RECT_LEFT, (uint32_t)(client_x - left));
    wr32(info + WINDOWINFO_WINDOW_RECT + RECT_TOP, (uint32_t)(client_y - top));
    wr32(info + WINDOWINFO_WINDOW_RECT + RECT_RIGHT, (uint32_t)(client_x + win->cw + right));
    wr32(info + WINDOWINFO_WINDOW_RECT + RECT_BOTTOM, (uint32_t)(client_y + win->ch + bottom));
    wr32(info + WINDOWINFO_CLIENT_RECT + RECT_LEFT, (uint32_t)client_x);
    wr32(info + WINDOWINFO_CLIENT_RECT + RECT_TOP, (uint32_t)client_y);
    wr32(info + WINDOWINFO_CLIENT_RECT + RECT_RIGHT, (uint32_t)(client_x + win->cw));
    wr32(info + WINDOWINFO_CLIENT_RECT + RECT_BOTTOM, (uint32_t)(client_y + win->ch));
    wr32(info + WINDOWINFO_STYLE, win->style);
    wr32(info + WINDOWINFO_EX_STYLE, win->exstyle);
    wr32(info + WINDOWINFO_STATUS, g_active == win->hwnd ? WS_ACTIVECAPTION : 0);
    wr32(info + WINDOWINFO_X_BORDERS, (uint32_t)left);
    wr32(info + WINDOWINFO_Y_BORDERS, (uint32_t)top);
    wr16(info + WINDOWINFO_ATOM, 0);
    wr16(info + WINDOWINFO_VERSION, 0x0500);
    RET(1);
}
void I_user32_dll_SetWindowPlacement(CPU *c) {
    Win *win = win_get(A0);
    if (!win) {
        RET(0);
        return;
    }
    uint64_t placement = A1;
    int left;
    int top;
    int right;
    int bottom;
    insets(win, &left, &top, &right, &bottom);
    uint64_t normal = placement + PLACEMENT_NORMAL_RECT;
    int32_t normal_left = (int32_t)rd32(normal + RECT_LEFT);
    int32_t normal_top = (int32_t)rd32(normal + RECT_TOP);
    int32_t normal_right = (int32_t)rd32(normal + RECT_RIGHT);
    int32_t normal_bottom = (int32_t)rd32(normal + RECT_BOTTOM);
    if (win->ns)
        cocoa_window_set_client(win->ns, normal_left + left, normal_top + top,
                                normal_right - normal_left - left - right, normal_bottom - normal_top - top - bottom);
    apply_show(c, win, (int)rd32(placement + PLACEMENT_SHOW_CMD));
    RET(1);
}
void I_user32_dll_IsIconic(CPU *c) {
    Win *win = win_get(A0);
    int minimized = 0;
    int zoomed = 0;
    int visible = 0;
    if (win && win->ns)
        cocoa_window_state(win->ns, &minimized, &zoomed, &visible);
    RET(minimized);
}
void I_user32_dll_IsZoomed(CPU *c) {
    Win *win = win_get(A0);
    int minimized = 0;
    int zoomed = 0;
    int visible = 0;
    if (win && win->ns)
        cocoa_window_state(win->ns, &minimized, &zoomed, &visible);
    RET(zoomed);
}
void I_user32_dll_CloseWindow(CPU *c) {
    Win *win = win_get(A0);
    if (win && win->ns)
        cocoa_window_minimize(win->ns, 1);
    RET(win != NULL);
}

// ---------------- window data ----------------
static uint64_t get_long(Win *win, int32_t idx) {
    switch (idx) {
    case -4:
        return win->proc;   // GWLP_WNDPROC
    case -6:
        return win->inst;   // GWLP_HINSTANCE
    case -8:
        return win->style & WS_CHILD ? win->parent : win->owner;   // GWLP_HWNDPARENT
    case -12:
        return win->id;   // GWLP_ID
    case -16:
        return win->style;   // GWL_STYLE
    case -20:
        return win->exstyle;   // GWL_EXSTYLE
    case -21:
        return win->userdata;   // GWLP_USERDATA
    default:
        if (idx >= 0 && win->extra && idx + 8 <= win->cls->wnd_extra)
            return rd64(G(win->extra) + (uint64_t)idx);
        if (idx >= 0 && win->extra && idx + 4 <= win->cls->wnd_extra)
            return rd32(G(win->extra) + (uint64_t)idx);
        set_last_error(ERROR_INVALID_INDEX);
        return 0;   // ERROR_INVALID_INDEX
    }
}
static uint64_t set_long(Win *win, int32_t idx, uint64_t value, int size) {
    uint64_t old = get_long(win, idx);
    switch (idx) {
    case -4:
        win->proc = value;
        break;
    case -6:
        win->inst = value;
        break;
    case -8:
        if (win->style & WS_CHILD)
            win->parent = value;
        else
            win->owner = value;
        break;
    case -12:
        win->id = value;
        break;
    case -16: {
        uint32_t visible_bit = win->style & WS_VISIBLE;
        int was_titled = titled(win->style);
        win->style = ((uint32_t)value & ~WS_VISIBLE) | visible_bit;   // visibility changes only through ShowWindow
        rt_log("[user32] SetWindowLong(0x%llx, GWL_STYLE, 0x%x)\n", (unsigned long long)win->hwnd, (uint32_t)value);
        if (toplevel(win) && titled(win->style) && !was_titled) {
            extern void display_restore_desktop(void);
            display_restore_desktop();
        }
        break;
    }
    case -20:
        win->exstyle = (uint32_t)value;
        break;
    case -21:
        win->userdata = value;
        break;
    default:
        if (idx >= 0 && win->extra && idx + size <= win->cls->wnd_extra) {
            if (size == 8)
                wr64(G(win->extra) + (uint64_t)idx, value);
            else
                wr32(G(win->extra) + (uint64_t)idx, (uint32_t)value);
        }
        break;
    }
    return old;
}
void I_user32_dll_GetWindowLongPtrA(CPU *c) {
    Win *win = win_get(A0);
    RET(win ? get_long(win, (int32_t)A1) : 0);
}
void I_user32_dll_GetWindowLongPtrW(CPU *c) {
    I_user32_dll_GetWindowLongPtrA(c);
}
void I_user32_dll_SetWindowLongPtrA(CPU *c) {
    Win *win = win_get(A0);
    RET(win ? set_long(win, (int32_t)A1, A2, 8) : 0);
}
void I_user32_dll_SetWindowLongPtrW(CPU *c) {
    I_user32_dll_SetWindowLongPtrA(c);
}
void I_user32_dll_GetWindowLongA(CPU *c) {
    Win *win = win_get(A0);
    RET(win ? (uint32_t)get_long(win, (int32_t)A1) : 0);
}
void I_user32_dll_GetWindowLongW(CPU *c) {
    I_user32_dll_GetWindowLongA(c);
}
void I_user32_dll_SetWindowLongA(CPU *c) {
    Win *win = win_get(A0);
    RET(win ? (uint32_t)set_long(win, (int32_t)A1, (uint32_t)A2, 4) : 0);
}
void I_user32_dll_SetWindowLongW(CPU *c) {
    I_user32_dll_SetWindowLongA(c);
}
// class data: GCLP_MENUNAME -8, HBRBACKGROUND -10, HCURSOR -12, HICON -14, HMODULE -16, CBWNDEXTRA -18,
// CBCLSEXTRA -20, WNDPROC -24, STYLE -26, HICONSM -34
static uint64_t *class_field(WClass *cls, int32_t idx) {
    switch (idx) {
    case -8:
        return &cls->menu;
    case -10:
        return &cls->brush;
    case -12:
        return &cls->cursor;
    case -14:
        return &cls->icon;
    case -16:
        return &cls->inst;
    case -24:
        return &cls->proc;
    case -34:
        return &cls->iconsm;
    default:
        return NULL;
    }
}
static uint64_t get_class_long(Win *win, int32_t idx) {
    if (!win)
        return 0;
    uint64_t *field = class_field(win->cls, idx);
    if (field)
        return *field;
    if (idx == -26)
        return win->cls->style;
    if (idx == -18)
        return (uint32_t)win->cls->wnd_extra;
    if (idx == -20)
        return (uint32_t)win->cls->cls_extra;
    if (idx == -32)
        return win->cls->atom;
    if (idx >= 0 && idx + 8 <= win->cls->cls_extra)
        return rd64(G(win->cls->extra) + (uint64_t)idx);
    return 0;
}
void I_user32_dll_GetClassLongPtrA(CPU *c) {
    RET(get_class_long(win_get(A0), (int32_t)A1));
}
void I_user32_dll_GetClassLongPtrW(CPU *c) {
    I_user32_dll_GetClassLongPtrA(c);
}
void I_user32_dll_GetClassLongA(CPU *c) {
    RET((uint32_t)get_class_long(win_get(A0), (int32_t)A1));
}
void I_user32_dll_SetClassLongPtrA(CPU *c) {
    Win *win = win_get(A0);
    int32_t idx = (int32_t)A1;
    if (!win) {
        RET(0);
        return;
    }
    uint64_t old = get_class_long(win, idx);
    uint64_t *field = class_field(win->cls, idx);
    if (field)
        *field = A2;
    else if (idx == -26)
        win->cls->style = (uint32_t)A2;
    else if (idx >= 0 && idx + 8 <= win->cls->cls_extra)
        wr64(G(win->cls->extra) + (uint64_t)idx, A2);
    RET(old);
}
void I_user32_dll_SetClassLongPtrW(CPU *c) {
    I_user32_dll_SetClassLongPtrA(c);
}
void I_user32_dll_GetClassNameA(CPU *c) {
    Win *win = win_get(A0);
    uint32_t size = (uint32_t)A2;
    if (!win || !size) {
        RET(0);
        return;
    }
    strlcpy(PTR(A1), win->cls->name, size);
    RET(strlen(PTR(A1)));
}
static void text_shim(CPU *c, int wide, int get) {
    Win *win = win_get(A0);
    if (!win) {
        RET(0);
        return;
    }
    RET(get ? def_proc(c, A0, WM_GETTEXT, A2, A1, wide) : def_proc(c, A0, WM_SETTEXT, 0, A1, wide));
}
void I_user32_dll_GetWindowTextA(CPU *c) {
    text_shim(c, 0, 1);
}
void I_user32_dll_GetWindowTextW(CPU *c) {
    text_shim(c, 1, 1);
}
void I_user32_dll_SetWindowTextA(CPU *c) {
    text_shim(c, 0, 0);
}
void I_user32_dll_SetWindowTextW(CPU *c) {
    text_shim(c, 1, 0);
}
void I_user32_dll_GetWindowTextLengthA(CPU *c) {
    Win *win = win_get(A0);
    RET(win && win->title ? strlen(win->title) : 0);
}
void I_user32_dll_GetWindowTextLengthW(CPU *c) {
    I_user32_dll_GetWindowTextLengthA(c);
}
// properties: name string or atom
static int prop_find(Win *win, uint64_t name) {
    for (int i = 0; i < win->nprops; i++) {
        if (name < 0x10000 ? win->props[i].atom == name
                           : (win->props[i].name && !strcmp(win->props[i].name, PTR(name))))
            return i;
    }
    return -1;
}
void I_user32_dll_SetPropA(CPU *c) {
    Win *win = win_get(A0);
    if (!win) {
        RET(0);
        return;
    }
    int i = prop_find(win, A1);
    if (i < 0) {
        if (win->nprops == 16) {
            RET(0);
            return;
        }
        i = win->nprops++;
        win->props[i].atom = A1 < 0x10000 ? A1 : 0;
        win->props[i].name = A1 < 0x10000 ? NULL : strdup(PTR(A1));
    }
    win->props[i].value = A2;
    RET(1);
}
void I_user32_dll_GetPropA(CPU *c) {
    Win *win = win_get(A0);
    int i = win ? prop_find(win, A1) : -1;
    RET(i >= 0 ? win->props[i].value : 0);
}
void I_user32_dll_RemovePropA(CPU *c) {
    Win *win = win_get(A0);
    int i = win ? prop_find(win, A1) : -1;
    if (i < 0) {
        RET(0);
        return;
    }
    uint64_t value = win->props[i].value;
    free(win->props[i].name);
    win->props[i] = win->props[--win->nprops];
    RET(value);
}
// The W versions: the same properties, their names given in 16-bit characters (SDL keeps its window data in one).
static void prop_with_wide_name(CPU *c, void (*narrow_version)(CPU *c)) {
    if (A1 < 0x10000) {   // an atom, not a name
        narrow_version(c);
        return;
    }
    char *name = w16_to_utf8(PTR(A1));
    c->rdx = G(name);
    narrow_version(c);
    free(name);
}
void I_user32_dll_SetPropW(CPU *c) {
    prop_with_wide_name(c, I_user32_dll_SetPropA);
}
void I_user32_dll_GetPropW(CPU *c) {
    prop_with_wide_name(c, I_user32_dll_GetPropA);
}
void I_user32_dll_RemovePropW(CPU *c) {
    prop_with_wide_name(c, I_user32_dll_RemovePropA);
}

// ---------------- hierarchy / state ----------------
void I_user32_dll_GetDesktopWindow(CPU *c) {
    RET(DESKTOP_HWND);
}
void I_user32_dll_IsWindow(CPU *c) {
    RET(win_get(A0) != NULL || A0 == DESKTOP_HWND);
}
void I_user32_dll_IsWindowVisible(CPU *c) {
    Win *win = win_get(A0);
    int visible = 1;
    for (int depth = 0; win && depth < 32; depth++) {
        if (!(win->style & WS_VISIBLE)) {
            visible = 0;
            break;
        }
        if (toplevel(win))
            break;
        win = win_get(win->parent);
    }
    RET(win && visible);
}
void I_user32_dll_IsWindowEnabled(CPU *c) {
    Win *win = win_get(A0);
    RET(win && win->enabled);
}
void I_user32_dll_EnableWindow(CPU *c) {
    Win *win = win_get(A0);
    int was_disabled = win && !win->enabled;
    if (win)
        win->enabled = A1 != 0;
    RET(was_disabled);
}
void I_user32_dll_GetParent(CPU *c) {
    Win *win = win_get(A0);
    RET(win ? (win->style & WS_CHILD ? win->parent : win->owner) : 0);
}
void I_user32_dll_SetParent(CPU *c) {
    Win *win = win_get(A0);
    uint64_t old = win ? win->parent : 0;
    if (win)
        win->parent = A1;
    RET(old);
}
void I_user32_dll_IsChild(CPU *c) {
    RET(is_descendant(A1, A0));
}
// GetAncestor(hwnd, GA_PARENT 1 / GA_ROOT 2 / GA_ROOTOWNER 3)
void I_user32_dll_GetAncestor(CPU *c) {
    Win *win = win_get(A0);
    if (!win) {
        RET(0);
        return;
    }
    if (A1 == 1) {
        RET(toplevel(win) ? DESKTOP_HWND : win->parent);
        return;
    }
    for (int depth = 0; depth < 32 && !toplevel(win); depth++) {
        Win *parent = win_get(win->parent);
        if (!parent)
            break;
        win = parent;
    }
    if (A1 == 3)
        for (int depth = 0; depth < 32 && win->owner; depth++) {
            Win *owner = win_get(win->owner);
            if (!owner)
                break;
            win = owner;
        }
    RET(win->hwnd);
}
// GetWindow(hwnd, GW_HWNDNEXT 2 / GW_OWNER 4 / GW_CHILD 5)
void I_user32_dll_GetWindow(CPU *c) {
    Win *win = win_get(A0);
    if (!win) {
        RET(0);
        return;
    }
    switch ((uint32_t)A1) {
    case 4:
        RET(win->owner);
        return;
    case 5:
        for (int i = 0; i < MAX_WINDOWS; i++)
            if (wins[i] && (wins[i]->style & WS_CHILD) && wins[i]->parent == A0) {
                RET(wins[i]->hwnd);
                return;
            }
        break;
    case 2: {
        int start = (int)((A0 - HWND_BASE) / 16) + 1;
        for (int i = start; i < MAX_WINDOWS; i++)
            if (wins[i] && toplevel(wins[i]) == toplevel(win) && (toplevel(win) || wins[i]->parent == win->parent)) {
                RET(wins[i]->hwnd);
                return;
            }
        break;
    }
    }
    RET(0);
}
void I_user32_dll_GetTopWindow(CPU *c) {
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (wins[i] &&
            (A0 && A0 != DESKTOP_HWND ? (wins[i]->style & WS_CHILD) && wins[i]->parent == A0 : toplevel(wins[i]))) {
            RET(wins[i]->hwnd);
            return;
        }
    RET(0);
}
void I_user32_dll_GetLastActivePopup(CPU *c) {
    RET(A0);
}
void I_user32_dll_GetDlgCtrlID(CPU *c) {
    Win *win = win_get(A0);
    RET(win ? win->id : 0);
}
void I_user32_dll_GetDlgItem(CPU *c) {
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (wins[i] && wins[i]->parent == A0 && wins[i]->id == A1) {
            RET(wins[i]->hwnd);
            return;
        }
    RET(0);
}
// GetWindowThreadProcessId(hwnd, *pid) -> tid
void I_user32_dll_GetWindowThreadProcessId(CPU *c) {
    Win *win = win_get(A0);
    if (A1)
        wr32(A1, 0x1000);
    RET(win ? win->tid : 0);
}
// EnumThreadWindows(tid, callback(hwnd, lparam), lparam)
void I_user32_dll_EnumThreadWindows(CPU *c) {
    uint32_t tid = (uint32_t)A0;
    uint64_t callback = A1;
    uint64_t lparam = A2;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        Win *win = wins[i];
        if (!win || win->tid != tid || !toplevel(win))
            continue;
        uint64_t args[2] = { win->hwnd, lparam };
        if (!(uint32_t)guest_call(c, callback, 2, args))
            break;
    }
    RET(1);
}
void I_user32_dll_WindowFromPoint(CPU *c) {
    int32_t x = (int32_t)A0;
    int32_t y = (int32_t)(A0 >> 32);
    for (int i = 0; i < MAX_WINDOWS; i++) {
        Win *win = wins[i];
        if (!win || !toplevel(win) || !(win->style & WS_VISIBLE))
            continue;
        sync_rect(win);
        if (x >= win->x && x < win->x + win->cw && y >= win->y && y < win->y + win->ch) {
            RET(win->hwnd);
            return;
        }
    }
    RET(DESKTOP_HWND);
}
void I_user32_dll_RealChildWindowFromPoint(CPU *c) {
    RET(A0);
}

// ---------------- activation / focus / capture ----------------
void I_user32_dll_GetActiveWindow(CPU *c) {
    RET(g_active);
}
void I_user32_dll_GetForegroundWindow(CPU *c) {
    RET(g_active);
}
void I_user32_dll_GetFocus(CPU *c) {
    RET(g_focus);
}
// rawinput.c: where packets without a target window go
uint64_t win_focus(void) {
    return g_focus ? g_focus : g_active;
}
static uint64_t activate(uint64_t hwnd) {
    uint64_t prev = g_active;
    Win *win = win_get(hwnd);
    while (win && !toplevel(win))
        win = win_get(win->parent);
    if (win) {
        if (win->ns)
            cocoa_window_activate(win->ns);
        g_active = win->hwnd;
        g_focus = hwnd;
    }
    return prev;
}
void I_user32_dll_SetActiveWindow(CPU *c) {
    RET(activate(A0));
}
void I_user32_dll_SetForegroundWindow(CPU *c) {
    activate(A0);
    RET(win_get(A0) != NULL);
}
void I_user32_dll_BringWindowToTop(CPU *c) {
    activate(A0);
    RET(win_get(A0) != NULL);
}
void I_user32_dll_SetFocus(CPU *c) {
    uint64_t prev = g_focus;
    if (win_get(A0))
        g_focus = A0;
    else if (!A0)
        g_focus = 0;
    RET(prev);
}
void I_user32_dll_GetCapture(CPU *c) {
    RET(g_capture);
}
void I_user32_dll_SetCapture(CPU *c) {
    uint64_t prev = g_capture;
    g_capture = A0;
    RET(prev);
}
void I_user32_dll_ReleaseCapture(CPU *c) {
    g_capture = 0;
    RET(1);
}
void I_user32_dll_AttachThreadInput(CPU *c) {
    RET(1);
}

// ---------------- painting (the game renders through Vulkan) ----------------
#define PSEUDO_DC 0x4744490000000001ull
void I_user32_dll_InvalidateRect(CPU *c) {
    RET(1);
}
void I_user32_dll_ValidateRect(CPU *c) {
    RET(1);
}
void I_user32_dll_RedrawWindow(CPU *c) {
    RET(1);
}
void I_user32_dll_LockWindowUpdate(CPU *c) {
    RET(1);
}
void I_user32_dll_GetUpdateRect(CPU *c) {
    if (A1)
        put_rect(A1, 0, 0, 0, 0);
    RET(0);
}
// BeginPaint(hwnd, PAINTSTRUCT*): hdc +0, fErase +8, rcPaint +12 (72 bytes)
void I_user32_dll_BeginPaint(CPU *c) {
    Win *win = win_get(A0);
    memset(PTR(A1), 0, 72);
    wr64(A1, PSEUDO_DC);
    if (win)
        put_rect(A1 + 12, 0, 0, win->cw, win->ch);
    RET(PSEUDO_DC);
}
void I_user32_dll_EndPaint(CPU *c) {
    RET(1);
}
void I_user32_dll_SetLayeredWindowAttributes(CPU *c) {
    RET(1);
}
void I_user32_dll_UpdateLayeredWindow(CPU *c) {
    RET(1);
}
void I_user32_dll_ShowOwnedPopups(CPU *c) {
    RET(1);
}

// ---------------- cursor ----------------
static int cursor_count;
// with rt_game.win32_cursors: the game's last SetCursor was NULL, which hides the cursor as a negative ShowCursor count
// does (SDL2's relative mouse mode hides it so)
static int cursor_set_to_none;
static void update_virtual_cursor_locked(void);
void *rt_cursor_native(uint64_t hwnd);   // user32.c
// SetCursor(h): with rt_game.win32_cursors, a custom cursor (CreateIconIndirect) shows its image, a system cursor
// the arrow and NULL no image; without it the handle is only recorded (GetCursor returns it)
static void apply_cursor(uint64_t hwnd) {
    if (hwnd == g_cursor)
        return;
    g_cursor = hwnd;
    if (!rt_game.win32_cursors)
        return;
    cocoa_cursor_set(rt_cursor_native(hwnd), hwnd == 0);
    cursor_set_to_none = hwnd == 0;
    update_virtual_cursor_locked();
}
void I_user32_dll_SetCursor(CPU *c) {
    uint64_t prev = g_cursor;
    apply_cursor(A0);
    RET(prev);
}
void I_user32_dll_GetCursor(CPU *c) {
    RET(g_cursor);
}
static int32_t clip_rect[4];
static int clip_on;

// ---- the virtual cursor (rt_game.virtual_cursor) ----
// id Tech 7 reads the mouse only through raw input and pins the hidden Windows cursor to the screen center with
// SetCursorPos every frame. Warping the Mac cursor that often swallows mouse events (macOS suppresses them for a
// moment after each warp), and a warp's jump leaks into the next event's delta. So while the cursor is hidden the
// Mac cursor is detached from the mouse and never warped: it stays where it was (no Dock, no hot corners, no clicks
// outside the window), motion still arrives as event deltas (raw input), and the Windows cursor position is kept
// here, moved by the deltas and clamped to ClipCursor.
static pthread_mutex_t virtual_cursor_lock = PTHREAD_MUTEX_INITIALIZER;
static int virtual_cursor_on;
static int app_active = 1;
static double virtual_cursor_x;
static double virtual_cursor_y;
// under virtual_cursor_lock
static void update_virtual_cursor(void) {
    int hidden = cursor_count < 0 || cursor_set_to_none;
    int want = rt_game.virtual_cursor && hidden && app_active;
    if (want == virtual_cursor_on)
        return;
    virtual_cursor_on = want;
    if (want) {
        int x = 0;
        int y = 0;
        cocoa_cursor_pos(&x, &y);
        virtual_cursor_x = x;
        virtual_cursor_y = y;
        cocoa_mouse_associate(0);
    } else {
        cocoa_mouse_associate(1);   // the Mac cursor reappears where it was hidden
    }
}
// mouse motion (pixels) from cocoa.c: 1 if the virtual cursor took it
int rt_cursor_moved(int dx, int dy) {
    pthread_mutex_lock(&virtual_cursor_lock);
    int taken = virtual_cursor_on;
    if (taken) {
        int32_t bounds[4];
        if (clip_on)
            memcpy(bounds, clip_rect, 16);
        else
            rt_primary_rect(bounds);
        virtual_cursor_x += dx;
        virtual_cursor_y += dy;
        if (virtual_cursor_x < bounds[0])
            virtual_cursor_x = bounds[0];
        if (virtual_cursor_x > bounds[2] - 1)
            virtual_cursor_x = bounds[2] - 1;
        if (virtual_cursor_y < bounds[1])
            virtual_cursor_y = bounds[1];
        if (virtual_cursor_y > bounds[3] - 1)
            virtual_cursor_y = bounds[3] - 1;
    }
    pthread_mutex_unlock(&virtual_cursor_lock);
    return taken;
}
static void update_virtual_cursor_locked(void) {
    pthread_mutex_lock(&virtual_cursor_lock);
    update_virtual_cursor();
    pthread_mutex_unlock(&virtual_cursor_lock);
}
void rt_cursor_app_active(int active) {
    pthread_mutex_lock(&virtual_cursor_lock);
    app_active = active;
    update_virtual_cursor();
    pthread_mutex_unlock(&virtual_cursor_lock);
}

// RT_CURSOR_TRACE=1: every cursor call the game makes, with the caller
static int cursor_trace_on(void) {
    static int on = -1;
    if (on < 0)
        on = getenv("RT_CURSOR_TRACE") != NULL;
    return on;
}
#define CURSOR_TRACE(...)                                                                                              \
    do {                                                                                                               \
        if (cursor_trace_on())                                                                                         \
            rt_log("[cursor] " __VA_ARGS__);                                                                           \
    } while (0)
// ShowCursor(show) -> new display counter; the cursor is hidden while it is negative
void I_user32_dll_ShowCursor(CPU *c) {
    CURSOR_TRACE("ShowCursor(%d) from %llx\n", (int)A0, (unsigned long long)rd64(c->rsp));
    int visibility_change = 0;   // 1: show, -1: hide; applied once the lock is released
    pthread_mutex_lock(&virtual_cursor_lock);
    int before = cursor_count;
    cursor_count += A0 ? 1 : -1;
    if (before >= 0 && cursor_count < 0)
        visibility_change = -1;
    if (before < 0 && cursor_count >= 0)
        visibility_change = 1;
    update_virtual_cursor();
    int count = cursor_count;
    pthread_mutex_unlock(&virtual_cursor_lock);
    // not under the lock: showing or hiding waits for the main thread, which takes the lock on every mouse move
    if (visibility_change)
        cocoa_cursor_visible(visibility_change > 0);
    RET((uint32_t)count);
}
void I_user32_dll_GetCursorPos(CPU *c) {
    int x = 0;
    int y = 0;
    pthread_mutex_lock(&virtual_cursor_lock);
    if (virtual_cursor_on) {
        x = (int)virtual_cursor_x;
        y = (int)virtual_cursor_y;
    } else {
        cocoa_cursor_pos(&x, &y);
    }
    pthread_mutex_unlock(&virtual_cursor_lock);
    CURSOR_TRACE("GetCursorPos -> %d,%d from %llx\n", x, y, (unsigned long long)rd64(c->rsp));
    wr32(A0 + POINT_X, (uint32_t)x);
    wr32(A0 + POINT_Y, (uint32_t)y);
    RET(1);
}
void I_user32_dll_SetCursorPos(CPU *c) {
    CURSOR_TRACE("SetCursorPos(%d,%d) from %llx\n", (int32_t)A0, (int32_t)A1, (unsigned long long)rd64(c->rsp));
    pthread_mutex_lock(&virtual_cursor_lock);
    if (virtual_cursor_on) {
        virtual_cursor_x = (int32_t)A0;
        virtual_cursor_y = (int32_t)A1;
    } else {
        cocoa_set_cursor_pos((int32_t)A0, (int32_t)A1);
    }
    pthread_mutex_unlock(&virtual_cursor_lock);
    RET(1);
}
// enforced by cocoa.c on each mouse move: the cursor is put back inside the rectangle (rt_clip_cursor)
void I_user32_dll_ClipCursor(CPU *c) {
    if (A0)
        CURSOR_TRACE("ClipCursor(%d,%d,%d,%d)\n", rd32(A0), rd32(A0 + 4), rd32(A0 + 8), rd32(A0 + 12));
    else
        CURSOR_TRACE("ClipCursor(NULL)\n");
    clip_on = A0 != 0;
    if (A0)
        memcpy(clip_rect, PTR(A0), 16);
    RET(1);
}
int rt_clip_cursor(int32_t rect[4]) {
    if (clip_on)
        memcpy(rect, clip_rect, 16);
    return clip_on;
}
void I_user32_dll_GetClipCursor(CPU *c) {
    int32_t rect[4];
    if (clip_on)
        memcpy(rect, clip_rect, 16);
    else
        rt_primary_rect(rect);
    memcpy(PTR(A0), rect, 16);
    RET(1);
}
void I_user32_dll_TrackMouseEvent(CPU *c) {
    RET(1);
}

// ---------------- keyboard ----------------
// Mac virtual keycode -> Windows virtual key, set-1 scancode, extended flag, key name
typedef struct {
    uint8_t mac;
    uint8_t vk;
    uint8_t scan;
    uint8_t extended;
    uint8_t sided_vk;   // for Shift, Ctrl and Alt: the left or right key's own virtual key
    const char *name;
} Key;
enum {
    VK_SHIFT = 0x10,
    VK_CONTROL = 0x11,
    VK_MENU = 0x12,
    VK_CAPITAL = 0x14,
    VK_F10 = 0x79,
    VK_LSHIFT = 0xA0,
    VK_RSHIFT,
    VK_LCONTROL,
    VK_RCONTROL,
    VK_LMENU,
    VK_RMENU
};
static const Key keys[] = {
    { 0x00, 'A', 0x1E, 0, 0, "A" },
    { 0x01, 'S', 0x1F, 0, 0, "S" },
    { 0x02, 'D', 0x20, 0, 0, "D" },
    { 0x03, 'F', 0x21, 0, 0, "F" },
    { 0x04, 'H', 0x23, 0, 0, "H" },
    { 0x05, 'G', 0x22, 0, 0, "G" },
    { 0x06, 'Z', 0x2C, 0, 0, "Z" },
    { 0x07, 'X', 0x2D, 0, 0, "X" },
    { 0x08, 'C', 0x2E, 0, 0, "C" },
    { 0x09, 'V', 0x2F, 0, 0, "V" },
    { 0x0B, 'B', 0x30, 0, 0, "B" },
    { 0x0C, 'Q', 0x10, 0, 0, "Q" },
    { 0x0D, 'W', 0x11, 0, 0, "W" },
    { 0x0E, 'E', 0x12, 0, 0, "E" },
    { 0x0F, 'R', 0x13, 0, 0, "R" },
    { 0x10, 'Y', 0x15, 0, 0, "Y" },
    { 0x11, 'T', 0x14, 0, 0, "T" },
    { 0x12, '1', 0x02, 0, 0, "1" },
    { 0x13, '2', 0x03, 0, 0, "2" },
    { 0x14, '3', 0x04, 0, 0, "3" },
    { 0x15, '4', 0x05, 0, 0, "4" },
    { 0x16, '6', 0x07, 0, 0, "6" },
    { 0x17, '5', 0x06, 0, 0, "5" },
    { 0x18, 0xBB, 0x0D, 0, 0, "=" },
    { 0x19, '9', 0x0A, 0, 0, "9" },
    { 0x1A, '7', 0x08, 0, 0, "7" },
    { 0x1B, 0xBD, 0x0C, 0, 0, "-" },
    { 0x1C, '8', 0x09, 0, 0, "8" },
    { 0x1D, '0', 0x0B, 0, 0, "0" },
    { 0x1E, 0xDD, 0x1B, 0, 0, "]" },
    { 0x1F, 'O', 0x18, 0, 0, "O" },
    { 0x20, 'U', 0x16, 0, 0, "U" },
    { 0x21, 0xDB, 0x1A, 0, 0, "[" },
    { 0x22, 'I', 0x17, 0, 0, "I" },
    { 0x23, 'P', 0x19, 0, 0, "P" },
    { 0x24, 0x0D, 0x1C, 0, 0, "Enter" },
    { 0x25, 'L', 0x26, 0, 0, "L" },
    { 0x26, 'J', 0x24, 0, 0, "J" },
    { 0x27, 0xDE, 0x28, 0, 0, "'" },
    { 0x28, 'K', 0x25, 0, 0, "K" },
    { 0x29, 0xBA, 0x27, 0, 0, ";" },
    { 0x2A, 0xDC, 0x2B, 0, 0, "\\" },
    { 0x2B, 0xBC, 0x33, 0, 0, "," },
    { 0x2C, 0xBF, 0x35, 0, 0, "/" },
    { 0x2D, 'N', 0x31, 0, 0, "N" },
    { 0x2E, 'M', 0x32, 0, 0, "M" },
    { 0x2F, 0xBE, 0x34, 0, 0, "." },
    { 0x30, 0x09, 0x0F, 0, 0, "Tab" },
    { 0x31, 0x20, 0x39, 0, 0, "Space" },
    { 0x32, 0xC0, 0x29, 0, 0, "`" },
    { 0x33, 0x08, 0x0E, 0, 0, "Backspace" },
    { 0x35, 0x1B, 0x01, 0, 0, "Esc" },
    { 0x37, 0x5B, 0x5B, 1, 0, "Left Windows" },
    { 0x36, 0x5C, 0x5C, 1, 0, "Right Windows" },
    { 0x38, VK_SHIFT, 0x2A, 0, VK_LSHIFT, "Shift" },
    { 0x3C, VK_SHIFT, 0x36, 0, VK_RSHIFT, "Right Shift" },
    { 0x3B, VK_CONTROL, 0x1D, 0, VK_LCONTROL, "Ctrl" },
    { 0x3E, VK_CONTROL, 0x1D, 1, VK_RCONTROL, "Right Ctrl" },
    { 0x3A, VK_MENU, 0x38, 0, VK_LMENU, "Alt" },
    { 0x3D, VK_MENU, 0x38, 1, VK_RMENU, "Right Alt" },
    { 0x39, VK_CAPITAL, 0x3A, 0, 0, "Caps Lock" },
    { 0x41, 0x6E, 0x53, 0, 0, "Num Del" },
    { 0x43, 0x6A, 0x37, 0, 0, "Num *" },
    { 0x45, 0x6B, 0x4E, 0, 0, "Num +" },
    { 0x47, 0x90, 0x45, 0, 0, "Num Lock" },
    { 0x4B, 0x6F, 0x35, 1, 0, "Num /" },
    { 0x4C, 0x0D, 0x1C, 1, 0, "Num Enter" },
    { 0x4E, 0x6D, 0x4A, 0, 0, "Num -" },
    { 0x52, 0x60, 0x52, 0, 0, "Num 0" },
    { 0x53, 0x61, 0x4F, 0, 0, "Num 1" },
    { 0x54, 0x62, 0x50, 0, 0, "Num 2" },
    { 0x55, 0x63, 0x51, 0, 0, "Num 3" },
    { 0x56, 0x64, 0x4B, 0, 0, "Num 4" },
    { 0x57, 0x65, 0x4C, 0, 0, "Num 5" },
    { 0x58, 0x66, 0x4D, 0, 0, "Num 6" },
    { 0x59, 0x67, 0x47, 0, 0, "Num 7" },
    { 0x5B, 0x68, 0x48, 0, 0, "Num 8" },
    { 0x5C, 0x69, 0x49, 0, 0, "Num 9" },
    { 0x7A, 0x70, 0x3B, 0, 0, "F1" },
    { 0x78, 0x71, 0x3C, 0, 0, "F2" },
    { 0x63, 0x72, 0x3D, 0, 0, "F3" },
    { 0x76, 0x73, 0x3E, 0, 0, "F4" },
    { 0x60, 0x74, 0x3F, 0, 0, "F5" },
    { 0x61, 0x75, 0x40, 0, 0, "F6" },
    { 0x62, 0x76, 0x41, 0, 0, "F7" },
    { 0x64, 0x77, 0x42, 0, 0, "F8" },
    { 0x65, 0x78, 0x43, 0, 0, "F9" },
    { 0x6D, 0x79, 0x44, 0, 0, "F10" },
    { 0x67, 0x7A, 0x57, 0, 0, "F11" },
    { 0x6F, 0x7B, 0x58, 0, 0, "F12" },
    { 0x69, 0x7C, 0x64, 0, 0, "F13" },
    { 0x6B, 0x7D, 0x65, 0, 0, "F14" },
    { 0x71, 0x7E, 0x66, 0, 0, "F15" },
    { 0x72, 0x2D, 0x52, 1, 0, "Insert" },
    { 0x73, 0x24, 0x47, 1, 0, "Home" },
    { 0x74, 0x21, 0x49, 1, 0, "Page Up" },
    { 0x75, 0x2E, 0x53, 1, 0, "Delete" },
    { 0x77, 0x23, 0x4F, 1, 0, "End" },
    { 0x79, 0x22, 0x51, 1, 0, "Page Down" },
    { 0x7B, 0x25, 0x4B, 1, 0, "Left" },
    { 0x7C, 0x27, 0x4D, 1, 0, "Right" },
    { 0x7D, 0x28, 0x50, 1, 0, "Down" },
    { 0x7E, 0x26, 0x48, 1, 0, "Up" },
};
#define NKEYS (sizeof keys / sizeof *keys)
static uint8_t keystate[256];   // 0x80 down, 0x01 toggled
static const Key *key_mac(uint16_t mac_keycode) {
    for (size_t i = 0; i < NKEYS; i++)
        if (keys[i].mac == mac_keycode)
            return &keys[i];
    return NULL;
}
static const Key *key_vk(uint32_t vk) {
    for (size_t i = 0; i < NKEYS; i++)
        if (keys[i].vk == vk || (keys[i].sided_vk && keys[i].sided_vk == vk))
            return &keys[i];
    return NULL;
}
static const Key *key_scan(uint32_t scan, int extended) {
    for (size_t i = 0; i < NKEYS; i++)
        if (keys[i].scan == scan && keys[i].extended == extended)
            return &keys[i];
    return NULL;
}
void win_set_key(int vk, int down) {
    if (vk > 0 && vk < 256)
        keystate[vk] = (uint8_t)((keystate[vk] & 1) | (down ? 0x80 : 0));
    static const int mouse_button[7] = { -1, 0, 1, -1, 2, 3, 4 };   // VK_LBUTTON, RBUTTON, MBUTTON, XBUTTON1/2
    if (vk > 0 && vk < 7 && mouse_button[vk] >= 0)
        di_mouse_button(mouse_button[vk], down);
}

void win_key_from_cocoa(uint64_t hwnd, uint16_t mac_keycode, int down, int repeat, const uint16_t *chars, int nchars) {
    Win *win = win_get(hwnd);
    if (!win)
        return;
    if (mac_keycode == 0x65 && down && !repeat) {   // F9: RT_VK_DUMP frame snapshot
        extern void rt_vk_snapshot_request(void);
        rt_vk_snapshot_request();
    }
    if (mac_keycode == 0x6D && down && !repeat) {   // F10: RT_VK_DUMP bisection
        extern void rt_vk_skip_next(void);
        rt_vk_skip_next();
    }
    const Key *key = key_mac(mac_keycode);
    if (key) {
        if (key->vk == VK_CAPITAL && down)
            keystate[VK_CAPITAL] ^= 1;
        win_set_key(key->vk, down);
        if (key->sided_vk) {   // a left or right modifier: the generic key is down while either side is
            win_set_key(key->sided_vk, down);
            win_set_key(key->vk, (keystate[key->sided_vk ^ 1] & 0x80) || down);
        }
        di_key(key->scan, key->extended, down);
        rt_raw_key(key->scan, key->extended, key->vk, down);
    }
    int alt = (keystate[VK_MENU] & 0x80) != 0;
    uint32_t scan = key ? key->scan : 0;
    uint32_t extended = key ? key->extended : 0;
    uint64_t lparam = 1 | (uint64_t)scan << 16 | (uint64_t)extended << 24 | (alt ? 1ull << 29 : 0) |
                      ((repeat || !down) ? 1ull << 30 : 0) | (!down ? 1ull << 31 : 0);
    if (key) {
        int system_key = alt || key->vk == VK_MENU || key->vk == VK_F10;
        if (key->vk == VK_MENU && !down)
            system_key = 1;
        post(win->tid, hwnd, down ? (system_key ? WM_SYSKEYDOWN : WM_KEYDOWN) : (system_key ? WM_SYSKEYUP : WM_KEYUP),
             key->vk, lparam);
    }
    for (int i = 0; i < nchars; i++) {
        uint16_t ch = chars[i];
        if (ch >= 0xF700 && ch <= 0xF8FF)
            continue;   // AppKit function-key placeholders
        if (ch == 0x7F)
            ch = 0x08;   // Mac backspace
        post(win->tid, hwnd, alt ? WM_SYSCHAR : WM_CHAR, ch, lparam);
    }
}
void I_user32_dll_GetAsyncKeyState(CPU *c) {
    uint32_t vk = (uint32_t)A0 & 0xFF;
    RET((keystate[vk] & 0x80) ? 0x8000 : 0);
}
void I_user32_dll_GetKeyState(CPU *c) {
    uint32_t vk = (uint32_t)A0 & 0xFF;
    RET((uint64_t)(int64_t)(int16_t)(((keystate[vk] & 0x80) ? 0xFF80 : 0) | (keystate[vk] & 1)));
}
void I_user32_dll_GetKeyboardState(CPU *c) {
    memcpy(PTR(A0), keystate, 256);
    RET(1);
}
// US layout character for a virtual key
static uint16_t vk_char(uint32_t vk, int shift) {
    if (vk >= 'A' && vk <= 'Z')
        return (uint16_t)(shift ? vk : vk + 32);
    if (vk >= '0' && vk <= '9')
        return shift ? (uint16_t)")!@#$%^&*("[vk - '0'] : (uint16_t)vk;
    if (vk >= 0x60 && vk <= 0x69)
        return (uint16_t)('0' + vk - 0x60);
    switch (vk) {
    case 0x20:
        return ' ';
    case 0x0D:
        return '\r';
    case 0x09:
        return '\t';
    case 0x08:
        return 8;
    case 0x1B:
        return 0x1B;
    case 0xBA:
        return shift ? ':' : ';';
    case 0xBB:
        return shift ? '+' : '=';
    case 0xBC:
        return shift ? '<' : ',';
    case 0xBD:
        return shift ? '_' : '-';
    case 0xBE:
        return shift ? '>' : '.';
    case 0xBF:
        return shift ? '?' : '/';
    case 0xC0:
        return shift ? '~' : '`';
    case 0xDB:
        return shift ? '{' : '[';
    case 0xDC:
        return shift ? '|' : '\\';
    case 0xDD:
        return shift ? '}' : ']';
    case 0xDE:
        return shift ? '"' : '\'';
    case 0x6A:
        return '*';
    case 0x6B:
        return '+';
    case 0x6D:
        return '-';
    case 0x6E:
        return '.';
    case 0x6F:
        return '/';
    default:
        return 0;
    }
}
// MapVirtualKey(code, type: VK_TO_VSC 0, VSC_TO_VK 1, VK_TO_CHAR 2, VSC_TO_VK_EX 3, VK_TO_VSC_EX 4)
static uint32_t map_vk(uint32_t code, uint32_t type) {
    const Key *key;
    switch (type) {
    case 0:
    case 4:
        key = key_vk(code);
        return key ? (key->scan | (type == 4 && key->extended ? 0xE000 : 0)) : 0;
    case 1:
    case 3:
        key = key_scan(code & 0xFF, (code & 0xFF00) == 0xE000);
        return key ? (type == 3 && key->sided_vk ? key->sided_vk : key->vk) : 0;
    case 2:
        return vk_char(code, 1) >= 'A' && vk_char(code, 1) <= 'Z' ? vk_char(code, 1) : vk_char(code, 0);
    default:
        return 0;
    }
}
void I_user32_dll_MapVirtualKeyA(CPU *c) {
    RET(map_vk((uint32_t)A0, (uint32_t)A1));
}
void I_user32_dll_MapVirtualKeyW(CPU *c) {
    RET(map_vk((uint32_t)A0, (uint32_t)A1));
}
void I_user32_dll_MapVirtualKeyExA(CPU *c) {
    RET(map_vk((uint32_t)A0, (uint32_t)A1));
}
void I_user32_dll_MapVirtualKeyExW(CPU *c) {
    RET(map_vk((uint32_t)A0, (uint32_t)A1));
}
// ToUnicode(vk, scan, keystate[256], buf, n, flags)
void I_user32_dll_ToUnicode(CPU *c) {
    const uint8_t *key_states = PTR(A2);
    uint16_t ch = vk_char((uint32_t)A0, key_states && ((key_states[VK_SHIFT] & 0x80) != 0) !=
                                                          ((key_states[VK_CAPITAL] & 1) && A0 >= 'A' && A0 <= 'Z'));
    if (!ch || !AN(4)) {
        RET(0);
        return;
    }
    wr16(A3, ch);
    if (AN(4) > 1)
        wr16(A3 + 2, 0);
    RET(1);
}
// ToAsciiEx(vk, scan, keystate[256], WORD *out, flags, hkl)
void I_user32_dll_ToAsciiEx(CPU *c) {
    const uint8_t *key_states = PTR(A2);
    uint16_t ch = vk_char((uint32_t)A0, key_states && (key_states[VK_SHIFT] & 0x80));
    if (!ch || ch > 0x7F) {
        RET(0);
        return;
    }
    wr16(A3, ch);
    RET(1);
}
void I_user32_dll_ToAscii(CPU *c) {
    I_user32_dll_ToAsciiEx(c);
}
// GetKeyNameText(lParam, buf, n): scancode in bits 16-23, extended in bit 24
static void key_name(CPU *c, int wide) {
    const Key *key = key_scan((uint32_t)(A0 >> 16) & 0xFF, (int)(A0 >> 24) & 1);
    if (!key)
        key = key_scan((uint32_t)(A0 >> 16) & 0xFF, 0);
    const char *name = key ? key->name : "";
    uint32_t size = (uint32_t)A2;
    if (!size) {
        RET(0);
        return;
    }
    if (wide) {
        uint16_t *wide_name = utf8_to_w16(name);
        size_t length = w16len(wide_name);
        if (length >= size)
            length = size - 1;
        memcpy(PTR(A1), wide_name, length * 2);
        wr16(A1 + 2 * length, 0);
        free(wide_name);
        RET(length);
    } else {
        strlcpy(PTR(A1), name, size);
        RET(strlen(PTR(A1)));
    }
}
void I_user32_dll_GetKeyNameTextA(CPU *c) {
    key_name(c, 0);
}
void I_user32_dll_GetKeyNameTextW(CPU *c) {
    key_name(c, 1);
}

// ---------------- rectangles ----------------
static int32_t R(uint64_t rect, int i) {
    return (int32_t)rd32(rect + 4ull * (uint64_t)i);
}
void I_user32_dll_SetRect(CPU *c) {
    put_rect(A0, (int32_t)A1, (int32_t)A2, (int32_t)A3, (int32_t)AN(4));
    RET(1);
}
void I_user32_dll_SetRectEmpty(CPU *c) {
    put_rect(A0, 0, 0, 0, 0);
    RET(1);
}
void I_user32_dll_CopyRect(CPU *c) {
    if (!A0 || !A1) {
        RET(0);
        return;
    }
    memmove(PTR(A0), PTR(A1), 16);
    RET(1);
}
void I_user32_dll_IsRectEmpty(CPU *c) {
    RET(!A0 || R(A0, 2) <= R(A0, 0) || R(A0, 3) <= R(A0, 1));
}
void I_user32_dll_EqualRect(CPU *c) {
    RET(!memcmp(PTR(A0), PTR(A1), 16));
}
void I_user32_dll_InflateRect(CPU *c) {
    int32_t dx = (int32_t)A1;
    int32_t dy = (int32_t)A2;
    put_rect(A0, R(A0, 0) - dx, R(A0, 1) - dy, R(A0, 2) + dx, R(A0, 3) + dy);
    RET(1);
}
void I_user32_dll_OffsetRect(CPU *c) {
    int32_t dx = (int32_t)A1;
    int32_t dy = (int32_t)A2;
    put_rect(A0, R(A0, 0) + dx, R(A0, 1) + dy, R(A0, 2) + dx, R(A0, 3) + dy);
    RET(1);
}
void I_user32_dll_PtInRect(CPU *c) {
    int32_t x = (int32_t)A1;
    int32_t y = (int32_t)(A1 >> 32);
    RET(x >= R(A0, 0) && x < R(A0, 2) && y >= R(A0, 1) && y < R(A0, 3));
}
void I_user32_dll_IntersectRect(CPU *c) {
    int32_t left = R(A1, 0) > R(A2, 0) ? R(A1, 0) : R(A2, 0);
    int32_t top = R(A1, 1) > R(A2, 1) ? R(A1, 1) : R(A2, 1);
    int32_t right = R(A1, 2) < R(A2, 2) ? R(A1, 2) : R(A2, 2);
    int32_t bottom = R(A1, 3) < R(A2, 3) ? R(A1, 3) : R(A2, 3);
    if (right <= left || bottom <= top) {
        put_rect(A0, 0, 0, 0, 0);
        RET(0);
        return;
    }
    put_rect(A0, left, top, right, bottom);
    RET(1);
}
void I_user32_dll_UnionRect(CPU *c) {
    int first_empty = R(A1, 2) <= R(A1, 0) || R(A1, 3) <= R(A1, 1);
    int second_empty = R(A2, 2) <= R(A2, 0) || R(A2, 3) <= R(A2, 1);
    if (first_empty && second_empty) {
        put_rect(A0, 0, 0, 0, 0);
        RET(0);
        return;
    }
    if (first_empty) {
        memmove(PTR(A0), PTR(A2), 16);
        RET(1);
        return;
    }
    if (second_empty) {
        memmove(PTR(A0), PTR(A1), 16);
        RET(1);
        return;
    }
    put_rect(A0, R(A1, 0) < R(A2, 0) ? R(A1, 0) : R(A2, 0), R(A1, 1) < R(A2, 1) ? R(A1, 1) : R(A2, 1),
             R(A1, 2) > R(A2, 2) ? R(A1, 2) : R(A2, 2), R(A1, 3) > R(A2, 3) ? R(A1, 3) : R(A2, 3));
    RET(1);
}
// SubtractRect: only exact when the second rect covers a full side of the first (as on Windows)
void I_user32_dll_SubtractRect(CPU *c) {
    int32_t result[4];
    int32_t subtracted[4];
    for (int i = 0; i < 4; i++) {
        result[i] = R(A1, i);
        subtracted[i] = R(A2, i);
    }
    if (subtracted[0] <= result[0] && subtracted[2] >= result[2]) {
        if (subtracted[1] <= result[1] && subtracted[3] > result[1])
            result[1] = subtracted[3];
        else if (subtracted[3] >= result[3] && subtracted[1] < result[3])
            result[3] = subtracted[1];
    } else if (subtracted[1] <= result[1] && subtracted[3] >= result[3]) {
        if (subtracted[0] <= result[0] && subtracted[2] > result[0])
            result[0] = subtracted[2];
        else if (subtracted[2] >= result[2] && subtracted[0] < result[2])
            result[2] = subtracted[0];
    }
    put_rect(A0, result[0], result[1], result[2], result[3]);
    RET(result[2] > result[0] && result[3] > result[1]);
}

// ---------------- system parameters / message boxes / misc ----------------
#define LOGFONT_HEIGHT 0
#define LOGFONT_WEIGHT 16
#define LOGFONT_FACE_NAME 28
#define LOGFONT_FACE_NAME_LEN 32
#define LOGFONTA_SIZE 60
#define FW_NORMAL 400
static void put_logfont(uint64_t logfont) {
    memset(PTR(logfont), 0, LOGFONTA_SIZE);
    wr32(logfont + LOGFONT_HEIGHT, (uint32_t)-12);
    wr32(logfont + LOGFONT_WEIGHT, FW_NORMAL);
    strlcpy(PTR(logfont + LOGFONT_FACE_NAME), "Segoe UI", LOGFONT_FACE_NAME_LEN);
}
// NONCLIENTMETRICSA
#define NCM_BORDER_WIDTH 4
#define NCM_SCROLL_WIDTH 8
#define NCM_SCROLL_HEIGHT 12
#define NCM_CAPTION_WIDTH 16
#define NCM_CAPTION_HEIGHT 20
#define NCM_CAPTION_FONT 24
#define NCM_SM_CAPTION_WIDTH 84
#define NCM_SM_CAPTION_HEIGHT 88
#define NCM_SM_CAPTION_FONT 92
#define NCM_MENU_WIDTH 152
#define NCM_MENU_HEIGHT 156
#define NCM_MENU_FONT 160
#define NCM_STATUS_FONT 220
#define NCM_MESSAGE_FONT 280
#define NCM_SIZE 344
enum {
    SPI_GETMOUSE = 0x03,
    SPI_GETKEYBOARDSPEED = 0x0A,
    SPI_GETSCREENSAVEACTIVE = 0x10,
    SPI_SETSCREENSAVEACTIVE = 0x11,
    SPI_GETKEYBOARDDELAY = 0x16,
    SPI_GETNONCLIENTMETRICS = 0x29,
    SPI_GETWORKAREA = 0x30,
    SPI_GETFILTERKEYS = 0x32,
    SPI_SETFILTERKEYS = 0x33,
    SPI_GETTOGGLEKEYS = 0x34,
    SPI_SETTOGGLEKEYS = 0x35,
    SPI_GETSTICKYKEYS = 0x3A,
    SPI_SETSTICKYKEYS = 0x3B,
    SPI_GETHIGHCONTRAST = 0x42,
    SPI_SETHIGHCONTRAST = 0x43,
    SPI_GETFONTSMOOTHING = 0x4A,
    SPI_GETWHEELSCROLLLINES = 0x68,
    SPI_GETMOUSESPEED = 0x70,
    SPI_SETMOUSESPEED = 0x71,
    SPI_GETMENUANIMATION = 0x1002,
    SPI_GETKEYBOARDCUES = 0x100A,
    SPI_GETTOOLTIPFADE = 0x1018,
    SPI_GETFLATMENU = 0x1022,
    SPI_GETDROPSHADOW = 0x1024,
};
// SystemParametersInfoA(action, uiParam, pv, winIni)
void I_user32_dll_SystemParametersInfoA(CPU *c) {
    uint32_t action = (uint32_t)A0;
    uint64_t param = A2;
    switch (action) {
    case SPI_GETWORKAREA: {
        int32_t work_area[4];
        rt_primary_rect(work_area);
        put_rect(param, work_area[0], work_area[1], work_area[2], work_area[3]);
        RET(1);
        return;
    }
    case SPI_GETNONCLIENTMETRICS: {
        uint32_t size = rd32(param);
        if (size > NCM_SIZE)
            size = NCM_SIZE;
        memset(PTR(param + 4), 0, size - 4);
        wr32(param + NCM_BORDER_WIDTH, 1);
        wr32(param + NCM_SCROLL_WIDTH, 17);
        wr32(param + NCM_SCROLL_HEIGHT, 17);
        wr32(param + NCM_CAPTION_WIDTH, 22);
        wr32(param + NCM_CAPTION_HEIGHT, 22);
        put_logfont(param + NCM_CAPTION_FONT);
        wr32(param + NCM_SM_CAPTION_WIDTH, 22);
        wr32(param + NCM_SM_CAPTION_HEIGHT, 22);
        put_logfont(param + NCM_SM_CAPTION_FONT);
        wr32(param + NCM_MENU_WIDTH, 19);
        wr32(param + NCM_MENU_HEIGHT, 19);
        put_logfont(param + NCM_MENU_FONT);
        put_logfont(param + NCM_STATUS_FONT);
        put_logfont(param + NCM_MESSAGE_FONT);
        RET(1);
        return;
    }
    case SPI_GETFILTERKEYS:
    case SPI_GETTOGGLEKEYS:
    case SPI_GETSTICKYKEYS:
    case SPI_GETHIGHCONTRAST:   // all off
    {
        uint32_t size = rd32(param);
        if (size >= 8 && size <= 64)
            memset(PTR(param + 4), 0, size - 4);
        RET(1);
        return;
    }
    case SPI_SETFILTERKEYS:
    case SPI_SETTOGGLEKEYS:
    case SPI_SETSTICKYKEYS:
    case SPI_SETSCREENSAVEACTIVE:
    case SPI_SETHIGHCONTRAST:
    case SPI_SETMOUSESPEED:
        RET(1);
        return;
    case SPI_GETSCREENSAVEACTIVE:
        wr32(param, 0);
        RET(1);
        return;
    case SPI_GETMOUSE:   // the two thresholds and the acceleration
        wr32(param, 6);
        wr32(param + 4, 10);
        wr32(param + 8, 1);
        RET(1);
        return;
    case SPI_GETMOUSESPEED:
        wr32(param, 10);
        RET(1);
        return;
    case SPI_GETKEYBOARDSPEED:
        wr32(param, 31);
        RET(1);
        return;
    case SPI_GETKEYBOARDDELAY:
        wr32(param, 1);
        RET(1);
        return;
    case SPI_GETWHEELSCROLLLINES:
        wr32(param, 3);
        RET(1);
        return;
    case SPI_GETFONTSMOOTHING:
        wr32(param, 1);
        RET(1);
        return;
    case SPI_GETMENUANIMATION:
    case SPI_GETDROPSHADOW:
    case SPI_GETFLATMENU:
    case SPI_GETTOOLTIPFADE:
    case SPI_GETKEYBOARDCUES:   // menu/UI effects: off
        wr32(param, 0);
        RET(1);
        return;
    default: {
        static uint32_t seen[64];
        static int seen_count;
        int already_seen = 0;
        for (int i = 0; i < seen_count; i++)
            if (seen[i] == action)
                already_seen = 1;
        if (!already_seen && seen_count < 64) {
            seen[seen_count++] = action;
            rt_log("[user32] SystemParametersInfoA(0x%x) not supported\n", action);
        }
        RET(0);
    }
    }
}
// MessageBox(hwnd, text, caption, type): logged; the "yes"/"ok" answer is returned
#define MB_TYPEMASK 0xF
enum { MB_OK, MB_OKCANCEL, MB_ABORTRETRYIGNORE, MB_YESNOCANCEL, MB_YESNO, MB_RETRYCANCEL };
enum { IDOK = 1, IDCANCEL = 2, IDABORT = 3, IDYES = 6 };
static void message_box(CPU *c, int wide) {
    char *text = A1 ? str_arg(A1, wide) : strdup("");
    char *caption = A2 ? str_arg(A2, wide) : strdup("");
    rt_log("[user32] MessageBox \"%s\": %s\n", caption, text);
    free(text);
    free(caption);
    switch ((uint32_t)A3 & MB_TYPEMASK) {
    case MB_ABORTRETRYIGNORE:
        RET(IDABORT);
        break;
    case MB_YESNOCANCEL:
    case MB_YESNO:
        RET(IDYES);
        break;
    case MB_RETRYCANCEL:
        RET(IDCANCEL);
        break;
    default:
        RET(IDOK);
    }
}
void I_user32_dll_MessageBoxA(CPU *c) {
    message_box(c, 0);
}
void I_user32_dll_MessageBoxW(CPU *c) {
    message_box(c, 1);
}
void I_user32_dll_MessageBeep(CPU *c) {
    RET(1);
}
void I_user32_dll_DisableProcessWindowsGhosting(CPU *c) {
}
void I_user32_dll_NotifyWinEvent(CPU *c) {
}
void I_user32_dll_RegisterDeviceNotificationW(CPU *c) {
    RET(0xDE7000001ull);
}
void I_user32_dll_UnregisterDeviceNotification(CPU *c) {
    RET(1);
}
// hooks are accepted but never called
void I_user32_dll_SetWindowsHookExA(CPU *c) {
    RET(0x400001);
}
void I_user32_dll_SetWindowsHookExW(CPU *c) {
    RET(0x400001);
}
void I_user32_dll_UnhookWindowsHookEx(CPU *c) {
    RET(1);
}
void I_user32_dll_CallNextHookEx(CPU *c) {
    RET(0);
}

// ---------------- RT_INPUT_SCRIPT: scripted input for testing menus without a person ----------------
// "ms:item,ms:item,...": after each delay (ms since the previous item) press a key or take a screenshot.
// Items: esc enter up down left right tab space backspace, a mac key code number, or shot=/path.ppm.
// Keys go to the window the game renders into, like real key presses (window messages + DirectInput).
#include <pthread.h>
#include <unistd.h>
extern uint64_t rt_last_surface_hwnd;
void rt_request_screenshot(const char *path);
static void *input_script(void *arg) {
    char *script = strdup((const char *)arg);
    char *save_ptr = NULL;
    for (char *item = strtok_r(script, ",", &save_ptr); item; item = strtok_r(NULL, ",", &save_ptr)) {
        char *colon = strchr(item, ':');
        if (!colon)
            continue;
        *colon = 0;
        usleep((useconds_t)atoi(item) * 1000);
        const char *what = colon + 1;
        if (!strncmp(what, "shot=", 5)) {
            rt_request_screenshot(what + 5);
            rt_log("[input] screenshot %s\n", what + 5);
            continue;
        }
        static const struct {
            const char *name;
            uint16_t mac;
        } names[] = { { "esc", 0x35 },   { "enter", 0x24 }, { "up", 0x7E },    { "down", 0x7D },     { "left", 0x7B },
                      { "right", 0x7C }, { "tab", 0x30 },   { "space", 0x31 }, { "backspace", 0x33 } };
        int mac = -1;
        for (size_t i = 0; i < sizeof names / sizeof *names; i++)
            if (!strcmp(what, names[i].name))
                mac = names[i].mac;
        if (mac < 0 && *what >= '0' && *what <= '9')
            mac = atoi(what);
        uint64_t hwnd = rt_last_surface_hwnd;
        if (mac < 0 || !hwnd) {
            rt_log("[input] skipped %s\n", what);
            continue;
        }
        rt_log("[input] %s\n", what);
        uint16_t ch = mac == 0x24 ? '\r' : mac == 0x35 ? 27 : 0;
        win_key_from_cocoa(hwnd, (uint16_t)mac, 1, 0, &ch, ch ? 1 : 0);
        usleep(60000);
        win_key_from_cocoa(hwnd, (uint16_t)mac, 0, 0, NULL, 0);
    }
    free(script);
    return NULL;
}
__attribute__((constructor)) static void input_script_start(void) {
    const char *script = getenv("RT_INPUT_SCRIPT");
    if (!script || !*script)
        return;
    pthread_t thread;
    pthread_create(&thread, NULL, input_script, (void *)script);
    pthread_detach(thread);
}
