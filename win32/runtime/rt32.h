// win32 runtime: shared declarations for the Windows API shims.
//
// Import shims are `void I_<dll>_<name>(CPU *c)`. The translated caller has pushed the return address, so the
// first stack argument is at esp+4; after the shim returns the caller pops the return address itself. stdcall
// shims (almost all of the Windows API) also pop their arguments: SHIM(sym, n) adds 4*n to esp; CRT functions are
// cdecl (CSHIM, the caller cleans up).
#pragma once
#include "cpu32.h"
#include "tables32.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <pthread.h>

#define ARG(i) rds32(c->esp + 4 + 4 * (i))
#define ARGF(i) rdsf(c->esp + 4 + 4 * (i))
#define ARGD(i) rdsd(c->esp + 4 + 4 * (i))   // a double occupying stack slots i, i+1
#define ARG64(i) rds64(c->esp + 4 + 4 * (i))
// Natives (translator --native: guest functions replaced by host code; RT_NATIVE_OFF=all|addr,... runs the translated
// code instead). A native reads its arguments with ARG(i) (this = c->ecx for thiscall), sets c->eax, and pops its
// stack arguments itself if the guest function is callee-cleanup (stdcall/thiscall `ret n`): NATIVE_POP(n slots).
// CALL_ORIG runs the translated original with the same registers and arguments, leaving esp as it was.
int rt_native_enabled(uint32_t a);
#define NATIVE_POP(n) (c->esp += 4u * (n))
#define CALL_ORIG(addr)                                                                                                \
    do {                                                                                                               \
        void F_##addr##__orig(CPU *);                                                                                  \
        uint32_t sp_ = c->esp;                                                                                         \
        F_##addr##__orig(c);                                                                                           \
        c->esp = sp_;                                                                                                  \
    } while (0)
static inline void *gp(uint32_t guest_address) {   // guest pointer -> host (NULL stays NULL)
    return guest_address ? G2H(guest_address) : NULL;
}
static inline uint32_t hg(const void *host_pointer) {   // host pointer into the window -> guest
    return host_pointer ? H2G(host_pointer) : 0;
}
#define PTR(i) gp(ARG(i))
#define STR(i) ((const char *)gp(ARG(i)))
#define WSTR(i) ((const uint16_t *)gp(ARG(i)))

#define SHIM(sym, n)                                                                                                   \
    static uint32_t sym##_body(CPU *c);                                                                                \
    void I_##sym(CPU *c) {                                                                                             \
        uint32_t r_ = sym##_body(c);                                                                                   \
        c->eax = r_;                                                                                                   \
        c->esp += 4u * (n);                                                                                            \
    }                                                                                                                  \
    static uint32_t sym##_body(CPU *c)
#define CSHIM(sym) SHIM(sym, 0)
// a shim that an opt-in part of the runtime may replace with a fuller one (gdi32.c's GDI over misc.c's stubs)
#define WEAK_SHIM(sym, n)                                                                                              \
    static uint32_t sym##_body(CPU *c);                                                                                \
    __attribute__((weak)) void I_##sym(CPU *c) {                                                                       \
        uint32_t r_ = sym##_body(c);                                                                                   \
        c->eax = r_;                                                                                                   \
        c->esp += 4u * (n);                                                                                            \
    }                                                                                                                  \
    static uint32_t sym##_body(CPU *c)
// shims that set registers themselves (64-bit results in edx:eax, x87 results in st0)
#define RAWSHIM(sym) void I_##sym(CPU *c)

