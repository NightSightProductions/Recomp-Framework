// No GPU or controller required. Use the runtime's real window lookup and message queue.
#include "window.c"
#include <assert.h>

int cocoa_active(void) {
    return 0;
}
void cocoa_cursor_pos(int *x, int *y) {
    assert(0);
}
void *cocoa_window_layer(void *window) {
    return window;
}

void test_gamepad_callbacks(void);

int main(void) {
    Win top = { .hwnd = HWND_BASE, .tid = 42 };
    Win child = { .hwnd = HWND_BASE + 16, .parent = HWND_BASE, .style = WS_CHILD };
    wins[0] = &top;
    wins[1] = &child;
    test_gamepad_callbacks();
    assert(!rt_window_metal_layer(child.hwnd));
    assert(!nqueues);
    top.ns = &top;
    assert(rt_window_metal_layer(child.hwnd) == &top);
    assert(nqueues == 1);
    Queue *queue = queues[0];
    assert(queue->tid == top.tid && queue->count == 1);
    assert(rt_window_metal_layer(top.hwnd) == &top);
    assert(queue->count == 1);
    test_gamepad_callbacks();
    assert(queue->count == 3);
    for (int i = 0; i < queue->count; i++) {
        QMsg *message = &queue->messages[i];
        assert(message->hwnd == top.hwnd && message->msg == 0x0219);
        assert(message->wparam == 7 && !message->lparam);
    }
    puts("DXMT controller notifications passed");
    return 0;
}

// window.c's input script constructor references these runtime services.
uint64_t rt_last_surface_hwnd;
void rt_log(const char *format, ...) {}
void rt_raw_key(uint32_t scan, int extended, uint32_t vk, int down) {}
void di_key(uint32_t scan, int ext, int down) {}
void di_mouse_button(int button, int down) {}
void rt_request_screenshot(const char *path) {}
void rt_vk_snapshot_request(void) {}
void rt_vk_skip_next(void) {}
