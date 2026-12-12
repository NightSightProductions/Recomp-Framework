// steam_api.dll for 32-bit guests. Each interface the game asks for (SteamInternal_FindOrCreateUserInterface /
// SteamInternal_CreateInterface by version string) is a guest object whose vtable slots are native functions; the
// slot table (steam32_slots.h, generated from the SDK's steam_api.json) says how many stack bytes each 32-bit
// thiscall method pops and how it returns. Methods are implemented by name, so one implementation serves every
// interface version.
//
// Online (the Steam for Mac client is running and logged in): identity calls go to Valve's libsteam_api.dylib
// through its flat API -- the Steam ID, logged-on state, persona name, language, DLC and subscription checks.
// Offline (no client, or <RT_STEAM_OFFLINE>): as the x86-64 framework does, SteamAPI_Init succeeds, the user is
// "Player" and logged on, and everything else answers 0.
#include <stdbool.h>
#include "rt32.h"
#include "steam32_slots.h"
#include <dlfcn.h>
#include <strings.h>
#include <sys/stat.h>

typedef struct {
    const SteamIface *table;
    int slot;
} SlotCtx;
typedef struct {
    const SteamIface *table;
    uint32_t guest;
} Obj;
static Obj objs[64];
static int nobjs;
static pthread_mutex_t objects_mutex = PTHREAD_MUTEX_INITIALIZER;

// ---------------- the real client ----------------
static struct {
    int online;
    int tried;
    void *user;
    void *friends;
    void *utils;
    void *apps;
    void *stats;
    int (*InitSafe)(void);
    void (*RunCallbacks)(void);
    int (*BLoggedOn)(void *);
    uint64_t (*GetSteamID)(void *);
    const char *(*GetPersonaName)(void *);
    uint32_t (*GetAppID)(void *);
    const char *(*GetCurrentGameLanguage)(void *);
    int (*BIsDlcInstalled)(void *, uint32_t);
    int (*BIsSubscribedApp)(void *, uint32_t);
    int (*BIsSubscribed)(void *);
    const char *(*GetIPCountry)(void *);
    // newer SDKs add an identity argument (may be NULL)
    uint32_t (*GetAuthSessionTicket)(void *, void *, int, uint32_t *, const void *);
    void (*CancelAuthTicket)(void *, uint32_t);
    // ISteamRemoteStorage of the real client: the game's cloud files go to Steam Cloud (shared with Windows)
    void *remote_storage;
    bool (*FileWrite)(void *, const char *, const void *, int32_t);
    int32_t (*FileRead)(void *, const char *, void *, int32_t);
    bool (*FileExists)(void *, const char *);
    bool (*FilePersisted)(void *, const char *);
    int32_t (*GetFileSize)(void *, const char *);
    int64_t (*GetFileTimestamp)(void *, const char *);
    bool (*FileDelete)(void *, const char *);
    int32_t (*GetFileCount)(void *);
    const char *(*GetFileNameAndSize)(void *, int, int32_t *);
    bool (*GetQuota)(void *, uint64_t *, uint64_t *);
} client;

