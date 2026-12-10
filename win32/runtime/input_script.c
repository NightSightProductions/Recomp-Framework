// RT_INPUT_SCRIPT: scripted input for unattended runs (title -> menu -> gameplay, benchmarks).
//
// The file is a list of timed steps (one per line); the runtime replays them into the same input state the
// shims already serve: keys go through DirectInput (dinput8.c) + the window messages / GetAsyncKeyState state
// (cocoa32.m), and the controller buttons/triggers/sticks become a virtual XInput pad in slot 0 (misc.c),
// merged with a real controller if one is connected. Captures are requested from the D3D9 bridge.
//
// Format (times in seconds since launch; `#` starts a comment, blank lines are ignored):
//
//     t=1.5 key=return down          key down            key names: return esc space tab backspace up down left right a..z 0..9
//     t=1.7 key=return up            key up              (or a raw macOS virtual key code number)
//     t=2.0 key=return press         down then up (hold 60 ms, override with `hold=<ms>`)
//     t=2.5 pad=a down               controller button   a b x y start back lb rb lthumb rthumb pup pdown pleft pright
//     t=2.7 pad=a up
//     t=3.0 trigger=lt 200           analog trigger 0..255 (lt/rt)
//     t=3.2 axis=lx 24000            thumbstick axis, signed 16-bit (lx ly rx ry); `stick=ly 0.5` takes -1..1
//     t=4.0 shot=/tmp/menu.bmp       capture the next presented frame to this path
//     t=4.1 log=reached-title        a marker line in the log (harmless, useful for synchronization)
//
// An item is only applied once; the reader then waits for the next item's time. The process start is the
// origin, and the game window is not up for the first seconds, so keep the first step a few seconds in.
//
// RT_INPUT_SCRIPT may also be the script inline (steps separated by ';' or newlines) instead of a file path.
#include "rt32.h"
#include <time.h>
#include <unistd.h>
#include <string.h>
#include <strings.h>

// Virtual XInput pad in slot 0, set by the script and merged into XInputGetState (misc.c).
volatile uint16_t rt_script_buttons;
volatile uint8_t rt_script_lt, rt_script_rt;
volatile int16_t rt_script_lx, rt_script_ly, rt_script_rx, rt_script_ry;
int rt_script_pad_on;   // once the script touches the pad, slot 0 reports connected for the rest of the run

// cocoa32.m: a key event through the normal path (DirectInput state + window messages + GetAsyncKeyState)
void rt_input_key(unsigned short mac_code, int down);
// d3d9_bridge.cpp: capture the next present to this path (weak fallback below when there is no D3D9 backend)
__attribute__((weak)) void rt_capture_request(const char *path) { (void)path; }