// ---- runtime services (rt32.c) ----
extern int rt_verbose;
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void rt_fatal(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
void rt_game_on_fatal(void) __attribute__((weak));   // optional, in the game project: called by rt_fatal before abort
uint32_t guest_call(CPU *c, uint32_t addr, int nargs, const uint32_t *args);   // any convention: esp restored
// run another shim with its own argument frame below the caller's (kernel32.c): a shim built on another shim
uint32_t rt_call_shim(CPU *c, void (*fn)(CPU *), int n, const uint32_t *args);
uint32_t rt_host_fn(gfn f, const char *name);   // native function -> guest-callable address (stdcall/cdecl as f does)
uint32_t rt_host_fn_ctx(void (*f)(CPU *, uintptr_t), uintptr_t ctx, const char *name);   // same, with a context value
gfn rt_import_by_name(const char *dll, const char *name);   // shim for GetProcAddress
CPU *rt_cpu(void);   // the calling thread's CPU

// guest address space
uint32_t gvm_alloc(uint32_t addr, uint32_t size, int commit, uint32_t prot);   // VirtualAlloc-like; 0 on failure
int gvm_free(uint32_t addr);
int gvm_protect(uint32_t addr, uint32_t size, uint32_t prot);
int gvm_query(uint32_t addr, uint32_t *base, uint32_t *size, uint32_t *state, uint32_t *prot);
uint32_t gmalloc(uint32_t n);
uint32_t gcalloc(uint32_t n, uint32_t sz);
uint32_t grealloc(uint32_t p, uint32_t n);
void gfree(uint32_t p);
uint32_t gmsize(uint32_t p);
uint32_t gstrdup(const char *s);

// debugging: RT_WATCH=<guest address> logs bulk writes by runtime shims (file reads, memcpy...) that cover it
extern uint32_t rt_watch_addr;
void rt_watch_bulk(uint32_t dst, uint32_t n, const char *who);
#define WATCH_BULK(dst, n, who)                                                                                        \
    do {                                                                                                               \
        if (__builtin_expect(rt_watch_addr != 0, 0))                                                                   \
            rt_watch_bulk((dst), (n), (who));                                                                          \
    } while (0)

// per-thread state
typedef struct RtThread {
    CPU *cpu;
    uint32_t teb, tid;
    uint32_t last_error;
    pthread_t pt;
    uint32_t handle;
} RtThread;
RtThread *rt_thread(void);
#define LAST_ERROR (rt_thread()->last_error)
uint32_t rt_teb_alloc(RtThread *t, uint32_t stack_lo, uint32_t stack_hi);
extern uint32_t rt_peb, rt_process_heap;

// rt_game.dinput_filter: a game's own changes to what DirectInput reports (dinput8.c), e.g. keys a script holds or
// disables. Each function may be 0. They run with dinput8's lock held, on the thread reading the device, so they must
// not call back into dinput8 (rt_dinput_queue_key_event takes the same lock).
typedef struct {
    void (*keyboard_state)(uint8_t keys[256]);            // the state GetDeviceState returns, after the user's keys
    uint8_t (*mouse_button)(int button, uint8_t state);   // a mouse button's state byte (0 or 0x80), button 0..7
    int (*key_event_visible)(uint8_t dik);                // 0: a buffered key event the game never sees
} RtDinputFilter;

// per-game settings: the game project fills rt_game before rt_init (see src/game.c)
typedef struct {
    const char *name;   // display name (window titles, logs)
    const char *exe;   // the Windows executable's file name ("game.exe")
    const char *win_dir;   // where the game believes it is installed (default C:\Games\Game)
    const char *docs_dir;   // the folder SHGetFolderPath returns (default C:\Users\Player\Documents)
    const char *image;   // the executable image to load, e.g. a DRM-free copy made at build time ("orig.exe"):
    // found in the app's Resources, next to the binary, or one folder up (dev builds)
    uint32_t steam_app_id;   // Steam app ID (0: not a Steam game); steam32.c signs in through the Steam for Mac client
    uint32_t features;       // RT_F_* opt-in runtime behaviours (0: the runtime behaves as it always has)
    const RtDinputFilter *dinput_filter;   // 0: DirectInput reports the user's input as it is
    uint32_t features2;   // RT_F2_*: more opt-in runtime behaviours (features has no bits left)
    int display_width, display_height;   // the display the game sees (0: the Mac's screen), the frame scaled to fit
} RtGame32;
void rt_update_screen_size(void);   // rt_screen_w/h: the display's size (see display_width)

// dinput8.c, for a game's own code: the user's key (a DIK scan code), and a buffered key event that changes no key's
// state (a scripted tap)
int rt_dinput_key_down(int dik);
void rt_dinput_queue_key_event(uint8_t dik, int down);

// rt_game.features: behaviours a game opts into. Each was added for a particular port (FNV, BLR) and changes what an
// existing game would see, so none is on unless the game's game.c sets it before rt_init.
#define RT_F_THREAD_MSGQ          (1u << 0)    // user32: a window's messages go to the thread that created it; WM_QUIT
                                               // to the calling thread; a thread's windows close when it exits;
                                               // ShowWindow orders the Mac window in and out
#define RT_F_KEEP_CAPTURE         (1u << 1)    // user32: ReleaseCapture ignored while the mouse is grabbed (BLR)
#define RT_F_MOUSE_GRAB           (1u << 2)    // cocoa/dinput: a hidden cursor is parked and detached (relative mouse);
                                               // an exclusive DirectInput mouse hides and grabs it
#define RT_F_MOUSE_PIXEL_DELTAS   (1u << 3)    // cocoa: mouse deltas in backing pixels (x backingScaleFactor)
#define RT_F_WHEEL_NOTCHES        (1u << 4)    // cocoa: the wheel in 120-per-notch steps, trackpad momentum dropped
#define RT_F_NO_DEACTIVATE        (1u << 5)    // cocoa: losing focus posts no WM_ACTIVATE(WA_INACTIVE)
#define RT_F_BRING_FORWARD        (1u << 6)    // cocoa: the game's window is ordered front (and re-activated) on
                                               // creation and on entering fullscreen
#define RT_F_NO_APP_NAP           (1u << 7)    // cocoa: App Nap off while running (latency-critical activity)
#define RT_F_METAL_HUD            (1u << 8)    // cocoa: Cmd+Shift+H toggles Apple's Metal HUD, Cmd+Shift+U MetalFX
#define RT_F_SRGB_LAYER           (1u << 9)    // Metal layers tagged sRGB
#define RT_F_METALFX_PRESENT      (1u << 10)   // mtl_render: the drawable at window pixels, MetalFX spatial upscale
#define RT_F_METAL_2_FRAMES       (1u << 11)   // mtl_render: 2 frames in flight (default 3)
#define RT_F_METAL_PIPELINE_ARCHIVE (1u << 12) // mtl_render: a binary pipeline archive for mtlr_prewarm
#define RT_F_METAL_STATE_CACHE    (1u << 13)   // mtl_render: encoder state cache, trimmed constant uploads
#define RT_F_DXVK_DRAWABLE_SIZE   (1u << 14)   // d3d9 (DXVK): the swapchain extent is the layer's drawable size
#define RT_F_PP_FULL              (1u << 15)   // sm3msl at run time: partial-precision (_pp) math at full precision
#define RT_F_COM_DSOUND_DSHOW     (1u << 16)   // CoCreateInstance gives DirectSound and a DirectShow filter graph
#define RT_F_STEAM_AUTH_TICKET    (1u << 17)   // steam: GetAuthSessionTicket (a placeholder ticket offline)
#define RT_F_NETWORK              (1u << 18)   // winsock/wininet open real sockets and HTTP requests
#define RT_F_CXX_EH               (1u << 19)   // _CxxThrowException catches through the translator's --cxx-eh frames
#define RT_F_WM_CHAR              (1u << 20)   // cocoa: keyDown posts WM_CHAR (as TranslateMessage would)
#define RT_F_GUEST_MIMALLOC       (1u << 21)   // the guest heap on mimalloc (a 1.5 GiB arena; HeapSize is the usable size)
#define RT_F_CHDIR_GAME_DIR       (1u << 22)   // rt_init: chdir to the game folder (relative paths resolve there)
#define RT_F_GUARD_FILE_MODIFY    (1u << 23)   // deletes/renames only under the game's content, save and temp folders
#define RT_F_PATH_ABOVE_WINDIR    (1u << 24)   // drive paths above win_dir map next to the game folder (exe in Binaries\Win32)
#define RT_F_SYSTEM_DLL_HANDLES   (1u << 25)   // GetModuleHandle/LoadLibrary give handles for system DLLs the runtime
                                               // implements (d3d11, dxgi, opengl32, physxloader included)
#define RT_F_STRICT_RESERVE       (1u << 26)   // VirtualAlloc(MEM_RESERVE) over a taken range fails (487) as on Windows
#define RT_F_INI_UNQUOTE          (1u << 27)   // GetPrivateProfileString strips matching quotes from values
#define RT_F_THREAD_QOS           (1u << 28)   // the game's main thread at QoS USER_INTERACTIVE, SetThreadPriority as a
                                               // QoS class, the processor count the host's (chips with few top cores)
#define RT_F_CENTER_WINDOW        (1u << 29)   // cocoa: the windowed game window is centered on its screen (exactly, and
                                               // again when the game resizes it, until the player moves it); dragging
                                               // the title bar doesn't grab the mouse
#define RT_F_PANEL_MODE           (1u << 30)   // cocoa: fullscreen on a scaled display mode switches that display to its
                                               // panel's own pixels until fullscreen ends (RT_PANEL_MODE=0/1 overrides)
// rt_game.features2
#define RT_F2_MODULES_ON_LOAD     (1u << 0)    // modules the exe doesn't import load when the game LoadLibrary's them,
                                               // from the file it names (DLLs a game unpacks at run time)
#define RT_F2_INPUT_ROUTING       (1u << 1)    // user32: keyboard messages go to the focus window and mouse messages to
                                               // the child window under the cursor, in its coordinates, as on Windows
#define RT_F2_FIT_DRAWABLE        (1u << 2)    // cocoa: the game's layer keeps its drawable's size and aspect, fitted in
                                               // the window on black (host fitted_drawable), mouse positions inside it
#define RT_F2_CS_DEBUG_INFO       (1u << 3)    // InitializeCriticalSection gives each section a zeroed DebugInfo block,
                                               // as Windows 7 and Wine do, instead of -1 (Windows 8+): for code that
                                               // writes to it (Wine's msvcp140 names its _Lockit sections there)
#define RT_F2_FOLDERS_ABOVE_EXIST (1u << 4)    // CreateDirectoryA/W on a folder above the save or game folder (C:\Users,
                                               // C:\Users\Player) fails with ERROR_ALREADY_EXISTS, as _wmkdir does, so
                                               // a game that makes its save path one folder at a time gets past them
#define RT_F2_OWN_PROCESS_ID      (1u << 5)    // GetProcessId(GetCurrentProcess()) gives GetCurrentProcessId's id (the one
                                               // GetWindowThreadProcessId reports) instead of 1000: DXMT compares them
#define RT_F2_NO_FOLDER_OPEN      (1u << 6)    // CreateFileA on a folder fails with ERROR_ACCESS_DENIED unless it asks
                                               // for FILE_FLAG_BACKUP_SEMANTICS, as on Windows: a game that opens a file
                                               // whose name came out empty (just the folder) then takes its fallback
#define RT_F2_HIDDEN_WINDOWS      (1u << 7)    // a top-level window made without WS_VISIBLE stays hidden on the Mac
                                               // until ShowWindow shows it, and ShowWindow(SW_HIDE) hides it, as on
                                               // Windows: a game's never-shown helper windows (Unreal's log windows)
                                               // don't appear, take the focus or count as its main window
#define RT_F2_DSOUND_ENUMERATE    (1u << 8)    // dsound.dll's DirectSoundEnumerateA/W exist (GetProcAddress finds
                                               // them) and list the one output, as Windows does: FMOD Ex's DirectSound
                                               // output looks them up and fails to start without a device
#define RT_F2_SYSTEM_DLL_FILES    (1u << 9)    // CreateFileA reading a DLL in the system folder that the runtime stands in
                                               // for (d3d9.dll, dsound.dll...) opens an empty file, as the file exists on
                                               // Windows: FMOD Ex opens d3d9.dll to tell DirectX 9 from 8, and without
                                               // DirectX 9 it refuses any output with more than two channels
#define RT_F2_DXMT_FULLSCREEN     (1u << 10)   // D3DKMTEscape's Wine "set present rect", which DXMT sends when a swap
                                               // chain enters (a rect) or leaves (an empty one) fullscreen, turns the
                                               // window's macOS fullscreen on or off; otherwise a D3D11 game's
                                               // fullscreen stays a window
#define RT_F2_EVENT_SET_ONLY      (1u << 11)   // SetEvent only sets the event, as the runtime did before: a thread
                                               // waiting on it that runs after a ResetEvent finds it reset and sleeps
                                               // on. Without this switch SetEvent releases the threads waiting when it
                                               // is called, as on Windows (BioShock sets and at once resets one)
#define RT_F2_STACK_AS_ASKED      (1u << 12)   // CreateThread gives the thread the stack size it names (1 MiB for 0),
                                               // as the runtime did before. Without this switch the size is what
                                               // Windows reserves: at least the exe's SizeOfStackReserve (BioShock's
                                               // script interpreter recurses past 1 MiB on its game thread)
#define RT_F2_LOUD_FOLD_DOWN      (1u << 13)   // dsound folds 4 to 8 channels down to stereo by adding the others to
                                               // left and right, as the runtime did before: a loud surround mix clips
                                               // (BioShock's gunshots lose their bang). Without this switch the fold
                                               // is scaled so a full-scale mix stays at full scale
extern RtGame32 rt_game;
const char *rt_guest_environment(const char *name);   // crt.c: the few variables the guest sees
int rt_is_folder_above_mapped(const char *windows_path);   // crt.c: C:\Users\Player above C:\Users\Player\Documents

// paths: Windows path in the game -> host path (backslashes, drive letters, the save folder)
const char *rt_host_path(const char *win, char *out, size_t n);
extern char rt_game_dir[1024], rt_data_dir[1024], rt_exe_dir[1024];
void rt_log_to_file(const char *name);   // not on a terminal: log to ~/Library/Logs/<name>.log (keeps 4 old ones)
// set before rt_init: called once with the whole guest window while it is still mapped read/write and before anything
// is protected (a GPU API can wrap it then, e.g. Metal's newBufferWithBytesNoCopy, which refuses PROT_NONE pages)
extern void (*rt_guest_window_hook)(void *base, uint64_t size);

// UTF-16 helpers
size_t w_len(const uint16_t *s);
void w_to_utf8(const uint16_t *s, char *out, size_t n);
void utf8_to_w(const char *s, uint16_t *out, size_t n);
