#include <crt_externs.h>
#include <spawn.h>
// Entry point: load the recompiled game image and run the game's CRT entry point. Game-specific names come from
// rt_game (game.h).
//
//   <App>.app (no arguments): finds the game folder (remembered choice, $<PREFIX>_GAME_DIR, the usual Steam and
//   CrossOver locations, else a folder picker), loads rt_game.exe from it, and logs to
//   ~/Library/Logs/<log_name>.log. Extra arguments are passed to the game.
//
//   Development: boot GAME_EXE GAME_DIR [game args...]
#include "rt.h"
#include "cocoa.h"
#include "game.h"
#include "host/clipboard.h"
#include "host/dialog.h"
#include "host/hash.h"
#include "host/process.h"
#ifdef HOST_IOS
#include "host/ios/start.h"   // UIKit owns the main thread: main() below runs on a thread of its own
#endif
#include <glob.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#include <strings.h>

void win32_init(int argc, char **argv);
extern FILE *rt_log_copy;   // rt.c

static const char *home_dir(void) {
    return getenv("HOME") ? getenv("HOME") : "";
}
static int is_game_dir(const char *dir) {
    char exe[PATH_MAX];
    if (!dir || !*dir)
        return 0;
    snprintf(exe, sizeof exe, "%s/%s", dir, rt_game.exe);
    return access(exe, R_OK) == 0;
}
static void config_path(char *out, size_t size) {
    snprintf(out, size, "%s/Library/Application Support/%s/game-dir.txt", home_dir(), rt_game.data_name);
}
static void remember(const char *dir) {
    if (rt_started_by_recomp_launcher())
        return;   // the launcher keeps the player's choice, and the game writes only to its folders
    char config[PATH_MAX];
    config_path(config, sizeof config);
    char config_dir[PATH_MAX];
    snprintf(config_dir, sizeof config_dir, "%s", config);
    *strrchr(config_dir, '/') = 0;
    mkdir(config_dir, 0755);
    FILE *file = fopen(config, "w");
    if (file) {
        fprintf(file, "%s\n", dir);
        fclose(file);
    }
}
#ifdef HOST_IOS
// On iOS the game's files are copied into the app's Documents folder (in the Files app under "On My iPhone", or
// in the Finder with the device connected): the folder itself, or a folder inside it.
static char *find_in_documents(void) {
    const char *patterns[] = { "%s/Documents", "%s/Documents/*" };
    for (size_t i = 0; i < sizeof patterns / sizeof *patterns; i++) {
        char pattern[PATH_MAX];
        snprintf(pattern, sizeof pattern, patterns[i], home_dir());
        glob_t found;
        if (glob(pattern, 0, NULL, &found) != 0)
            continue;
        char *dir = NULL;
        for (size_t k = 0; k < found.gl_pathc && !dir; k++)
            if (is_game_dir(found.gl_pathv[k]))
                dir = strdup(found.gl_pathv[k]);
        globfree(&found);
        if (dir)
            return dir;
    }
    return NULL;
}
// The Files picker that comes next shows no message of its own.
static void explain_where_the_game_goes(void) {
    char title[256];
    char text[1024];
    snprintf(title, sizeof title, "%s needs the game's files", rt_game.name);
    snprintf(text, sizeof text,
             "Copy your %s game folder (the one that contains %s) from a computer into this app's folder: in the "
             "Files app under On My iPhone or On My iPad, or in the Finder with the device connected. Then open the "
             "app again.\n\nIf the folder is already on this device, choose it next.",
             rt_game.name, rt_game.exe);
    cocoa_alert(title, text);
}
#endif
static char *find_game_dir(void) {
    if (rt_started_by_recomp_launcher()) {
        const char *chosen_in_launcher = rt_game_env("GAME_DIR");
        if (is_game_dir(chosen_in_launcher))
            return strdup(chosen_in_launcher);
    }
    char config[PATH_MAX];
    char line[PATH_MAX];
    config_path(config, sizeof config);
    FILE *file = fopen(config, "r");
    if (file) {
        int got_line = fgets(line, sizeof line, file) != NULL;
        fclose(file);
        if (got_line) {
            line[strcspn(line, "\n")] = 0;
            if (is_game_dir(line))
                return strdup(line);
        }
    }
    const char *env = rt_game_env("GAME_DIR");
    if (env && is_game_dir(env))
        return strdup(env);
#ifdef HOST_IOS
    char *copied = find_in_documents();
    if (copied)
        return copied;
    explain_where_the_game_goes();
#endif
    // Steam (Mac, or the Windows client in a CrossOver bottle), then /Applications/<steam folder>
    const char *patterns[] = {
        "%s/Library/Application Support/Steam/steamapps/common/%s",
        "%s/Library/Application Support/CrossOver/Bottles/*/drive_c/Program Files (x86)/Steam/steamapps/common/%s",
        "%s/Library/Application Support/CrossOver/Bottles/*/drive_c/Program Files/Steam/steamapps/common/%s",
        "%s/Library/Containers/com.isaacmarovitz.Whisky/Bottles/*/drive_c/Program Files "
        "(x86)/Steam/steamapps/common/%s",
    };
    for (size_t i = 0; rt_game.steam_folder && i <= sizeof patterns / sizeof *patterns; i++) {
        char pattern[PATH_MAX];
        if (i < sizeof patterns / sizeof *patterns)
            snprintf(pattern, sizeof pattern, patterns[i], home_dir(), rt_game.steam_folder);
        else
            snprintf(pattern, sizeof pattern, "/Applications/%s", rt_game.steam_folder);
        glob_t found;
        if (glob(pattern, 0, NULL, &found) == 0) {
            for (size_t k = 0; k < found.gl_pathc; k++)
                if (is_game_dir(found.gl_pathv[k])) {
                    char *dir = strdup(found.gl_pathv[k]);
                    globfree(&found);
                    remember(dir);
                    return dir;
                }
            globfree(&found);
        }
    }
    char msg[512];
    char title[256];
    char text[512];
    if (rt_game.pick_folder_msg)
        snprintf(msg, sizeof msg, "%s", rt_game.pick_folder_msg);
    else
        snprintf(msg, sizeof msg, "Choose your %s game folder: the one that contains %s.", rt_game.name, rt_game.exe);
    snprintf(title, sizeof title, "That folder doesn't contain %s", rt_game.name);
    snprintf(text, sizeof text, "Pick the %s folder from your Steam library: it contains %s.", rt_game.name,
             rt_game.exe);
    for (;;) {
        char *dir = cocoa_choose_folder(msg);
        if (!dir)
            return NULL;
        if (is_game_dir(dir)) {
            remember(dir);
            return dir;
        }
        cocoa_alert(title, text);
        free(dir);
    }
}

