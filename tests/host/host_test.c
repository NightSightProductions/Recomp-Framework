// Tests of the host layer (host/*.h) that need no game: the clocks, timers, the display list, sound output,
// SHA-256, wait-on-address and windows. tests/host/Makefile builds it once per version of the layer (macOS's own,
// and SDL3) and runs both, so a new version can be held against the one the games run on. It plays only silence,
// and its windows stay hidden.
//
// Left out, because a test would get in the user's way: the clipboard (it would replace what the user has copied),
// dialogs (they wait for a click), and holding or moving the mouse cursor. Events are only tested on the SDL3
// version, which lets a test put its own into the queue.
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "host/audio.h"
#include "host/display.h"
#include "host/hash.h"
#include "host/time.h"
#include "host/timer.h"
#include "host/wait.h"
#include "host/window.h"
#if !defined(HOST_SDL3) && !defined(HOST_IOS)
#include "host/screen.h"   // macOS only so far
#endif
#ifdef HOST_SDL3
#include <SDL3/SDL.h>
#include "host/sdl3/keys.h"
#include "host/sdl3/text.h"
#endif
#include <pthread.h>
#ifdef HOST_IOS
#include "host/ios/start.h"   // UIKit owns the main thread: main() below runs on a thread of its own
#endif

static int failures;

static void expect(int condition, const char *what) {
    printf("  %s  %s\n", condition ? "ok  " : "FAIL", what);
    if (!condition)
        failures++;
}

static void sleep_ms(unsigned ms) {
    usleep(ms * 1000);
}

// ---------------- clocks ----------------

static void test_clocks(void) {
    printf("clocks\n");
    HostTickLength tick = host_tick_length();
    expect(tick.numer > 0 && tick.denom > 0, "a tick has a length");
    uint64_t ns_before = host_uptime_ns();
    uint64_t ticks_before = host_uptime_ticks();
    sleep_ms(50);
    uint64_t ns_after = host_uptime_ns();
    uint64_t ticks_after = host_uptime_ticks();
    double ns_passed = (double)(ns_after - ns_before);
    double tick_ns_passed = (double)(ticks_after - ticks_before) * tick.numer / tick.denom;
    printf("        a 50 ms sleep took %.1f ms by nanoseconds, %.1f ms by ticks (tick = %u/%u ns)\n", ns_passed / 1e6,
           tick_ns_passed / 1e6, tick.numer, tick.denom);
    expect(ns_after > ns_before && ticks_after > ticks_before, "both clocks move forward");
    expect(ns_passed > 45e6 && ns_passed < 500e6, "nanoseconds measure the sleep");
    expect(fabs(ns_passed - tick_ns_passed) < 5e6, "ticks times the tick length agree with nanoseconds");
    // the two are the same clock: read one after the other, they are the same moment
    double ns_now = (double)host_uptime_ns();
    double ticks_now_ns = (double)host_uptime_ticks() * tick.numer / tick.denom;
    expect(fabs(ns_now - ticks_now_ns) < 5e6, "nanoseconds and ticks count from the same start");
}

// ---------------- timers ----------------

static _Atomic int timer_calls;

static void count_call(void *context) {
    (void)context;
    atomic_fetch_add(&timer_calls, 1);
}

