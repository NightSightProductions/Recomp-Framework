// Libraries a game of the period links but can run without, answered the way a machine without them (or with
// the feature off) would: movies that don't open, images that don't load, no crash reporting, shaders that don't
// compile at run time. Every function here has its real argument count, so stdcall callers' stacks stay balanced.
// Libraries only one game links are in runtime/optional/ (FW_OPTIONAL in win32.mk).
#include "rt32.h"

// ---- Bink video (stdcall): no movie opens, so the game skips them ----
SHIM(binkw32__BinkOpen_8, 2) {
    return 0;
}
SHIM(binkw32__BinkClose_4, 1) {
    return 0;
}
SHIM(binkw32__BinkDoFrameAsyncWait_8, 2) {
    return 1;
}
SHIM(binkw32__BinkDoFrameAsync_12, 3) {
    return 0;
}
SHIM(binkw32__BinkGetFrameBuffersInfo_8, 2) {
    return 0;
}
SHIM(binkw32__BinkGetRects_8, 2) {
    return 0;
}
SHIM(binkw32__BinkGoto_12, 3) {
    return 0;
}
SHIM(binkw32__BinkNextFrame_4, 1) {
    return 0;
}
SHIM(binkw32__BinkPause_8, 2) {
    return 0;
}
SHIM(binkw32__BinkRegisterFrameBuffers_8, 2) {
    return 0;
}
SHIM(binkw32__BinkSetSoundTrack_8, 2) {
    return 0;
}
SHIM(binkw32__BinkShouldSkip_4, 1) {
    return 0;
}
SHIM(binkw32__BinkStartAsyncThread_8, 2) {
    return 1;   // the game treats a failure here as fatal
}
SHIM(binkw32__BinkWait_4, 1) {
    return 0;
}

// ---- GDI+ (stdcall, Status codes; GdiplusStartup is in misc.c): no image file opens ----
SHIM(gdiplus_GdipCreateBitmapFromFile, 2) {
    if (ARG(1))
        wr32(ARG(1), 0);
    return 10;   // FileNotFound
}
SHIM(gdiplus_GdipCloneImage, 2) {
    if (ARG(1))
        wr32(ARG(1), 0);
    return 2;
}
SHIM(gdiplus_GdipCreateHBITMAPFromBitmap, 3) {
    if (ARG(1))
        wr32(ARG(1), 0);
    return 2;
}
SHIM(gdiplus_GdipDisposeImage, 1) {
    return 0;
}
SHIM(gdiplus_GdipGetImageWidth, 2) {
    if (ARG(1))
        wr32(ARG(1), 0);
    return 2;
}
SHIM(gdiplus_GdipGetImageHeight, 2) {
    if (ARG(1))
        wr32(ARG(1), 0);
    return 2;
}
SHIM(gdiplus_GdipAlloc, 1) {
    return gmalloc(ARG(0) ? ARG(0) : 1);
}
SHIM(gdiplus_GdipFree, 1) {
    gfree(ARG(0));
    return 0;
}

// ---- dbghelp (stdcall): no symbols, no minidumps ----
SHIM(dbghelp_SymGetOptions, 0) {
    return 0;
}
SHIM(dbghelp_SymSetOptions, 1) {
    return ARG(0);
}
SHIM(dbghelp_SymInitialize, 3) {
    return 0;
}
SHIM(dbghelp_SymSetSearchPath, 2) {
    return 0;
}
SHIM(dbghelp_SymLoadModule64, 7) {
    return 0;
}
SHIM(dbghelp_SymGetModuleInfo64, 4) {
    return 0;
}
SHIM(dbghelp_SymGetModuleBase64, 3) {
    return 0;
}
SHIM(dbghelp_SymFunctionTableAccess64, 3) {
    return 0;
}
SHIM(dbghelp_SymGetSymFromAddr64, 5) {
    return 0;
}
SHIM(dbghelp_SymGetLineFromAddr64, 5) {
    return 0;
}
SHIM(dbghelp_StackWalk64, 9) {
    return 0;
}
SHIM(dbghelp_MiniDumpWriteDump, 7) {
    return 0;
}
SHIM(faultrep_ReportFault, 2) {
    return 0;
}

