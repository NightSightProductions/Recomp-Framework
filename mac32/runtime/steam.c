#include <time.h>
#include <dirent.h>
#include <sys/stat.h>
// Steamworks replacement for 2011-era Mac games: runs without the Steam client. Stats and achievements are kept
// locally in ~/Library/Application Support/<rt32_game.support_dir>.
// Interfaces are guest objects whose vtables point at native stubs that log their slot;
// methods the game really needs get behaviour as they are identified.
#include "rt.h"
#include "tables.h"
#include "game32.h"
#include <stdio.h>
#include <stdlib.h>

#define RET(v) (c->eax = (uint32_t)(v))
#define NSLOTS 96
static const char *iface_name[16];
static uint8_t seen[16][NSLOTS];

static uint32_t app_id = 0;
static char ach_path[1024];
void steam_set_app_id(uint32_t id) {
    app_id = id;
    snprintf(ach_path, sizeof ach_path, "%s/Library/Application Support/%s/achievements_offline.txt",
             getenv("HOME") ? getenv("HOME") : ".", rt32_game.support_dir ? rt32_game.support_dir : "recomp32");
}

static int stat_get(const char *name, char *val);
static void stat_set(const char *name, const char *val);
static void stats_received(void);
static void stats_stored(void);
static int ach_has(const char *name);
static void ach_set(const char *name);
static void vcall(CPU *c, uint32_t ctx) {
    int iface = (int)(ctx >> 8);
    int slot = (int)(ctx & 0xFF);
    // known methods (Steamworks SDK of 2011 interface layouts)
    if (iface == 0 && slot == 1) {   // ISteamUser::BLoggedOn
        RET(1);
        return;
    }
    if (iface == 0 && slot == 2) {   // ISteamUser::GetSteamID: 64-bit CSteamID in edx:eax,
        c->eax = 0x00000001u;
        c->edx = 0x01100001u;   // the same user the stats callback (1101) reports
        static int once;
        if (!once++)
            fprintf(stderr, "[steam] ISteamUser::GetSteamID -> 0x0110000100000001\n");
        return;
    }
    if (iface == 1 && slot == 34) {   // ISteamFriends::SetRichPresence (nothing to show offline)
        RET(1);
        return;
    }
    if (iface == 3 && slot == 9) {   // ISteamUtils::GetAppID
        RET(app_id);
        return;
    }
    if (iface == 2) {   // ISteamUserStats
        const char *name = ARG(1) ? (const char *)G2H(ARG(1)) : "";
        switch (slot) {
        case 0: {
            static int once;
            if (!once++)
                fprintf(stderr, "[steam] RequestCurrentStats (from %s)\n", rt_func_name(rd32(c->esp)));
        }
            stats_received();
            RET(1);
            return;   // RequestCurrentStats
        // GetStat(name, int32*)
        case 1: {
            char value_text[64];
            int ok = stat_get(name, value_text);
            if (ARG(2))
                wr32(ARG(2), ok ? (uint32_t)atoi(value_text) : 0);
            RET(1);
            return;
        }
        // GetStat(name, float*)
        case 2: {
            char value_text[64];
            int ok = stat_get(name, value_text);
            if (ARG(2))
                wrf(ARG(2), ok ? (float)atof(value_text) : 0.0f);
            RET(1);
            return;
        }
        // SetStat(name, int32)
        case 3: {
            char value_text[64];
            snprintf(value_text, sizeof value_text, "%d", (int32_t)ARG(2));
            stat_set(name, value_text);
            RET(1);
            return;
        }
        // SetStat(name, float)
        case 4: {
            char value_text[64];
            snprintf(value_text, sizeof value_text, "%g", (double)ARGF(2));
            stat_set(name, value_text);
            RET(1);
            return;
        }
        case 6:
            if (ARG(2))
                wr8(ARG(2), (uint8_t)ach_has(name));
            RET(1);
            return;   // GetAchievement(name, bool*)
        case 7:
            ach_set(name);
            RET(1);
            return;   // SetAchievement(name)
        case 10:
            stats_stored();
            RET(1);
            return;   // StoreStats
        }
    }
    // ISteamRemoteStorage, a local folder standing in for Steam Cloud. Nothing is ever deleted: FileDelete moves the
    // file into SteamCloud/_to_delete/.
    if (iface == 4) {
        // Slot layout (older SDK, no write streams), checked against this game's calls: 0 FileWrite, 1 FileRead,
        // 2 FileForget, 3 FileDelete, 4 FileShare, 5 SetSyncPlatforms, 6 FileExists, 7 FilePersisted, 8 GetFileSize,
        // 9 GetFileTimestamp, 10 GetSyncPlatforms, 11 GetFileCount, 12 GetFileNameAndSize, 13 GetQuota,
        // 14 IsCloudEnabledForAccount, 15 IsCloudEnabledForApp, 16 SetCloudEnabledForApp
        static char dir[1024];
        if (!dir[0]) {
            snprintf(dir, sizeof dir, "%s/Library/Application Support/%s/SteamCloud",
                     getenv("HOME") ? getenv("HOME") : ".", rt32_game.support_dir ? rt32_game.support_dir : "recomp32");
            // parent first
            char *last_slash = strrchr(dir, '/');
            *last_slash = 0;
            mkdir(dir, 0755);
            *last_slash = '/';
            mkdir(dir, 0755);
        }
        const char *name = (slot <= 10 && ARG(1)) ? (const char *)G2H(ARG(1)) : "";
        char path[1400];
        snprintf(path, sizeof path, "%s/%s", dir, name);
        {
            static int logged_calls;
            if (logged_calls++ < 60)
                fprintf(stderr, "[steam] RemoteStorage slot %d (from %s) args %08x %08x %08x  name '%s'\n", slot,
                        rt_func_name(rd32(c->esp)), ARG(1), ARG(2), ARG(3), name);
        }
        struct stat file_info;
        switch (slot) {
        case 0: {
            FILE *file = fopen(path, "wb");
            int ok = file && fwrite(G2H(ARG(2)), 1, ARG(3), file) == ARG(3);
            if (file)
                fclose(file);
            RET(ok);
            return;
        }
        case 1: {
            FILE *file = fopen(path, "rb");
            uint32_t bytes_read = file ? (uint32_t)fread(G2H(ARG(2)), 1, ARG(3), file) : 0;
            if (file)
                fclose(file);
            RET(bytes_read);
            return;
        }
        case 2:
            RET(1);
            return;
        case 3: {
            char trash_dir[1100];
            char trashed_path[1500];
            snprintf(trash_dir, sizeof trash_dir, "%s/_to_delete", dir);
            mkdir(trash_dir, 0755);
            snprintf(trashed_path, sizeof trashed_path, "%s/%s.%ld", trash_dir, name, (long)time(NULL));
            RET(rename(path, trashed_path) == 0);
            return;
        }
        case 4:
            c->eax = 0;
            c->edx = 0;
            return;   // FileShare: no API call
        case 5:
            RET(1);
            return;
        case 6:
        case 7:
            RET(name[0] && stat(path, &file_info) == 0 && S_ISREG(file_info.st_mode));
            return;
        case 8:
            RET(name[0] && stat(path, &file_info) == 0 ? (uint32_t)file_info.st_size : 0);
            return;
        case 9: {
            int64_t mtime = name[0] && stat(path, &file_info) == 0 ? (int64_t)file_info.st_mtime : 0;
            c->eax = (uint32_t)mtime;
            c->edx = (uint32_t)(mtime >> 32);
            return;
        }
        case 10:
            RET(3);
            return;
        case 11:
        case 12: {
            DIR *folder = opendir(dir);
            struct dirent *entry;
            int index = 0;
            int want = slot == 12 ? (int)ARG(1) : -1;
            uint32_t result = 0;
            while (folder && (entry = readdir(folder))) {
                if (entry->d_name[0] == '.' || entry->d_name[0] == '_')
                    continue;
                if (index == want) {
                    static uint32_t buf;
                    if (!buf)
                        buf = gmalloc(260);
                    snprintf((char *)G2H(buf), 260, "%s", entry->d_name);
                    char file_path[1400];
                    snprintf(file_path, sizeof file_path, "%s/%s", dir, entry->d_name);
                    if (ARG(2))
                        wr32(ARG(2), stat(file_path, &file_info) == 0 ? (uint32_t)file_info.st_size : 0);
                    result = buf;
                }
                index++;
            }
            if (folder)
                closedir(folder);
            RET(slot == 11 ? (uint32_t)index : result);
            return;
        }
        case 13:
            if (ARG(1))
                wr32(ARG(1), 100u << 20);
            if (ARG(2))
                wr32(ARG(2), 99u << 20);
            RET(1);
            return;
        case 14:
        case 15:
            RET(1);
            return;
        case 16:
            return;
        }
    }
    // ISteamApps (2011-era layout). The slot numbers weren't checked against that SDK's headers.
    if (iface == 5) {
        static uint32_t language;
        if (!language)
            language = gstrdup("english");
        switch (slot) {
        case 0:
            RET(1);
            return;   // BIsSubscribed
        case 4:
            RET(language);
            return;   // GetCurrentGameLanguage
        case 5:
            RET(language);
            return;   // GetAvailableGameLanguages
        }
    }
    if (!seen[iface][slot]) {
        seen[iface][slot] = 1;
        fprintf(stderr, "[steam] %s vtable slot %d (from %s) -> 0\n", iface_name[iface], slot,
                rt_func_name(rd32(c->esp)));
    }
    RET(0);
}
static uint32_t interfaces[16];
static uint32_t get(int id, const char *name) {
    if (interfaces[id])
        return interfaces[id];
    iface_name[id] = name;
    uint32_t vtable = gmalloc(4 * NSLOTS);
    uint32_t obj = gmalloc(16);
    for (int slot = 0; slot < NSLOTS; slot++)
        wr32(vtable + 4 * slot, rt_host_fn_ctx(vcall, ((uint32_t)id << 8) | (uint32_t)slot));
    wr32(obj, vtable);
    interfaces[id] = obj;
    return obj;
}

