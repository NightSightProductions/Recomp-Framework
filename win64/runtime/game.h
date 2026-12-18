// Per-game settings. The runtime is game-agnostic; everything that names a particular game lives in one
// `const RtGame rt_game` that each game project defines (game.c).
#pragma once
#include <stddef.h>
#include <stdint.h>

// A Steam depot of the build a port supports, and its manifest (steamapps/appmanifest_<app ID>.acf, InstalledDepots)
typedef struct {
    uint32_t depot;         // 0 ends a list
    const char *manifest;   // the manifest ID, as Steam writes it
    uint64_t size;          // bytes, as the .acf gives them
} RtSteamDepot;

typedef struct {
    const char *name;   // display name, e.g. "My Game"
    const char *exe;   // the Windows executable, e.g. "MyGame.exe"
    const char *win_dir;   // where the game believes it is installed, e.g. "C:\\Games\\MyGame" (no trailing backslash)
    const char *data_name;   // per-user data folder: ~/Library/Application Support/<data_name>
    const char *log_name;   // ~/Library/Logs/<log_name>.log
    const char *env_prefix;   // prefix of the environment settings: <prefix>_GAME_DIR, <prefix>_DATA_DIR, ...
    const char *steam_folder;   // the game's folder in steamapps/common, for finding it
    uint32_t steam_app_id;   // Steam app ID (0: no Steam)
    const char *relaunch_prefix;   // CreateProcess/ShellExecute of an exe whose name starts with this relaunches us
    const char *const *extra_args;   // arguments always appended to the game's command line (NULL-terminated, or NULL)
    // save folder synced to Steam Cloud, under the data folder; "%llu" = Steam ID (or NULL)
    const char *cloud_save_dir;
    const char *cloud_prefix;   // name prefix of the synced files in the game's cloud space, e.g. "mygame-recomp/"
    // Steam Auto-Cloud shared with the Windows version (autocloud.c), or NULL: the folder under the guest's
    // C:\users\Player\Saved Games that the game's Auto-Cloud rule covers on Windows, e.g. "MachineGames". It becomes
    // a link into the compatibility tool's prefix, which Steam for Mac syncs; cloud_save_dir's sync is then left off.
    const char *auto_cloud_folder;
    const char *auto_cloud_create;   // a folder inside it to create, e.g. "Wolfenstein The Old Blood/base" (or NULL)
    // files inside it (settings, which Steam doesn't sync) carried from earlier saves when Steam's folder has none,
    // e.g. "Wolfenstein The Old Blood/base/wolftobConfig.cfg" (NULL-terminated, or NULL)
    const char *const *auto_cloud_carry;
    int auto_cloud_needs_nsr;   // only when the game is registered with NSR; 0: whenever Steam for Mac is installed
    // Called once with an earlier build's save folder before it is kept aside, to bring saves into Steam's folder
    // (steam); a Steam save it replaces goes under backup. NULL: earlier saves are only kept aside.
    void (*auto_cloud_merge)(const char *earlier, const char *steam, const char *backup);
    const char *computer_name;   // what GetComputerName reports
    const char *pick_folder_msg;   // message of the folder picker when the game isn't found
    // optional: the executable image to load, from the app's Resources when it is there (e.g. a DRM-free copy of the
    // exe made at build time); else <game folder>/<exe>
    const char *image;
    // OpenGL games: extra names for GL_EXTENSIONS, space-separated (e.g. an extension the engine checks before loading
    // entry points that the core profile has anyway)
    const char *gl_extensions;
    // Opt-in Win32 behaviour (0 keeps the older behaviour that existing ports were built and tested against):
    // GetEnvironmentVariable reports a Windows environment (LOCALAPPDATA, APPDATA, TEMP, USERNAME, SystemRoot... in the
    // virtual C:); 0: only DXVK_/MESA_/VKD3D_ host variables
    int windows_env;
    // SetCursor changes the on-screen cursor (custom cursors from CreateIconIndirect, SetCursor(NULL) hides it), and
    // mouse moves send WM_SETCURSOR, as on Windows (UE4)
    int win32_cursors;
    // at startup, the executable and the translated DLLs must be the files they were translated from, else an alert
    // asks for the app to be rebuilt (after a game update); <PREFIX>_SKIP_FILE_CHECK skips it. Reads those files once
    // (about 50 ms for 100 MB).
    int check_game_files;
    // When the Steam layer runs offline (no Steam client, or <PREFIX>_STEAM_OFFLINE):
    // ISteamUser::BLoggedOn reports false, as Steam in offline mode does; 0: true, so the game tries its online sign-in
    // and waits for the ticket requests to fail
    int steam_offline_logged_off;
    // Raw Input mouse motion is the mouse's own counts (IOHID: DPI, no acceleration), as on Windows, instead of
    // AppKit's accelerated cursor deltas (hidmouse.m)
    int raw_mouse_hid;
    // while the game hides the cursor (ShowCursor count < 0) and the app is active, the cursor is virtual, as Wine's
    // Mac driver does it: the Mac cursor stays put (mouse and cursor disassociated), mouse motion moves a position
    // kept here (clamped to ClipCursor), and GetCursorPos / SetCursorPos read and set it. For games that re-center
    // the cursor every frame (id Tech 7): warping the real one stutters.
    int virtual_cursor;
    // ISteamRemoteStorage (v012-v014 layout) goes to the Steam client: a game that keeps its saves in Steam Cloud
    // through the API (not files Auto-Cloud syncs) shares them with its Windows release. 0: every method answers 0
    // (cloud off, no files)
    int steam_remote_storage;
    // WinHttpCheckPlatform reports WinHTTP unavailable, so the game makes no web requests (telemetry, online config).
    // Needs the check to come after SteamAPI_Init, unless offline is forced by <PREFIX>_STEAM_OFFLINE.
    int offline_no_http;
    // SetCurrentDirectory changes the directory relative paths are resolved against (Unreal Engine: it moves to
    // <game>\\Binaries\\Win64 and names its files "../../../Game/Content/..."). 0: the current directory is always
    // win_dir
    int guest_cwd;
    // lowercase hex SHA-256 of the image that is loaded (the game's exe, or the bundled image): any other file is
    // refused with a message before the game starts. NULL: no check. Translated code only fits the build it was
    // translated from.
    const char *exe_sha256;
    // When the image is a converted copy of the game's exe (rt_game.image, bundled in the app), the game folder's exe is
    // not what is loaded, so exe_sha256 can't tell that the game was updated. source_sha256: lowercase hex SHA-256 of
    // the game folder's rt_game.exe the image was made from; any other file there stops the game with a message
    // before it loads anything (a Steam update replaced it, most likely). NULL: no check.
    const char *source_sha256;
    // For that message: the Steam build the port supports (the .acf's "buildid") and the manifest of each of its
    // depots. The message names the installed build, and its button copies the Steam console commands that download
    // the supported build (download_depot) for the depots that differ, then opens the Steam console. NULL: the
    // message only says the file changed.
    const char *steam_build;
    const RtSteamDepot *steam_depots;
    // a paragraph the game adds to that message (how to keep Steam from updating it again, say); NULL: none
    const char *steam_update_help;
    // the game only starts when the Steam client is running and its account has a licence for steam_app_id
    // (ISteamApps::BIsSubscribedApp); else a message. 0: the game also runs without Steam, offline
    int steam_require_ownership;
    // Vulkan render passes keep their attachments' contents where the game says it doesn't care (DONT_CARE load and
    // store ops become LOAD and STORE). A desktop GPU keeps them anyway and a game can come to rely on it (Coherent
    // Gameface redraws only what changed); Apple's tile-based GPUs discard them, leaving black and stale regions.
    // Costs memory bandwidth on every pass. 0: the passes as the game asks
    int vk_keep_attachment_contents;
    // SetWindowPos with a size gives the window the frame of its style as SetWindowLong(GWL_STYLE) last set it, as
    // Windows recomputes the frame (WM_NCCALCSIZE) when it sizes a window, even without SWP_FRAMECHANGED. SDL2's
    // exclusive fullscreen drops the caption that way; without this the window keeps its title bar and stays a
    // window. 0: the style reaches the Mac window only with SWP_FRAMECHANGED
    int restyle_on_resize;
    // ExitThread signals the thread's handle and sets its exit code, as on Windows; a thread that ends that way
    // (_endthreadex, so std::thread) can then be joined. 0: only a thread whose start function returns is signaled
    int exit_thread_signals_handle;
    // VirtualFree(MEM_DECOMMIT) of a range that isn't made of whole host pages (Windows' are 4 KB, Apple Silicon's
    // 16 KB): the host pages wholly inside it get fresh zero pages and the rest of the range is zeroed in place, so
    // data beside it on a shared host page survives. 0: the range is remapped as it is, which wipes up to 12 KB past
    // its end, and does nothing (the remap fails) when it starts inside a host page
    int decommit_within_host_pages;
    // A new XAudio2 mastering voice runs the engine again, as making one on a new device does on Windows. A game
    // that stops the engine, resets its audio and makes a new mastering voice without StartEngine is silent from
    // then on otherwise (DOOM (2016): the video terminals' messages). 0: only StartEngine runs it
    int mastering_voice_starts_engine;
    // Started by Recomp Launcher (it sets RECOMPLAUNCHER=1; docs/recomp-launcher.md): the game folder the player
    // chose there (<env_prefix>_GAME_DIR, from the manifest) comes before a remembered one, and isn't remembered;
    // the game's data goes in the launcher's folder for it (RECOMPLAUNCHER_DATA) unless <env_prefix>_DATA_DIR says
    // otherwise. 0: the launcher's settings are ignored
    int recomp_launcher;
    // The game's own check that this Mac can run it, before any other (the game files, Steam): 0 stops the app, after
    // the check has told the player why (host_alert). NULL: none.
    int (*start_check)(void);
    // CPUID reports AVX, AVX2, FMA, F16C, BMI1, BMI2, MOVBE and LZCNT (with OSXSAVE, for XGETBV), for a game compiled
    // for AVX2 and translated with them (RECOMP_AVX=1: recomp64.py --avx). 0: SSE4.2 is the newest reported
    int cpu_avx2;
} RtGame;

