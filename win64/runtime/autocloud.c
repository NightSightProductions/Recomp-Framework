// Steam Auto-Cloud saves shared with the Windows version (opt-in: rt_game.auto_cloud_folder).
//
// Many games never call the Steam Cloud API: Steam Auto-Cloud syncs their saves, the Steam client itself running a
// rule such as "root WinSavedGames, MachineGames/<game>/base/savegame.user" on Windows' Saved Games folder. Steam for
// Mac resolves that Windows root for a game that runs through a compatibility tool, into the tool's Wine-style prefix
//   <library>/steamapps/compatdata/<app ID>/pfx/drive_c/users/steamuser/Saved Games
// and syncs it there before launch and after exit, in both directions, as the Windows client does. It only does so
// when the tool's internal name contains "proton"; NSR's tool ID, "nsr_proton", does (tools/nsr.py).
//
// So the guest's C:\users\Player\Saved Games\<auto_cloud_folder> becomes a link into that prefix: the game reads and
// writes the very files Steam syncs with Windows, with nothing to import. The framework's own Mac-only sync
// (rt_game.cloud_save_dir, steam.c) is then left off, since Steam already syncs these files.
//
// Nothing is deleted. Saves an earlier build made in the app's own folder are kept, the folder renamed to
// <auto_cloud_folder>.local-<date>; the game's auto_cloud_merge, if it has one, first brings what it wants of them
// into Steam's folder. <PREFIX>_LOCAL_SAVES=1 keeps saves in the app's folder (no link).
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "game.h"
#include "rt.h"

#define TOOL_GAMES_LIST "Library/Application Support/Steam/compatibilitytools.d/nsr_proton/games.conf"

static int linked;

int rt_auto_cloud_linked(void) {
    return linked;
}

static int is_folder(const char *path) {
    struct stat status;
    return stat(path, &status) == 0 && S_ISDIR(status.st_mode);
}

static int exists(const char *path) {
    struct stat status;
    return lstat(path, &status) == 0;
}

static void make_folders(const char *path) {
    char partial[PATH_MAX];
    snprintf(partial, sizeof partial, "%s", path);
    for (char *slash = partial + 1; *slash; slash++) {
        if (*slash == '/') {
            *slash = 0;
            mkdir(partial, 0755);
            *slash = '/';
        }
    }
    mkdir(partial, 0755);
}

static void copy_file(const char *from, const char *to) {
    FILE *input = fopen(from, "rb");
    if (!input)
        return;
    FILE *output = fopen(to, "wb");
    if (!output) {
        fclose(input);
        return;
    }
    char buffer[65536];
    size_t count;
    while ((count = fread(buffer, 1, sizeof buffer, input)) > 0)
        fwrite(buffer, 1, count, output);
    fclose(input);
    fclose(output);
}

// The files in rt_game.auto_cloud_carry (settings, which Steam doesn't sync) from an earlier folder into Steam's,
// where Steam's folder has none.
static void carry_settings(const char *earlier, const char *steam) {
    if (!rt_game.auto_cloud_carry)
        return;
    for (const char *const *name = rt_game.auto_cloud_carry; *name; name++) {
        char from[PATH_MAX];
        char to[PATH_MAX];
        snprintf(from, sizeof from, "%s/%s", earlier, *name);
        snprintf(to, sizeof to, "%s/%s", steam, *name);
        if (!exists(to))
            copy_file(from, to);
    }
}

// The game is registered with NSR (in the tool's games.conf), or this launch came through a compatibility tool.
static int launched_through_nsr(const char *home) {
    if (getenv("STEAM_COMPAT_DATA_PATH"))
        return 1;
    char path[PATH_MAX];
    char line[4096];
    char app_id[16];
    snprintf(path, sizeof path, "%s/" TOOL_GAMES_LIST, home);
    snprintf(app_id, sizeof app_id, "%u\t", rt_game.steam_app_id);
    FILE *list = fopen(path, "r");
    if (!list)
        return 0;
    int found = 0;
    while (!found && fgets(line, sizeof line, list))
        found = !strncmp(line, app_id, strlen(app_id));
    fclose(list);
    return found;
}

// The game's compatdata folder, in the Steam library that holds the game:
//   1. STEAM_COMPAT_DATA_PATH, which Steam sets for a compatibility tool (a launch from Steam);
//   2. next to the game folder (<library>/steamapps/common/<game>);
//   3. the default library.
static void compat_data_folder(const char *home, const char *game_dir, char *out, size_t size) {
    const char *from_steam = getenv("STEAM_COMPAT_DATA_PATH");
    if (from_steam && *from_steam) {
        snprintf(out, size, "%s", from_steam);
        return;
    }
    char library[PATH_MAX];
    snprintf(library, sizeof library, "%s", game_dir);
    char *common = strstr(library, "/steamapps/common/");
    if (common) {
        *common = 0;
        snprintf(out, size, "%s/steamapps/compatdata/%u", library, rt_game.steam_app_id);
        if (is_folder(out))
            return;
    }
    snprintf(out, size, "%s/Library/Application Support/Steam/steamapps/compatdata/%u", home, rt_game.steam_app_id);
}