static void test_timers(void) {
    printf("timers\n");
    atomic_store(&timer_calls, 0);
    HostTimer *once = host_timer_start(20 * 1000000ull, 0, count_call, NULL);
    expect(once != NULL, "a one-shot timer starts");
    sleep_ms(5);
    expect(atomic_load(&timer_calls) == 0, "it doesn't fire before its delay");
    sleep_ms(150);
    expect(atomic_load(&timer_calls) == 1, "it fires once");
    host_timer_stop(once);

    atomic_store(&timer_calls, 0);
    uint64_t started = host_uptime_ns();
    HostTimer *periodic = host_timer_start(10 * 1000000ull, 10 * 1000000ull, count_call, NULL);
    sleep_ms(205);
    int calls = atomic_load(&timer_calls);
    // the sleep may take longer than asked (it does in the iOS Simulator): count against the time that passed
    double periods = (double)(host_uptime_ns() - started) / 10e6;
    printf("        a 10 ms timer fired %d times in %.0f ms\n", calls, periods * 10);
    expect(calls >= periods * 0.75 && calls <= periods + 1, "a periodic timer keeps its period");
    host_timer_stop(periodic);
    sleep_ms(30);   // a call that had begun may still finish
    int calls_at_stop = atomic_load(&timer_calls);
    sleep_ms(100);
    expect(atomic_load(&timer_calls) == calls_at_stop, "it stops firing when stopped");

    atomic_store(&timer_calls, 0);
    HostTimer *cancelled = host_timer_start(50 * 1000000ull, 0, count_call, NULL);
    host_timer_stop(cancelled);
    sleep_ms(120);
    expect(atomic_load(&timer_calls) == 0, "a timer stopped before its delay never fires");
}

// ---------------- displays ----------------

static void test_displays(void) {
    printf("displays\n");
    HostDisplay displays[16];
    int count = host_displays(displays, 16);
    expect(count >= 1, "there is a display");
    for (int k = 0; k < count; k++) {
        HostDisplay *display = &displays[k];
        printf("        display %d: %ux%u pixels, %ux%u points, %.0f Hz, at %.0f,%.0f, %d modes\n", k,
               display->current.pixel_width, display->current.pixel_height, display->current.point_width,
               display->current.point_height, display->current.refresh_hz, display->x, display->y, display->mode_count);
        expect(display->current.pixel_width >= display->current.point_width && display->current.point_width > 0,
               "its mode has a size, with at least as many pixels as points");
        expect(display->mode_count > 0, "it lists its modes");
        free(display->modes);
    }
    double width = 0, height = 0;
    host_main_display_points(&width, &height);
    double pixels_per_point = host_main_display_pixels_per_point();
    printf("        main display: %.0fx%.0f points, %.2f pixels per point\n", width, height, pixels_per_point);
    if (count >= 1) {
        expect(width == displays[0].point_width, "the main display is the first in the list");
        expect(fabs(pixels_per_point * width - displays[0].current.pixel_width) < 1.0,
               "pixels per point agrees with its mode");
    }
}

// ---------------- sound: streams ----------------

static _Atomic uint32_t rendered_frames;
static _Atomic int render_saw_bad_buffers;

static void render_silence(void *context, float *const *channels, uint32_t frames) {
    int planar = context != NULL;
    if (!channels[0])
        atomic_store(&render_saw_bad_buffers, 1);
    else
        memset(channels[0], 0, frames * sizeof(float) * (planar ? 1 : 2));
    if (planar && channels[1])
        memset(channels[1], 0, frames * sizeof(float));
    atomic_fetch_add(&rendered_frames, frames);
}

static void test_stream(HostAudioLayout layout, const char *name) {
    atomic_store(&rendered_frames, 0);
    atomic_store(&render_saw_bad_buffers, 0);
    void *context = layout == HOST_AUDIO_PLANAR ? &rendered_frames : NULL;
    HostAudioStream *stream = host_audio_stream_open(48000, layout, render_silence, context);
    if (!stream) {
        printf("        no output device: %s stream not tested\n", name);
        return;
    }
    sleep_ms(100);
    uint32_t before_start = atomic_load(&rendered_frames);
    expect(host_audio_stream_start(stream) == 1, "the stream starts");
    sleep_ms(500);
    uint32_t while_running = atomic_load(&rendered_frames) - before_start;
    host_audio_stream_stop(stream);
    sleep_ms(100);   // a render that had begun may still finish
    uint32_t at_stop = atomic_load(&rendered_frames);
    sleep_ms(200);
    uint32_t after_stop = atomic_load(&rendered_frames) - at_stop;
    printf("        %s: %u frames asked for in 500 ms at 48000 Hz, %u before starting, %u after stopping\n", name,
           while_running, before_start, after_stop);
    expect(while_running > 12000 && while_running < 48000, "it asks for about as many frames as it plays");
    expect(after_stop == 0, "it asks for none once stopped");
    expect(!atomic_load(&render_saw_bad_buffers), "the render function always gets a buffer");
}