void I__SteamAPI_Init(CPU *c) {
    fprintf(stderr, "[steam] SteamAPI_Init -> true (offline port)\n");
    RET(1);
}
// ---------- callbacks ----------
// CCallbackBase: vptr, uint8 flags @4, int iCallback @8; vtable: [0] Run(void *param)
#define CALLBACK_FLAGS 4
#define CALLBACK_ID 8
#define CALLBACK_FLAG_REGISTERED 1   // k_ECallbackFlagsRegistered
#define NCALLBACKS 64
static struct {
    uint32_t obj;
    int id;
} callbacks[NCALLBACKS];
static struct {
    int id;
    uint8_t data[64];
    uint32_t size;
} pending[32];
static int npending;
static void queue_cb(int id, const void *data, uint32_t size) {
    if (npending < 32) {
        pending[npending].id = id;
        memcpy(pending[npending].data, data, size);
        pending[npending].size = size;
        npending++;
    }
}
void I__SteamAPI_RegisterCallback(CPU *c) {
    uint32_t obj = ARG(0);
    int id = (int)ARG(1);
    wr8(obj + CALLBACK_FLAGS, rd8(obj + CALLBACK_FLAGS) | CALLBACK_FLAG_REGISTERED);
    wr32(obj + CALLBACK_ID, (uint32_t)id);
    for (int i = 0; i < NCALLBACKS; i++)
        if (!callbacks[i].obj) {
            callbacks[i].obj = obj;
            callbacks[i].id = id;
            break;
        }
    fprintf(stderr, "[steam] RegisterCallback id %d\n", id);
}
void I__SteamAPI_UnregisterCallback(CPU *c) {
    for (int i = 0; i < NCALLBACKS; i++)
        if (callbacks[i].obj == ARG(0))
            callbacks[i].obj = 0;
}
void I__SteamAPI_RunCallbacks(CPU *c) {
    int count = npending;
    npending = 0;
    for (int k = 0; k < count; k++) {
        uint32_t buf = gmalloc(64);
        memcpy(M + buf, pending[k].data, pending[k].size);
        for (int i = 0; i < NCALLBACKS; i++)
            if (callbacks[i].obj && callbacks[i].id == pending[k].id) {
                uint32_t args[2] = { callbacks[i].obj, buf };
                {
                    static int logged[8];
                    int log_slot = pending[k].id % 8;
                    if (logged[log_slot]++ < 2)
                        fprintf(stderr, "[steam] delivering callback %d\n", pending[k].id);
                }
                guest_call(c, rd32(rd32(callbacks[i].obj)), 2, args);   // virtual Run(void *)
            }
        gfree(buf);
    }
}

