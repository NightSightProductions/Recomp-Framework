// amd_ags_x64.dll (AMD GPU Services 5.x), for a game that imports it (FW_OPTIONAL += amd_ags).
//
// Engines use AGS for AMD-only driver extensions (shader intrinsics, crossfire). A Mac has no AMD driver, so agsInit
// fails the way it does on a PC with an NVIDIA or Intel GPU, and the game carries on without them.
//   AGSReturnCode agsInit(AGSContext **context, const AGSConfiguration *config, AGSGPUInfo *gpuInfo)
#include "rt.h"

#define AGS_SUCCESS 0
#define AGS_ERROR_LEGACY_DRIVER 7   // AGS 5: "returned if driver doesn't support AGS"

void I_amd_ags_x64_dll_agsInit(CPU *c) {
    static int logged;
    if (!logged++)
        rt_log("[ags] agsInit: no AMD driver\n");
    uint64_t context_out = A0;
    if (context_out)
        *(uint64_t *)PTR(context_out) = 0;
    RET(AGS_ERROR_LEGACY_DRIVER);
}

void I_amd_ags_x64_dll_agsDeInit(CPU *c) {
    RET(AGS_SUCCESS);
}
