// The TeamSpeak 3 client SDK (ts3client_win32.dll) with no voice chat, for a game that imports it
// (FW_OPTIONAL += teamspeak).
//
// Every call fails with ERROR_undefined, so the game runs without voice chat, as when it can't reach a server. The
// SDK's functions are cdecl and return unsigned int error codes (ERROR_ok = 0).
#include "rt32.h"

#define ERROR_ok 0
#define ERROR_undefined 1

#define TS3_FAILS(name)                                                                                                \
    CSHIM(ts3client_win32_ts3client_##name) {                                                                          \
        return ERROR_undefined;                                                                                        \
    }
TS3_FAILS(allowWhispersFrom)
TS3_FAILS(createIdentity)
TS3_FAILS(destroyServerConnectionHandler)
TS3_FAILS(flushClientSelfUpdates)
TS3_FAILS(getChannelVariableAsString)
TS3_FAILS(getClientID)
TS3_FAILS(getClientLibVersion)
TS3_FAILS(getClientVariableAsString)
TS3_FAILS(getDefaultCaptureMode)
TS3_FAILS(getDefaultPlayBackMode)
TS3_FAILS(openCaptureDevice)
TS3_FAILS(openPlaybackDevice)
TS3_FAILS(requestMuteClients)
TS3_FAILS(requestUnmuteClients)
TS3_FAILS(setClientSelfVariableAsInt)
TS3_FAILS(setPlaybackConfigValue)
TS3_FAILS(setPreProcessorConfigValue)
TS3_FAILS(spawnNewServerConnectionHandler)
TS3_FAILS(startConnection)
TS3_FAILS(stopConnection)

CSHIM(ts3client_win32_ts3client_initClientLib) {
    rt_log("[stubs] TeamSpeak: no voice chat");
    return ERROR_undefined;
}
CSHIM(ts3client_win32_ts3client_destroyClientLib) {
    return ERROR_ok;
}
CSHIM(ts3client_win32_ts3client_freeMemory) {
    return ERROR_ok;
}
// (error code, char **message): one message for every error, allocated once and never freed (freeMemory does nothing)
CSHIM(ts3client_win32_ts3client_getErrorMessage) {
    static uint32_t message;
    if (!message)
        message = gstrdup("voice chat is not available");
    if (ARG(1))
        wr32(ARG(1), message);
    return ERROR_ok;
}
