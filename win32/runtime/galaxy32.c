// Offline GOG Galaxy 1.x ABI. No online identity or authentication is fabricated.
// Interface ordering follows the Galaxy SDK headers; the legacy SignInGalaxy
// signature is (bool, IAuthListener*), before the SDK added its timeout argument.
#include "rt32.h"

typedef struct { uint32_t listener, slot, nargs, args[3]; } GalaxyEvent;
static GalaxyEvent events[64];
static unsigned nevents;
static pthread_mutex_t galaxy_mu = PTHREAD_MUTEX_INITIALIZER;
static void queue_event(uint32_t listener, uint32_t slot, unsigned n, const uint32_t *args) {
    if (!listener) return;
    pthread_mutex_lock(&galaxy_mu);
    if (nevents < 64) {
        GalaxyEvent *e = &events[nevents++];
        e->listener = listener; e->slot = slot; e->nargs = n;
        memcpy(e->args, args, n * 4);
    }
    pthread_mutex_unlock(&galaxy_mu);
}
SHIM(galaxy_user_signed_in, 0) { return 0; }
SHIM(galaxy_user_id, 1) { wr64(ARG(0), 0); return ARG(0); }
SHIM(galaxy_user_sign_in, 2) {
    uint32_t reason = 1; // GALAXY_SERVICE_NOT_AVAILABLE
    queue_event(ARG(1), 2, 1, &reason); return 0;
}
SHIM(galaxy_stats_request, 3) {
    uint32_t args[3] = {ARG(0), ARG(1), 1}; // connection failure
    queue_event(ARG(2), 2, 3, args); return 0;
}
static void unavailable(CPU *c, uintptr_t slot) {
    rt_fatal("unimplemented Galaxy offline interface method slot=%u (this=0x%x caller=0x%x)", (unsigned)slot, c->ecx, rd32(c->esp));
}
static uint32_t user, stats;
static uint32_t interface_new(void) {
    uint32_t p = gcalloc(1, 4), vt = gcalloc(32, 4);
    for (unsigned i = 0; i < 32; i++) wr32(vt + i * 4, rt_host_fn_ctx(unavailable, i, "Galaxy unsupported method"));
    wr32(p, vt); return p;
}
CSHIM(galaxy__User_api_galaxy__YAPAVIUser_12_XZ) {
    pthread_mutex_lock(&galaxy_mu);
    if (!user) {
        user = interface_new(); uint32_t vt = rd32(user);
        wr32(vt + 4, rt_host_fn(I_galaxy_user_signed_in, "IUser::SignedIn"));
        wr32(vt + 8, rt_host_fn(I_galaxy_user_id, "IUser::GetGalaxyID"));
        wr32(vt + 28, rt_host_fn(I_galaxy_user_sign_in, "IUser::SignInGalaxy"));
    }
    pthread_mutex_unlock(&galaxy_mu); return user;
}
CSHIM(galaxy__Stats_api_galaxy__YAPAVIStats_12_XZ) {
    pthread_mutex_lock(&galaxy_mu);
    if (!stats) {
        stats = interface_new();
        wr32(rd32(stats) + 4, rt_host_fn(I_galaxy_stats_request, "IStats::RequestUserStatsAndAchievements"));
    }
    pthread_mutex_unlock(&galaxy_mu); return stats;
}
CSHIM(galaxy__Init_api_galaxy__YAXABUInitOptions_12__Z) {
    rt_log("[galaxy] offline compatibility: online services unavailable"); return 0;
}
CSHIM(galaxy__ListenerRegistrar_api_galaxy__YAPAVIListenerRegistrar_12_XZ) { return 0; }
CSHIM(galaxy__Shutdown_api_galaxy__YAXXZ) { return 0; }
CSHIM(galaxy__ProcessData_api_galaxy__YAXXZ) {
    GalaxyEvent pending[64];
    pthread_mutex_lock(&galaxy_mu);
    unsigned count = nevents; memcpy(pending, events, count * sizeof *events); nevents = 0;
    pthread_mutex_unlock(&galaxy_mu);
    for (unsigned i = 0; i < count; i++) {
        GalaxyEvent *e = &pending[i]; uint32_t ecx = c->ecx;
        c->ecx = e->listener;
        guest_call(c, rd32(rd32(e->listener) + e->slot * 4), e->nargs, e->args);
        c->ecx = ecx;
    }
    return 0;
}