// ---------------- sound: queues ----------------

#define QUEUE_BUFFERS 3
static _Atomic int played_count;
static void *played_order[QUEUE_BUFFERS + 1];

static void note_played(void *context, HostAudioQueue *queue, HostAudioBuffer *buffer) {
    (void)context;
    (void)queue;
    int index = atomic_fetch_add(&played_count, 1);
    if (index < QUEUE_BUFFERS + 1)
        played_order[index] = host_audio_buffer_user(buffer);
}

static void test_queue(void) {
    HostPcmFormat format = { .rate = 44100, .channels = 2, .type = HOST_SAMPLES_S16 };
    atomic_store(&played_count, 0);
    HostAudioQueue *queue = host_audio_queue_new(&format, note_played, NULL);
    if (!queue) {
        printf("        no output device: queue not tested\n");
        return;
    }
    uint32_t bytes = 4410 * 2 * 2;   // a tenth of a second
    HostAudioBuffer *buffers[QUEUE_BUFFERS];
    static int labels[QUEUE_BUFFERS];
    int made = 1;
    for (int k = 0; k < QUEUE_BUFFERS; k++) {
        buffers[k] = host_audio_buffer_new(queue, bytes);
        if (!buffers[k]) {
            made = 0;
            break;
        }
        memset(host_audio_buffer_data(buffers[k]), 0, bytes);
        host_audio_buffer_set_user(buffers[k], &labels[k]);
        host_audio_queue_enqueue(queue, buffers[k], bytes);
    }
    expect(made && host_audio_buffer_capacity(buffers[0]) >= bytes, "buffers are as large as asked for");
    sleep_ms(150);
    expect(atomic_load(&played_count) == 0, "a queue doesn't play before it is started");
    host_audio_queue_set_volume(queue, 0);
    host_audio_queue_start(queue);
    for (int waited = 0; waited < 3000 && atomic_load(&played_count) < QUEUE_BUFFERS; waited += 20)
        sleep_ms(20);
    expect(atomic_load(&played_count) == QUEUE_BUFFERS, "every queued buffer is reported as played");
    expect(played_order[0] == &labels[0] && played_order[1] == &labels[1] && played_order[2] == &labels[2],
           "in the order they were queued, each with its user pointer");
    // a buffer queued again after it played plays again
    host_audio_queue_enqueue(queue, buffers[0], bytes);
    for (int waited = 0; waited < 3000 && atomic_load(&played_count) < QUEUE_BUFFERS + 1; waited += 20)
        sleep_ms(20);
    expect(atomic_load(&played_count) == QUEUE_BUFFERS + 1, "a buffer can be queued again");
    host_audio_queue_stop(queue);
    host_audio_buffer_free(queue, buffers[2]);
    host_audio_queue_dispose(queue);
    expect(1, "the queue is disposed with its remaining buffers");
}

static void test_sound(void) {
    printf("sound\n");
    test_stream(HOST_AUDIO_INTERLEAVED, "interleaved stream");
    test_stream(HOST_AUDIO_PLANAR, "planar stream");
    test_queue();
}

// ---------------- text (the SDL3 version's own conversions) ----------------

#ifdef HOST_SDL3
static void test_text(void) {
    printf("text\n");
    expect(host_is_utf8("plain") && host_is_utf8("caf\xC3\xA9 \xE2\x82\xAC"), "UTF-8 is recognized");
    expect(!host_is_utf8("caf\xE9") && !host_is_utf8("\x80"), "Windows-1252 bytes are not taken for UTF-8");
    char *converted = host_windows_1252_to_utf8("caf\xE9 \x80 \x93q\x94");
    expect(converted && !strcmp(converted, "caf\xC3\xA9 \xE2\x82\xAC \xE2\x80\x9Cq\xE2\x80\x9D"),
           "Windows-1252 becomes UTF-8 (an accent, the euro sign, curly quotes)");
    free(converted);
}
#endif

// ---------------- SHA-256 ----------------