// ---------- local achievements (no Steam): kept in the game's user folder ----------
static int ach_has(const char *name) {
    FILE *file = fopen(ach_path, "r");
    char line[256];
    int found = 0;
    if (!file)
        return 0;
    while (fgets(line, sizeof line, file)) {
        line[strcspn(line, "\n")] = 0;
        if (!strcmp(line, name)) {
            found = 1;
            break;
        }
    }
    fclose(file);
    return found;
}
static void ach_set(const char *name) {
    if (ach_has(name))
        return;
    FILE *file = fopen(ach_path, "a");
    if (file) {
        fprintf(file, "%s\n", name);
        fclose(file);
    }
    fprintf(stderr, "[steam] achievement unlocked: %s\n", name);
}
static void stats_received(void) {   // UserStatsReceived_t (1101): uint64 gameID, EResult, CSteamID
    uint8_t data[20] = { 0 };
    uint64_t game_id = app_id;
    uint32_t result = 1;
    uint64_t steam_id = 0x0110000100000001ull;
    memcpy(data, &game_id, 8);
    memcpy(data + 8, &result, 4);
    memcpy(data + 12, &steam_id, 8);
    queue_cb(1101, data, sizeof data);
}
static void stats_stored(void) {   // UserStatsStored_t (1102): uint64 gameID, EResult
    uint8_t data[12] = { 0 };
    uint64_t game_id = app_id;
    uint32_t result = 1;
    memcpy(data, &game_id, 8);
    memcpy(data + 8, &result, 4);
    queue_cb(1102, data, sizeof data);
}
void I__SteamUser(CPU *c) {
    RET(get(0, "ISteamUser"));
}
void I__SteamFriends(CPU *c) {
    RET(get(1, "ISteamFriends"));
}
void I__SteamUserStats(CPU *c) {
    RET(get(2, "ISteamUserStats"));
}
void I__SteamUtils(CPU *c) {
    RET(get(3, "ISteamUtils"));
}
// Extra interfaces (BioShock Infinite): every method returns 0 and is logged once as "[steam] <iface> vtable slot N".
void I__SteamRemoteStorage(CPU *c) {
    RET(get(4, "ISteamRemoteStorage"));
}
void I__SteamApps(CPU *c) {
    RET(get(5, "ISteamApps"));
}
void I__SteamNetworking(CPU *c) {
    RET(get(6, "ISteamNetworking"));
}
void I__SteamMatchmaking(CPU *c) {
    RET(get(7, "ISteamMatchmaking"));
}
void I__SteamMatchmakingServers(CPU *c) {
    RET(get(8, "ISteamMatchmakingServers"));
}
void I__SteamClient(CPU *c) {
    RET(get(9, "ISteamClient"));
}
// (CCallbackBase *, SteamAPICall_t): results are never delivered offline
void I__SteamAPI_RegisterCallResult(CPU *c) {
}
void I__SteamAPI_UnregisterCallResult(CPU *c) {
}
void I__SteamAPI_Shutdown(CPU *c) {
}
// Game server side: an offline single-player port has no dedicated/listen server, so Init fails cleanly.
void I__SteamGameServer_Init(CPU *c) {
    RET(0);
}
void I__SteamGameServer_Shutdown(CPU *c) {
}
void I__SteamGameServer_RunCallbacks(CPU *c) {
}
void I__SteamGameServer_BSecure(CPU *c) {
    RET(0);
}
void I__SteamGameServer_GetSteamID(CPU *c) {   // uint64 result in edx:eax
    c->eax = 0;
    c->edx = 0;
}
void I__SteamGameServer(CPU *c) {
    RET(get(10, "ISteamGameServer"));
}
void I__SteamGameServerNetworking(CPU *c) {
    RET(get(11, "ISteamGameServerNetworking"));
}
void I__SteamMasterServerUpdater(CPU *c) {
    RET(get(12, "ISteamMasterServerUpdater"));
}