static void *steam_lib(void) {
    // RT_STEAM_API=path: the steam_api library to load first
    const char *env = getenv("RT_STEAM_API");
    if (env) {
        void *library = dlopen(env, RTLD_NOW | RTLD_LOCAL);
        if (library)
            return library;
    }
    char path[2048];
    snprintf(path, sizeof path, "%s/../Frameworks/libsteam_api.dylib", rt_exe_dir);
    void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (library)
        return library;
    const char *home = getenv("HOME") ? getenv("HOME") : "";
    const char *known[] = {
        "%s/Library/Application Support/Steam/Steam.AppBundle/Steam/Contents/MacOS/Frameworks/Steam "
        "Helper.app/Contents/MacOS/libsteam_api.dylib",
        "%s/Library/Application Support/Steam/steamapps/common/Half-Life/libsteam_api.dylib",
    };
    for (size_t i = 0; i < sizeof known / sizeof *known; i++) {
        snprintf(path, sizeof path, known[i], home);
        if ((library = dlopen(path, RTLD_NOW | RTLD_LOCAL))) {
            rt_log("[steam] using %s", path);
            return library;
        }
    }
    return NULL;
}
static void *accessor(void *library, const char *iface, int newest, int oldest) {
    char symbol[96];
    for (int version = newest; version >= oldest; version--) {
        snprintf(symbol, sizeof symbol, "SteamAPI_%s_v%03d", iface, version);
        void *function = dlsym(library, symbol);
        if (function)
            return function;
    }
    return NULL;
}
static void connect_client(void) {
    if (client.tried)
        return;
    client.tried = 1;
    if (getenv("RT_STEAM_OFFLINE")) {
        rt_log("[steam] offline (RT_STEAM_OFFLINE)");
        return;
    }
    void *library = steam_lib();
    if (!library) {
        rt_log("[steam] libsteam_api.dylib not found: offline");
        return;
    }
#define SYM(field, name)                                                                                               \
    *(void **)&client.field = dlsym(library, name);                                                                    \
    if (!client.field) {                                                                                               \
        rt_log("[steam] %s missing: offline", name);                                                                   \
        return;                                                                                                        \
    }
    // clang-format off
    SYM(InitSafe, "SteamAPI_InitSafe")
    SYM(RunCallbacks, "SteamAPI_RunCallbacks")
    SYM(BLoggedOn, "SteamAPI_ISteamUser_BLoggedOn")
    SYM(GetSteamID, "SteamAPI_ISteamUser_GetSteamID")
    SYM(GetPersonaName, "SteamAPI_ISteamFriends_GetPersonaName")
    SYM(GetAppID, "SteamAPI_ISteamUtils_GetAppID")
    SYM(GetCurrentGameLanguage, "SteamAPI_ISteamApps_GetCurrentGameLanguage")
    SYM(BIsDlcInstalled, "SteamAPI_ISteamApps_BIsDlcInstalled")
    SYM(BIsSubscribedApp, "SteamAPI_ISteamApps_BIsSubscribedApp")
    SYM(BIsSubscribed, "SteamAPI_ISteamApps_BIsSubscribed")
    SYM(GetIPCountry, "SteamAPI_ISteamUtils_GetIPCountry")
    // clang-format on
#undef SYM
    // optional: offline auth tickets stand in when the library lacks them
    *(void **)&client.GetAuthSessionTicket = dlsym(library, "SteamAPI_ISteamUser_GetAuthSessionTicket");
    *(void **)&client.CancelAuthTicket = dlsym(library, "SteamAPI_ISteamUser_CancelAuthTicket");
    void *(*user_v)(void) = accessor(library, "SteamUser", 24, 21);
    void *(*friends_v)(void) = accessor(library, "SteamFriends", 18, 15);
    void *(*utils_v)(void) = accessor(library, "SteamUtils", 11, 9);
    void *(*apps_v)(void) = accessor(library, "SteamApps", 9, 8);
    if (!user_v || !friends_v || !utils_v || !apps_v) {
        rt_log("[steam] libsteam_api.dylib is from an unsupported SDK: offline");
        return;
    }
    char id[16];
    snprintf(id, sizeof id, "%u", rt_game.steam_app_id);
    setenv("SteamAppId", id, 1);
    setenv("SteamGameId", id, 1);
    if (!rt_game.steam_app_id || !client.InitSafe()) {
        rt_log("[steam] Steam client not running (or not logged in): offline");
        return;
    }
    client.user = user_v();
    client.friends = friends_v();
    client.utils = utils_v();
    client.apps = apps_v();
    client.online = client.user && client.friends && client.utils && client.apps;
    rt_log("[steam] online through the Steam client (app %u)", rt_game.steam_app_id);
    // Steam Cloud: the client keeps these files in Steam/userdata/<account>/<app>/remote and syncs them; without it
    // (or with RT_STEAM_LOCAL_SAVES) they stay in <data>/userdata/<app>/remote
    void *(*remote_storage_v)(void) = accessor(library, "SteamRemoteStorage", 16, 14);
    if (remote_storage_v && !getenv("RT_STEAM_LOCAL_SAVES")) {
#define RS(field, name) *(void **)&client.field = dlsym(library, "SteamAPI_ISteamRemoteStorage_" name);
        // clang-format off
        RS(FileWrite, "FileWrite")
        RS(FileRead, "FileRead")
        RS(FileExists, "FileExists")
        RS(FilePersisted, "FilePersisted")
        RS(GetFileSize, "GetFileSize")
        RS(GetFileTimestamp, "GetFileTimestamp")
        RS(FileDelete, "FileDelete")
        RS(GetFileCount, "GetFileCount")
        RS(GetFileNameAndSize, "GetFileNameAndSize")
        RS(GetQuota, "GetQuota")
        // clang-format on
#undef RS
        if (client.FileWrite && client.FileRead && client.FileExists && client.GetFileSize && client.GetFileTimestamp &&
            client.FileDelete && client.GetFileCount && client.GetFileNameAndSize && client.GetQuota &&
            client.FilePersisted)
            client.remote_storage = remote_storage_v();
        rt_log(client.remote_storage ? "[steam] cloud files through Steam Cloud"
                    : "[steam] Steam Cloud unavailable: cloud files kept locally");
    }
}

// ---------------- method implementations (by interface and method name) ----------------
typedef struct {
    CPU *c;
    uint32_t self;
    uint32_t sret;
} Call;
#define A(i)                                                                                                           \
    rds32(c->esp + 4 + 4 * (i) + (call->sret ? 4 : 0))   // i-th declared argument (after a hidden return pointer)
#define STR_A(i) ((const char *)gp(A(i)))
typedef uint64_t (*Impl)(CPU *c, Call *call);