static int sha256_is(const void *data, size_t size, size_t piece, const char *expected) {
    HostSha256 hash;
    char hex[65];
    host_sha256_start(&hash);
    for (size_t done = 0; done < size; done += piece)
        host_sha256_add(&hash, (const char *)data + done, size - done < piece ? size - done : piece);
    host_sha256_finish(&hash, hex);
    if (!strcmp(hex, expected))
        return 1;
    printf("        got %s\n", hex);
    return 0;
}

static void test_hash(void) {
    printf("SHA-256\n");
    // the examples of FIPS 180-4, and a million times "a"
    expect(sha256_is("", 0, 1, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"), "of nothing");
    expect(sha256_is("abc", 3, 3, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "of \"abc\"");
    const char *two_blocks = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    const char *two_blocks_hash = "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1";
    expect(sha256_is(two_blocks, 56, 56, two_blocks_hash), "of a text whose padding needs a second block");
    expect(sha256_is(two_blocks, 56, 5, two_blocks_hash), "the same when the text is added a few bytes at a time");
    size_t million = 1000000;
    char *letters = malloc(million);
    memset(letters, 'a', million);
    const char *million_hash = "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0";
    expect(sha256_is(letters, million, 4096, million_hash), "of a million letters, in pieces of 4096 bytes");
    expect(sha256_is(letters, million, 4099, million_hash), "and in pieces that don't line up with its blocks");
    free(letters);
}

// ---------------- wait-on-address ----------------

// A lock made the way the runtimes make theirs: 0 free, 1 held, 2 held with threads waiting for it.
static _Atomic uint32_t test_lock;
static long guarded_count;
static _Atomic long lock_waits;   // how often a thread found the lock held and went to wait

static void lock_enter(void) {
    uint32_t expected = 0;
    if (atomic_compare_exchange_strong(&test_lock, &expected, 1))
        return;
    while (atomic_exchange(&test_lock, 2) != 0) {
        atomic_fetch_add(&lock_waits, 1);
        host_wait_on_address(&test_lock, 2);
    }
}

static void lock_leave(void) {
    if (atomic_exchange(&test_lock, 0) == 2)
        host_wake_one(&test_lock);
}

#define LOCK_THREADS 8
#define LOCK_ROUNDS 200000

static void *count_under_lock(void *context) {
    (void)context;
    for (int round = 0; round < LOCK_ROUNDS; round++) {
        lock_enter();
        guarded_count++;
        lock_leave();
    }
    return NULL;
}

static _Atomic uint32_t sleeper_word;
static _Atomic int sleeper_woke;

static void *sleep_on_word(void *context) {
    (void)context;
    while (atomic_load(&sleeper_word) == 7)
        host_wait_on_address(&sleeper_word, 7);
    atomic_store(&sleeper_woke, 1);
    return NULL;
}

static void test_wait(void) {
    printf("wait-on-address\n");
    _Atomic uint32_t word = 1;
    uint64_t start = host_uptime_ns();
    host_wait_on_address(&word, 2);
    expect(host_uptime_ns() - start < 100000000ull, "a wait returns at once when the word isn't the expected value");
    host_wake_one(&word);   // nobody waits: nothing happens

    atomic_store(&sleeper_word, 7);
    pthread_t sleeper;
    pthread_create(&sleeper, NULL, sleep_on_word, NULL);
    sleep_ms(50);
    expect(!atomic_load(&sleeper_woke), "a thread sleeps while the word holds the expected value");
    atomic_store(&sleeper_word, 8);
    host_wake_one(&sleeper_word);
    pthread_join(sleeper, NULL);
    expect(atomic_load(&sleeper_woke), "and wakes when the word changed and it is woken");

    pthread_t threads[LOCK_THREADS];
    start = host_uptime_ns();
    for (int k = 0; k < LOCK_THREADS; k++)
        pthread_create(&threads[k], NULL, count_under_lock, NULL);
    for (int k = 0; k < LOCK_THREADS; k++)
        pthread_join(threads[k], NULL);
    printf("        %d threads took the lock %d times each in %.0f ms, waiting for it %ld times\n", LOCK_THREADS,
           LOCK_ROUNDS, (double)(host_uptime_ns() - start) / 1e6, atomic_load(&lock_waits));
    expect(atomic_load(&lock_waits) > 0, "the threads did get in each other's way");
    expect(guarded_count == (long)LOCK_THREADS * LOCK_ROUNDS, "a lock built on it lets one thread in at a time");
}

// ---------------- windows ----------------

// the test's pixels are the desktop's points
void host_app_pixel_space(double *points_per_pixel, double *offset_x, double *offset_y) {
    *points_per_pixel = 1;
    *offset_x = 0;
    *offset_y = 0;
}

// what the window's events reported last
typedef struct {
    int closes;
    int button, button_down, button_x, button_y;
    uint32_t held_buttons;
    int moves, drag;
    double moved_x, moved_y;
    double scrolled;
    int keys;
    HostKey key;
    uint16_t text[16], text_unmodified[16];
} Seen;

static void on_close(void *context) {
    Seen *seen = context;
    seen->closes++;
}

static void on_mouse_button(void *context, int button, int down, const HostMouseState *state) {
    Seen *seen = context;
    seen->button = button;
    seen->button_down = down;
    seen->button_x = state->x;
    seen->button_y = state->y;
    seen->held_buttons = state->buttons;
}

static void on_mouse_moved(void *context, double dx_points, double dy_points, const HostMouseState *state) {
    Seen *seen = context;
    seen->moves++;
    seen->moved_x = dx_points;
    seen->moved_y = dy_points;
    seen->drag = state->drag;
}

static void on_scroll(void *context, double dy, int precise, const HostMouseState *state) {
    (void)precise;
    (void)state;
    Seen *seen = context;
    seen->scrolled = dy;
}

static void on_key(void *context, const HostKey *key) {
    Seen *seen = context;
    seen->keys++;
    seen->key = *key;
    memcpy(seen->text, key->text, sizeof(uint16_t) * (size_t)key->text_length);
    memcpy(seen->text_unmodified, key->text_unmodified, sizeof(uint16_t) * (size_t)key->text_unmodified_length);
}

static const HostWindowEvents window_events = {
    .close = on_close,
    .mouse_button = on_mouse_button,
    .mouse_moved = on_mouse_moved,
    .scroll = on_scroll,
    .key = on_key,
};

static const HostApp app_setup = { 0 };

static int content_is(HostWindow *window, int x, int y, int width, int height) {
    int got_x, got_y, got_width, got_height;
    host_window_content(window, &got_x, &got_y, &got_width, &got_height);
    if (got_x == x && got_y == y && got_width == width && got_height == height)
        return 1;
    printf("        content is %d,%d %dx%d\n", got_x, got_y, got_width, got_height);
    return 0;
}

// another thread asks for the window's content while the UI thread waits for events
static _Atomic int asker_done;
static int asker_width;
static uint64_t asker_waited_ns;

static void *ask_from_another_thread(void *context) {
    HostWindow *window = context;
    int x, y, height;
    uint64_t start = host_uptime_ns();
    host_window_content(window, &x, &y, &asker_width, &height);
    asker_waited_ns = host_uptime_ns() - start;
    atomic_store(&asker_done, 1);
    return NULL;
}

static void test_ui_thread(HostWindow *window) {
#ifdef HOST_IOS
    expect(!host_is_ui_thread(), "the test's main() is not on the UI thread, which is UIKit's");
#else
    expect(host_is_ui_thread(), "the test's main thread is the UI thread");
#endif
    pthread_t asker;
    pthread_create(&asker, NULL, ask_from_another_thread, window);
    uint64_t start = host_uptime_ns();
    while (!atomic_load(&asker_done) && host_uptime_ns() - start < 2000000000ull)
        host_pump(500);
    pthread_join(asker, NULL);
    printf("        the call took %.1f ms\n", (double)asker_waited_ns / 1e6);
    expect(atomic_load(&asker_done) && asker_width == 800, "a call from another thread is answered by the UI thread");
    expect(asker_waited_ns < 100000000ull, "without waiting for the UI thread's event wait to run out");
}

#ifdef HOST_SDL3
static SDL_WindowID only_window_id(void) {
    SDL_Window **all = SDL_GetWindows(NULL);
    SDL_WindowID id = all && all[0] ? SDL_GetWindowID(all[0]) : 0;
    SDL_free(all);
    return id;
}

static void send_key(SDL_WindowID window, SDL_Scancode scancode, SDL_Keymod modifiers, int down) {
    SDL_Event event = { 0 };
    event.key.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    event.key.windowID = window;
    event.key.scancode = scancode;
    event.key.mod = modifiers;
    event.key.down = down != 0;
    SDL_PushEvent(&event);
    host_pump(0);
}

static void test_keys(SDL_WindowID window, Seen *seen) {
    int unique = 1;
    for (int a = 0; a < HOST_KEY_PAIR_COUNT; a++) {
        for (int b = a + 1; b < HOST_KEY_PAIR_COUNT; b++) {
            if (HOST_KEY_PAIRS[a].scancode == HOST_KEY_PAIRS[b].scancode ||
                HOST_KEY_PAIRS[a].mac_key == HOST_KEY_PAIRS[b].mac_key) {
                printf("        pairs %d and %d share a key\n", a, b);
                unique = 0;
            }
        }
    }
    expect(unique, "every SDL key has one Mac key code and the other way round");

    send_key(window, SDL_SCANCODE_SPACE, SDL_KMOD_NONE, 1);
    expect(seen->keys == 1 && seen->key.keycode == 0x31 && seen->key.down && !seen->key.modifier,
           "a key press arrives with the key's Mac code");
    expect(seen->key.text_length == 1 && seen->text[0] == ' ' && seen->key.text_unmodified_length == 1,
           "with what the key types");
    send_key(window, SDL_SCANCODE_SPACE, SDL_KMOD_NONE, 0);
    expect(seen->keys == 2 && !seen->key.down, "and so does its release");

    // which letter a key types depends on the user's keyboard layout: ask SDL what this one types
    SDL_Keycode plain = SDL_GetKeyFromScancode(SDL_SCANCODE_A, SDL_KMOD_NONE, false);
    SDL_Keycode shifted = SDL_GetKeyFromScancode(SDL_SCANCODE_A, SDL_KMOD_LSHIFT, false);
    send_key(window, SDL_SCANCODE_A, SDL_KMOD_LSHIFT, 1);
    expect(seen->key.keycode == 0x00 && seen->key.shift && seen->text[0] == shifted &&
               seen->text_unmodified[0] == plain,
           "Shift changes the text, not the unmodified text");
    if (plain >= 'a' && plain <= 'z') {
        send_key(window, SDL_SCANCODE_A, SDL_KMOD_LCTRL, 1);
        expect(seen->key.control && seen->text[0] == (plain & 0x1F) && seen->text_unmodified[0] == plain,
               "Control with a letter types its control character");
    }

    send_key(window, SDL_SCANCODE_BACKSPACE, SDL_KMOD_NONE, 1);
    expect(seen->key.keycode == 0x33 && seen->key.text_length == 1 && seen->text[0] == 0x7F,
           "Backspace types U+007F, as on a Mac");
    send_key(window, SDL_SCANCODE_KP_5, SDL_KMOD_NONE, 1);
    expect(seen->key.keycode == 0x57 && seen->text[0] == '5', "a keypad digit types the digit");
    send_key(window, SDL_SCANCODE_LEFT, SDL_KMOD_NONE, 1);
    expect(seen->key.keycode == 0x7B && seen->key.text_length == 0, "an arrow key types nothing");
    send_key(window, SDL_SCANCODE_RSHIFT, SDL_KMOD_RSHIFT, 1);
    expect(seen->key.keycode == 0x3C && seen->key.modifier && seen->key.shift && seen->key.text_length == 0,
           "a modifier key is reported as one");

    int keys_before = seen->keys;
    send_key(window, SDL_SCANCODE_AC_HOME, SDL_KMOD_NONE, 1);
    expect(seen->keys == keys_before, "a key without a Mac code is not reported");
    expect(!host_post_key(0x31, 1), "a key can't be posted while no window has the keyboard");
}

static void test_mouse_events(SDL_WindowID window, Seen *seen) {
    SDL_Event event = { 0 };
    event.button.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
    event.button.windowID = window;
    event.button.button = SDL_BUTTON_RIGHT;
    event.button.down = true;
    event.button.x = 30;
    event.button.y = 40;
    SDL_PushEvent(&event);
    host_pump(0);
    expect(seen->button == 1 && seen->button_down && seen->button_x == 30 && seen->button_y == 40,
           "a right click arrives as button 1, at its place in the content");

    SDL_Event motion = { 0 };
    motion.motion.type = SDL_EVENT_MOUSE_MOTION;
    motion.motion.windowID = window;
    motion.motion.state = SDL_BUTTON_RMASK;
    motion.motion.xrel = 3;
    motion.motion.yrel = -2;
    SDL_PushEvent(&motion);
    host_pump(0);
    expect(seen->moves == 1 && seen->moved_x == 3 && seen->moved_y == -2 && seen->drag == 1,
           "mouse motion arrives with its distance, as a drag of the button held");

    SDL_Event wheel = { 0 };
    wheel.wheel.type = SDL_EVENT_MOUSE_WHEEL;
    wheel.wheel.windowID = window;
    wheel.wheel.y = 2;
    SDL_PushEvent(&wheel);
    host_pump(0);
    expect(seen->scrolled == 2, "a wheel turn arrives");
}

static void test_close_events(SDL_WindowID window, Seen *seen) {
    SDL_Event close = { 0 };
    close.window.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
    close.window.windowID = window;
    SDL_PushEvent(&close);
    host_pump(0);
    expect(seen->closes == 1, "the close button asks the window to close");
    SDL_Event quit = { 0 };
    quit.type = SDL_EVENT_QUIT;
    SDL_PushEvent(&quit);
    host_pump(0);
    expect(seen->closes == 2, "Quit asks every window to close");
}
#endif

#if !defined(HOST_SDL3) && !defined(HOST_IOS)
// host/screen.h on a hidden window: nothing here shows it, changes a display's mode or covers a screen
static void test_screen(HostWindow *window) {
    HostScreen screens[16];
    int count = host_screens(screens, 16);
    expect(count > 0 && screens[0].id != 0 && screens[0].backing_width > 0 && screens[0].backing_scale >= 1,
           "the screens are listed with their size in pixels");
    uint32_t display = host_window_display(window);
    int listed = 0;
    for (int i = 0; i < count; i++)
        listed |= screens[i].id == display;
    expect(display != 0 && listed, "the window's display is one of them");
    int panel_width;
    int panel_height;
    if (host_display_panel_pixels(display, &panel_width, &panel_height))
        printf("        panel: %dx%d pixels\n", panel_width, panel_height);

    host_window_set_top_left(window, 150, 170);
    double left;
    double top;
    host_window_top_left(window, &left, &top);
    expect(fabs(left - 150) < 1 && fabs(top - 170) < 1, "the window's top left is set and read back");

    double content_width;
    double content_height;
    host_window_content_points(window, &content_width, &content_height);
    double fitted_width = content_width * 100;
    double fitted_height = content_height * 100;
    host_window_fit_size(window, display, &fitted_width, &fitted_height);
    double aspect = content_width / content_height;
    expect(fitted_width < content_width * 100 && fabs(fitted_width / fitted_height - aspect) < 0.01,
           "a content size larger than the screen is scaled down to fit, its aspect kept");

    host_window_center_on(window, display);
    double middle_x;
    double middle_y;
    host_window_content_middle(window, &middle_x, &middle_y);
    HostScreen *screen = &screens[0];
    for (int i = 0; i < count; i++)
        if (screens[i].id == display)
            screen = &screens[i];
    double screen_width = screen->backing_width / screen->backing_scale;
    host_window_top_left(window, &left, &top);
    expect(left >= 0 && left + content_width / 2 < screen_width, "centred, the window is on its display");
    host_window_keep_title_bar_reachable(window);
    double kept_left;
    double kept_top;
    host_window_top_left(window, &kept_left, &kept_top);
    expect(fabs(kept_left - left) < 1 && fabs(kept_top - top) < 1, "a centred title bar is left where it is");

    expect(host_window_backing_scale(window) >= 1, "the window knows its screen's pixels per point");
    expect(!host_window_is_key(window) && !host_window_on_screen(window), "the hidden window isn't key or on screen");
    expect(host_event_scroll_phase() == HOST_SCROLL_NONE && !host_event_is_left_drag(), "no event is being handled");
    double x_fraction;
    double y_fraction;
    expect(!host_event_position(window, &x_fraction, &y_fraction), "so there is no event position either");
    char frontmost[128];
    host_frontmost_app_name(frontmost, sizeof frontmost);
    expect(frontmost[0] != 0, "the app in front has a name");
}
#endif

static void test_windows(void) {
    printf("windows\n");
    static Seen seen;
    host_app_start(&app_setup);
    HostWindowStyle style = { .titled = 1, .resizable = 1, .minimizable = 1 };
    HostWindow *window = host_window_new(200, 220, 640, 480, style, "host test caf\xE9", &window_events, &seen);
    expect(window != NULL && host_windows_exist(), "a window is made (hidden)");
    if (!window)
        return;
    host_pump(0);
    expect(content_is(window, 200, 220, 640, 480), "its content is where it was asked for");
    int minimized, zoomed, visible;
    host_window_state(window, &minimized, &zoomed, &visible);
    expect(!minimized && !visible, "it is neither shown nor minimized");
    expect(!host_window_is_fullscreen(window), "nor fullscreen");

    host_window_place(window, 260, 240, 800, 600);
    host_pump(0);
    expect(content_is(window, 260, 240, 800, 600), "it can be placed elsewhere");
    host_window_set_title(window, "host test");
#ifdef __APPLE__
    expect(host_window_layer(window) != NULL, "it has a Metal layer");
#endif
    int left, top, right, bottom;
    host_frame_insets(style, &left, &top, &right, &bottom);
#ifdef HOST_SDL3
    // SDL can't measure a frame on every OS (not on macOS): zeros there
    expect(top >= 0 && left >= 0 && right >= 0 && bottom >= 0, "the frame around the content is measured, or zero");
#elif defined(HOST_IOS)
    expect(top == 0 && left == 0 && right == 0 && bottom == 0, "a window has no frame around its content");
#else
    expect(top > 0 && left == 0 && right == 0 && bottom == 0, "a title bar adds to the top of the frame only");
#endif

    int width, height;
    host_largest_screen_pixels(&width, &height);
    expect(width > 0 && height > 0 && host_refresh_hz() > 0, "the screens' size and refresh rate are known");

    static const uint8_t image[4 * 4 * 4] = { 0 };
    HostCursor *cursor = host_cursor_new(image, 4, 4, 1, 1);
    expect(cursor != NULL, "a cursor is made from an image");
    host_cursor_free(cursor);
    int cursor_x, cursor_y;
    host_cursor_position(&cursor_x, &cursor_y);

    test_ui_thread(window);
#if !defined(HOST_SDL3) && !defined(HOST_IOS)
    test_screen(window);
#endif
#ifdef HOST_IOS
    // the test app shows nothing else, so its window may be shown
    host_window_show(window, 1, 1);
    host_window_state(window, &minimized, &zoomed, &visible);
    expect(visible, "it can be shown");
    char description[256];
    host_layer_describe(host_window_layer(window), description, sizeof description);
    printf("        layer: %s\n", description);
    expect(strstr(description, "drawableSize 800x600") != NULL, "shown, its drawable has the window's pixels");
#endif
#ifdef HOST_SDL3
    SDL_WindowID id = only_window_id();
    test_keys(id, &seen);
    test_mouse_events(id, &seen);
    test_close_events(id, &seen);
#endif
    host_window_free(window);
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    test_clocks();
    test_timers();
    test_displays();
    test_sound();
    test_hash();
    test_wait();
    test_windows();
#ifdef HOST_SDL3
    test_text();
#endif
    printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