// How this process was started, minus the game arguments: [boot, orig.exe, dir] in a dev build, [app] in the
// app bundle. rt_relaunch() starts a new copy with other game arguments (games restart themselves, e.g. to switch
// renderer or game mode).
static char **boot_prefix;
static int boot_prefix_count;
int rt_relaunch(int nargs, char **args) {
    char exe[PATH_MAX];
    if (!host_executable_path(exe, sizeof exe))
        return 0;
    char **argv = calloc((size_t)(boot_prefix_count + nargs + 1), sizeof *argv);
    int argc = 0;
    for (int i = 0; i < boot_prefix_count; i++)
        argv[argc++] = boot_prefix[i];
    for (int i = 0; i < nargs; i++)
        argv[argc++] = args[i];
    argv[0] = exe;
    pid_t pid;
    unsetenv("RT_INPUT_SCRIPT");   // a test script drives one session only
    int error = posix_spawn(&pid, exe, NULL, NULL, argv, *_NSGetEnviron());
    rt_log("[boot] relaunch: %s (%d game args) -> %s\n", exe, nargs, error ? strerror(error) : "started");
    free(argv);
    return error == 0 ? (int)pid : 0;
}

#ifdef __LLVM_INSTR_PROFILE_GENERATE
// PGO builds (recomp.mk PGO=gen): each run writes its profile to ~/Library/Application Support/<data_name>/pgo/
// (RT_PGO_DIR overrides), not into the game folder the game changes to. Merge with `make pgo-merge PGO_DIR=...`.
void __llvm_profile_set_filename(const char *);
static void pgo_output(void) {
    static char profile[PATH_MAX];
    char dir[PATH_MAX];
    const char *override = getenv("RT_PGO_DIR");
    if (override && *override)
        snprintf(dir, sizeof dir, "%s", override);
    else
        snprintf(dir, sizeof dir, "%s/Library/Application Support/%s/pgo", home_dir(), rt_game.data_name);
    for (char *cursor = dir + 1; *cursor; cursor++)
        if (*cursor == '/') {
            *cursor = 0;
            mkdir(dir, 0755);
            *cursor = '/';
        }
    mkdir(dir, 0755);
    snprintf(profile, sizeof profile, "%s/run-%%p.profraw", dir);
    __llvm_profile_set_filename(profile);
}
#endif

