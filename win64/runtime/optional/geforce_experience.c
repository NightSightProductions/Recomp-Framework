// GfeSDK.dll (NVIDIA GeForce Experience: Highlights video capture), for a game that imports it
// (FW_OPTIONAL += geforce_experience).
//
// A Mac has no GeForce Experience: NVGSDK_Create fails as it does on a PC without it, and the game turns the
// feature off. The asynchronous calls never report back, as they wouldn't without an SDK handle.
#include "rt.h"

#define NVGSDK_ERR_GENERIC (-1001)

void I_gfesdk_dll_NVGSDK_Create(CPU *c) {
    static int logged;
    if (!logged++)
        rt_log("[gfe] NVGSDK_Create: no GeForce Experience\n");
    uint64_t handle_out = A0;
    if (handle_out)
        *(uint64_t *)PTR(handle_out) = 0;
    RET((uint32_t)NVGSDK_ERR_GENERIC);
}

void I_gfesdk_dll_NVGSDK_Release(CPU *c) {
    RET((uint32_t)NVGSDK_ERR_GENERIC);
}

void I_gfesdk_dll_NVGSDK_Poll(CPU *c) {
    RET((uint32_t)NVGSDK_ERR_GENERIC);
}

void I_gfesdk_dll_NVGSDK_RequestPermissionsAsync(CPU *c) {
    (void)c;
}

void I_gfesdk_dll_NVGSDK_Highlights_ConfigureAsync(CPU *c) {
    (void)c;
}

void I_gfesdk_dll_NVGSDK_Highlights_OpenGroupAsync(CPU *c) {
    (void)c;
}

void I_gfesdk_dll_NVGSDK_Highlights_CloseGroupAsync(CPU *c) {
    (void)c;
}

void I_gfesdk_dll_NVGSDK_Highlights_SetVideoHighlightAsync(CPU *c) {
    (void)c;
}

void I_gfesdk_dll_NVGSDK_Highlights_SetScreenshotHighlightAsync(CPU *c) {
    (void)c;
}

void I_gfesdk_dll_NVGSDK_Highlights_GetNumberOfHighlightsAsync(CPU *c) {
    (void)c;
}

void I_gfesdk_dll_NVGSDK_Highlights_OpenSummaryAsync(CPU *c) {
    (void)c;
}