static uint64_t ret1(CPU *c, Call *call) {
    return 1;
}
static uint64_t u_BLoggedOn(CPU *c, Call *call) {
    return client.online ? (uint64_t)(client.BLoggedOn(client.user) != 0) : 1;
}
static uint64_t u_GetSteamID(CPU *c, Call *call) {
    uint64_t id =
        client.online ? client.GetSteamID(client.user) : 0x0110000100000001ull;   // offline: individual account 1
    wr64(call->sret, id);
    return call->sret;
}
static uint64_t u_GetHSteamUser(CPU *c, Call *call) {
    return 1;
}
// GetUserDataFolder(char *buf, int cbBuffer): where Steam games keep their saves (Steam\userdata\<id>\<app>\local on
// Windows). A folder under the game's documents path, which rt_host_path maps into the app's data folder.
static uint64_t u_GetUserDataFolder(CPU *c, Call *call) {
    uint32_t buf = A(0);
    uint32_t buf_size = A(1);
    char win_path[512];
    char host_path[1200];
    snprintf(win_path, sizeof win_path, "%s\\userdata\\%u", rt_game.docs_dir, rt_game.steam_app_id);
    rt_host_path(win_path, host_path, sizeof host_path);
    char *cursor = host_path + strlen(rt_data_dir);   // create every level below the data folder
    for (; *cursor; cursor++)
        if (*cursor == '/') {
            *cursor = 0;
            mkdir(host_path, 0755);
            *cursor = '/';
        }
    mkdir(host_path, 0755);
    if (!buf || buf_size <= strlen(win_path))
        return 0;
    memcpy(G2H(buf), win_path, strlen(win_path) + 1);
    if (rt_verbose)
        rt_log("[steam] GetUserDataFolder -> %s (%s)", win_path, host_path);
    return 1;
}
static uint32_t persona;
static uint64_t f_GetPersonaName(CPU *c, Call *call) {
    if (!persona)
        persona = gstrdup(client.online ? client.GetPersonaName(client.friends) : "Player");
    return persona;
}
static uint64_t ut_GetAppID(CPU *c, Call *call) {
    return client.online ? client.GetAppID(client.utils) : rt_game.steam_app_id;
}
static uint32_t country;
static uint64_t ut_GetIPCountry(CPU *c, Call *call) {
    if (!country)
        country = gstrdup(client.online ? client.GetIPCountry(client.utils) : "US");
    return country;
}
static uint32_t language;
static uint64_t a_GetCurrentGameLanguage(CPU *c, Call *call) {
    if (!language)
        language = gstrdup(client.online ? client.GetCurrentGameLanguage(client.apps) : "english");
    return language;
}
static uint64_t a_BIsDlcInstalled(CPU *c, Call *call) {
    return client.online ? (uint64_t)(client.BIsDlcInstalled(client.apps, A(0)) != 0) : 0;
}
static uint64_t a_BIsSubscribedApp(CPU *c, Call *call) {
    if (client.online)
        return (uint64_t)(client.BIsSubscribedApp(client.apps, A(0)) != 0);
    return A(0) == rt_game.steam_app_id;
}
static uint64_t a_BIsSubscribed(CPU *c, Call *call) {
    return client.online ? (uint64_t)(client.BIsSubscribed(client.apps) != 0) : 1;
}