// The five other interface factories. Their methods are auxiliary online features that are never meaningful
// offline; unlike the fatal `unavailable` above, a method that does get called logs once and returns 0 so a stray
// call cannot abort the game.
//
// GOG Galaxy's interfaces are plain C++ virtual classes, so on Win32 their methods are __thiscall: `this` in ECX and
// the caller's arguments on the stack, popped by the callee (`ret n`). The generated code at every call site
// therefore expects the callee to clean up the stack, so a stub that silently returns corrupts the caller's ESP (the
// IStorage save-file path did exactly that). Each method's argument count is taken from the Galaxy SDK headers, and
// the dispatcher pops that many bytes through rt_host_fn_ctx_pop.
static void gx_stub(CPU *c, uintptr_t slot) {
    static uint32_t logged;
    if (slot < 32 && !(logged & (1u << slot))) { logged |= 1u << slot; rt_log("[galaxy] unsupported interface method slot=%u -> 0 (tid %u this=0x%x caller=0x%x)", (unsigned)slot, rt_thread() ? rt_thread()->tid : 0, c->ecx, rd32(c->esp)); }
    c->eax = 0;
}
// IStorage (galaxy_sdk/IStorage.h): the cloud-save file interface. Slots in vtable order, `-1` meaning "unknown
// (0 arguments)": 0 FileWrite(3), 1 FileRead(3), 2 FileDelete(1), 3 FileExists(1), 4 GetFileSize(1),
// 5 GetFileTimestamp(1), 6 GetFileCount(0), 7 GetFileNameByIndex(1), 8 GetFileNameCopyByIndex(3), 9 FileShare(2),
// 10 DownloadSharedFile(3: uint64 SharedFileID + listener), 11 GetSharedFileName(2), 12 GetSharedFileNameCopy(4),
// 13 GetSharedFileOwner(2), 14 GetSharedFileSize(2), 15 GetDownloadedSharedFileCount(0),
// 16 GetDownloadedSharedFileByIndex(1), 17 SharedFileClose(2), 18 SharedFileRead(5: uint64 + ptr + size + offset).
static const uint8_t storage_args[32] = { 3, 3, 1, 1, 1, 1, 0, 1, 3, 2, 3, 2, 4, 2, 2, 0, 1, 2, 5, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
static const uint8_t no_args[32] = { 0 };
static uint32_t generic_iface(const uint8_t *args) {
    uint32_t p = gcalloc(1, 4), vt = gcalloc(32, 4);
    for (unsigned i = 0; i < 32; i++) wr32(vt + i * 4, rt_host_fn_ctx_pop(gx_stub, i, 4u * args[i], "Galaxy stub"));
    wr32(p, vt); return p;
}
#define GALAXY_IFACE(nm) static uint32_t iface_##nm(void) { static uint32_t p; if (!p) p = generic_iface(no_args); return p; }
GALAXY_IFACE(Apps)
GALAXY_IFACE(Friends)
GALAXY_IFACE(Matchmaking)
GALAXY_IFACE(Networking)
CSHIM(galaxy__Apps_api_galaxy__YAPAVIApps_12_XZ) { return iface_Apps(); }
CSHIM(galaxy__Friends_api_galaxy__YAPAVIFriends_12_XZ) { return iface_Friends(); }
CSHIM(galaxy__Matchmaking_api_galaxy__YAPAVIMatchmaking_12_XZ) { return iface_Matchmaking(); }
CSHIM(galaxy__Networking_api_galaxy__YAPAVINetworking_12_XZ) { return iface_Networking(); }
CSHIM(galaxy__Storage_api_galaxy__YAPAVIStorage_12_XZ) {
    static uint32_t p; if (!p) p = generic_iface(storage_args); return p;
}