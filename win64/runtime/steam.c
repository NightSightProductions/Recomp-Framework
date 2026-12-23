// steam_api64.dll. Each interface the game asks for is an object whose vtable slots are native functions,
// laid out as the game's SDK had them (SteamUser018, SteamFriends015, SteamUtils007, SteamApps007, ...).
//
// Online (default when the Steam for Mac client is running; <PREFIX>_STEAM_OFFLINE=1 forces offline): identity
// calls are forwarded through Valve's libsteam_api.dylib flat API: Steam ID, persona name, auth/encrypted
// app tickets (which online services need), language/DLC. Every callback / call-result object the game
// registers gets a native twin (an Itanium-ABI CCallbackBase) registered with the real library; Steam's own
// SteamAPI_RunCallbacks fires the twins, which convert the struct (macOS SDK structs are packed to 4,
// Windows ones to 8) and call the game's handler.
// Offline (no client or no library): SteamAPI_Init still succeeds, the user is "Player", and async calls
// complete with k_EResultNoConnection after a delay. BLoggedOn reports true, or false with
// rt_game.steam_offline_logged_off.
// Slots not implemented log once and return 0.
#include "rt.h"
#include "cocoa.h"
#include "host/process.h"
#include "host/time.h"
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <time.h>

#define NSLOTS 96
// ISteamRemoteStorage: unless rt_game.steam_remote_storage, every method answers 0 (cloud disabled, no files), so
// saves stay on local disk
enum {
    IF_USER,
    IF_FRIENDS,
    IF_UTILS,
    IF_APPS,
    IF_USERSTATS,
    IF_MATCHMAKING,
    IF_NETWORKING,
    IF_CONTROLLER,
    IF_CLIENT,
    IF_REMOTESTORAGE,
    IF_GENERIC,
    NIF
};
static const char *if_names[NIF] = { "ISteamUser",      "ISteamFriends",       "ISteamUtils",      "ISteamApps",
                                     "ISteamUserStats", "ISteamMatchmaking",   "ISteamNetworking", "ISteamController",
                                     "ISteamClient",    "ISteamRemoteStorage", "ISteamGeneric" };
static uint64_t interface_objects[NIF];
#include "game.h"
#define app_id (rt_game.steam_app_id)

typedef void (*slotfn)(CPU *c, int iface, int slot);
static void slot_default(CPU *c, int iface, int slot);
static slotfn slot_handlers[NIF][NSLOTS];

static void slot_default(CPU *c, int iface, int slot) {
    static uint8_t seen[NIF][NSLOTS];
    if (!seen[iface][slot]) {
        seen[iface][slot] = 1;
        rt_log("[steam] %s::slot %d (this=%llx) -> 0\n", if_names[iface], slot, (unsigned long long)A0);
    }
    RET(0);
}
static void dispatch(CPU *c, int iface, int slot) {
    slotfn handler = slot_handlers[iface][slot];
    (handler ? handler : slot_default)(c, iface, slot);
}

// one native function per (interface, slot): see steam_slots.h (tools/gen_steam_slots.py NIF NSLOTS)
#include "steam_slots.h"

static uint64_t make_iface(int iface) {
    if (interface_objects[iface])
        return interface_objects[iface];
    uint64_t *vtable = calloc(NSLOTS, 8);
    for (int slot = 0; slot < NSLOTS; slot++) {
        char *name = malloc(48);
        snprintf(name, 48, "%s#%d", if_names[iface], slot);
        vtable[slot] = rt_host_fn(slot_fns[iface][slot], name);
    }
    uint64_t *obj = calloc(4, 8);
    obj[0] = G(vtable);
    interface_objects[iface] = G(obj);
    return interface_objects[iface];
}

// ---------------- the real Steam client (libsteam_api.dylib) ----------------
static struct {
    int online;
    // host interface pointers
    void *user;
    void *friends;
    void *utils;
    void *apps;
    void *matchmaking;
    void *networking;
    void *stats;
    void *remote_storage;
    int32_t pipe;
    bool (*InitSafe)(void);
    void (*Shutdown)(void);
    int32_t (*GetHSteamPipe)(void);
    bool (*BLoggedOn)(void *);
    uint64_t (*GetSteamID)(void *);
    uint32_t (*GetAuthSessionTicket)(void *, void *, int, uint32_t *, const void *);
    void (*CancelAuthTicket)(void *, uint32_t);
    uint64_t (*RequestEncryptedAppTicket)(void *, void *, int);
    bool (*GetEncryptedAppTicket)(void *, void *, int, uint32_t *);
    int (*GetPlayerSteamLevel)(void *);
    const char *(*GetPersonaName)(void *);
    uint32_t (*GetAppID)(void *);
    const char *(*GetCurrentGameLanguage)(void *);
    bool (*BIsDlcInstalled)(void *, uint32_t);
    bool (*BIsSubscribedApp)(void *, uint32_t);
    const char *(*GetIPCountry)(void *);
    bool (*IsAPICallCompleted)(void *, uint64_t, bool *);
    bool (*GetAPICallResult)(void *, uint64_t, void *, int, int, bool *);
    void (*RunCallbacks)(void);
    void (*RegisterCallback)(void *, int);
    void (*UnregisterCallback)(void *);
    void (*RegisterCallResult)(void *, uint64_t);
    void (*UnregisterCallResult)(void *, uint64_t);
} S;

static void flat_load(void *library);
static void *steam_lib(void) {
    char path[PATH_MAX];
    const char *env = rt_game_env("STEAM_API");
    if (env) {
        void *library = dlopen(env, RTLD_NOW | RTLD_LOCAL);
        if (library)
            return library;
    }
    if (host_executable_path(path, sizeof path)) {   // inside the app bundle: Contents/Frameworks/libsteam_api.dylib
        char *slash = strrchr(path, '/');
        if (slash) {
            snprintf(slash, sizeof path - (size_t)(slash - path), "/../Frameworks/libsteam_api.dylib");
            void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
            if (library)
                return library;
        }
    }
    const char *home = getenv("HOME") ? getenv("HOME") : "";
    const char *known[] = {
        // the Steam client's own copy, which every Mac Steam install has
        "%s/Library/Application Support/Steam/Steam.AppBundle/Steam/Contents/MacOS/Frameworks/Steam "
        "Helper.app/Contents/MacOS/libsteam_api.dylib",
        // copies bundled with Mac Steam games
        "%s/Library/Application "
        "Support/Steam/steamapps/common/Balatro/Balatro.app/Contents/Resources/libsteam_api.dylib",
        "%s/Library/Application Support/Steam/steamapps/common/Half-Life/libsteam_api.dylib",
    };
    for (size_t i = 0; i < sizeof known / sizeof *known; i++) {
        snprintf(path, sizeof path, known[i], home);
        void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        if (library) {
            rt_log("[steam] using %s\n", path);
            return library;
        }
    }
    return NULL;
}
static void *steam_accessor(void *library, const char *iface, int newest, int oldest) {
    char name[96];
    for (int version = newest; version >= oldest; version--) {
        snprintf(name, sizeof name, "SteamAPI_%s_v%03d", iface, version);
        void *accessor = dlsym(library, name);
        if (accessor)
            return accessor;
    }
    return NULL;
}
static int steam_link(void) {
    void *library = steam_lib();
    if (!library) {
        rt_log("[steam] libsteam_api.dylib not found: offline (set <PREFIX>_STEAM_API to its path)\n");
        return 0;
    }
#define SYM(field, name)                                                                                               \
    S.field = dlsym(library, name);                                                                                    \
    if (!S.field) {                                                                                                    \
        rt_log("[steam] %s missing in libsteam_api.dylib: offline\n", name);                                           \
        return 0;                                                                                                      \
    }
    // clang-format off
    SYM(InitSafe, "SteamAPI_InitSafe")
    SYM(Shutdown, "SteamAPI_Shutdown")
    SYM(GetHSteamPipe, "SteamAPI_GetHSteamPipe")
    SYM(RunCallbacks, "SteamAPI_RunCallbacks")
    SYM(RegisterCallback, "SteamAPI_RegisterCallback")
    SYM(UnregisterCallback, "SteamAPI_UnregisterCallback")
    SYM(RegisterCallResult, "SteamAPI_RegisterCallResult")
    SYM(UnregisterCallResult, "SteamAPI_UnregisterCallResult")
    SYM(GetAPICallResult, "SteamAPI_ISteamUtils_GetAPICallResult")
    SYM(BLoggedOn, "SteamAPI_ISteamUser_BLoggedOn")
    SYM(GetSteamID, "SteamAPI_ISteamUser_GetSteamID")
    SYM(GetAuthSessionTicket, "SteamAPI_ISteamUser_GetAuthSessionTicket")
    SYM(CancelAuthTicket, "SteamAPI_ISteamUser_CancelAuthTicket")
    SYM(RequestEncryptedAppTicket, "SteamAPI_ISteamUser_RequestEncryptedAppTicket")
    SYM(GetEncryptedAppTicket, "SteamAPI_ISteamUser_GetEncryptedAppTicket")
    SYM(GetPlayerSteamLevel, "SteamAPI_ISteamUser_GetPlayerSteamLevel")
    SYM(GetPersonaName, "SteamAPI_ISteamFriends_GetPersonaName")
    SYM(GetAppID, "SteamAPI_ISteamUtils_GetAppID")
    SYM(GetIPCountry, "SteamAPI_ISteamUtils_GetIPCountry")
    SYM(IsAPICallCompleted, "SteamAPI_ISteamUtils_IsAPICallCompleted")
    SYM(GetCurrentGameLanguage, "SteamAPI_ISteamApps_GetCurrentGameLanguage")
    SYM(BIsDlcInstalled, "SteamAPI_ISteamApps_BIsDlcInstalled")
    SYM(BIsSubscribedApp, "SteamAPI_ISteamApps_BIsSubscribedApp")
    // clang-format on
#undef SYM
    // interface accessors: the newest version first. Calls go through the flat API, whose functions keep their
    // signatures across these versions.
    void *(*user_accessor)(void) = steam_accessor(library, "SteamUser", 24, 23);
    void *(*friends_accessor)(void) = steam_accessor(library, "SteamFriends", 18, 17);
    void *(*utils_accessor)(void) = steam_accessor(library, "SteamUtils", 11, 10);
    void *(*apps_accessor)(void) = steam_accessor(library, "SteamApps", 9, 8);
    if (!user_accessor || !friends_accessor || !utils_accessor || !apps_accessor) {
        rt_log("[steam] libsteam_api.dylib is from an unsupported SDK version: offline\n");
        return 0;
    }
    char app_id_text[16];
    snprintf(app_id_text, sizeof app_id_text, "%u", app_id);
    setenv("SteamAppId", app_id_text, 1);
    setenv("SteamGameId", app_id_text, 1);
    if (!S.InitSafe()) {
        rt_log("[steam] Steam client not running (or not logged in): offline\n");
        return 0;
    }
    S.user = user_accessor();
    S.friends = friends_accessor();
    S.utils = utils_accessor();
    S.apps = apps_accessor();
    void *(*matchmaking_accessor)(void) = dlsym(library, "SteamAPI_SteamMatchmaking_v009");
    void *(*networking_accessor)(void) = dlsym(library, "SteamAPI_SteamNetworking_v006");
    S.matchmaking = matchmaking_accessor ? matchmaking_accessor() : NULL;
    S.networking = networking_accessor ? networking_accessor() : NULL;
    void *(*stats_accessor)(void) = steam_accessor(library, "SteamUserStats", 13, 12);
    S.stats = stats_accessor ? stats_accessor() : NULL;
    void *(*remote_storage_accessor)(void) = dlsym(library, "SteamAPI_SteamRemoteStorage_v016");
    S.remote_storage = remote_storage_accessor ? remote_storage_accessor() : NULL;
    flat_load(library);
    S.pipe = S.GetHSteamPipe();
    return S.user && S.friends && S.utils && S.apps;
}

// ---------------- offline async results ----------------
typedef struct {
    uint64_t handle;
    int id;
    int size;
    uint8_t data[64];
    int done;
    uint64_t ready_ms;
} CallResult;
// offline Steam takes seconds to fail; answering at once makes the game retry every frame
#define OFFLINE_DELAY_MS 10000
static CallResult results[256];
static int result_count;
static uint64_t next_call = 0x5354454100000001ull;
static pthread_mutex_t steam_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t now_ms(void) {
    return host_uptime_ns() / 1000000;
}
static uint64_t complete_call(int id, const void *data, int size) {
    pthread_mutex_lock(&steam_mutex);
    uint64_t handle = next_call++;
    CallResult *result = &results[result_count++ % 256];
    result->handle = handle;
    result->id = id;
    result->size = size;
    result->done = 0;
    memcpy(result->data, data, (size_t)size);
    result->ready_ms = now_ms() + OFFLINE_DELAY_MS;
    pthread_mutex_unlock(&steam_mutex);
    return handle;
}