// rt_game.exe_sha256: the image has to be the build the port was made from. 1 when it is (or nothing is declared).
static int image_checked(const char *path) {
    if (!rt_game.exe_sha256)
        return 1;
    char hex[65] = "unreadable";
    FILE *file = fopen(path, "rb");
    if (file) {
        HostSha256 hash;
        host_sha256_start(&hash);
        static unsigned char buffer[1 << 20];
        size_t count;
        while ((count = fread(buffer, 1, sizeof buffer, file)) > 0)
            host_sha256_add(&hash, buffer, count);
        fclose(file);
        host_sha256_finish(&hash, hex);
    }
    if (!strcasecmp(hex, rt_game.exe_sha256))
        return 1;
    rt_log("[boot] %s is not the supported build: SHA-256 %s, expected %s\n", path, hex, rt_game.exe_sha256);
    char text[PATH_MAX + 512];
    snprintf(text, sizeof text,
             "%s is not from the supported release of %s. Make sure the game is fully updated and its files are not "
             "modified (Steam: Properties > Installed Files > Verify integrity of game files).\n\n%s",
             rt_game.exe, rt_game.name, path);
    cocoa_alert("Unsupported game files", text);
    return 0;
}

// ---- rt_game.source_sha256: the game folder's exe is the one the bundled image was made from ----

static int file_sha256(const char *path, char hex[65]) {
    FILE *file = fopen(path, "rb");
    if (!file)
        return 0;
    HostSha256 hash;
    host_sha256_start(&hash);
    static unsigned char buffer[1 << 20];
    size_t count;
    while ((count = fread(buffer, 1, sizeof buffer, file)) > 0)
        host_sha256_add(&hash, buffer, count);
    fclose(file);
    host_sha256_finish(&hash, hex);
    return 1;
}

// A Steam .acf (KeyValues text): its quoted strings and braces, in order. Each token is a malloc'd string; a brace is
// "{" or "}" and quoted text never is (it keeps its quotes off but is marked by quoted[i]).
typedef struct {
    char **text;
    char *quoted;
    int count;
} AcfTokens;

static AcfTokens acf_read(const char *path) {
    AcfTokens tokens = { 0 };
    FILE *file = fopen(path, "rb");
    if (!file)
        return tokens;
    int capacity = 0;
    int ch;
    while ((ch = fgetc(file)) != EOF) {
        char word[512];
        int quoted = 0;
        if (ch == '{' || ch == '}') {
            word[0] = (char)ch;
            word[1] = 0;
        } else if (ch == '"') {
            int n = 0;
            while ((ch = fgetc(file)) != EOF && ch != '"') {
                if (ch == '\\' && (ch = fgetc(file)) == EOF)
                    break;
                if (n < (int)sizeof word - 1)
                    word[n++] = (char)ch;
            }
            word[n] = 0;
            quoted = 1;
        } else {
            continue;
        }
        if (tokens.count == capacity) {
            capacity = capacity ? capacity * 2 : 64;
            tokens.text = realloc(tokens.text, (size_t)capacity * sizeof *tokens.text);
            tokens.quoted = realloc(tokens.quoted, (size_t)capacity);
        }
        tokens.text[tokens.count] = strdup(word);
        tokens.quoted[tokens.count++] = (char)quoted;
    }
    fclose(file);
    return tokens;
}

// The installed build and each installed depot's manifest, from <library>/steamapps/appmanifest_<app ID>.acf next
// to the game folder (<library>/steamapps/common/<folder>). 0 when there is none.
typedef struct {
    char build[32];
    int depot_count;
    uint32_t depot[64];
    char manifest[64][32];
} SteamInstall;

