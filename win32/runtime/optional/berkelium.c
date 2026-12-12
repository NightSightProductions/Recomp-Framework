// Berkelium (Chromium in a DLL, for in-game store and news pages) with no browser, for a game that imports it
// (FW_OPTIONAL += berkelium).
//
// init reports failure, so the game runs without its browser pages, as on a machine where Chromium can't start.
// Every function has its real argument count, so stdcall callers' stacks stay balanced.
#include "rt32.h"

CSHIM(berkelium__init_Berkelium__YA_NU__WeakString__W_1__Z) {
    rt_log("[stubs] Berkelium::init: no browser");
    return 0;
}
CSHIM(berkelium__update_Berkelium__YAXXZ) {
    return 0;
}
CSHIM(berkelium__destroy_Berkelium__YAXXZ) {
    return 0;
}
CSHIM(berkelium__create_Context_Berkelium__SAPAV12_XZ) {
    return 0;
}
CSHIM(berkelium__create_Window_Berkelium__SAPAV12_PBVContext_2__Z) {
    return 0;
}
SHIM(berkelium__destroy_Window_Berkelium__QAEXXZ, 0) {
    return 0;
}