extern const RtGame rt_game;

// getenv("<env_prefix>_<name>")
const char *rt_game_env(const char *name);

// The game supports Recomp Launcher (rt_game.recomp_launcher) and was started by it.
int rt_started_by_recomp_launcher(void);

// ISteamRemoteStorage (steam_remote_storage): a hook the game may define, called for each call that names a file or
// changes something. op is what the call does; name is the file ("" for calls without one). It returns the name to
// use (name itself, or another one written to buf), or NULL to refuse the call, which then fails as Steam would
// report it. The default lets every call through as it is. RT_RS_LIST comes before the game counts the files.
enum { RT_RS_READ, RT_RS_WRITE, RT_RS_DELETE, RT_RS_SHARE, RT_RS_STREAM, RT_RS_SETTING, RT_RS_LIST };
const char *rt_steam_storage_name(int op, const char *name, char *buf, size_t n);
// for such a hook: the files Steam holds for the game (count -1 without Steam), whether one exists, and deleting one
int rt_steam_storage_count(void);
const char *rt_steam_storage_file(int i, int32_t *size);
int rt_steam_storage_exists(const char *name);
int rt_steam_storage_delete(const char *name);
// The Steam layer runs offline: forced by <PREFIX>_STEAM_OFFLINE, or SteamAPI_Init found no Steam client
// (0 before SteamAPI_Init, unless forced).
int rt_steam_offline(void);
// steam_require_ownership: 1 when the game may start (or nothing is required); 0 after telling the user why not.
int rt_steam_owned(void);