// ---- ISteamRemoteStorage: the "cloud" files: Steam Cloud through the client when it runs
// (client.remote_storage), else kept locally in <data>/userdata/<app>/remote (Steam's own layout) ----
#include <dirent.h>
#include <unistd.h>
static void rs_path(const char *name, char *out, size_t size) {
    snprintf(out, size, "%s/userdata/%u/remote/%s", rt_data_dir, rt_game.steam_app_id, name ? name : "");
    for (char *cursor = out + strlen(rt_data_dir); *cursor; cursor++)
        if (*cursor == '\\')
            *cursor = '/';
}
static void rs_mkdirs(char *path) {   // every directory above the file
    for (char *cursor = path + strlen(rt_data_dir) + 1; *cursor; cursor++)
        if (*cursor == '/') {
            *cursor = 0;
            mkdir(path, 0755);
            *cursor = '/';
        }
}
static uint64_t rs_FileWrite(CPU *c, Call *call) {   // (const char *file, const void *data, int32 size) -> bool
    if (client.remote_storage) {
        int ok = client.FileWrite(client.remote_storage, STR_A(0), A(2) ? G2H(A(1)) : NULL, (int32_t)A(2));
        if (rt_verbose)
            rt_log("[steam] cloud write %s (%u bytes) -> %d", STR_A(0), A(2), ok);
        return (uint64_t)ok;
    }
    char path[1400];
    rs_path(STR_A(0), path, sizeof path);
    rs_mkdirs(path);
    FILE *file = fopen(path, "wb");
    if (!file)
        return 0;
    size_t count = A(2) ? fwrite(G2H(A(1)), 1, A(2), file) : 0;
    fclose(file);
    if (rt_verbose)
        rt_log("[steam] RemoteStorage write %s (%u bytes)", STR_A(0), A(2));
    return count == A(2);
}
void rt_auto_event(const char *what);   // cocoa32.m: scripted runs time their menus from the first saved-data read
static uint64_t rs_FileRead(CPU *c, Call *call) {   // (const char *file, void *data, int32 size) -> int32 bytes read
    rt_auto_event("load");
    if (client.remote_storage)
        return (uint32_t)client.FileRead(client.remote_storage, STR_A(0), G2H(A(1)), (int32_t)A(2));
    char path[1400];
    rs_path(STR_A(0), path, sizeof path);
    FILE *file = fopen(path, "rb");
    if (!file)
        return 0;
    size_t count = fread(G2H(A(1)), 1, A(2), file);
    fclose(file);
    return count;
}
static uint64_t rs_FileExists(CPU *c, Call *call) {
    if (client.remote_storage)
        return (uint64_t)client.FileExists(client.remote_storage, STR_A(0));
    char path[1400];
    struct stat st;
    rs_path(STR_A(0), path, sizeof path);
    return stat(path, &st) == 0;
}
static uint64_t rs_FilePersisted(CPU *c, Call *call) {
    if (client.remote_storage)
        return (uint64_t)client.FilePersisted(client.remote_storage, STR_A(0));
    return rs_FileExists(c, call);
}
static uint64_t rs_GetFileSize(CPU *c, Call *call) {
    if (client.remote_storage)
        return (uint32_t)client.GetFileSize(client.remote_storage, STR_A(0));
    char path[1400];
    struct stat st;
    rs_path(STR_A(0), path, sizeof path);
    return stat(path, &st) ? 0 : (uint32_t)st.st_size;
}
static uint64_t rs_GetFileTimestamp(CPU *c, Call *call) {
    if (client.remote_storage)
        return (uint64_t)client.GetFileTimestamp(client.remote_storage, STR_A(0));
    char path[1400];
    struct stat st;
    rs_path(STR_A(0), path, sizeof path);
    return stat(path, &st) ? 0 : (uint64_t)st.st_mtime;
}
static uint64_t rs_FileDelete(CPU *c, Call *call) {
    if (client.remote_storage)
        return (uint64_t)client.FileDelete(client.remote_storage, STR_A(0));
    char path[1400];
    rs_path(STR_A(0), path, sizeof path);
    return unlink(path) == 0;
}
static char rs_names[256][260];
static int rs_name_count;
static void rs_scan(const char *dir, const char *prefix) {
    DIR *dir_handle = opendir(dir);
    struct dirent *entry;
    if (!dir_handle)
        return;
    while ((entry = readdir(dir_handle)) && rs_name_count < 256) {
        if (entry->d_name[0] == '.')
            continue;
        char full[1400];
        char rel[300];
        snprintf(full, sizeof full, "%s/%s", dir, entry->d_name);
        snprintf(rel, sizeof rel, "%s%s", prefix, entry->d_name);
        if (entry->d_type == DT_DIR) {
            char sub_prefix[300];
            snprintf(sub_prefix, sizeof sub_prefix, "%s/", rel);
            rs_scan(full, sub_prefix);
        } else
            snprintf(rs_names[rs_name_count++], 260, "%s", rel);
    }
    closedir(dir_handle);
}
static uint64_t rs_GetFileCount(CPU *c, Call *call) {
    if (client.remote_storage)
        return (uint32_t)client.GetFileCount(client.remote_storage);
    char path[1400];
    rs_path("", path, sizeof path);
    rs_name_count = 0;
    rs_scan(path, "");
    return (uint32_t)rs_name_count;
}
static uint32_t rs_name_buf;
static uint64_t rs_GetFileNameAndSize(CPU *c, Call *call) {   // (int index, int32 *size) -> const char *
    int index = (int)A(0);
    if (client.remote_storage) {
        int32_t size = 0;
        const char *name = client.GetFileNameAndSize(client.remote_storage, index, &size);
        if (A(1))
            wr32(A(1), (uint32_t)size);
        if (!name)
            return 0;
        if (!rs_name_buf)
            rs_name_buf = gmalloc(264);
        snprintf(G2H(rs_name_buf), 260, "%s", name);
        return rs_name_buf;
    }
    if (index < 0 || index >= rs_name_count) {
        if (A(1))
            wr32(A(1), 0);
        return 0;
    }
    char path[1400];
    struct stat st;
    rs_path(rs_names[index], path, sizeof path);
    if (A(1))
        wr32(A(1), stat(path, &st) ? 0 : (uint32_t)st.st_size);
    if (!rs_name_buf)
        rs_name_buf = gmalloc(264);
    snprintf(G2H(rs_name_buf), 260, "%s", rs_names[index]);
    return rs_name_buf;
}
static uint64_t rs_GetQuota(CPU *c, Call *call) {   // (uint64 *total, uint64 *available) -> bool
    if (client.remote_storage) {
        uint64_t total = 0;
        uint64_t available = 0;
        int ok = client.GetQuota(client.remote_storage, &total, &available);
        if (A(0))
            wr64(A(0), total);
        if (A(1))
            wr64(A(1), available);
        return (uint64_t)ok;
    }
    if (A(0))
        wr64(A(0), 100ull << 20);
    if (A(1))
        wr64(A(1), 100ull << 20);
    return 1;
}

// ---- ISteamClient (older games, e.g. SteamClient017: SteamAPI_Init then SteamClient()->GetISteamUser(hUser, hPipe,
// "SteamUser019") and so on): every GetISteam* takes the interface version string as its last argument ----
static uint32_t make_iface(const char *version);
static uint64_t client_get_interface(CPU *c, Call *call, int nargs) {
    const char *version = STR_A(nargs - 1);
    uint32_t object = version ? make_iface(version) : 0;
    if (rt_verbose || !object)
        rt_log("[steam] ISteamClient interface %s -> 0x%x", version ? version : "(null)", object);
    return object;
}
static uint64_t cl_GetInterface3(CPU *c, Call *call) {   // (hUser, hPipe, version)
    return client_get_interface(c, call, 3);
}
static uint64_t cl_GetInterface2(CPU *c, Call *call) {   // (hPipe, version)
    return client_get_interface(c, call, 2);
}
static uint64_t cl_Pipe(CPU *c, Call *call) {
    return 1;
}
static uint64_t u_BIsBehindNAT(CPU *c, Call *call) {
    return 0;
}