static double now_s(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

// macOS virtual key codes for the named keys (the same set the hotkey automation uses)
static int key_code(const char *n) {
    static const struct { const char *n; int c; } keys[] = {
        {"return", 36}, {"enter", 36}, {"esc", 53}, {"space", 49}, {"tab", 48}, {"backspace", 51},
        {"up", 126}, {"down", 125}, {"left", 123}, {"right", 124},
        {"a", 0}, {"s", 1}, {"d", 2}, {"f", 3}, {"h", 4}, {"g", 5}, {"z", 6}, {"x", 7}, {"c", 8}, {"v", 9},
        {"b", 11}, {"q", 12}, {"w", 13}, {"e", 14}, {"r", 15}, {"y", 16}, {"t", 17}, {"1", 18}, {"2", 19},
        {"3", 20}, {"4", 21}, {"6", 22}, {"5", 23}, {"0", 29}, {"9", 25}, {"7", 26}, {"8", 28},
    };
    for (unsigned i = 0; i < sizeof keys / sizeof *keys; i++) if (!strcasecmp(n, keys[i].n)) return keys[i].c;
    if (*n >= '0' && *n <= '9') return atoi(n);   // a raw macOS key code
    return -1;
}

static uint16_t pad_button(const char *n) {
    static const struct { const char *n; uint16_t b; } pad[] = {
        {"a", 0x1000}, {"b", 0x2000}, {"x", 0x4000}, {"y", 0x8000}, {"start", 0x0010}, {"back", 0x0020},
        {"lb", 0x0100}, {"rb", 0x0200}, {"lthumb", 0x0040}, {"rthumb", 0x0080},
        {"pup", 0x0001}, {"pdown", 0x0002}, {"pleft", 0x0004}, {"pright", 0x0008},
        {"up", 0x0001}, {"down", 0x0002}, {"left", 0x0004}, {"right", 0x0008},
    };
    for (unsigned i = 0; i < sizeof pad / sizeof *pad; i++) if (!strcasecmp(n, pad[i].n)) return pad[i].b;
    return 0;
}

// apply one "<op>=<value> [argument]" step; `hold` is the default press duration in ms
static void apply_step(char *op, char *value, char *arg, int hold) {
    if (!strcmp(op, "pad") || !strcmp(op, "trigger") || !strcmp(op, "axis") || !strcmp(op, "stick"))
        rt_script_pad_on = 1;
    if (!strcmp(op, "key")) {
        int code = key_code(value);
        if (code < 0) { rt_log("[input] unknown key '%s'", value); return; }
        int down = !arg || !strcasecmp(arg, "down") || !strcasecmp(arg, "press");
        int up = !arg || !strcasecmp(arg, "up") || !strcasecmp(arg, "press");
        if (down) rt_input_key((unsigned short)code, 1);
        if (!strcasecmp(arg ? arg : "press", "press")) { usleep((useconds_t)hold * 1000); rt_input_key((unsigned short)code, 0); }
        else if (arg && !strcasecmp(arg, "up")) rt_input_key((unsigned short)code, 0);
        (void)up;
        rt_log("[input] key %s %s", value, arg ? arg : "press");
    } else if (!strcmp(op, "pad")) {
        uint16_t b = pad_button(value);
        if (!b) { rt_log("[input] unknown pad button '%s'", value); return; }
        if (!arg || !strcasecmp(arg, "down") || !strcasecmp(arg, "press")) rt_script_buttons |= b;
        if (!arg || !strcasecmp(arg, "up") || !strcasecmp(arg, "press")) {
            if (!strcasecmp(arg ? arg : "press", "press")) { usleep((useconds_t)hold * 1000); rt_script_buttons &= (uint16_t)~b; }
            else if (arg && !strcasecmp(arg, "up")) rt_script_buttons &= (uint16_t)~b;
        }
        rt_log("[input] pad %s %s", value, arg ? arg : "press");
    } else if (!strcmp(op, "trigger")) {
        uint8_t v = (uint8_t)(arg ? atoi(arg) : 255);
        if (!strcasecmp(value, "lt")) rt_script_lt = v; else if (!strcasecmp(value, "rt")) rt_script_rt = v;
        rt_log("[input] trigger %s %u", value, v);
    } else if (!strcmp(op, "axis")) {
        int v = arg ? atoi(arg) : 0;
        if (!strcasecmp(value, "lx")) rt_script_lx = (int16_t)v; else if (!strcasecmp(value, "ly")) rt_script_ly = (int16_t)v;
        else if (!strcasecmp(value, "rx")) rt_script_rx = (int16_t)v; else if (!strcasecmp(value, "ry")) rt_script_ry = (int16_t)v;
        rt_log("[input] axis %s %d", value, v);
    } else if (!strcmp(op, "stick")) {   // -1..1 floats
        int v = (int)(atof(arg ? arg : "0") * (arg && atof(arg) < 0 ? 32768 : 32767));
        if (!strcasecmp(value, "lx")) rt_script_lx = (int16_t)v; else if (!strcasecmp(value, "ly")) rt_script_ly = (int16_t)v;
        else if (!strcasecmp(value, "rx")) rt_script_rx = (int16_t)v; else if (!strcasecmp(value, "ry")) rt_script_ry = (int16_t)v;
        rt_log("[input] stick %s %d", value, v);
    } else if (!strcmp(op, "shot")) {
        rt_capture_request(value); rt_log("[input] shot %s", value);
    } else if (!strcmp(op, "log")) {
        rt_log("[input] %s", value);
    } else {
        rt_log("[input] unknown step '%s'", op);
    }
}

// Expand $NAME / ${NAME} from the environment so one script can write into a per-run capture directory
// (RT_CAPTURE_DIR/f30.bmp). Unknown names expand to the empty string.
static char *expand_env(const char *in) {
    size_t cap = strlen(in) + 64, n = 0;
    char *out = malloc(cap);
    for (const char *p = in; *p; ) {
        if (*p != '$') { if (n + 2 > cap) { cap *= 2; out = realloc(out, cap); } out[n++] = *p++; continue; }
        const char *name = p + 1; int brace = 0;
        if (*name == '{') { brace = 1; name++; }
        const char *end = name;
        while ((*end >= 'A' && *end <= 'Z') || (*end >= 'a' && *end <= 'z') || (*end >= '0' && *end <= '9') || *end == '_') end++;
        size_t nl = (size_t)(end - name);
        if (brace && *end == '}') end++;
        char key[128];
        if (nl < sizeof key) { memcpy(key, name, nl); key[nl] = 0; } else key[0] = 0;
        const char *v = key[0] ? getenv(key) : NULL;
        if (v) { size_t vl = strlen(v); if (n + vl + 2 > cap) { cap = (n + vl) * 2 + 64; out = realloc(out, cap); } memcpy(out + n, v, vl); n += vl; }
        p = end;
    }
    out[n] = 0;
    return out;
}

static void run_script(char *text) {
    double t0 = now_s();
    char *save = NULL;
    // split on ';' and newlines so the inline form and the file form share one reader
    for (char *line = strtok_r(text, "\r\n;", &save); line; line = strtok_r(NULL, "\r\n;", &save)) {
        char *hash = strchr(line, '#'); if (hash) *hash = 0;
        while (*line == ' ' || *line == '\t') line++;
        char *end = line + strlen(line); while (end > line && (end[-1] == ' ' || end[-1] == '\t')) *--end = 0;
        if (!*line) continue;
        double at = 0; int hold = 60;
        char *p = line;
        if (!strncmp(p, "t=", 2) || !strncmp(p, "at=", 3)) { p = strchr(p, '=') + 1; at = atof(p); while (*p && *p != ' ' && *p != '\t') p++; while (*p == ' ' || *p == '\t') p++; }
        char *eq = strchr(p, '='); if (!eq) continue;
        *eq = 0;
        char *value = eq + 1;
        char *arg = NULL;
        char *sp = value; while (*sp && *sp != ' ' && *sp != '\t') sp++;
        if (*sp) { *sp = 0; arg = sp + 1; while (*arg == ' ' || *arg == '\t') arg++; }
        char *hs = arg ? strstr(arg, "hold=") : NULL;
        if (hs) { hold = atoi(hs + 5); *hs = 0; }
        double wait = at - (now_s() - t0);
        if (wait > 0) usleep((useconds_t)(wait * 1e6));
        apply_step(p, value, arg && *arg ? arg : NULL, hold);
    }
}

static void *input_script_thread(void *arg) {
    run_script((char *)arg);
    return NULL;
}

__attribute__((constructor)) static void input_script_start(void) {
    const char *s = getenv("RT_INPUT_SCRIPT");
    if (!s || !*s) return;
    FILE *f = fopen(s, "rb");
    char *text = NULL;
    if (f) {
        fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        if (n > 0) { text = malloc((size_t)n + 1); size_t got = fread(text, 1, (size_t)n, f); text[got] = 0; }
        fclose(f);
    }
    if (!text) text = strdup(s);   // inline form
    char *expanded = expand_env(text);
    free(text);
    rt_log("[input] script %s (%zu bytes)", f ? s : "<inline>", strlen(expanded));
    pthread_t t; pthread_create(&t, NULL, input_script_thread, expanded); pthread_detach(t);
}