static int steam_install_read(const char *game_dir, SteamInstall *install) {
    memset(install, 0, sizeof *install);
    if (!rt_game.steam_app_id)
        return 0;
    char real[PATH_MAX];
    if (!realpath(game_dir, real))
        snprintf(real, sizeof real, "%s", game_dir);
    char *common = strstr(real, "/steamapps/common/");
    if (!common)
        return 0;
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%.*s/steamapps/appmanifest_%u.acf", (int)(common - real), real, rt_game.steam_app_id);
    AcfTokens tokens = acf_read(path);
    if (!tokens.count)
        return 0;
    for (int i = 0; i + 1 < tokens.count; i++) {
        if (!tokens.quoted[i])
            continue;
        if (!strcmp(tokens.text[i], "buildid") && tokens.quoted[i + 1])
            snprintf(install->build, sizeof install->build, "%s", tokens.text[i + 1]);
        if (strcmp(tokens.text[i], "InstalledDepots") || i + 1 >= tokens.count || strcmp(tokens.text[i + 1], "{"))
            continue;
        // "InstalledDepots" { "<depot>" { "manifest" "<id>" "size" "<n>" ... } ... }
        int at = i + 2;
        while (at + 1 < tokens.count && tokens.quoted[at] && !strcmp(tokens.text[at + 1], "{")) {
            uint32_t depot = (uint32_t)strtoul(tokens.text[at], NULL, 10);
            const char *manifest = "";
            int depth = 0;
            for (at++; at < tokens.count; at++) {
                if (!tokens.quoted[at] && tokens.text[at][0] == '{')
                    depth++;
                else if (!tokens.quoted[at] && tokens.text[at][0] == '}') {
                    if (--depth == 0) {
                        at++;
                        break;
                    }
                } else if (depth == 1 && !strcmp(tokens.text[at], "manifest") && at + 1 < tokens.count)
                    manifest = tokens.text[at + 1];
            }
            if (install->depot_count < 64) {
                install->depot[install->depot_count] = depot;
                snprintf(install->manifest[install->depot_count++], sizeof install->manifest[0], "%s", manifest);
            }
        }
    }
    for (int i = 0; i < tokens.count; i++)
        free(tokens.text[i]);
    free(tokens.text);
    free(tokens.quoted);
    return install->build[0] != 0;
}

static int source_checked(const char *game_dir) {
    if (!rt_game.source_sha256 || rt_game_env("SKIP_FILE_CHECK"))
        return 1;
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", game_dir, rt_game.exe);
    char hex[65] = "unreadable";
    file_sha256(path, hex);
    SteamInstall install;
    int steam = steam_install_read(game_dir, &install);
    if (!strcasecmp(hex, rt_game.source_sha256)) {
        rt_log("[boot] %s is the supported release%s%s\n", rt_game.exe, steam ? ": Steam build " : "",
               steam ? install.build : "");
        return 1;
    }
    rt_log("[boot] %s is not the release this app was made from: SHA-256 %s, expected %s; Steam build %s, supported %s\n",
           path, hex, rt_game.source_sha256, steam ? install.build : "unknown",
           rt_game.steam_build ? rt_game.steam_build : "unknown");

    // the commands that download the supported build's depots that differ from the installed ones
    char commands[4096] = "";
    size_t used = 0;
    int changed = 0;
    uint64_t bytes = 0;
    int updated = steam && rt_game.steam_build && rt_game.steam_depots && strcmp(install.build, rt_game.steam_build);
    if (updated) {
        for (const RtSteamDepot *depot = rt_game.steam_depots; depot->depot; depot++) {
            int installed = -1;
            for (int i = 0; i < install.depot_count; i++)
                if (install.depot[i] == depot->depot)
                    installed = i;
            if (installed < 0 || !strcmp(install.manifest[installed], depot->manifest))
                continue;   // not installed (another language's), or unchanged
            used += (size_t)snprintf(commands + used, used < sizeof commands ? sizeof commands - used : 0,
                                     "download_depot %u %u %s\n", rt_game.steam_app_id, depot->depot, depot->manifest);
            changed++;
            bytes += depot->size;
        }
        for (int i = 0; i < install.depot_count; i++) {   // installed depots this app has no manifest for
            int known = 0;
            for (const RtSteamDepot *depot = rt_game.steam_depots; depot->depot; depot++)
                known |= depot->depot == install.depot[i];
            if (!known)
                rt_log("[boot] installed depot %u is not in this app's list for build %s\n", install.depot[i],
                       rt_game.steam_build);
        }
        if (used >= sizeof commands)
            used = sizeof commands - 1;
        rt_log("[boot] to download Steam build %s (%d depots, %.1f GB):\n%s", rt_game.steam_build, changed,
               bytes / 1e9, commands);
    }

    char title[256];
    char text[4096];
    const char *buttons[2];
    int button_count;
    if (updated && changed) {
        snprintf(title, sizeof title, "%s was updated by Steam", rt_game.name);
        snprintf(text, sizeof text,
                 "Steam installed build %s of the game. This version of the Mac app works with build %s only, so it "
                 "can't start.\n\n"
                 "To play now, download build %s through Steam:\n"
                 "1. Click \"Copy Commands and Open Steam Console\".\n"
                 "2. Paste the commands into the Steam console and press Return (%d download%s, %.1f GB).\n"
                 "3. When the console says each download is complete, it shows the folder it saved the files in. "
                 "Copy the files from that folder into the game folder, replacing the ones there:\n%s\n\n"
                 "Or wait for a version of the Mac app for build %s.%s%s\n\nDetails are in the log file.",
                 install.build, rt_game.steam_build, rt_game.steam_build, changed, changed == 1 ? "" : "s",
                 bytes / 1e9, game_dir, install.build, rt_game.steam_update_help ? "\n\n" : "",
                 rt_game.steam_update_help ? rt_game.steam_update_help : "");
        buttons[0] = "Copy Commands and Open Steam Console";
        buttons[1] = "Quit";
        button_count = 2;
    } else {
        snprintf(title, sizeof title, "%s's files have changed", rt_game.name);
        snprintf(text, sizeof text,
                 "%s is not the file this app was made from%s%s%s.\n\nIf Steam updated the game, a version of the Mac "
                 "app for the new build is needed. Otherwise, repair the game: Steam > right-click the game > "
                 "Properties > Installed Files > Verify integrity of game files.\n\n%s",
                 rt_game.exe, rt_game.steam_build ? " (Steam build " : "",
                 rt_game.steam_build ? rt_game.steam_build : "", rt_game.steam_build ? ")" : "", path);
        buttons[0] = "Quit";
        button_count = 1;
    }
    HostAlert alert = { .style = HOST_ALERT_CRITICAL,
                        .title = title,
                        .text = text,
                        .buttons = buttons,
                        .button_count = button_count,
                        .bring_to_front = 1 };
    if (host_alert(&alert) == 0 && button_count == 2) {
        host_clipboard_set_text(commands);
        host_run_shell("open steam://open/console");
    }
    return 0;
}