// ---------------- interface methods ----------------
void steam_register_pending(void);
static void ret_true(CPU *c, int iface, int slot) {
    RET(1);
}
// ISteamUser018: 1 BLoggedOn, 2 GetSteamID, 13 GetAuthSessionTicket, 16 CancelAuthTicket,
// 20 RequestEncryptedAppTicket, 21 GetEncryptedAppTicket, 23 GetPlayerSteamLevel
static void u_BLoggedOn(CPU *c, int iface, int slot) {
    RET(S.online ? S.BLoggedOn(S.user) : !rt_game.steam_offline_logged_off);
}
// CSteamID is returned through a hidden pointer (rdx) under the MSVC ABI
static void u_GetSteamID(CPU *c, int iface, int slot) {
    wr64(A1, S.online ? S.GetSteamID(S.user) : 0x0110000100000001ull);
    RET(A1);
}
// GetAuthSessionTicket(ticket, cbMax, *pcbTicket) -> HAuthTicket
static void u_GetAuthSessionTicket(CPU *c, int iface, int slot) {
    if (!S.online) {
        if (A3)
            wr32(A3, 0);
        RET(0);
        return;
    }
    uint32_t ticket_size = 0;
    uint32_t ticket = S.GetAuthSessionTicket(S.user, PTR(A1), (int)A2, &ticket_size, NULL);
    if (A3)
        wr32(A3, ticket_size);
    rt_log("[steam] GetAuthSessionTicket -> handle %u, %u bytes\n", ticket, ticket_size);
    RET(ticket);
}
static void u_CancelAuthTicket(CPU *c, int iface, int slot) {
    if (S.online)
        S.CancelAuthTicket(S.user, (uint32_t)A1);
}
// RequestEncryptedAppTicket(data, size) -> SteamAPICall_t; result EncryptedAppTicketResponse_t (id 154)
static void u_RequestEncryptedAppTicket(CPU *c, int iface, int slot) {
    if (S.online) {
        uint64_t call = S.RequestEncryptedAppTicket(S.user, PTR(A1), (int)A2);
        rt_log("[steam] RequestEncryptedAppTicket -> call %llx\n", (unsigned long long)call);
        RET(call);
        return;
    }
    int32_t eresult = 3;   // k_EResultNoConnection
    static int logged;
    if (logged++ < 3)
        rt_log("[steam] RequestEncryptedAppTicket -> offline failure%s\n",
               logged == 3 ? " (further requests not logged)" : "");
    RET(complete_call(154, &eresult, 4));
}
// GetEncryptedAppTicket(ticket, cbMax, *pcbTicket) -> bool
static void u_GetEncryptedAppTicket(CPU *c, int iface, int slot) {
    uint32_t ticket_size = 0;
    bool ok = S.online && S.GetEncryptedAppTicket(S.user, PTR(A1), (int)A2, &ticket_size);
    rt_log("[steam] GetEncryptedAppTicket -> %d, %u bytes\n", ok, ticket_size);
    if (A3)
        wr32(A3, ticket_size);
    RET(ok);
}
static void u_GetPlayerSteamLevel(CPU *c, int iface, int slot) {
    RET(S.online ? (uint32_t)S.GetPlayerSteamLevel(S.user) : 0);
}
// ISteamFriends015: 0 GetPersonaName (the returned string lives in host memory, which the guest can read)
static void f_GetPersonaName(CPU *c, int iface, int slot) {
    static const char player_name[] = "Player";
    RET(S.online ? G(S.GetPersonaName(S.friends)) : G(player_name));
}
// ISteamUtils007: 2 GetConnectedUniverse, 4 GetIPCountry, 9 GetAppID, 11 IsAPICallCompleted, 12
// GetAPICallFailureReason, 13 GetAPICallResult
static void ut_GetConnectedUniverse(CPU *c, int iface, int slot) {   // k_EUniversePublic
    RET(1);
}
static void ut_GetIPCountry(CPU *c, int iface, int slot) {
    static const char country[] = "US";
    RET(S.online ? G(S.GetIPCountry(S.utils)) : G(country));
}
static void ut_GetAppID(CPU *c, int iface, int slot) {
    RET(app_id);
}
// polled call results (IsAPICallCompleted(h, *failed) / GetAPICallResult(h, p, cub, iExpected, *failed))
static CallResult *offline_result(uint64_t handle) {
    for (int k = 0; k < result_count && k < 256; k++)
        if (results[k].handle == handle)
            return &results[k];
    return NULL;
}
static void ut_IsAPICallCompleted(CPU *c, int iface, int slot) {
    if (S.online) {
        bool failed = 0;
        bool done = S.IsAPICallCompleted(S.utils, A1, &failed);
        if (A2)
            wr8(A2, failed);
        RET(done);
        return;
    }
    pthread_mutex_lock(&steam_mutex);
    CallResult *result = offline_result(A1);
    int done = result && now_ms() >= result->ready_ms;
    pthread_mutex_unlock(&steam_mutex);
    if (A2)
        wr8(A2, 0);
    RET(done);
}
static void ut_GetAPICallFailureReason(CPU *c, int iface, int slot) {   // k_ESteamAPICallFailureNone
    RET((uint32_t)-1);
}
static void ut_GetAPICallResult(CPU *c, int iface, int slot) {
    if (S.online) {
        bool failed = 0;
        bool ok = S.GetAPICallResult(S.utils, A1, PTR(A2), (int)A3, (int)AN(4), &failed);
        if (AN(5))
            wr8(AN(5), failed);
        RET(ok);
        return;
    }
    pthread_mutex_lock(&steam_mutex);
    CallResult *result = offline_result(A1);
    int ok = result && now_ms() >= result->ready_ms;
    if (ok) {
        memcpy(PTR(A2), result->data,
               (size_t)((uint32_t)A3 < (uint32_t)result->size ? (uint32_t)A3 : (uint32_t)result->size));
        result->done = 1;
    }
    pthread_mutex_unlock(&steam_mutex);
    if (AN(5))
        wr8(AN(5), 0);
    RET(ok);
}
// ISteamApps007: 0 BIsSubscribed, 4 GetCurrentGameLanguage, 6 BIsSubscribedApp, 7 BIsDlcInstalled
static void a_GetCurrentGameLanguage(CPU *c, int iface, int slot) {
    static const char language[] = "english";
    RET(S.online ? G(S.GetCurrentGameLanguage(S.apps)) : G(language));
}
static void a_BIsSubscribedApp(CPU *c, int iface, int slot) {
    RET(S.online ? S.BIsSubscribedApp(S.apps, (uint32_t)A1) : 1);
}
static void a_BIsDlcInstalled(CPU *c, int iface, int slot) {
    RET(S.online ? S.BIsDlcInstalled(S.apps, (uint32_t)A1) : 1);
}

// ---------------- matchmaking (SteamMatchMaking009), P2P (SteamNetworking005), rich presence ----------------
// Flat API entry points, looked up by name; a missing one leaves the slot answering 0.
// MSVC ABI reminders: `this` is rcx; a returned CSteamID goes through a hidden pointer in rdx (arguments
// then start at r8); CSteamID arguments are passed by value as a uint64.
#define FLAT(ret, name, ...) static ret (*f_##name)(void *, ##__VA_ARGS__);
// clang-format off
#define FLATS \
    FLAT(uint64_t, RequestLobbyList) \
    FLAT(void, AddRequestLobbyListStringFilter, const char *, const char *, int) \
    FLAT(void, AddRequestLobbyListNumericalFilter, const char *, int, int) \
    FLAT(void, AddRequestLobbyListNearValueFilter, const char *, int) \
    FLAT(void, AddRequestLobbyListFilterSlotsAvailable, int) \
    FLAT(void, AddRequestLobbyListDistanceFilter, int) \
    FLAT(void, AddRequestLobbyListResultCountFilter, int) \
    FLAT(void, AddRequestLobbyListCompatibleMembersFilter, uint64_t) \
    FLAT(uint64_t, GetLobbyByIndex, int) \
    FLAT(uint64_t, CreateLobby, int, int) \
    FLAT(uint64_t, JoinLobby, uint64_t) \
    FLAT(void, LeaveLobby, uint64_t) \
    FLAT(bool, InviteUserToLobby, uint64_t, uint64_t) \
    FLAT(int, GetNumLobbyMembers, uint64_t) \
    FLAT(uint64_t, GetLobbyMemberByIndex, uint64_t, int) \
    FLAT(const char *, GetLobbyData, uint64_t, const char *) \
    FLAT(bool, SetLobbyData, uint64_t, const char *, const char *) \
    FLAT(int, GetLobbyDataCount, uint64_t) \
    FLAT(bool, GetLobbyDataByIndex, uint64_t, int, char *, int, char *, int) \
    FLAT(bool, DeleteLobbyData, uint64_t, const char *) \
    FLAT(const char *, GetLobbyMemberData, uint64_t, uint64_t, const char *) \
    FLAT(void, SetLobbyMemberData, uint64_t, const char *, const char *) \
    FLAT(bool, SendLobbyChatMsg, uint64_t, const void *, int) \
    FLAT(int, GetLobbyChatEntry, uint64_t, int, uint64_t *, void *, int, int *) \
    FLAT(bool, RequestLobbyData, uint64_t) \
    FLAT(void, SetLobbyGameServer, uint64_t, uint32_t, uint16_t, uint64_t) \
    FLAT(bool, GetLobbyGameServer, uint64_t, uint32_t *, uint16_t *, uint64_t *) \
    FLAT(bool, SetLobbyMemberLimit, uint64_t, int) \
    FLAT(int, GetLobbyMemberLimit, uint64_t) \
    FLAT(bool, SetLobbyType, uint64_t, int) \
    FLAT(bool, SetLobbyJoinable, uint64_t, bool) \
    FLAT(uint64_t, GetLobbyOwner, uint64_t) \
    FLAT(bool, SetLobbyOwner, uint64_t, uint64_t) \
    FLAT(bool, SetLinkedLobby, uint64_t, uint64_t) \
    FLAT(bool, SendP2PPacket, uint64_t, const void *, uint32_t, int, int) \
    FLAT(bool, IsP2PPacketAvailable, uint32_t *, int) \
    FLAT(bool, ReadP2PPacket, void *, uint32_t, uint32_t *, uint64_t *, int) \
    FLAT(bool, AcceptP2PSessionWithUser, uint64_t) \
    FLAT(bool, CloseP2PSessionWithUser, uint64_t) \
    FLAT(bool, CloseP2PChannelWithUser, uint64_t, int) \
    FLAT(bool, GetP2PSessionState, uint64_t, void *) \
    FLAT(bool, AllowP2PPacketRelay, bool) \
    FLAT(bool, SetRichPresence, const char *, const char *) \
    FLAT(void, ClearRichPresence) \
    FLAT(const char *, GetFriendPersonaName, uint64_t) \
    FLAT(int, GetFriendCount, int) \
    FLAT(uint64_t, GetFriendByIndex, int, int) \
    FLAT(int, GetFriendPersonaState, uint64_t) \
    FLAT(int, GetFriendRelationship, uint64_t) \
    FLAT(bool, ActivateGameOverlayInviteDialog, uint64_t) \
    FLAT(int, GetSmallFriendAvatar, uint64_t) \
    FLAT(int, GetMediumFriendAvatar, uint64_t) \
    FLAT(int, GetLargeFriendAvatar, uint64_t) \
    FLAT(bool, GetImageSize, int, uint32_t *, uint32_t *) \
    FLAT(bool, GetImageRGBA, int, uint8_t *, int) \
    FLAT(const char *, GetFriendRichPresence, uint64_t, const char *) \
    FLAT(bool, IsOverlayEnabled) \
    FLAT(bool, RequestCurrentStats) \
    FLAT(bool, GetStatInt32, const char *, int32_t *) \
    FLAT(bool, GetStatFloat, const char *, float *) \
    FLAT(bool, SetStatInt32, const char *, int32_t) \
    FLAT(bool, SetStatFloat, const char *, float) \
    FLAT(bool, GetAchievement, const char *, bool *) \
    FLAT(bool, SetAchievement, const char *) \
    FLAT(bool, ClearAchievement, const char *) \
    FLAT(bool, GetAchievementAndUnlockTime, const char *, bool *, uint32_t *) \
    FLAT(bool, StoreStats) \
    FLAT(const char *, GetAchievementDisplayAttribute, const char *, const char *) \
    FLAT(bool, IndicateAchievementProgress, const char *, uint32_t, uint32_t) \
    FLAT(uint32_t, GetNumAchievements) \
    FLAT(const char *, GetAchievementName, uint32_t) \
    FLAT(uint64_t, RequestUserStats, uint64_t) \
    FLAT(bool, FileWrite, const char *, const void *, int32_t) \
    FLAT(int32_t, FileRead, const char *, void *, int32_t) \
    FLAT(bool, FileDelete, const char *) \
    FLAT(int32_t, GetFileSize, const char *) \
    FLAT(int64_t, GetFileTimestamp, const char *) \
    FLAT(int32_t, GetFileCount) \
    FLAT(const char *, GetFileNameAndSize, int, int32_t *) \
    FLAT(bool, BeginFileWriteBatch) \
    FLAT(bool, EndFileWriteBatch) \
    FLAT(uint64_t, FileWriteAsync, const char *, const void *, uint32_t) \
    FLAT(uint64_t, FileReadAsync, const char *, uint32_t, uint32_t) \
    FLAT(bool, FileReadAsyncComplete, uint64_t, void *, uint32_t) \
    FLAT(bool, FileForget, const char *) \
    FLAT(uint64_t, FileShare, const char *) \
    FLAT(bool, SetSyncPlatforms, const char *, int) \
    FLAT(uint64_t, FileWriteStreamOpen, const char *) \
    FLAT(bool, FileWriteStreamWriteChunk, uint64_t, const void *, int32_t) \
    FLAT(bool, FileWriteStreamClose, uint64_t) \
    FLAT(bool, FileWriteStreamCancel, uint64_t) \
    FLAT(bool, FileExists, const char *) \
    FLAT(bool, FilePersisted, const char *) \
    FLAT(int, GetSyncPlatforms, const char *) \
    FLAT(bool, GetQuota, uint64_t *, uint64_t *) \
    FLAT(bool, IsCloudEnabledForAccount) \
    FLAT(bool, IsCloudEnabledForApp) \
    FLAT(void, SetCloudEnabledForApp, bool)