// ---- callbacks (old SDK: SteamAPI_RegisterCallback(CCallbackBase *, int id)) ----
// CCallbackBase (32-bit MSVC): {vtable, uint8 flags, int id}; the vtable holds Run(void *, bool, SteamAPICall_t),
// Run(void *) and GetCallbackSizeBytes() -- MSVC places the overloads of Run in reverse declaration order, so
// Run(void *pvParam) is slot 1. Callbacks the runtime raises itself (GetAuthSessionTicketResponse) are queued and
// delivered from the game's own SteamAPI_RunCallbacks, as Steam does.
#define CALLBACK_RUN_SLOT 4   // vtable offset of Run(void *)
#define MAX_CALLBACKS 256
#define MAX_PENDING 64
#define PENDING_DATA 64
#define MAX_OBJECTS_PER_CALLBACK 16
typedef struct {
    uint32_t object;   // the game's CCallbackBase
    int id;
} RegisteredCallback;
typedef struct {
    int id;
    uint8_t data[PENDING_DATA];
    uint32_t size;
} PendingCallback;
static RegisteredCallback callbacks[MAX_CALLBACKS];
static int ncallbacks;
static PendingCallback pending[MAX_PENDING];
static int npending;
static pthread_mutex_t callbacks_mutex = PTHREAD_MUTEX_INITIALIZER;
static void queue_callback(int id, const void *data, uint32_t size) {
    pthread_mutex_lock(&callbacks_mutex);
    if (npending < MAX_PENDING && size <= PENDING_DATA) {
        pending[npending].id = id;
        memcpy(pending[npending].data, data, size);
        pending[npending].size = size;
        npending++;
    }
    pthread_mutex_unlock(&callbacks_mutex);
}
// one queued callback to every object registered for it: thiscall Run(void *), the callee pops its argument and
// guest_call restores esp
static void deliver_callback(CPU *c, const PendingCallback *callback, const uint32_t *objects, int nobjects) {
    if (!nobjects) {
        rt_log("[steam] callback %d: nobody registered for it", callback->id);
        return;
    }
    uint32_t buf = gmalloc(callback->size ? callback->size : 4);
    memcpy(G2H(buf), callback->data, callback->size);
    for (int k = 0; k < nobjects; k++) {
        uint32_t object = objects[k];
        uint32_t run = rd32(rd32(object) + CALLBACK_RUN_SLOT);
        if (rt_verbose)
            rt_log("[steam] callback %d -> object 0x%x (Run 0x%x)", callback->id, object, run);
        uint32_t saved_ecx = c->ecx;
        c->ecx = object;
        guest_call(c, run, 1, &buf);
        c->ecx = saved_ecx;
    }
    gfree(buf);
}
static void run_callbacks(CPU *c) {
    // take the queue and each callback's objects under the lock, call the game without it
    pthread_mutex_lock(&callbacks_mutex);
    int count = npending;
    PendingCallback queued[MAX_PENDING];
    memcpy(queued, pending, sizeof queued[0] * (size_t)count);
    npending = 0;
    uint32_t objects_for[MAX_PENDING][MAX_OBJECTS_PER_CALLBACK];
    int nobjects_for[MAX_PENDING];
    for (int i = 0; i < count; i++) {
        nobjects_for[i] = 0;
        for (int k = 0; k < ncallbacks && nobjects_for[i] < MAX_OBJECTS_PER_CALLBACK; k++)
            if (callbacks[k].id == queued[i].id)
                objects_for[i][nobjects_for[i]++] = callbacks[k].object;
    }
    pthread_mutex_unlock(&callbacks_mutex);
    for (int i = 0; i < count; i++)
        deliver_callback(c, &queued[i], objects_for[i], nobjects_for[i]);
}

// GetAuthSessionTicket(void *ticket, int max, uint32 *len) -> HAuthTicket; the ticket comes from the Steam client;
// GetAuthSessionTicketResponse_t (163: {HAuthTicket, EResult}) follows on the next RunCallbacks
#define OFFLINE_AUTH_TICKET 0x1234
#define CALLBACK_GET_AUTH_SESSION_TICKET_RESPONSE 163
#define EResultOK 1
static uint64_t u_GetAuthSessionTicket(CPU *c, Call *call) {
    uint32_t buf = A(0);
    uint32_t max = A(1);
    uint32_t length_addr = A(2);
    uint32_t length = 0;
    uint32_t ticket = 0;
    if (!(rt_game.features & RT_F_STEAM_AUTH_TICKET))
        return 0;   // off: k_HAuthTicketInvalid, as before
    if (client.online && client.GetAuthSessionTicket && buf && max)
        ticket = client.GetAuthSessionTicket(client.user, G2H(buf), (int)max, &length, NULL);
    if (!ticket) {   // offline: a fake ticket, accepted by servers that do not check it with Steam
        ticket = OFFLINE_AUTH_TICKET;
        length = max < 16 ? max : 16;
        if (buf)
            for (uint32_t i = 0; i < length; i++)
                wr8(buf + i, (uint8_t)(0x40 + i));
    }
    if (length_addr)
        wr32(length_addr, length);
    struct {
        uint32_t ticket, result;
    } response = { ticket, EResultOK };
    queue_callback(CALLBACK_GET_AUTH_SESSION_TICKET_RESPONSE, &response, sizeof response);
    rt_log("[steam] GetAuthSessionTicket -> handle 0x%x, %u bytes%s", ticket, length,
           client.online ? "" : " (offline)");
    return ticket;
}
static uint64_t u_CancelAuthTicket(CPU *c, Call *call) {
    if (!(rt_game.features & RT_F_STEAM_AUTH_TICKET))
        return 0;   // off: no ticket was handed out
    if (client.online && client.CancelAuthTicket && A(0) != OFFLINE_AUTH_TICKET)
        client.CancelAuthTicket(client.user, A(0));
    return 0;
}