// ---- D3DX / D3DCompiler: shaders come precompiled; compiling at run time fails ----
SHIM(d3dx9_43_D3DXCheckVersion, 2) {
    return 1;
}
SHIM(d3dx9_43_D3DXDebugMute, 1) {
    return 0;
}
SHIM(d3dx9_43_D3DXCompileShader, 10) {
    if (ARG(8))
        wr32(ARG(8), 0);
    if (ARG(7))
        wr32(ARG(7), 0);
    return 0x80004005u;
}
SHIM(d3dx9_43_D3DXDisassembleShader, 4) {
    if (ARG(3))
        wr32(ARG(3), 0);
    return 0x80004005u;
}
SHIM(d3dx9_43_D3DXPreprocessShader, 6) {
    if (ARG(4))
        wr32(ARG(4), 0);
    if (ARG(5))
        wr32(ARG(5), 0);
    return 0x80004005u;
}
SHIM(d3dx11_43_D3DX11CheckVersion, 2) {
    return 1;
}
SHIM(d3dcompiler_43_D3DCompile, 11) {
    if (ARG(9))
        wr32(ARG(9), 0);
    if (ARG(10))
        wr32(ARG(10), 0);
    return 0x80004005u;
}
SHIM(d3dcompiler_43_D3DPreprocess, 7) {
    if (ARG(5))
        wr32(ARG(5), 0);
    if (ARG(6))
        wr32(ARG(6), 0);
    return 0x80004005u;
}
SHIM(d3dcompiler_43_D3DReflect, 4) {
    if (ARG(3))
        wr32(ARG(3), 0);
    return 0x80004005u;
}
SHIM(d3d9_D3DPERF_BeginEvent, 2) {
    return 0;
}
SHIM(d3d9_D3DPERF_EndEvent, 0) {
    return 0;
}

// ---- GDI drawing the game does for its own windows (splash, browser surfaces): accepted, nothing drawn ----
WEAK_SHIM(gdi32_CreateDIBSection, 6) {
    if (ARG(3))
        wr32(ARG(3), 0);
    return 0;
}
WEAK_SHIM(gdi32_CreatePen, 3) {
    return 0x30001;
}
WEAK_SHIM(gdi32_CreateSolidBrush, 1) {
    return 0x30002;
}
WEAK_SHIM(gdi32_CreateRectRgn, 4) {
    return 0x30003;
}
WEAK_SHIM(gdi32_GdiFlush, 0) {
    return 1;
}
WEAK_SHIM(gdi32_LineTo, 3) {
    return 1;
}
WEAK_SHIM(gdi32_MoveToEx, 4) {
    if (ARG(3)) {
        wr32(ARG(3), 0);
        wr32(ARG(3) + 4, 0);
    }
    return 1;
}
SHIM(gdi32_OffsetViewportOrgEx, 4) {
    return 1;
}
SHIM(gdi32_SetViewportOrgEx, 4) {
    return 1;
}
WEAK_SHIM(gdi32_Rectangle, 5) {
    return 1;
}
WEAK_SHIM(gdi32_SelectClipRgn, 2) {
    return 2;   // SIMPLEREGION
}
WEAK_SHIM(gdi32_SetMapMode, 2) {
    return 1;
}
WEAK_SHIM(user32_DrawTextExW, 6) {
    return 0;
}
WEAK_SHIM(user32_FillRect, 3) {
    return 1;
}
WEAK_SHIM(user32_FrameRect, 3) {
    return 1;
}
WEAK_SHIM(user32_InvertRect, 2) {
    return 1;
}
SHIM(msimg32_AlphaBlend, 11) {
    return 1;
}

// ---- the rest ----
SHIM(advapi32_RegCreateKeyExA, 9) {
    return 5;   // ERROR_ACCESS_DENIED: nothing is written to a registry
}
SHIM(advapi32_RegSetValueExA, 6) {
    return 6;   // ERROR_INVALID_HANDLE
}
SHIM(powrprof_CallNtPowerInformation, 5) {
    return 0xC0000001u;
}