// clang-format on
FLATS
#undef FLAT
static void flat_load(void *library) {
    static const char *const interface_names[] = { "ISteamMatchmaking", "ISteamNetworking", "ISteamFriends",
                                                   "ISteamUtils",       "ISteamUserStats",  "ISteamRemoteStorage" };
    char symbol[128];
#define FLAT(ret, name, ...)                                                                                           \
    for (size_t k = 0; k < 6 && !f_##name; k++) {                                                                      \
        snprintf(symbol, sizeof symbol, "SteamAPI_%s_%s", interface_names[k], #name);                                  \
        f_##name = dlsym(library, symbol);                                                                             \
    }
    FLATS
#undef FLAT
}
#define NEED(fn)                                                                                                       \
    if (!S.online || !f_##fn) {                                                                                        \
        RET(0);                                                                                                        \
        return;                                                                                                        \
    }
#define STR(a) ((const char *)PTR(a))
// SteamMatchMaking009
static void mm_RequestLobbyList(CPU *c, int iface, int slot) {
    NEED(RequestLobbyList)
    uint64_t call = f_RequestLobbyList(S.matchmaking);
    rt_log("[steam] RequestLobbyList -> call %llx\n", (unsigned long long)call);
    RET(call);
}
static void mm_StrFilter(CPU *c, int iface, int slot) {
    NEED(AddRequestLobbyListStringFilter)
    f_AddRequestLobbyListStringFilter(S.matchmaking, STR(A1), STR(A2), (int)A3);
}
static void mm_NumFilter(CPU *c, int iface, int slot) {
    NEED(AddRequestLobbyListNumericalFilter)
    f_AddRequestLobbyListNumericalFilter(S.matchmaking, STR(A1), (int)A2, (int)A3);
}
static void mm_NearFilter(CPU *c, int iface, int slot) {
    NEED(AddRequestLobbyListNearValueFilter)
    f_AddRequestLobbyListNearValueFilter(S.matchmaking, STR(A1), (int)A2);
}
static void mm_SlotsFilter(CPU *c, int iface, int slot) {
    NEED(AddRequestLobbyListFilterSlotsAvailable)
    f_AddRequestLobbyListFilterSlotsAvailable(S.matchmaking, (int)A1);
}
static void mm_DistFilter(CPU *c, int iface, int slot) {
    NEED(AddRequestLobbyListDistanceFilter)
    f_AddRequestLobbyListDistanceFilter(S.matchmaking, (int)A1);
}
static void mm_CountFilter(CPU *c, int iface, int slot) {
    NEED(AddRequestLobbyListResultCountFilter)
    f_AddRequestLobbyListResultCountFilter(S.matchmaking, (int)A1);
}
static void mm_CompatFilter(CPU *c, int iface, int slot) {
    NEED(AddRequestLobbyListCompatibleMembersFilter)
    f_AddRequestLobbyListCompatibleMembersFilter(S.matchmaking, A1);
}
static void mm_GetLobbyByIndex(CPU *c, int iface, int slot) {
    uint64_t id = S.online && f_GetLobbyByIndex ? f_GetLobbyByIndex(S.matchmaking, (int)A2) : 0;
    wr64(A1, id);
    RET(A1);
}
static void mm_CreateLobby(CPU *c, int iface, int slot) {
    NEED(CreateLobby)
    uint64_t call = f_CreateLobby(S.matchmaking, (int)A1, (int)A2);
    rt_log("[steam] CreateLobby(type %d, max %d) -> call %llx\n", (int)A1, (int)A2, (unsigned long long)call);
    RET(call);
}
static void mm_JoinLobby(CPU *c, int iface, int slot) {
    NEED(JoinLobby)
    uint64_t call = f_JoinLobby(S.matchmaking, A1);
    rt_log("[steam] JoinLobby(%llu) -> call %llx\n", (unsigned long long)A1, (unsigned long long)call);
    RET(call);
}
static void mm_LeaveLobby(CPU *c, int iface, int slot) {
    NEED(LeaveLobby)
    f_LeaveLobby(S.matchmaking, A1);
}
static void mm_Invite(CPU *c, int iface, int slot) {
    NEED(InviteUserToLobby)
    RET(f_InviteUserToLobby(S.matchmaking, A1, A2));
}
static void mm_NumMembers(CPU *c, int iface, int slot) {
    NEED(GetNumLobbyMembers)
    RET((uint32_t)f_GetNumLobbyMembers(S.matchmaking, A1));
}
static void mm_MemberByIndex(CPU *c, int iface, int slot) {
    uint64_t id = S.online && f_GetLobbyMemberByIndex ? f_GetLobbyMemberByIndex(S.matchmaking, A2, (int)A3) : 0;
    wr64(A1, id);
    RET(A1);
}
static void mm_GetData(CPU *c, int iface, int slot) {
    static const char empty[1];
    RET(S.online && f_GetLobbyData ? G(f_GetLobbyData(S.matchmaking, A1, STR(A2))) : G(empty));
}
static void mm_SetData(CPU *c, int iface, int slot) {
    NEED(SetLobbyData)
    RET(f_SetLobbyData(S.matchmaking, A1, STR(A2), STR(A3)));
}
static void mm_DataCount(CPU *c, int iface, int slot) {
    NEED(GetLobbyDataCount)
    RET((uint32_t)f_GetLobbyDataCount(S.matchmaking, A1));
}
static void mm_DataByIndex(CPU *c, int iface, int slot) {
    NEED(GetLobbyDataByIndex)
    RET(f_GetLobbyDataByIndex(S.matchmaking, A1, (int)A2, PTR(A3), (int)AN(4), PTR(AN(5)), (int)AN(6)));
}
static void mm_DeleteData(CPU *c, int iface, int slot) {
    NEED(DeleteLobbyData)
    RET(f_DeleteLobbyData(S.matchmaking, A1, STR(A2)));
}
static void mm_GetMemberData(CPU *c, int iface, int slot) {
    static const char empty[1];
    RET(S.online && f_GetLobbyMemberData ? G(f_GetLobbyMemberData(S.matchmaking, A1, A2, STR(A3))) : G(empty));
}
static void mm_SetMemberData(CPU *c, int iface, int slot) {
    NEED(SetLobbyMemberData)
    f_SetLobbyMemberData(S.matchmaking, A1, STR(A2), STR(A3));
}
static void mm_SendChat(CPU *c, int iface, int slot) {
    NEED(SendLobbyChatMsg)
    RET(f_SendLobbyChatMsg(S.matchmaking, A1, PTR(A2), (int)A3));
}
// GetLobbyChatEntry(lobby, chatID, CSteamID *user, data, cub, EChatEntryType *type)
static void mm_GetChat(CPU *c, int iface, int slot) {
    NEED(GetLobbyChatEntry)
    uint64_t user = 0;
    int type = 0;
    int size = f_GetLobbyChatEntry(S.matchmaking, A1, (int)A2, &user, PTR(AN(4)), (int)AN(5), &type);
    if (A3)
        wr64(A3, user);
    if (AN(6))
        wr32(AN(6), (uint32_t)type);
    RET((uint32_t)size);
}
static void mm_RequestData(CPU *c, int iface, int slot) {
    NEED(RequestLobbyData)
    RET(f_RequestLobbyData(S.matchmaking, A1));
}
static void mm_SetGameServer(CPU *c, int iface, int slot) {
    NEED(SetLobbyGameServer)
    f_SetLobbyGameServer(S.matchmaking, A1, (uint32_t)A2, (uint16_t)A3, AN(4));
}
static void mm_GetGameServer(CPU *c, int iface, int slot) {
    NEED(GetLobbyGameServer)
    uint32_t ip = 0;
    uint16_t port = 0;
    uint64_t server_id = 0;
    bool ok = f_GetLobbyGameServer(S.matchmaking, A1, &ip, &port, &server_id);
    if (A2)
        wr32(A2, ip);
    if (A3)
        wr16(A3, port);
    if (AN(4))
        wr64(AN(4), server_id);
    RET(ok);
}
static void mm_SetLimit(CPU *c, int iface, int slot) {
    NEED(SetLobbyMemberLimit)
    RET(f_SetLobbyMemberLimit(S.matchmaking, A1, (int)A2));
}
static void mm_GetLimit(CPU *c, int iface, int slot) {
    NEED(GetLobbyMemberLimit)
    RET((uint32_t)f_GetLobbyMemberLimit(S.matchmaking, A1));
}
static void mm_SetType(CPU *c, int iface, int slot) {
    NEED(SetLobbyType)
    RET(f_SetLobbyType(S.matchmaking, A1, (int)A2));
}
static void mm_SetJoinable(CPU *c, int iface, int slot) {
    NEED(SetLobbyJoinable)
    RET(f_SetLobbyJoinable(S.matchmaking, A1, (uint8_t)A2 != 0));
}
static void mm_GetOwner(CPU *c, int iface, int slot) {
    uint64_t id = S.online && f_GetLobbyOwner ? f_GetLobbyOwner(S.matchmaking, A2) : 0;
    wr64(A1, id);
    RET(A1);
}
static void mm_SetOwner(CPU *c, int iface, int slot) {
    NEED(SetLobbyOwner)
    RET(f_SetLobbyOwner(S.matchmaking, A1, A2));
}
static void mm_SetLinked(CPU *c, int iface, int slot) {
    NEED(SetLinkedLobby)
    RET(f_SetLinkedLobby(S.matchmaking, A1, A2));
}
// SteamNetworking005 (P2P)
static void n_Send(CPU *c, int iface, int slot) {
    NEED(SendP2PPacket)
    RET(f_SendP2PPacket(S.networking, A1, PTR(A2), (uint32_t)A3, (int)AN(4), (int)AN(5)));
}
static void n_Available(CPU *c, int iface, int slot) {
    NEED(IsP2PPacketAvailable)
    uint32_t size = 0;
    bool ok = f_IsP2PPacketAvailable(S.networking, &size, (int)A2);
    if (A1)
        wr32(A1, size);
    RET(ok);
}
static void n_Read(CPU *c, int iface, int slot) {
    NEED(ReadP2PPacket)
    uint32_t size = 0;
    uint64_t from = 0;
    bool ok = f_ReadP2PPacket(S.networking, PTR(A1), (uint32_t)A2, &size, &from, (int)AN(5));
    if (A3)
        wr32(A3, size);
    if (AN(4))
        wr64(AN(4), from);
    RET(ok);
}
static void n_Accept(CPU *c, int iface, int slot) {
    NEED(AcceptP2PSessionWithUser)
    RET(f_AcceptP2PSessionWithUser(S.networking, A1));
}
static void n_Close(CPU *c, int iface, int slot) {
    NEED(CloseP2PSessionWithUser)
    RET(f_CloseP2PSessionWithUser(S.networking, A1));
}
static void n_CloseChan(CPU *c, int iface, int slot) {
    NEED(CloseP2PChannelWithUser)
    RET(f_CloseP2PChannelWithUser(S.networking, A1, (int)A2));
}
static void n_State(CPU *c, int iface, int slot) {   // P2PSessionState_t: same layout
    NEED(GetP2PSessionState)
    RET(f_GetP2PSessionState(S.networking, A1, PTR(A2)));
}
static void n_Relay(CPU *c, int iface, int slot) {
    NEED(AllowP2PPacketRelay)
    RET(f_AllowP2PPacketRelay(S.networking, (uint8_t)A1 != 0));
}
// SteamFriends015
static void f_SetRP(CPU *c, int iface, int slot) {
    NEED(SetRichPresence)
    RET(f_SetRichPresence(S.friends, STR(A1), STR(A2)));
}
static void f_ClearRP(CPU *c, int iface, int slot) {
    NEED(ClearRichPresence)
    f_ClearRichPresence(S.friends);
}
static void f_GetRP(CPU *c, int iface, int slot) {
    static const char empty[1];
    RET(S.online && f_GetFriendRichPresence ? G(f_GetFriendRichPresence(S.friends, A1, STR(A2))) : G(empty));
}
static void f_FriendName(CPU *c, int iface, int slot) {
    static const char unknown[] = "[unknown]";
    RET(S.online && f_GetFriendPersonaName ? G(f_GetFriendPersonaName(S.friends, A1)) : G(unknown));
}
static void f_FriendCount(CPU *c, int iface, int slot) {
    NEED(GetFriendCount)
    RET((uint32_t)f_GetFriendCount(S.friends, (int)A1));
}
static void f_FriendByIndex(CPU *c, int iface, int slot) {
    uint64_t id = S.online && f_GetFriendByIndex ? f_GetFriendByIndex(S.friends, (int)A2, (int)A3) : 0;
    wr64(A1, id);
    RET(A1);
}
static void f_FriendRel(CPU *c, int iface, int slot) {
    NEED(GetFriendRelationship)
    RET((uint32_t)f_GetFriendRelationship(S.friends, A1));
}
static void f_FriendState(CPU *c, int iface, int slot) {
    NEED(GetFriendPersonaState)
    RET((uint32_t)f_GetFriendPersonaState(S.friends, A1));
}
// ActivateGameOverlayInviteDialog(lobby): the Steam overlay's invite dialog when the overlay is up (when Steam
// launched the game); otherwise a native picker lists the online friends and the invites go out with
// ISteamMatchmaking::InviteUserToLobby (the friend gets them in Steam chat;
// accepting starts or joins the game through GameLobbyJoinRequested_t).
#include "host/dialog.h"
typedef struct {
    uint64_t lobby;
    int count;
    uint64_t ids[];
} InvitePick;
static void invite_done(const int *picked, int picked_count, void *context) {
    InvitePick *pick = context;
    for (int k = 0; k < picked_count; k++) {
        uint64_t id = pick->ids[picked[k]];
        bool ok = f_InviteUserToLobby && f_InviteUserToLobby(S.matchmaking, pick->lobby, id);
        rt_log("[steam] invite %s to lobby %llx -> %s\n",
               f_GetFriendPersonaName ? f_GetFriendPersonaName(S.friends, id) : "?", (unsigned long long)pick->lobby,
               ok ? "sent" : "failed");
    }
    free(pick);
}
// The picker: a checkbox per online friend, "name  —  what they're doing". Shown without waiting; invite_done gets
// the answer later on the main thread.
static void show_invite_picker(int count, const char *const *names, const char *const *details, InvitePick *pick) {
    if (!count) {
        HostAlert none = { .title = "Invite Friends",
                           .text = "None of your Steam friends are online right now.",
                           .buttons = (const char *const[]){ "OK" },
                           .button_count = 1,
                           .bring_to_front = 1,
                           .above_fullscreen = 1 };
        host_choose_items(&none, 0, NULL, invite_done, pick);
        return;
    }
    char **labels = calloc((size_t)count, sizeof *labels);
    for (int k = 0; k < count; k++) {
        const char *name = names[k] ? names[k] : "?";
        const char *detail = details[k] ? details[k] : "";
        size_t size = strlen(name) + strlen(detail) + 16;
        labels[k] = malloc(size);
        if (*detail)
            snprintf(labels[k], size, "%s  \u2014  %s", name, detail);
        else
            snprintf(labels[k], size, "%s", name);
    }
    static const char *const buttons[] = { "Invite", "Cancel" };
    HostAlert picker = { .title = "Invite Friends",
                         .text = "Choose who to invite to your lobby. They get the invite in Steam.",
                         .buttons = buttons,
                         .button_count = 2,
                         .bring_to_front = 1,
                         .above_fullscreen = 1 };
    host_choose_items(&picker, count, (const char *const *)labels, invite_done, pick);   // copies the strings
    for (int k = 0; k < count; k++)
        free(labels[k]);
    free(labels);
}
static void f_InviteDialog(CPU *c, int iface, int slot) {
    if (S.online && f_IsOverlayEnabled && f_IsOverlayEnabled(S.utils) &&
        f_ActivateGameOverlayInviteDialog) {   // the real overlay
        rt_log("[steam] overlay invite dialog for lobby %llx\n", (unsigned long long)A1);
        f_ActivateGameOverlayInviteDialog(S.friends, A1);
        return;
    }
    if (!S.online || !f_GetFriendCount || !f_GetFriendByIndex || !f_GetFriendPersonaName || !f_GetFriendPersonaState)
        return;
    enum { FRIEND_IMMEDIATE = 4 };
    static const char *const states[] = { "Offline",          "Online",          "Busy",     "Away", "Snooze",
                                          "Looking to trade", "Looking to play", "Invisible" };
    int total = f_GetFriendCount(S.friends, FRIEND_IMMEDIATE);
    int online = 0;
    InvitePick *pick = malloc(sizeof *pick + sizeof(uint64_t) * (size_t)(total > 0 ? total : 1));
    const char **names = calloc((size_t)(total > 0 ? total : 1), sizeof *names);
    const char **details = calloc((size_t)(total > 0 ? total : 1), sizeof *details);
    pick->lobby = A1;
    for (int k = 0; k < total; k++) {   // online friends, in Steam's order
        uint64_t id = f_GetFriendByIndex(S.friends, k, FRIEND_IMMEDIATE);
        int state = f_GetFriendPersonaState(S.friends, id);
        if (state <= 0 || state >= 7)
            continue;
        const char *game = f_GetFriendRichPresence ? f_GetFriendRichPresence(S.friends, id, "status") : NULL;
        pick->ids[online] = id;
        names[online] = f_GetFriendPersonaName(S.friends, id);
        details[online] = game && *game ? game : states[state];
        online++;
    }
    pick->count = online;
    rt_log("[steam] invite dialog for lobby %llx: %d of %d friends online\n", (unsigned long long)A1, online, total);
    show_invite_picker(online, names, details, pick);
    free(names);
    free(details);
}
// ISteamUtils010 34 IsSteamRunningOnSteamDeck (the slot from the SDK's flat API, steam_api64.dll): a Mac is not one
static void ut_IsSteamRunningOnSteamDeck(CPU *c, int iface, int slot) {
    RET(0);
}
// ISteamUtils007 17 IsOverlayEnabled: the game only offers "Invite friend" when the overlay is on; the invite dialog
// above stands in for it
static void ut_IsOverlayEnabled(CPU *c, int iface, int slot) {
    static int logged;
    int real = S.online && f_IsOverlayEnabled && f_IsOverlayEnabled(S.utils);
    if (real != logged) {
        logged = real;
        rt_log("[steam] Steam overlay %s\n", real ? "active" : "not active (invites use the native picker)");
    }
    RET(S.online ? 1 : 0);
}
static void f_SmallAvatar(CPU *c, int iface, int slot) {
    NEED(GetSmallFriendAvatar)
    RET((uint32_t)f_GetSmallFriendAvatar(S.friends, A1));
}
static void f_MediumAvatar(CPU *c, int iface, int slot) {
    NEED(GetMediumFriendAvatar)
    RET((uint32_t)f_GetMediumFriendAvatar(S.friends, A1));
}
static void f_LargeAvatar(CPU *c, int iface, int slot) {
    NEED(GetLargeFriendAvatar)
    RET((uint32_t)f_GetLargeFriendAvatar(S.friends, A1));
}
// SteamUserStats011: 0 RequestCurrentStats, 1/2 GetStat(name, int32* | float*), 3/4 SetStat(name, int32 | float),
// 6 GetAchievement, 7 SetAchievement, 8 ClearAchievement, 9 GetAchievementAndUnlockTime, 10 StoreStats.
// The overloads' slot order depends on MSVC, so both slots of a pair ask Steam which type the stat has.
static int stats_received_pending;   // a UserStatsReceived_t to post ourselves (SDK 1.61+, see us_Request)
static void us_Request(CPU *c, int iface, int slot) {
    // SDK 1.61 dropped RequestCurrentStats: the client syncs stats itself and still posts UserStatsReceived
    if (S.online && S.stats && !f_RequestCurrentStats) {   // answered in RunCallbacks (stats_received_pending)
        stats_received_pending = 1;
        rt_log("[steam] RequestCurrentStats: automatic in this SDK\n");
        RET(1);
        return;
    }
    NEED(RequestCurrentStats)
    bool ok = f_RequestCurrentStats(S.stats);
    rt_log("[steam] RequestCurrentStats -> %d\n", ok);
    RET(ok);
}
static void us_GetStat(CPU *c, int iface, int slot) {
    NEED(GetStatInt32)
    int32_t value;
    float float_value;
    if (f_GetStatInt32(S.stats, STR(A1), &value)) {
        wr32(A2, (uint32_t)value);
        RET(1);
        return;
    }
    if (f_GetStatFloat && f_GetStatFloat(S.stats, STR(A1), &float_value)) {
        memcpy(&value, &float_value, 4);
        wr32(A2, (uint32_t)value);
        RET(1);
        return;
    }
    RET(0);
}
static void us_SetStat(CPU *c, int iface, int slot) {
    NEED(SetStatInt32)
    int32_t current;
    if (f_GetStatInt32(S.stats, STR(A1), &current)) {
        RET(f_SetStatInt32(S.stats, STR(A1), (int32_t)A2));
        return;
    }
    float float_value;
    memcpy(&float_value, &c->xmm[2].u[0], 4);   // float argument 3 arrives in xmm2
    RET(f_SetStatFloat && f_SetStatFloat(S.stats, STR(A1), float_value));
}
static void us_GetAch(CPU *c, int iface, int slot) {
    NEED(GetAchievement)
    bool achieved = 0;
    bool ok = f_GetAchievement(S.stats, STR(A1), &achieved);
    if (A2)
        wr8(A2, achieved);
    RET(ok);
}
static void us_SetAch(CPU *c, int iface, int slot) {
    NEED(SetAchievement)
    rt_log("[steam] SetAchievement(%s)\n", STR(A1));
    RET(f_SetAchievement(S.stats, STR(A1)));
}
static void us_ClearAch(CPU *c, int iface, int slot) {
    NEED(ClearAchievement)
    RET(f_ClearAchievement(S.stats, STR(A1)));
}
static void us_GetAchTime(CPU *c, int iface, int slot) {
    NEED(GetAchievementAndUnlockTime)
    bool achieved = 0;
    uint32_t unlock_time = 0;
    bool ok = f_GetAchievementAndUnlockTime(S.stats, STR(A1), &achieved, &unlock_time);
    if (A2)
        wr8(A2, achieved);
    if (A3)
        wr32(A3, unlock_time);
    RET(ok);
}
static void us_Store(CPU *c, int iface, int slot) {
    NEED(StoreStats)
    RET(f_StoreStats(S.stats));
}
// 12 GetAchievementDisplayAttribute(name, key), 13 IndicateAchievementProgress(name, cur, max),
// 14 GetNumAchievements(), 15 GetAchievementName(index)
static void us_DispAttr(CPU *c, int iface, int slot) {
    static const char empty[1];
    RET(S.online && f_GetAchievementDisplayAttribute ? G(f_GetAchievementDisplayAttribute(S.stats, STR(A1), STR(A2)))
                                                     : G(empty));
}
static void us_Progress(CPU *c, int iface, int slot) {
    NEED(IndicateAchievementProgress)
    RET(f_IndicateAchievementProgress(S.stats, STR(A1), (uint32_t)A2, (uint32_t)A3));
}
static void us_NumAch(CPU *c, int iface, int slot) {
    NEED(GetNumAchievements)
    RET(f_GetNumAchievements(S.stats));
}
static void us_AchName(CPU *c, int iface, int slot) {
    static const char empty[1];
    RET(S.online && f_GetAchievementName ? G(f_GetAchievementName(S.stats, (uint32_t)A1)) : G(empty));
}
// RequestUserStats(steam_id) -> SteamAPICall_t; result UserStatsReceived_t (id 1101)
static void us_RequestUserStats(CPU *c, int iface, int slot) {
    NEED(RequestUserStats)
    RET(f_RequestUserStats(S.stats, A1));
}
// STEAMUSERSTATS_INTERFACE_VERSION013 (SDK 1.61) has no RequestCurrentStats, so every method after it is one slot
// earlier than in the versions before. With the old slots a game's SetAchievement(name) ran GetAchievement, which
// wrote its result through whatever the unused third argument register held.
static void user_stats_v013_slots(void) {
    slot_handlers[IF_USERSTATS][0] = us_GetStat;
    slot_handlers[IF_USERSTATS][1] = us_GetStat;
    slot_handlers[IF_USERSTATS][2] = us_SetStat;
    slot_handlers[IF_USERSTATS][3] = us_SetStat;
    slot_handlers[IF_USERSTATS][4] = NULL;   // UpdateAvgRateStat
    slot_handlers[IF_USERSTATS][5] = us_GetAch;
    slot_handlers[IF_USERSTATS][6] = us_SetAch;
    slot_handlers[IF_USERSTATS][7] = us_ClearAch;
    slot_handlers[IF_USERSTATS][8] = us_GetAchTime;
    slot_handlers[IF_USERSTATS][9] = us_Store;
    slot_handlers[IF_USERSTATS][10] = NULL;   // GetAchievementIcon
    slot_handlers[IF_USERSTATS][11] = us_DispAttr;
    slot_handlers[IF_USERSTATS][12] = us_Progress;
    slot_handlers[IF_USERSTATS][13] = us_NumAch;
    slot_handlers[IF_USERSTATS][14] = us_AchName;
    slot_handlers[IF_USERSTATS][15] = us_RequestUserStats;
}
// SteamUtils007: 5 GetImageSize(image, *w, *h), 6 GetImageRGBA(image, dest, size)
static void ut_ImageSize(CPU *c, int iface, int slot) {
    NEED(GetImageSize)
    uint32_t width = 0;
    uint32_t height = 0;
    bool ok = f_GetImageSize(S.utils, (int)A1, &width, &height);
    if (A2)
        wr32(A2, width);
    if (A3)
        wr32(A3, height);
    RET(ok);
}
static void ut_ImageRGBA(CPU *c, int iface, int slot) {
    NEED(GetImageRGBA)
    RET(f_GetImageRGBA(S.utils, (int)A1, PTR(A2), (int)A3));
}

// ---------------- ISteamRemoteStorage (rt_game.steam_remote_storage) ----------------
// STEAMREMOTESTORAGE_INTERFACE_VERSION012..014 slots 0-23 (the file and cloud-switch methods; UGC and the rest keep
// answering 0). Offline, NEED answers 0 for each: no cloud, no files.
// A game can have a say over every call (rt_steam_storage_name in game.h, for a test mode that keeps a port away
// from the player's saves): it gets the file name and what the call does with it, and answers with the name to use
// or refuses the call. The rt_steam_storage_* functions below are for such a hook.
__attribute__((weak)) const char *rt_steam_storage_name(int op, const char *name, char *buf, size_t n) {
    (void)op;
    (void)buf;
    (void)n;
    return name;
}
// RS_NAME: for a call that names a file (its first argument). Declares `name`, the name the hook says to use, or
// answers `ret` when the hook refuses the call.
#define RS_NAME(op, ret)                                                                                               \
    char name_buf_[512];                                                                                               \
    const char *name = rt_steam_storage_name(op, A1 ? STR(A1) : "", name_buf_, sizeof name_buf_);                      \
    if (!name) {                                                                                                       \
        RET(ret);                                                                                                      \
        return;                                                                                                        \
    }
// RS_ASK: for a call without a file name. Answers `ret` when the hook refuses the call.
#define RS_ASK(op, ret)                                                                                                \
    {                                                                                                                  \
        char name_buf_[8];                                                                                             \
        if (!rt_steam_storage_name(op, "", name_buf_, sizeof name_buf_)) {                                             \
            RET(ret);                                                                                                  \
            return;                                                                                                    \
        }                                                                                                              \
    }
int rt_steam_storage_count(void) {
    return S.remote_storage && f_GetFileCount ? f_GetFileCount(S.remote_storage) : -1;
}
const char *rt_steam_storage_file(int i, int32_t *size) {
    return S.remote_storage && f_GetFileNameAndSize ? f_GetFileNameAndSize(S.remote_storage, i, size) : NULL;
}
int rt_steam_storage_exists(const char *name) {
    return S.remote_storage && f_FileExists ? f_FileExists(S.remote_storage, name) : 0;
}
int rt_steam_storage_delete(const char *name) {
    return S.remote_storage && f_FileDelete ? f_FileDelete(S.remote_storage, name) : 0;
}

static void rs_FileWrite(CPU *c, int iface, int slot) {
    RS_NAME(RT_RS_WRITE, 0)
    NEED(FileWrite)
    RET(f_FileWrite(S.remote_storage, name, PTR(A2), (int32_t)A3));
}
static void rs_FileRead(CPU *c, int iface, int slot) {
    RS_NAME(RT_RS_READ, 0)
    NEED(FileRead)
    RET((uint32_t)f_FileRead(S.remote_storage, name, PTR(A2), (int32_t)A3));
}
static void rs_FileWriteAsync(CPU *c, int iface, int slot) {
    RS_NAME(RT_RS_WRITE, 0)
    NEED(FileWriteAsync)
    RET(f_FileWriteAsync(S.remote_storage, name, PTR(A2), (uint32_t)A3));
}
static void rs_FileReadAsync(CPU *c, int iface, int slot) {
    RS_NAME(RT_RS_READ, 0)
    NEED(FileReadAsync)
    RET(f_FileReadAsync(S.remote_storage, name, (uint32_t)A2, (uint32_t)A3));
}
static void rs_FileReadAsyncComplete(CPU *c, int iface, int slot) {
    NEED(FileReadAsyncComplete)
    RET(f_FileReadAsyncComplete(S.remote_storage, A1, PTR(A2), (uint32_t)A3));
}
static void rs_FileForget(CPU *c, int iface, int slot) {
    RS_NAME(RT_RS_DELETE, 0)
    NEED(FileForget)
    RET(f_FileForget(S.remote_storage, name));
}
static void rs_FileDelete(CPU *c, int iface, int slot) {
    RS_NAME(RT_RS_DELETE, 0)
    NEED(FileDelete)
    RET(f_FileDelete(S.remote_storage, name));
}
static void rs_FileShare(CPU *c, int iface, int slot) {
    RS_NAME(RT_RS_SHARE, 0)
    NEED(FileShare)
    RET(f_FileShare(S.remote_storage, name));
}
static void rs_SetSyncPlatforms(CPU *c, int iface, int slot) {
    RS_NAME(RT_RS_SETTING, 0)
    NEED(SetSyncPlatforms)
    RET(f_SetSyncPlatforms(S.remote_storage, name, (int)A2));
}
static void rs_StreamOpen(CPU *c, int iface, int slot) {
    RS_NAME(RT_RS_STREAM, ~0ull)
    NEED(FileWriteStreamOpen)
    RET(f_FileWriteStreamOpen(S.remote_storage, name));
}
static void rs_StreamChunk(CPU *c, int iface, int slot) {
    RS_ASK(RT_RS_STREAM, 0)
    NEED(FileWriteStreamWriteChunk)
    RET(f_FileWriteStreamWriteChunk(S.remote_storage, A1, PTR(A2), (int32_t)A3));
}
static void rs_StreamClose(CPU *c, int iface, int slot) {
    RS_ASK(RT_RS_STREAM, 0)
    NEED(FileWriteStreamClose)
    RET(f_FileWriteStreamClose(S.remote_storage, A1));
}
static void rs_StreamCancel(CPU *c, int iface, int slot) {
    RS_ASK(RT_RS_STREAM, 0)
    NEED(FileWriteStreamCancel)
    RET(f_FileWriteStreamCancel(S.remote_storage, A1));
}
static void rs_FileExists(CPU *c, int iface, int slot) {
    RS_NAME(RT_RS_READ, 0)
    NEED(FileExists)
    RET(f_FileExists(S.remote_storage, name));
}
static void rs_FilePersisted(CPU *c, int iface, int slot) {
    NEED(FilePersisted)
    RET(f_FilePersisted(S.remote_storage, STR(A1)));
}
static void rs_GetFileSize(CPU *c, int iface, int slot) {
    RS_NAME(RT_RS_READ, 0)
    NEED(GetFileSize)
    RET((uint32_t)f_GetFileSize(S.remote_storage, name));
}
static void rs_GetFileTimestamp(CPU *c, int iface, int slot) {
    RS_NAME(RT_RS_READ, 0)
    NEED(GetFileTimestamp)
    RET((uint64_t)f_GetFileTimestamp(S.remote_storage, name));
}
static void rs_GetSyncPlatforms(CPU *c, int iface, int slot) {
    NEED(GetSyncPlatforms)
    RET((uint32_t)f_GetSyncPlatforms(S.remote_storage, STR(A1)));
}
static void rs_GetFileCount(CPU *c, int iface, int slot) {
    RS_ASK(RT_RS_LIST, 0)
    NEED(GetFileCount)
    RET((uint32_t)f_GetFileCount(S.remote_storage));
}
static void rs_GetFileNameAndSize(CPU *c, int iface, int slot) {
    NEED(GetFileNameAndSize)
    // the name lives in the Steam client's memory, which the guest can read (identity-mapped host pointers)
    RET((uint64_t)(uintptr_t)f_GetFileNameAndSize(S.remote_storage, (int)A1, PTR(A2)));
}
static void rs_GetQuota(CPU *c, int iface, int slot) {
    NEED(GetQuota)
    RET(f_GetQuota(S.remote_storage, PTR(A1), PTR(A2)));
}
static void rs_CloudForAccount(CPU *c, int iface, int slot) {
    NEED(IsCloudEnabledForAccount)
    RET(f_IsCloudEnabledForAccount(S.remote_storage));
}
static void rs_CloudForApp(CPU *c, int iface, int slot) {
    NEED(IsCloudEnabledForApp)
    RET(f_IsCloudEnabledForApp(S.remote_storage));
}
static void rs_SetCloudForApp(CPU *c, int iface, int slot) {
    char name_buf[8];
    if (!rt_steam_storage_name(RT_RS_SETTING, "", name_buf, sizeof name_buf))
        return;
    NEED(SetCloudEnabledForApp)
    f_SetCloudEnabledForApp(S.remote_storage, (bool)(A1 & 0xff));
}
static void remote_storage_slots(void) {
    if (!rt_game.steam_remote_storage)
        return;
    static const slotfn methods[] = {
        rs_FileWrite,   rs_FileRead,         rs_FileWriteAsync,   rs_FileReadAsync,    rs_FileReadAsyncComplete,
        rs_FileForget,  rs_FileDelete,       rs_FileShare,        rs_SetSyncPlatforms, rs_StreamOpen,
        rs_StreamChunk, rs_StreamClose,      rs_StreamCancel,     rs_FileExists,       rs_FilePersisted,
        rs_GetFileSize, rs_GetFileTimestamp, rs_GetSyncPlatforms, rs_GetFileCount,     rs_GetFileNameAndSize,
        rs_GetQuota,    rs_CloudForAccount,  rs_CloudForApp,      rs_SetCloudForApp
    };
    for (size_t k = 0; k < sizeof methods / sizeof *methods; k++)
        slot_handlers[IF_REMOTESTORAGE][k] = methods[k];
}

__attribute__((constructor)) static void steam_slots(void) {
    remote_storage_slots();
    slot_handlers[IF_USER][1] = u_BLoggedOn;
    slot_handlers[IF_USER][2] = u_GetSteamID;
    slot_handlers[IF_USER][13] = u_GetAuthSessionTicket;
    slot_handlers[IF_USER][16] = u_CancelAuthTicket;
    slot_handlers[IF_USER][20] = u_RequestEncryptedAppTicket;
    slot_handlers[IF_USER][21] = u_GetEncryptedAppTicket;
    slot_handlers[IF_USER][23] = u_GetPlayerSteamLevel;
    slot_handlers[IF_FRIENDS][0] = f_GetPersonaName;
    slot_handlers[IF_UTILS][2] = ut_GetConnectedUniverse;
    slot_handlers[IF_UTILS][4] = ut_GetIPCountry;
    slot_handlers[IF_UTILS][9] = ut_GetAppID;
    slot_handlers[IF_UTILS][11] = ut_IsAPICallCompleted;
    slot_handlers[IF_UTILS][12] = ut_GetAPICallFailureReason;
    slot_handlers[IF_UTILS][13] = ut_GetAPICallResult;
    slot_handlers[IF_APPS][0] = ret_true;
    slot_handlers[IF_APPS][4] = a_GetCurrentGameLanguage;
    slot_handlers[IF_APPS][6] = a_BIsSubscribedApp;
    slot_handlers[IF_APPS][7] = a_BIsDlcInstalled;
    static const slotfn matchmaking_methods[] = { [4] = mm_RequestLobbyList,
                                                  mm_StrFilter,
                                                  mm_NumFilter,
                                                  mm_NearFilter,
                                                  mm_SlotsFilter,
                                                  mm_DistFilter,
                                                  mm_CountFilter,
                                                  mm_CompatFilter,
                                                  mm_GetLobbyByIndex,
                                                  mm_CreateLobby,
                                                  mm_JoinLobby,
                                                  mm_LeaveLobby,
                                                  mm_Invite,
                                                  mm_NumMembers,
                                                  mm_MemberByIndex,
                                                  mm_GetData,
                                                  mm_SetData,
                                                  mm_DataCount,
                                                  mm_DataByIndex,
                                                  mm_DeleteData,
                                                  mm_GetMemberData,
                                                  mm_SetMemberData,
                                                  mm_SendChat,
                                                  mm_GetChat,
                                                  mm_RequestData,
                                                  mm_SetGameServer,
                                                  mm_GetGameServer,
                                                  mm_SetLimit,
                                                  mm_GetLimit,
                                                  mm_SetType,
                                                  mm_SetJoinable,
                                                  mm_GetOwner,
                                                  mm_SetOwner,
                                                  mm_SetLinked };
    for (size_t k = 0; k < sizeof matchmaking_methods / sizeof *matchmaking_methods; k++)
        if (matchmaking_methods[k])
            slot_handlers[IF_MATCHMAKING][k] = matchmaking_methods[k];
    static const slotfn networking_methods[] = { n_Send,  n_Available, n_Read,  n_Accept,
                                                 n_Close, n_CloseChan, n_State, n_Relay };
    for (size_t k = 0; k < sizeof networking_methods / sizeof *networking_methods; k++)
        slot_handlers[IF_NETWORKING][k] = networking_methods[k];
    slot_handlers[IF_FRIENDS][3] = f_FriendCount;
    slot_handlers[IF_FRIENDS][4] = f_FriendByIndex;
    slot_handlers[IF_FRIENDS][5] = f_FriendRel;
    slot_handlers[IF_FRIENDS][6] = f_FriendState;
    slot_handlers[IF_FRIENDS][7] = f_FriendName;
    slot_handlers[IF_FRIENDS][33] = f_InviteDialog;
    slot_handlers[IF_FRIENDS][34] = f_SmallAvatar;
    slot_handlers[IF_FRIENDS][35] = f_MediumAvatar;
    slot_handlers[IF_FRIENDS][36] = f_LargeAvatar;
    slot_handlers[IF_FRIENDS][43] = f_SetRP;
    slot_handlers[IF_FRIENDS][44] = f_ClearRP;
    slot_handlers[IF_FRIENDS][45] = f_GetRP;
    slot_handlers[IF_UTILS][5] = ut_ImageSize;
    slot_handlers[IF_UTILS][6] = ut_ImageRGBA;
    slot_handlers[IF_UTILS][17] = ut_IsOverlayEnabled;
    slot_handlers[IF_UTILS][34] = ut_IsSteamRunningOnSteamDeck;
    slot_handlers[IF_USERSTATS][0] = us_Request;
    slot_handlers[IF_USERSTATS][1] = us_GetStat;
    slot_handlers[IF_USERSTATS][2] = us_GetStat;
    slot_handlers[IF_USERSTATS][3] = us_SetStat;
    slot_handlers[IF_USERSTATS][4] = us_SetStat;
    slot_handlers[IF_USERSTATS][6] = us_GetAch;
    slot_handlers[IF_USERSTATS][7] = us_SetAch;
    slot_handlers[IF_USERSTATS][8] = us_ClearAch;
    slot_handlers[IF_USERSTATS][9] = us_GetAchTime;
    slot_handlers[IF_USERSTATS][10] = us_Store;
    slot_handlers[IF_USERSTATS][12] = us_DispAttr;
    slot_handlers[IF_USERSTATS][13] = us_Progress;
    slot_handlers[IF_USERSTATS][14] = us_NumAch;
    slot_handlers[IF_USERSTATS][15] = us_AchName;
}

// ---------------- Steam Cloud for the Mac port ----------------
// Windows games often sync saves with Steam Auto-Cloud, which Valve configures for the Windows paths only, so
// Mac Steam never syncs them. The save folder (rt_game.cloud_save_dir) is synced here through the Steam
// client's cloud API instead, as "<cloud_prefix><path>" in the game's cloud space: newer cloud copies are
// downloaded when the game starts, changed files are uploaded every 15 s and when it quits, and files deleted
// locally (a deleted save slot) are deleted in the cloud. A record of what was synced (manifest) lives outside
// the save folder. <PREFIX>_CLOUD=0 turns it off.
#include <dirent.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#define CLOUD_PREFIX (rt_game.cloud_prefix)
static char cloud_root[PATH_MAX];
static char cloud_manifest[PATH_MAX];
static pthread_mutex_t cloud_mutex = PTHREAD_MUTEX_INITIALIZER;
typedef struct {
    char *relative_path;
    int64_t mtime;
    int seen;
} CEntry;
static CEntry *manifest;
static int manifest_count;
static int manifest_capacity;
static int cloud_enabled;
static CEntry *manifest_find(const char *relative_path) {
    for (int i = 0; i < manifest_count; i++)
        if (!strcmp(manifest[i].relative_path, relative_path))
            return &manifest[i];
    return NULL;
}
static void manifest_set(const char *relative_path, int64_t mtime) {
    CEntry *entry = manifest_find(relative_path);
    if (!entry) {
        if (manifest_count == manifest_capacity) {
            manifest_capacity = manifest_capacity ? manifest_capacity * 2 : 64;
            manifest = realloc(manifest, sizeof *manifest * (size_t)manifest_capacity);
        }
        entry = &manifest[manifest_count++];
        entry->relative_path = strdup(relative_path);
    }
    entry->mtime = mtime;
}
static void manifest_load(void) {
    FILE *file = fopen(cloud_manifest, "r");
    if (!file)
        return;
    char line[PATH_MAX + 32];
    long long mtime;
    while (fgets(line, sizeof line, file)) {
        char *tab = strchr(line, '\t');
        if (!tab)
            continue;
        line[strcspn(line, "\n")] = 0;
        mtime = atoll(line);
        manifest_set(tab + 1, mtime);
    }
    fclose(file);
}
static void manifest_save(void) {
    char tmp_path[PATH_MAX + 8];
    snprintf(tmp_path, sizeof tmp_path, "%s.tmp", cloud_manifest);
    FILE *file = fopen(tmp_path, "w");
    if (!file)
        return;
    for (int i = 0; i < manifest_count; i++)
        fprintf(file, "%lld\t%s\n", (long long)manifest[i].mtime, manifest[i].relative_path);
    fclose(file);
    rename(tmp_path, cloud_manifest);
}
static int cloud_skip(const char *relative_path) {   // macOS litter and the local backups of the save importer
    return strstr(relative_path, ".DS_Store") || strstr(relative_path, "steam_autocloud.vdf") ||
           strstr(relative_path, "PROFILE.windows") || strstr(relative_path, "PROFILE.offline");
}
static void mkdirs(const char *path) {   // parent folders of a file
    char folder[PATH_MAX];
    snprintf(folder, sizeof folder, "%s", path);
    for (char *cursor = folder + 1; *cursor; cursor++)
        if (*cursor == '/') {
            *cursor = 0;
            mkdir(folder, 0755);
            *cursor = '/';
        }
}
static void cloud_down(void) {
    int count = f_GetFileCount(S.remote_storage);
    int downloaded = 0;
    for (int i = 0; i < count; i++) {
        int32_t size = 0;
        const char *name = f_GetFileNameAndSize(S.remote_storage, i, &size);
        if (!name || strncmp(name, CLOUD_PREFIX, strlen(CLOUD_PREFIX)))
            continue;
        const char *relative_path = name + strlen(CLOUD_PREFIX);
        char local[PATH_MAX];
        snprintf(local, sizeof local, "%s/%s", cloud_root, relative_path);
        int64_t cloud_time = f_GetFileTimestamp(S.remote_storage, name);
        struct stat st;
        int have = stat(local, &st) == 0;
        if (have && (int64_t)st.st_mtime >= cloud_time) {   // the local copy is as new: in sync if the same size
            if (st.st_size == size && !manifest_find(relative_path))
                manifest_set(relative_path, (int64_t)st.st_mtime);
            continue;
        }
        void *data = malloc((size_t)(size > 0 ? size : 1));
        int32_t bytes_read = f_FileRead(S.remote_storage, name, data, size);
        if (bytes_read != size)
            rt_log("[cloud] reading %s failed (%d of %d bytes)\n", relative_path, bytes_read, size);
        if (bytes_read == size) {
            mkdirs(local);
            char tmp_path[PATH_MAX + 8];
            snprintf(tmp_path, sizeof tmp_path, "%s.cloud", local);
            FILE *file = fopen(tmp_path, "wb");
            if (file) {
                fwrite(data, 1, (size_t)size, file);
                fclose(file);
                rename(tmp_path, local);
                struct timeval times[2] = { { (time_t)cloud_time, 0 }, { (time_t)cloud_time, 0 } };
                utimes(local, times);
                manifest_set(relative_path, cloud_time);
                downloaded++;
            }
        }
        free(data);
    }
    manifest_save();
    rt_log("[cloud] %d cloud files, %d downloaded into %s\n", count, downloaded, cloud_root);
}
static int uploaded_count;
static int manifest_changed;
static int more_to_upload;
static void cloud_walk(const char *dir, const char *relative_dir, int final) {
    DIR *folder = opendir(dir);
    if (!folder)
        return;
    struct dirent *dir_entry;
    while ((dir_entry = readdir(folder))) {
        if (dir_entry->d_name[0] == '.')
            continue;
        char path[PATH_MAX];
        char relative_path[PATH_MAX];
        snprintf(path, sizeof path, "%s/%s", dir, dir_entry->d_name);
        snprintf(relative_path, sizeof relative_path, "%s%s%s", relative_dir, *relative_dir ? "/" : "",
                 dir_entry->d_name);
        if (cloud_skip(relative_path))
            continue;
        struct stat st;
        if (stat(path, &st))
            continue;
        if (S_ISDIR(st.st_mode)) {
            cloud_walk(path, relative_path, final);
            continue;
        }
        CEntry *entry = manifest_find(relative_path);
        if (entry)
            entry->seen = 1;
        if (entry && entry->mtime == (int64_t)st.st_mtime)
            continue;
        if (!final && time(NULL) - st.st_mtime < 3)
            continue;   // still being written: next pass
        if (uploaded_count >= 40) {   // Steam limits writes: the rest next pass
            more_to_upload = 1;
            continue;
        }
        FILE *file = fopen(path, "rb");
        if (!file)
            continue;
        void *data = malloc((size_t)st.st_size + 1);
        size_t length = fread(data, 1, (size_t)st.st_size, file);
        fclose(file);
        char name[PATH_MAX + 16];
        snprintf(name, sizeof name, "%s%s", CLOUD_PREFIX, relative_path);
        if (f_FileWrite(S.remote_storage, name, data, (int32_t)length)) {
            // give the local file the cloud copy's time, so the next start sees them as the same version
            int64_t cloud_time = f_GetFileTimestamp ? f_GetFileTimestamp(S.remote_storage, name) : 0;
            int64_t synced_mtime = (int64_t)st.st_mtime;
            if (cloud_time > 0) {
                struct timeval times[2] = { { (time_t)cloud_time, 0 }, { (time_t)cloud_time, 0 } };
                if (!utimes(path, times))
                    synced_mtime = cloud_time;
            }
            manifest_set(relative_path, synced_mtime);
            manifest_find(relative_path)->seen = 1;
            uploaded_count++;
            manifest_changed = 1;
        } else
            rt_log("[cloud] upload of %s failed\n", relative_path);
        free(data);
    }
    closedir(folder);
}
static void cloud_up(int final) {
    pthread_mutex_lock(&cloud_mutex);
    if (!cloud_enabled || !S.online) {
        pthread_mutex_unlock(&cloud_mutex);
        return;
    }
    for (int i = 0; i < manifest_count; i++)
        manifest[i].seen = 0;
    uploaded_count = 0;
    manifest_changed = 0;
    more_to_upload = 0;
    if (f_BeginFileWriteBatch)
        f_BeginFileWriteBatch(S.remote_storage);
    cloud_walk(cloud_root, "", final);
    if (f_EndFileWriteBatch)
        f_EndFileWriteBatch(S.remote_storage);
    for (int i = 0; i < manifest_count; i++)
        if (!manifest[i].seen) {   // deleted here: delete in the cloud too
            char name[PATH_MAX + 16];
            snprintf(name, sizeof name, "%s%s", CLOUD_PREFIX, manifest[i].relative_path);
            f_FileDelete(S.remote_storage, name);
            rt_log("[cloud] deleted %s\n", manifest[i].relative_path);
            free(manifest[i].relative_path);
            manifest[i--] = manifest[--manifest_count];
            manifest_changed = 1;
        }
    if (manifest_changed)
        manifest_save();
    if (uploaded_count)
        rt_log("[cloud] uploaded %d file(s)%s\n", uploaded_count, more_to_upload ? ", more next pass" : "");
    pthread_mutex_unlock(&cloud_mutex);
}
static void *cloud_thread(void *arg) {
    for (;;) {
        sleep(15);
        cloud_up(0);
    }
    return NULL;
}
static void cloud_start(void) {
    const char *setting = rt_game_env("CLOUD");
    if ((setting && !strcmp(setting, "0")) || !rt_game.cloud_save_dir || !rt_game.cloud_prefix || !S.remote_storage ||
        !f_FileWrite || !f_GetFileCount)
        return;
    if (rt_auto_cloud_linked())   // Steam syncs the save folder itself (autocloud.c): a second sync would double it
        return;
    const char *home = getenv("HOME") ? getenv("HOME") : "";
    unsigned long long id = (unsigned long long)S.GetSteamID(S.user);
    char save_dir[PATH_MAX];
    snprintf(save_dir, sizeof save_dir, rt_game.cloud_save_dir, id);
    snprintf(cloud_root, sizeof cloud_root, "%s/Library/Application Support/%s/%s", home, rt_game.data_name, save_dir);
    snprintf(cloud_manifest, sizeof cloud_manifest, "%s/Library/Application Support/%s/cloud-%llu.txt", home,
             rt_game.data_name, id);
    mkdirs(cloud_manifest);
    char root_dir[PATH_MAX + 2];
    snprintf(root_dir, sizeof root_dir, "%s/", cloud_root);
    mkdirs(root_dir);
    pthread_mutex_lock(&cloud_mutex);
    manifest_load();
    cloud_enabled = 1;
    cloud_down();
    pthread_mutex_unlock(&cloud_mutex);
    cloud_up(1);   // the first sync uploads what the cloud doesn't have yet
    pthread_t thread;
    pthread_create(&thread, NULL, cloud_thread, NULL);
    pthread_detach(thread);
}

// The client is asked once: the ownership check (below) may come before the game's SteamAPI_Init.
static int steam_connect(void) {
    static int connected = -1;
    if (connected < 0)
        connected = steam_link();
    return connected;
}

// rt_game.steam_require_ownership: before the game starts, the Steam client has to be running, signed in to an
// account with a licence for the game (bought, or borrowed through Family Sharing; Steam's own offline mode
// counts, it keeps the licences). Otherwise a message, and 0: the game does not start. <PREFIX>_STEAM_OFFLINE does
// not skip this: it only keeps the game itself away from Steam afterwards.
int rt_steam_owned(void) {
    if (!app_id || !rt_game.steam_require_ownership)
        return 1;
    char text[512];
    if (!steam_connect()) {
        rt_log("[steam] ownership: no Steam client to ask: not starting\n");
        snprintf(text, sizeof text,
                 "%s needs Steam to check that you own the game. Start Steam, sign in to the account that owns %s, "
                 "then start the game again.",
                 rt_game.name, rt_game.name);
        cocoa_alert("Steam is not running", text);
        return 0;
    }
    int owned = S.BIsSubscribedApp(S.apps, app_id);
    rt_log("[steam] ownership: app %u %s by Steam ID %llu\n", app_id, owned ? "owned" : "NOT owned",
           (unsigned long long)S.GetSteamID(S.user));
    if (owned)
        return 1;
    snprintf(text, sizeof text,
             "The Steam account that is signed in does not own %s. This port only runs with a copy of the game "
             "bought on Steam.",
             rt_game.name);
    cocoa_alert("Game not owned", text);
    return 0;
}

static int steam_init_done;
int rt_steam_offline(void) {
    if (!app_id)
        return 0;   // no Steam app ID: the game runs as if Steam weren't installed, not "offline"
    if (rt_game_env("STEAM_OFFLINE"))
        return 1;
    return steam_init_done && !S.online;
}
static int steam_api_init(void) {
    if (!app_id) {
        rt_log("[steam] SteamAPI_Init -> false (no Steam app ID in game.c: the game runs as if Steam were not "
               "installed)\n");
        return 0;
    }
    S.online = !rt_game_env("STEAM_OFFLINE") && steam_connect();
    steam_init_done = 1;
    if (S.online)
        steam_register_pending();
    if (S.online)
        cloud_start();
    if (S.online)
        rt_log("[steam] SteamAPI_Init: online as \"%s\" (Steam ID %llu, logged on %d)\n", S.GetPersonaName(S.friends),
               (unsigned long long)S.GetSteamID(S.user), S.BLoggedOn(S.user));
    else
        rt_log("[steam] SteamAPI_Init (offline)\n");
    return 1;
}
void I_steam_api64_dll_SteamAPI_Init(CPU *c) {
    RET(steam_api_init());
}
// the newer SDKs' SteamAPI_InitEx / SteamAPI_InitFlat: SteamInternal_SteamAPI_Init(interface versions, SteamErrMsg
// *out) -> ESteamAPIInitResult (0 OK, 1 failed; out gets a message of up to 1024 bytes). Same start as SteamAPI_Init.
void I_steam_api64_dll_SteamInternal_SteamAPI_Init(CPU *c) {
    if (steam_api_init()) {
        RET(0);
        return;
    }
    if (A1) {
        static const char message[] = "no Steam app ID";
        for (size_t k = 0; k < sizeof message; k++)
            wr8(A1 + k, (uint8_t)message[k]);
    }
    RET(1);
}
void I_steam_api64_dll_SteamAPI_Shutdown(CPU *c) {
    if (S.online) {
        cloud_up(1);
        pthread_mutex_lock(&cloud_mutex);
        cloud_enabled = 0;
        pthread_mutex_unlock(&cloud_mutex);
        S.Shutdown();
        S.online = 0;
    }
}

// ---------------- callbacks and call results ----------------
// CCallbackBase (guest): vtable +0, m_nCallbackFlags +8, m_iCallback +12. Both Run overloads of the SDK's
// CCallback / CCallResult deliver to the handler, so slot 0 is called with (param, bIOFailure, handle).
typedef struct {
    uint64_t obj;
    uint64_t handle;
} Reg;   // offline call result registrations
static Reg registrations[256];
static int registration_count;

// Native twin of a guest CCallbackBase: the Itanium layout libsteam_api expects (vptr, uint8
// m_nCallbackFlags +8, int m_iCallback +12) followed by our bookkeeping.
typedef struct Twin {
    const void *const *vtable;
    uint8_t flags;
    int id;
    uint64_t obj;   // the guest object
    uint64_t handle;   // the call handle for a call result (0: callback)
    // the struct size each side expects
    int win_size;
    int mac_size;
    int registered;
    int fired;
    struct Twin *next;
} Twin;
static Twin *twins;
static __thread CPU *callback_cpu;   // the guest thread inside SteamAPI_RunCallbacks

static void deliver(CPU *c, uint64_t obj, void *data, int failed, uint64_t handle) {
    uint64_t args[4] = { obj, G(data), (uint64_t)failed, handle };
    guest_call(c, rd64(rd64(obj)), 4, args);   // MSVC vtable slot 0: Run(void *, bool, SteamAPICall_t)
}
// macOS SDK structs are packed to 4, Windows ones to 8: a uint64 after a smaller field sits 4 bytes later on
// Windows, and the struct is padded to 8. Each callback with such a field is described by its field sizes
// ("8,4,1": uint64, uint32, uint8; "1*128": a char[128]) and converted field by field.
static const struct {
    int id;
    const char *fields;
} layouts[] = {
    { 152, "4,8,1" },   // MicroTxnAuthorizationResponse_t
    { 304, "8,4" },   // PersonaStateChange_t
    { 333, "8,8" },   // GameLobbyJoinRequested_t
    { 337, "8,1*256" },   // GameRichPresenceJoinRequested_t
    { 503, "8,8,8" },   // LobbyInvite_t
    { 504, "8,4,1,4" },   // LobbyEnter_t
    { 505, "8,8,1" },   // LobbyDataUpdate_t
    { 506, "8,8,8,4" },   // LobbyChatUpdate_t
    { 507, "8,8,1,4" },   // LobbyChatMsg_t
    { 509, "8,8,4,2" },   // LobbyGameCreated_t
    { 510, "4" },   // LobbyMatchList_t
    { 512, "8,8,1" },   // LobbyKicked_t
    { 513, "4,8" },   // LobbyCreated_t
    { 1101, "8,4,8" },   // UserStatsReceived_t
    { 1102, "8,4" },   // UserStatsStored_t
    { 1103, "8,1,1*128,4,4" },   // UserAchievementStored_t
    { 1203, "8,1" },   // P2PSessionConnectFail_t
    { 1307, "4,8,1*260" },   // RemoteStorageFileShareResult_t
    { 1332, "8,4,4,4" },   // RemoteStorageFileReadAsyncComplete_t
};
// walks the fields for one packing: fills the offsets, returns the struct size; *field_count = number of fields
static int layout_offsets(const char *fields, int windows, int *offsets, int *sizes, int *counts, int *field_count) {
    int position = 0;
    int struct_alignment = 1;
    int field = 0;
    while (*fields && field < 16) {
        char *end;
        int size = (int)strtol(fields, &end, 10);
        int count = 1;
        fields = end;
        if (*fields == '*') {
            count = (int)strtol(fields + 1, &end, 10);
            fields = end;
        }
        if (*fields == ',')
            fields++;
        int alignment = windows ? size : (size < 4 ? size : 4);
        if (alignment > struct_alignment)
            struct_alignment = alignment;
        position = (position + alignment - 1) / alignment * alignment;
        offsets[field] = position;
        sizes[field] = size;
        counts[field] = count;
        field++;
        position += size * count;
    }
    *field_count = field;
    return (position + struct_alignment - 1) / struct_alignment * struct_alignment;
}
static const char *layout_of(int id) {
    for (size_t i = 0; i < sizeof layouts / sizeof *layouts; i++)
        if (layouts[i].id == id)
            return layouts[i].fields;
    return NULL;
}
static int to_windows(int id, const uint8_t *in, int in_size, uint8_t *out, int capacity) {
    memset(out, 0, (size_t)capacity);
    const char *fields = layout_of(id);
    if (fields) {
        int mac_offsets[16];
        int win_offsets[16];
        int sizes[16];
        int counts[16];
        int field_count;
        int mac_size = layout_offsets(fields, 0, mac_offsets, sizes, counts, &field_count);
        int win_size = layout_offsets(fields, 1, win_offsets, sizes, counts, &field_count);
        if (in_size >= mac_size && capacity >= win_size) {
            for (int k = 0; k < field_count; k++)
                memcpy(out + win_offsets[k], in + mac_offsets[k], (size_t)(sizes[k] * counts[k]));
            return win_size;
        }
    }
    memcpy(out, in, (size_t)(in_size < capacity ? in_size : capacity));
    return in_size;
}
static int mac_size_of(int id, int win_size) {
    const char *fields = layout_of(id);
    int offsets[16];
    int sizes[16];
    int counts[16];
    int field_count;
    return fields ? layout_offsets(fields, 0, offsets, sizes, counts, &field_count) : win_size;
}
static void twin_fire(Twin *twin, void *param, bool io_failure) {
    CPU *cpu = callback_cpu;
    if (!cpu || twin->fired) {
        static int dropped;
        if (!cpu && dropped++ < 10)
            rt_log("[steam] %s %d dropped: no guest thread in RunCallbacks\n", twin->handle ? "call result" : "callback",
                   twin->id);
        return;
    }
    static uint8_t windows_data[4096];
    to_windows(twin->id, param, twin->mac_size, windows_data, sizeof windows_data);
    if (twin->handle) {   // call results fire once; Steam has already dropped the registration
        twin->fired = 1;
        twin->registered = 0;
        rt_log("[steam] call result %d for %llx delivered%s\n", twin->id, (unsigned long long)twin->handle,
               io_failure ? " (I/O failure)" : "");
    } else {
        static int logged;
        if (logged++ < 40)
            rt_log("[steam] callback %d delivered\n", twin->id);
    }
    deliver(cpu, twin->obj, windows_data, io_failure, twin->handle);
}
static void twin_run1(Twin *twin, void *param) {
    twin_fire(twin, param, 0);
}
static void twin_run3(Twin *twin, void *param, bool io_failure, uint64_t handle) {
    twin_fire(twin, param, io_failure);
}
static int twin_size(Twin *twin) {
    return twin->mac_size;
}
static const void *const twin_vt[3] = { (void *)twin_run1, (void *)twin_run3, (void *)twin_size };

// CCallbackBase (MSVC x64): vtable +0, m_nCallbackFlags +8 (u8), m_iCallback +12
#define CALLBACK_FLAGS 8
#define CALLBACK_ID 12
#define CALLBACK_FLAG_REGISTERED 1   // k_ECallbackFlagsRegistered
#define VT_GET_CALLBACK_SIZE_BYTES 2
static Twin *twin_new(CPU *c, uint64_t obj, int id, uint64_t handle) {
    Twin *twin = calloc(1, sizeof *twin);
    twin->vtable = twin_vt;
    twin->obj = obj;
    twin->id = id;
    twin->handle = handle;
    // the guest object's GetCallbackSizeBytes gives the Windows struct size
    twin->win_size = (int)guest_call(c, rd64(rd64(obj) + 8 * VT_GET_CALLBACK_SIZE_BYTES), 1, &obj);
    twin->mac_size = mac_size_of(id, twin->win_size);
    twin->next = twins;
    twins = twin;
    return twin;
}
static void twin_register(Twin *twin) {
    if (!S.online || twin->registered || twin->fired)
        return;
    if (twin->handle)
        S.RegisterCallResult(twin, twin->handle);
    else
        S.RegisterCallback(twin, twin->id);
    twin->registered = 1;
}
static void twin_unregister(Twin *twin) {
    if (twin->registered && S.online) {
        if (twin->handle)
            S.UnregisterCallResult(twin, twin->handle);
        else
            S.UnregisterCallback(twin);
    }
    twin->registered = 0;
    twin->fired = 1;   // freed later, outside any Steam dispatch
}
static void twins_reap(void) {   // only outside SteamAPI_RunCallbacks
    for (Twin **link = &twins; *link;) {
        Twin *twin = *link;
        if (twin->fired && !twin->registered) {
            *link = twin->next;
            free(twin);
        } else
            link = &twin->next;
    }
}

// SteamAPI_RegisterCallback(CCallbackBase *cb, int iCallback): may come before SteamAPI_Init (global
// objects); those twins are registered with Steam when it connects
void I_steam_api64_dll_SteamAPI_RegisterCallback(CPU *c) {
    pthread_mutex_lock(&steam_mutex);
    wr8(A0 + CALLBACK_FLAGS, rd8(A0 + CALLBACK_FLAGS) | CALLBACK_FLAG_REGISTERED);
    wr32(A0 + CALLBACK_ID, (uint32_t)A1);
    Twin *twin = twin_new(c, A0, (int)A1, 0);
    twin_register(twin);
    pthread_mutex_unlock(&steam_mutex);
    rt_log("[steam] RegisterCallback(id %d, %d bytes)\n", (int)A1, twin->win_size);
}
void I_steam_api64_dll_SteamAPI_UnregisterCallback(CPU *c) {
    pthread_mutex_lock(&steam_mutex);
    for (Twin *twin = twins; twin; twin = twin->next)
        if (twin->obj == A0 && !twin->handle && !twin->fired)
            twin_unregister(twin);
    wr8(A0 + CALLBACK_FLAGS, rd8(A0 + CALLBACK_FLAGS) & ~CALLBACK_FLAG_REGISTERED);
    pthread_mutex_unlock(&steam_mutex);
}
// SteamAPI_RegisterCallResult(CCallbackBase *cb, SteamAPICall_t h)
void I_steam_api64_dll_SteamAPI_RegisterCallResult(CPU *c) {
    pthread_mutex_lock(&steam_mutex);
    if (S.online) {
        Twin *twin = twin_new(c, A0, (int)rd32(A0 + CALLBACK_ID), A1);
        twin_register(twin);
        rt_log("[steam] RegisterCallResult(id %d, handle %llx)\n", twin->id, (unsigned long long)A1);
    } else if (registration_count < 256)
        registrations[registration_count++] = (Reg){ A0, A1 };
    pthread_mutex_unlock(&steam_mutex);
}
void I_steam_api64_dll_SteamAPI_UnregisterCallResult(CPU *c) {
    pthread_mutex_lock(&steam_mutex);
    for (Twin *twin = twins; twin; twin = twin->next)
        if (twin->obj == A0 && twin->handle == A1 && !twin->fired)
            twin_unregister(twin);
    for (int i = 0; i < registration_count; i++)
        if (registrations[i].obj == A0 && registrations[i].handle == A1) {
            registrations[i] = registrations[--registration_count];
            break;
        }
    pthread_mutex_unlock(&steam_mutex);
}
// UserStatsReceived_t { uint64 m_nGameID; EResult m_eResult; CSteamID m_steamIDUser } for the game's registered
// callbacks. Newer clients sync stats by themselves and post this at startup, before the game is listening.
static void post_stats_received(void) {
    stats_received_pending = 0;
    const char *fields = layout_of(1101);
    int offsets[16];
    int sizes[16];
    int counts[16];
    int field_count;
    if (!fields)
        return;
    int size = layout_offsets(fields, 0, offsets, sizes, counts, &field_count);
    uint8_t mac_data[64] = { 0 };
    if (field_count < 3 || size > (int)sizeof mac_data)
        return;
    uint64_t game = app_id;
    uint64_t user = S.GetSteamID(S.user);
    int32_t result = 1;   // k_EResultOK
    memcpy(mac_data + offsets[0], &game, 8);
    memcpy(mac_data + offsets[1], &result, 4);
    memcpy(mac_data + offsets[2], &user, 8);
    pthread_mutex_lock(&steam_mutex);
    Twin *listeners[16];
    int count = 0;
    for (Twin *twin = twins; twin && count < 16; twin = twin->next)
        if (twin->id == 1101 && !twin->handle && twin->registered)
            listeners[count++] = twin;
    pthread_mutex_unlock(&steam_mutex);
    for (int i = 0; i < count; i++)
        twin_fire(listeners[i], mac_data, 0);
}
void steam_register_pending(void) {   // callbacks the game registered before SteamAPI_Init
    pthread_mutex_lock(&steam_mutex);
    for (Twin *twin = twins; twin; twin = twin->next)
        twin_register(twin);
    pthread_mutex_unlock(&steam_mutex);
}
// call results the client finished but did not dispatch to their twin: asked for here (IsAPICallCompleted /
// GetAPICallResult) and delivered like a dispatched one. Only inside SteamAPI_RunCallbacks (callback_cpu).
static void poll_call_results(void) {
    if (!S.IsAPICallCompleted || !S.GetAPICallResult)
        return;
    Twin *ready[16];
    int count = 0;
    pthread_mutex_lock(&steam_mutex);
    for (Twin *twin = twins; twin && count < 16; twin = twin->next) {
        bool failed = 0;
        if (twin->handle && twin->registered && !twin->fired && S.IsAPICallCompleted(S.utils, twin->handle, &failed))
            ready[count++] = twin;
    }
    pthread_mutex_unlock(&steam_mutex);
    for (int i = 0; i < count; i++) {
        Twin *twin = ready[i];
        static uint8_t data[4096];
        bool failed = 0;
        if (twin->mac_size <= 0 || twin->mac_size > (int)sizeof data)
            continue;
        S.UnregisterCallResult(twin, twin->handle);
        twin->registered = 0;
        if (!S.GetAPICallResult(S.utils, twin->handle, data, twin->mac_size, twin->id, &failed)) {
            memset(data, 0, sizeof data);
            failed = 1;
        }
        rt_log("[steam] call result %d for %llx: completed, not dispatched; delivered by polling\n", twin->id,
               (unsigned long long)twin->handle);
        twin_fire(twin, data, failed);
    }
}
void I_steam_api64_dll_SteamAPI_RunCallbacks(CPU *c) {
    if (S.online) {
        // handlers may register/unregister (smu is not held while Steam dispatches)
        CPU *outer_cpu = callback_cpu;
        callback_cpu = c;
        S.RunCallbacks();
        if (stats_received_pending)
            post_stats_received();
        poll_call_results();
        callback_cpu = outer_cpu;
        if (!outer_cpu) {
            pthread_mutex_lock(&steam_mutex);
            twins_reap();
            pthread_mutex_unlock(&steam_mutex);
        }
        return;
    }
    for (;;) {
        Reg registration = { 0, 0 };
        CallResult *result = NULL;
        pthread_mutex_lock(&steam_mutex);
        for (int i = 0; i < registration_count && !result; i++)
            for (int k = 0; k < result_count && k < 256; k++)
                if (!results[k].done && results[k].handle == registrations[i].handle &&
                    now_ms() >= results[k].ready_ms) {
                    result = &results[k];
                    registration = registrations[i];
                    registrations[i] = registrations[--registration_count];
                    result->done = 1;
                    break;
                }
        pthread_mutex_unlock(&steam_mutex);
        if (!result)
            return;
        static int logged;
        if (logged++ < 3)
            rt_log("[steam] call result %d for handle %llx delivered (offline failure)\n", result->id,
                   (unsigned long long)result->handle);
        deliver(c, registration.obj, result->data, 0, registration.handle);
    }
}
void I_steam_api64_dll_SteamUser(CPU *c) {
    RET(make_iface(IF_USER));
}
void I_steam_api64_dll_SteamFriends(CPU *c) {
    RET(make_iface(IF_FRIENDS));
}
void I_steam_api64_dll_SteamUtils(CPU *c) {
    RET(make_iface(IF_UTILS));
}
void I_steam_api64_dll_SteamApps(CPU *c) {
    RET(make_iface(IF_APPS));
}
void I_steam_api64_dll_SteamUserStats(CPU *c) {
    RET(make_iface(IF_USERSTATS));
}
void I_steam_api64_dll_SteamMatchmaking(CPU *c) {
    RET(make_iface(IF_MATCHMAKING));
}
void I_steam_api64_dll_SteamNetworking(CPU *c) {
    RET(make_iface(IF_NETWORKING));
}
void I_steam_api64_dll_SteamController(CPU *c) {
    RET(make_iface(IF_CONTROLLER));
}
void I_steam_api64_dll_SteamClient(CPU *c) {
    RET(make_iface(IF_CLIENT));
}
void I_steam_api64_dll_SteamRemoteStorage(CPU *c) {
    RET(make_iface(IF_REMOTESTORAGE));
}

// ---------------- Steamworks SDK 1.37+ (CSteamAPIContext) ----------------
// Newer SDKs (Wolfenstein II: 1.41) don't import SteamUser(), SteamFriends()...: the game's accessors go through a
// CSteamAPIContext, filled by SteamInternal_ContextInit, which runs the game's own init function. That calls
// SteamAPI_GetHSteamUser/Pipe, SteamInternal_CreateInterface("SteamClient0xx") and then
// ISteamClient::GetISteam*(hUser, hPipe, "<version>") for each interface. Every one of those getters takes the
// version string last, so they are recognized by it rather than by slot number (which shifts between versions).
// Interfaces modelled here get their usual object; any other (HTTP, UGC, screenshots...) a generic one whose
// slots all answer 0.
static int iface_for_version(const char *version) {
    static const struct {
        const char *prefix;
        int iface;
    } map[] = {
        { "SteamUser0", IF_USER },
        { "SteamFriends0", IF_FRIENDS },
        { "SteamUtils0", IF_UTILS },
        { "STEAMAPPS_INTERFACE_VERSION", IF_APPS },
        { "STEAMUSERSTATS_INTERFACE_VERSION", IF_USERSTATS },
        { "SteamMatchMaking0", IF_MATCHMAKING },
        { "SteamNetworking0", IF_NETWORKING },
        { "SteamController0", IF_CONTROLLER },
        { "SteamClient0", IF_CLIENT },
        { "STEAMREMOTESTORAGE_INTERFACE_VERSION", IF_REMOTESTORAGE },
    };
    for (size_t k = 0; k < sizeof map / sizeof *map; k++)
        if (!strncmp(version, map[k].prefix, strlen(map[k].prefix)))
            return map[k].iface;
    return IF_GENERIC;
}
// a guest pointer to an interface version string, or NULL (only pointers into the exe's image are read)
static const char *version_string(uint64_t address) {
    if (address < gimage_base || address + 64 > gimage_base + gimage_size)
        return NULL;
    const char *version = PTR(address);
    return !strncmp(version, "Steam", 5) || !strncmp(version, "STEAM", 5) ? version : NULL;
}
static uint64_t iface_for(const char *version) {
    int iface = iface_for_version(version);
    static int logged[NIF];
    if (iface == IF_GENERIC || !logged[iface]++)
        rt_log("[steam] interface %s -> %s\n", version, if_names[iface]);
    if (!strcmp(version, "STEAMUSERSTATS_INTERFACE_VERSION013"))
        user_stats_v013_slots();
    return make_iface(iface);
}

#define HSTEAMUSER 1
void I_steam_api64_dll_SteamAPI_GetHSteamUser(CPU *c) {
    RET(HSTEAMUSER);
}
void I_steam_api64_dll_SteamAPI_GetHSteamPipe(CPU *c) {
    RET(S.online && S.pipe ? (uint32_t)S.pipe : 1);
}
static void client_slots(void);
void I_steam_api64_dll_SteamInternal_CreateInterface(CPU *c) {
    client_slots();
    const char *version = version_string(A0);
    RET(version ? iface_for(version) : 0);
}
// SDK 1.42+: SteamInternal_FindOrCreateUserInterface(hSteamUser, version) and
// SteamInternal_FindOrCreateGameServerInterface(hSteamUser, version) hand out an interface by its version string
void I_steam_api64_dll_SteamInternal_FindOrCreateUserInterface(CPU *c) {
    client_slots();
    const char *version = version_string(A1);
    RET(version ? iface_for(version) : 0);
}
void I_steam_api64_dll_SteamInternal_FindOrCreateGameServerInterface(CPU *c) {
    RET(0);
}
// SteamInternal_ContextInit(ContextInitData *): { void (*pFn)(CSteamAPIContext *) +0; uintp counter +8;
// CSteamAPIContext ctx +16 }. The SDK re-runs pFn whenever its global counter (bumped by SteamAPI_Init and
// Shutdown) changed since; here the interfaces never change, so it runs once per context.
#define CONTEXT_INIT_FN 0
#define CONTEXT_INIT_COUNTER 8
#define CONTEXT_INIT_CONTEXT 16
void I_steam_api64_dll_SteamInternal_ContextInit(CPU *c) {
    uint64_t init_data = A0;
    client_slots();
    if (rd64(init_data + CONTEXT_INIT_COUNTER) != 1) {
        wr64(init_data + CONTEXT_INIT_COUNTER, 1);
        uint64_t context = init_data + CONTEXT_INIT_CONTEXT;
        guest_call(c, rd64(init_data + CONTEXT_INIT_FN), 1, &context);
    }
    RET(init_data + CONTEXT_INIT_CONTEXT);
}

// ISteamClient: 0 CreateSteamPipe, 1 BReleaseSteamPipe, 2 ConnectToGlobalUser, 3 CreateLocalUser, 4 ReleaseUser;
// from 5 on, every getter that has a version string argument returns that interface. Installed by the SDK 1.37+
// entry points above, so a game on the older accessors (SteamUser()...) keeps the default of 0 for every slot.
static void cl_pipe(CPU *c, int iface, int slot) {
    RET(S.online && S.pipe ? (uint32_t)S.pipe : 1);
}
static void cl_user(CPU *c, int iface, int slot) {
    RET(HSTEAMUSER);
}
static void cl_getter(CPU *c, int iface, int slot) {
    const char *version = version_string(A3);
    if (!version)
        version = version_string(A2);
    if (!version)
        version = version_string(A1);
    if (!version) {
        static uint8_t seen[NSLOTS];
        if (!seen[slot]++)
            rt_log("[steam] ISteamClient::slot %d (no interface version) -> 0\n", slot);
        RET(0);
        return;
    }
    RET(iface_for(version));
}
static void client_slots(void) {
    if (slot_handlers[IF_CLIENT][0])
        return;
    slot_handlers[IF_CLIENT][0] = cl_pipe;
    slot_handlers[IF_CLIENT][1] = ret_true;
    slot_handlers[IF_CLIENT][2] = cl_user;
    slot_handlers[IF_CLIENT][3] = cl_user;
    slot_handlers[IF_CLIENT][4] = ret_true;
    for (int slot = 5; slot < NSLOTS; slot++)
        slot_handlers[IF_CLIENT][slot] = cl_getter;
}