typedef struct {
    const char *iface;
    const char *method;
    Impl fn;
} ImplRow;
static const ImplRow impls[] = {
    { "ISteamClient", "CreateSteamPipe", cl_Pipe },
    { "ISteamClient", "ConnectToGlobalUser", cl_Pipe },
    { "ISteamClient", "BReleaseSteamPipe", ret1 },
    { "ISteamClient", "GetISteamUser", cl_GetInterface3 },
    { "ISteamClient", "GetISteamGameServer", cl_GetInterface3 },
    { "ISteamClient", "GetISteamFriends", cl_GetInterface3 },
    { "ISteamClient", "GetISteamUtils", cl_GetInterface2 },
    { "ISteamClient", "GetISteamMatchmaking", cl_GetInterface3 },
    { "ISteamClient", "GetISteamMatchmakingServers", cl_GetInterface3 },
    { "ISteamClient", "GetISteamGenericInterface", cl_GetInterface3 },
    { "ISteamClient", "GetISteamUserStats", cl_GetInterface3 },
    { "ISteamClient", "GetISteamGameServerStats", cl_GetInterface3 },
    { "ISteamClient", "GetISteamApps", cl_GetInterface3 },
    { "ISteamClient", "GetISteamNetworking", cl_GetInterface3 },
    { "ISteamClient", "GetISteamRemoteStorage", cl_GetInterface3 },
    { "ISteamClient", "GetISteamScreenshots", cl_GetInterface3 },
    { "ISteamClient", "GetISteamHTTP", cl_GetInterface3 },
    { "ISteamClient", "GetISteamUnifiedMessages", cl_GetInterface3 },
    { "ISteamClient", "GetISteamController", cl_GetInterface3 },
    { "ISteamClient", "GetISteamUGC", cl_GetInterface3 },
    { "ISteamClient", "GetISteamAppList", cl_GetInterface3 },
    { "ISteamClient", "GetISteamMusic", cl_GetInterface3 },
    { "ISteamClient", "GetISteamMusicRemote", cl_GetInterface3 },
    { "ISteamClient", "GetISteamHTMLSurface", cl_GetInterface3 },
    { "ISteamClient", "GetISteamInventory", cl_GetInterface3 },
    { "ISteamClient", "GetISteamVideo", cl_GetInterface3 },
    { "ISteamClient", "GetISteamParentalSettings", cl_GetInterface3 },
    { "ISteamClient", "SetWarningMessageHook", NULL },
    { "ISteamUser", "BIsBehindNAT", u_BIsBehindNAT },
    { "ISteamUser", "GetAuthSessionTicket", u_GetAuthSessionTicket },
    { "ISteamUser", "CancelAuthTicket", u_CancelAuthTicket },
    { "ISteamUser", "GetHSteamUser", u_GetHSteamUser },
    { "ISteamUser", "BLoggedOn", u_BLoggedOn },
    { "ISteamUser", "GetSteamID", u_GetSteamID },
    { "ISteamUser", "GetUserDataFolder", u_GetUserDataFolder },
    { "ISteamFriends", "GetPersonaName", f_GetPersonaName },
    { "ISteamUtils", "GetAppID", ut_GetAppID },
    { "ISteamUtils", "GetIPCountry", ut_GetIPCountry },
    { "ISteamUtils", "IsOverlayEnabled", NULL },
    { "ISteamUtils", "BOverlayNeedsPresent", NULL },
    { "ISteamApps", "GetCurrentGameLanguage", a_GetCurrentGameLanguage },
    { "ISteamApps", "GetAvailableGameLanguages", a_GetCurrentGameLanguage },
    { "ISteamApps", "BIsDlcInstalled", a_BIsDlcInstalled },
    { "ISteamApps", "BIsSubscribedApp", a_BIsSubscribedApp },
    { "ISteamApps", "BIsSubscribed", a_BIsSubscribed },
    { "ISteamApps", "BIsAppInstalled", a_BIsSubscribedApp },
    { "ISteamRemoteStorage", "FileWrite", rs_FileWrite },
    { "ISteamRemoteStorage", "FileRead", rs_FileRead },
    { "ISteamRemoteStorage", "FileExists", rs_FileExists },
    { "ISteamRemoteStorage", "FilePersisted", rs_FilePersisted },
    { "ISteamRemoteStorage", "GetFileSize", rs_GetFileSize },
    { "ISteamRemoteStorage", "GetFileTimestamp", rs_GetFileTimestamp },
    { "ISteamRemoteStorage", "FileDelete", rs_FileDelete },
    { "ISteamRemoteStorage", "FileForget", ret1 },
    { "ISteamRemoteStorage", "GetFileCount", rs_GetFileCount },
    { "ISteamRemoteStorage", "GetFileNameAndSize", rs_GetFileNameAndSize },
    { "ISteamRemoteStorage", "GetQuota", rs_GetQuota },
    { "ISteamRemoteStorage", "IsCloudEnabledForAccount", ret1 },
    { "ISteamRemoteStorage", "IsCloudEnabledForApp", ret1 },
    { "ISteamRemoteStorage", "SetCloudEnabledForApp", NULL },
    // stats: accept, report success (no achievements offline yet; online bridging comes with callbacks)
    { "ISteamUserStats", "RequestCurrentStats", ret1 },
    { "ISteamUserStats", "StoreStats", ret1 },
    { "ISteamUserStats", "SetAchievement", ret1 },
    { "ISteamUserStats", "ClearAchievement", ret1 },
    { "ISteamUserStats", "SetStat", ret1 },
    { "ISteamUserStats", "UpdateAvgRateStat", ret1 },
};