// rt_game.image bundled in the app: <app>/Contents/MacOS/<binary> -> <app>/Contents/Resources/<image>
static int bundled_image(const char *argv0, char *out, size_t size) {
    char self[PATH_MAX];
    if (!rt_game.image || !realpath(argv0, self))
        return 0;
    char *slash = strrchr(self, '/');
    if (slash)
        *slash = 0;
    char image[PATH_MAX + 64];
#ifdef HOST_IOS
    snprintf(image, sizeof image, "%s/%s", self, rt_game.image);   // an iOS app's files are beside its binary
#else
    snprintf(image, sizeof image, "%s/../Resources/%s", self, rt_game.image);
#endif
    if (access(image, R_OK) != 0)
        return 0;
    snprintf(out, size, "%s", image);
    return 1;
}

int main(int argc, char **argv) {
#ifdef __LLVM_INSTR_PROFILE_GENERATE
    pgo_output();
#endif
    rt_reexec_fixed_layout(argv);
    int dev_build = argc >= 3 && argv[1][0] != '-' && argv[1][0] != '+';
    {   // keep a log file: stderr itself when launched from Finder or Steam, a copy next to the terminal otherwise
        char log[PATH_MAX];
        snprintf(log, sizeof log, "%s/Library/Logs/%s.log", getenv("HOME") ? getenv("HOME") : "/tmp", rt_game.log_name);
#ifdef HOST_IOS
        {   // a new iOS app's Library has no Logs folder yet, and without it there would be no log at all
            char folder[PATH_MAX];
            snprintf(folder, sizeof folder, "%s/Library/Logs", getenv("HOME") ? getenv("HOME") : "/tmp");
            mkdir(folder, 0755);
        }
#endif
        // keep the previous sessions' logs: a game that restarts itself spans several processes.
        // <log_name>.prev.log is the last one, .prev2 to .prev4 the ones before.
        int stem = (int)(strlen(log) - 4);
        char older[PATH_MAX];
        char oldest[PATH_MAX];
        for (int k = 4; k >= 2; k--) {   // prev3 -> prev4, prev2 -> prev3, prev -> prev2
            if (k == 2)
                snprintf(older, sizeof older, "%.*s.prev.log", stem, log);
            else
                snprintf(older, sizeof older, "%.*s.prev%d.log", stem, log, k - 1);
            snprintf(oldest, sizeof oldest, "%.*s.prev%d.log", stem, log, k);
            rename(older, oldest);
        }
        char prev[PATH_MAX];
        snprintf(prev, sizeof prev, "%.*s.prev.log", stem, log);
        rename(log, prev);
        if (!isatty(2) || getenv("SteamAppId")) {
            freopen(log, "w", stderr);
        } else {
            rt_log_copy = fopen(log, "w");
            if (rt_log_copy)
                setvbuf(rt_log_copy, NULL, _IONBF, 0);
        }
    }
    setvbuf(stderr, NULL, _IONBF, 0);
    rt_init();

    char exe[PATH_MAX];
    const char *dir;
    int game_argc;
    char **game_argv;
    // absolute paths: the game chdirs into its folder before it ever relaunches
    boot_prefix_count = dev_build ? 3 : 1;
    boot_prefix = calloc(4, sizeof *boot_prefix);
    for (int i = 0; i < boot_prefix_count; i++) {
        char absolute[PATH_MAX];
        boot_prefix[i] = strdup(realpath(argv[i], absolute) ? absolute : argv[i]);
    }
    if (dev_build) {
        snprintf(exe, sizeof exe, "%s", argv[1]);
        // the game's own exe from its folder (a Steam Play launch passes it): the bundled image replaces it, as in
        // a normal app launch; any other exe (e.g. a dev build's orig.exe) is loaded as given
        const char *base = strrchr(argv[1], '/');
        base = base ? base + 1 : argv[1];
        if (!strcasecmp(base, rt_game.exe))
            bundled_image(argv[0], exe, sizeof exe);
        dir = argv[2];
        game_argc = argc - 2;
        game_argv = argv + 2;
    } else {
        char *found = find_game_dir();
        if (!found)
            return 0;   // picker cancelled
        dir = found;
        snprintf(exe, sizeof exe, "%s/%s", found, rt_game.exe);
        bundled_image(argv[0], exe, sizeof exe);
        // game arguments: everything except macOS launch noise (-psn_..., -NSDocumentRevisionsDebugMode ...)
        game_argv = calloc((size_t)argc + 1, sizeof *game_argv);
        game_argc = 0;
        game_argv[game_argc++] = argv[0];
        for (int i = 1; i < argc; i++) {
            if (!strncmp(argv[i], "-psn_", 5))
                continue;
            if (!strncmp(argv[i], "-NS", 3) && i + 1 < argc) {
                i++;
                continue;
            }
            game_argv[game_argc++] = argv[i];
        }
    }
    if (rt_game.extra_args) {   // arguments the game always gets (game.c), after the user's
        int extra_count = 0;
        while (rt_game.extra_args[extra_count])
            extra_count++;
        char **with_extras = calloc((size_t)(game_argc + extra_count + 1), sizeof *with_extras);
        memcpy(with_extras, game_argv, (size_t)game_argc * sizeof *with_extras);
        for (int i = 0; i < extra_count; i++)
            with_extras[game_argc++] = (char *)rt_game.extra_args[i];
        game_argv = with_extras;
    }
    rt_log("[boot] game folder %s\n", dir);
    rt_log("[boot] image %s\n", exe);
    if (rt_game.start_check && !rt_game.start_check())
        return 1;
    if (!source_checked(dir) || !image_checked(exe) || !rt_steam_owned())
        return 1;
    rt_check_game_files(exe, dir);
    rt_auto_cloud_start(dir);
    rt_load_image(exe);
    if (chdir(dir)) {
        perror(dir);
        return 1;
    }
    win32_init(game_argc, game_argv);
    CPU *c = cpu_new(8u << 20);
    rt_set_cur(c);
    rt_log("[boot] image at 0x%llx, entry 0x%llx, %d functions\n", (unsigned long long)gimage_base,
           (unsigned long long)gentry, ngfuncs);
    uint64_t result = guest_call(c, gentry, 0, NULL);
    rt_log("[boot] entry returned %llu\n", (unsigned long long)result);
    return 0;
}