// The guest's C:\users\Player\Saved Games, as files.c maps drive C: (its data folder, worked out the same way here
// so that boot doesn't set up files.c's paths before the game's working folder is known).
static void saved_games_folder(const char *home, char *out, size_t size) {
    const char *data = rt_game_env("DATA_DIR");
    if (data && *data)
        snprintf(out, size, "%s/c/users/Player/Saved Games", data);
    else
        snprintf(out, size, "%s/Library/Application Support/%s/c/users/Player/Saved Games", home, rt_game.data_name);
}

// The folders earlier runs kept next to the link, listed every time: the runtime re-executes itself once at startup,
// and the run that moved them may have been one whose log was replaced.
static void list_kept_folders(const char *saved_games) {
    char local[PATH_MAX];
    char steam[PATH_MAX];
    snprintf(local, sizeof local, "%s.local-", rt_game.auto_cloud_folder);
    snprintf(steam, sizeof steam, "%s.steam-", rt_game.auto_cloud_folder);
    DIR *folder = opendir(saved_games);
    if (!folder)
        return;
    struct dirent *entry;
    while ((entry = readdir(folder))) {
        if (!strncmp(entry->d_name, local, strlen(local)))
            rt_log("[cloud] earlier saves of this Mac kept in %s/%s\n", saved_games, entry->d_name);
        else if (!strncmp(entry->d_name, steam, strlen(steam)))
            rt_log("[cloud] Steam saves replaced by newer Mac ones kept in %s/%s\n", saved_games, entry->d_name);
    }
    closedir(folder);
}

// An earlier build's saves (a real folder where the link goes): the game merges what it wants into Steam's folder,
// the settings come along, and the folder is kept under another name. Returns 0 when it couldn't be moved aside.
static int keep_earlier_saves(const char *link, const char *steam, const char *saved_games, const char *stamp) {
    if (rt_game.auto_cloud_merge) {
        char backup[PATH_MAX];
        snprintf(backup, sizeof backup, "%s/%s.steam-%s", saved_games, rt_game.auto_cloud_folder, stamp);
        rt_game.auto_cloud_merge(link, steam, backup);
    }
    carry_settings(link, steam);
    char kept[PATH_MAX];
    snprintf(kept, sizeof kept, "%s.local-%s", link, stamp);
    if (rename(link, kept)) {
        rt_log("[cloud] could not move %s aside (%s): saves stay in the app's folder\n", link, strerror(errno));
        return 0;
    }
    return 1;
}

void rt_auto_cloud_start(const char *game_dir) {
    if (!rt_game.auto_cloud_folder || !rt_game.steam_app_id)
        return;
    const char *home = getenv("HOME");
    const char *local = rt_game_env("LOCAL_SAVES");
    if (!home)
        return;
    if (local && *local && strcmp(local, "0")) {
        rt_log("[cloud] %s_LOCAL_SAVES: saves stay in the app's folder\n", rt_game.env_prefix);
        return;
    }
    if (rt_game.auto_cloud_needs_nsr && !launched_through_nsr(home))
        return;   // as without this setting: rt_game.cloud_save_dir, if set, syncs the app's folder
    char steam_client[PATH_MAX];
    snprintf(steam_client, sizeof steam_client, "%s/Library/Application Support/Steam", home);
    if (!is_folder(steam_client)) {
        rt_log("[cloud] no Steam for Mac: saves stay in the app's folder\n");
        return;
    }

    char saved_games[PATH_MAX];
    char link[PATH_MAX];
    char compat_data[PATH_MAX];
    char steam[PATH_MAX];
    saved_games_folder(home, saved_games, sizeof saved_games);
    snprintf(link, sizeof link, "%s/%s", saved_games, rt_game.auto_cloud_folder);
    compat_data_folder(home, game_dir, compat_data, sizeof compat_data);
    snprintf(steam, sizeof steam, "%s/pfx/drive_c/users/steamuser/Saved Games/%s", compat_data,
             rt_game.auto_cloud_folder);
    if (rt_game.auto_cloud_create) {
        char inside[PATH_MAX];
        snprintf(inside, sizeof inside, "%s/%s", steam, rt_game.auto_cloud_create);
        make_folders(inside);
    } else {
        make_folders(steam);
    }
    make_folders(saved_games);
    char stamp[32];
    time_t now = time(NULL);
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", localtime(&now));

    struct stat status;
    int already_linked = 0;
    if (lstat(link, &status) == 0) {
        if (S_ISLNK(status.st_mode)) {
            char current[PATH_MAX];
            ssize_t length = readlink(link, current, sizeof current - 1);
            if (length > 0) {
                current[length] = 0;
                already_linked = !strcmp(current, steam);
                if (!already_linked)   // another library, or an earlier build's prefix: its settings come along
                    carry_settings(current, steam);
            }
            if (!already_linked)
                unlink(link);
        } else if (!keep_earlier_saves(link, steam, saved_games, stamp)) {
            return;
        }
    }
    if (!already_linked && symlink(steam, link)) {
        rt_log("[cloud] could not link %s (%s): saves stay in the app's folder\n", link, strerror(errno));
        return;
    }
    linked = 1;
    rt_log("[cloud] saves: Steam Cloud, shared with Windows (%s)\n", steam);
    list_kept_folders(saved_games);
}