// RT_F2_STEAM_INTERFACES: ISteamClient's methods (its GetISteam* calls return the interfaces) and the older SDK's
// tables they hand out (the exact_only rows). Off, neither exists, as before: ISteamClient's methods return 0.
static int steam_interfaces_on(void) {
    return (rt_game.features2 & RT_F2_STEAM_INTERFACES) != 0;
}
static int impl_usable(const ImplRow *row) {
    return steam_interfaces_on() || strcmp(row->iface, "ISteamClient") != 0;
}
static int table_usable(const SteamIface *table) {
    return steam_interfaces_on() || !table->exact_only;
}

static void slot_call(CPU *c, uintptr_t context) {
    const SlotCtx *slot_ctx = (const SlotCtx *)context;
    const SteamSlot *slot = &slot_ctx->table->slots[slot_ctx->slot];
    Call call = { c, c->ecx, slot->ret == 'S' ? ARG(0) : 0 };
    Impl fn = NULL;
    int found = 0;
    for (size_t i = 0; i < sizeof impls / sizeof *impls; i++)
        if (!strcmp(impls[i].iface, slot_ctx->table->iface) && !strcmp(impls[i].method, slot->name) &&
            impl_usable(&impls[i])) {
            fn = impls[i].fn;
            found = 1;
            break;
        }
    uint64_t result = 0;
    if (fn)
        result = fn(c, &call);
    else if (!found) {
        static const void *seen[512];
        static int nseen;
        int known = 0;
        for (int i = 0; i < nseen; i++)
            if (seen[i] == slot)
                known = 1;
        if (!known && nseen < 512) {
            seen[nseen++] = slot;
            rt_log("[steam] %s::%s (%s slot %d) -> 0", slot_ctx->table->iface, slot->name, slot_ctx->table->version,
                   slot_ctx->slot);
        }
        if (slot->ret == 'S') {
            memset(G2H(call.sret), 0, 8);
            result = call.sret;
        }
    }
    switch (slot->ret) {
    case 'q':
        c->eax = (uint32_t)result;
        c->edx = (uint32_t)(result >> 32);
        break;
    case 'f':
        FPUSH(c, 0.0);
        break;
    case 'v':
        break;
    default:
        c->eax = (uint32_t)result;
        break;
    }
    c->esp += slot->argbytes;   // thiscall: the callee pops its arguments (call_ind_slow pops the return address)
}

// find the table for a version string; a newer version of a known interface falls back to the newest we have
static const SteamIface *find_iface(const char *version) {
    for (int i = 0; i < NSTEAM_IFACES; i++)
        if (!strcasecmp(steam_ifaces[i].version, version) && table_usable(&steam_ifaces[i]))
            return &steam_ifaces[i];
    // family match: same name without the trailing number ("SteamFriends018" -> "SteamFriends017"); exact_only rows
    // (older SDK versions added for one game) never match this way, so they don't change what other games get
    size_t family_length = strlen(version);
    while (family_length && version[family_length - 1] >= '0' && version[family_length - 1] <= '9')
        family_length--;
    const SteamIface *best = NULL;
    for (int i = 0; i < NSTEAM_IFACES; i++)
        if (!steam_ifaces[i].exact_only && !strncasecmp(steam_ifaces[i].version, version, family_length) &&
            strlen(steam_ifaces[i].version) > family_length)
            best = &steam_ifaces[i];
    if (best)
        rt_log("[steam] no table for %s: using %s's (check the slots the game calls)", version, best->version);
    // ISteamClient's json entry has no version string
    if (!best && !strncasecmp(version, "SteamClient", 11))
        for (int i = 0; i < NSTEAM_IFACES; i++)
            if (!steam_ifaces[i].exact_only && !strcmp(steam_ifaces[i].iface, "ISteamClient"))
                best = &steam_ifaces[i];
    return best;
}