// ---------- local stats: "name=value" lines next to the achievements file ----------
static void stats_path(char *path, size_t size) {
    snprintf(path, size, "%s/Library/Application Support/%s/stats_offline.txt", getenv("HOME") ? getenv("HOME") : ".",
             rt32_game.support_dir ? rt32_game.support_dir : "recomp32");
}
static int stat_get(const char *name, char *val) {
    char path[1024];
    char line[256];
    stats_path(path, sizeof path);
    FILE *file = fopen(path, "r");
    int found = 0;
    if (!file)
        return 0;
    size_t name_length = strlen(name);
    while (fgets(line, sizeof line, file))
        if (!strncmp(line, name, name_length) && line[name_length] == '=') {
            snprintf(val, 64, "%s", line + name_length + 1);
            val[strcspn(val, "\n")] = 0;
            found = 1;
        }
    fclose(file);
    return found;
}
static void stat_set(const char *name, const char *val) {
    char path[1024];
    char line[256];
    stats_path(path, sizeof path);
    char *keep = calloc(1, 65536);
    size_t used = 0;
    size_t name_length = strlen(name);
    FILE *file = fopen(path, "r");
    if (file) {
        while (fgets(line, sizeof line, file))
            if (!(strncmp(line, name, name_length) == 0 && line[name_length] == '=') && used + strlen(line) < 65535) {
                strcpy(keep + used, line);
                used += strlen(line);
            }
        fclose(file);
    }
    file = fopen(path, "w");
    if (file) {
        fputs(keep, file);
        fprintf(file, "%s=%s\n", name, val);
        fclose(file);
    }
    free(keep);
}