static uint32_t make_iface(const char *version) {
    pthread_mutex_lock(&objects_mutex);
    const SteamIface *table = find_iface(version);
    if (!table) {
        pthread_mutex_unlock(&objects_mutex);
        rt_log("[steam] unknown interface %s -> NULL", version);
        return 0;
    }
    for (int i = 0; i < nobjs; i++)
        if (objs[i].table == table) {
            pthread_mutex_unlock(&objects_mutex);
            return objs[i].guest;
        }
    uint32_t vtable = gcalloc((uint32_t)table->n, 4);
    for (int slot = 0; slot < table->n; slot++) {
        SlotCtx *slot_ctx = malloc(sizeof *slot_ctx);
        slot_ctx->table = table;
        slot_ctx->slot = slot;
        char *name = malloc(96);
        snprintf(name, 96, "%s::%s", table->iface, table->slots[slot].name);
        wr32(vtable + 4u * (uint32_t)slot, rt_host_fn_ctx(slot_call, (uintptr_t)slot_ctx, name));
    }
    uint32_t obj = gcalloc(1, 16);
    wr32(obj, vtable);
    if (nobjs < 64)
        objs[nobjs++] = (Obj){ table, obj };
    pthread_mutex_unlock(&objects_mutex);
    if (rt_verbose)
        rt_log("[steam] interface %s (%s, %d slots) -> 0x%x", version, table->iface, table->n, obj);
    return obj;
}

// ---------------- flat exports (cdecl) ----------------
// SteamInternal_SteamAPI_Init(const char *versions, SteamErrMsg *err) -> ESteamAPIInitResult (0 = OK)
CSHIM(steam_api_SteamInternal_SteamAPI_Init) {
    connect_client();
    if (ARG(1))
        wr8(ARG(1), 0);
    return 0;
}
CSHIM(steam_api_SteamAPI_IsSteamRunning) {
    connect_client();
    return 1;
}
CSHIM(steam_api_SteamAPI_Shutdown) {
    return 0;
}
CSHIM(steam_api_SteamAPI_RunCallbacks) {
    if (client.online)
        client.RunCallbacks();
    run_callbacks(c);
    return 0;
}
CSHIM(steam_api_SteamAPI_GetHSteamUser) {
    return 1;
}
// ContextInit(ContextInitData *data): data = {void (*init)(void *ctx), counter, CSteamAPIContext ctx}; the SDK's
// inline accessors call it on every use: the first time (counter differs) it runs `init`, which fills ctx through
// SteamInternal_FindOrCreateUserInterface. Returns &data->ctx.
#define CONTEXT_INIT_FN 0
#define CONTEXT_INIT_COUNTER 4
#define CONTEXT_INIT_CONTEXT 8
static uint32_t ctx_counter = 1;
CSHIM(steam_api_SteamInternal_ContextInit) {
    uint32_t data = ARG(0);
    if (!data)
        return 0;
    if (rd32(data + CONTEXT_INIT_COUNTER) != ctx_counter) {
        wr32(data + CONTEXT_INIT_COUNTER, ctx_counter);
        uint32_t arg = data + CONTEXT_INIT_CONTEXT;
        guest_call(c, rd32(data + CONTEXT_INIT_FN), 1, &arg);
    }
    return data + CONTEXT_INIT_CONTEXT;
}
CSHIM(steam_api_SteamInternal_FindOrCreateUserInterface) {
    return STR(1) ? make_iface(STR(1)) : 0;
}
CSHIM(steam_api_SteamInternal_CreateInterface) {
    return STR(0) ? make_iface(STR(0)) : 0;
}
// callbacks the game registers (CCallbackBase objects): kept for when the client posts them; offline none fire
CSHIM(steam_api_SteamAPI_RegisterCallback) {
    if (rt_verbose)
        rt_log("[steam] RegisterCallback(0x%x, %u)", ARG(0), ARG(1));
    pthread_mutex_lock(&callbacks_mutex);
    if (ncallbacks < MAX_CALLBACKS) {
        callbacks[ncallbacks].object = ARG(0);
        callbacks[ncallbacks].id = (int)ARG(1);
        ncallbacks++;
    }
    pthread_mutex_unlock(&callbacks_mutex);
    return 0;
}
CSHIM(steam_api_SteamAPI_UnregisterCallback) {
    pthread_mutex_lock(&callbacks_mutex);
    for (int k = 0; k < ncallbacks; k++)
        if (callbacks[k].object == ARG(0)) {
            callbacks[k] = callbacks[--ncallbacks];
            break;
        }
    pthread_mutex_unlock(&callbacks_mutex);
    return 0;
}
CSHIM(steam_api_SteamAPI_RegisterCallResult) {
    return 0;
}
CSHIM(steam_api_SteamAPI_UnregisterCallResult) {
    return 0;
}

// ---------------- older flat API (Blacklight: Retribution's steam_api.dll) ----------------
CSHIM(steam_api_SteamAPI_Init) {   // bool: initialized
    connect_client();
    return 1;
}
CSHIM(steam_api_SteamAPI_RestartAppIfNecessary) {   // already running under Steam
    return 0;
}
CSHIM(steam_api_SteamAPI_GetHSteamPipe) {
    return 1;
}
CSHIM(steam_api_SteamGameServer_Shutdown) {
    return 0;
}
