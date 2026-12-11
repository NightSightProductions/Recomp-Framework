// cudart64_40_17.dll (the CUDA 4.0 runtime) with no CUDA device, for a game that imports it (FW_OPTIONAL += cuda).
//
// An engine may transcode textures on an NVIDIA GPU. A Mac has no CUDA device, so this is a runtime that finds none,
// and the engine uses its CPU path, as on a PC without an NVIDIA GPU. The CRT's static initializers register the
// kernels, textures and variables in .nvFatBi, so registration has to succeed; every query after that reports
// cudaErrorNoDevice, allocations fail, and freeing or destroying succeeds.
#include "rt.h"

#define cudaSuccess 0
#define cudaErrorMemoryAllocation 2
#define cudaErrorNoDevice 38

#define CUDA_4_0_VERSION 4000

// The first call that finds no device says so in the log.
static uint32_t no_device(const char *function) {
    static int logged;
    if (!logged++)
        rt_log("[cuda] %s: no CUDA device (CPU path)\n", function);
    return cudaErrorNoDevice;
}

static void clear_output(uint64_t pointer) {
    if (pointer)
        *(uint64_t *)PTR(pointer) = 0;
}

// ---- static registration (CRT initializers and atexit) ----

static uint64_t fat_binary_handle[4];

void I_cudart64_40_17_dll___cudaRegisterFatBinary(CPU *c) {
    RET(G(fat_binary_handle));
}

void I_cudart64_40_17_dll___cudaUnregisterFatBinary(CPU *c) {
    (void)c;
}

void I_cudart64_40_17_dll___cudaRegisterFunction(CPU *c) {
    (void)c;
}

void I_cudart64_40_17_dll___cudaRegisterVar(CPU *c) {
    (void)c;
}

void I_cudart64_40_17_dll___cudaRegisterTexture(CPU *c) {
    (void)c;
}

// struct cudaChannelFormatDesc { int x, y, z, w; enum cudaChannelFormatKind f; } cudaCreateChannelDesc(x, y, z, w, f)
// 20 bytes: returned through a hidden pointer in rcx, so the arguments start at rdx, and rax returns the pointer.
void I_cudart64_40_17_dll_cudaCreateChannelDesc(CPU *c) {
    int32_t *description = PTR(A0);
    description[0] = (int32_t)A1;
    description[1] = (int32_t)A2;
    description[2] = (int32_t)A3;
    description[3] = (int32_t)AN(4);
    description[4] = (int32_t)AN(5);
    RET(A0);
}

// ---- device and version queries ----

void I_cudart64_40_17_dll_cudaGetDeviceCount(CPU *c) {
    uint32_t result = no_device("cudaGetDeviceCount");
    if (A0)
        *(int32_t *)PTR(A0) = 0;
    RET(result);
}

void I_cudart64_40_17_dll_cudaDriverGetVersion(CPU *c) {
    if (A0)
        *(int32_t *)PTR(A0) = 0;
    RET(cudaSuccess);
}

void I_cudart64_40_17_dll_cudaRuntimeGetVersion(CPU *c) {
    if (A0)
        *(int32_t *)PTR(A0) = CUDA_4_0_VERSION;
    RET(cudaSuccess);
}

void I_cudart64_40_17_dll_cudaGetLastError(CPU *c) {
    RET(cudaSuccess);
}

void I_cudart64_40_17_dll_cudaGetErrorString(CPU *c) {
    static const char no_device_text[] = "no CUDA-capable device is detected";
    static const char other_text[] = "CUDA is not available";
    RET(G((uint32_t)A0 == cudaErrorNoDevice ? no_device_text : other_text));
}

void I_cudart64_40_17_dll_cudaGetDeviceProperties(CPU *c) {
    RET(no_device("cudaGetDeviceProperties"));
}

void I_cudart64_40_17_dll_cudaSetDeviceFlags(CPU *c) {
    RET(no_device("cudaSetDeviceFlags"));
}

void I_cudart64_40_17_dll_cudaGLSetGLDevice(CPU *c) {
    RET(no_device("cudaGLSetGLDevice"));
}

void I_cudart64_40_17_dll_cudaFuncGetAttributes(CPU *c) {
    RET(no_device("cudaFuncGetAttributes"));
}

void I_cudart64_40_17_dll_cudaDeviceReset(CPU *c) {
    RET(cudaSuccess);
}

void I_cudart64_40_17_dll_cudaThreadSynchronize(CPU *c) {
    RET(cudaSuccess);
}

// ---- memory: allocations fail, frees succeed ----

void I_cudart64_40_17_dll_cudaMalloc(CPU *c) {
    clear_output(A0);
    RET(cudaErrorMemoryAllocation);
}

void I_cudart64_40_17_dll_cudaMallocArray(CPU *c) {
    clear_output(A0);
    RET(cudaErrorMemoryAllocation);
}

void I_cudart64_40_17_dll_cudaHostAlloc(CPU *c) {
    clear_output(A0);
    RET(cudaErrorMemoryAllocation);
}

void I_cudart64_40_17_dll_cudaHostGetDevicePointer(CPU *c) {
    clear_output(A0);
    RET(cudaErrorNoDevice);
}

void I_cudart64_40_17_dll_cudaFree(CPU *c) {
    RET(cudaSuccess);
}

void I_cudart64_40_17_dll_cudaFreeHost(CPU *c) {
    RET(cudaSuccess);
}

void I_cudart64_40_17_dll_cudaMemcpyAsync(CPU *c) {
    RET(no_device("cudaMemcpyAsync"));
}

void I_cudart64_40_17_dll_cudaMemcpy2DToArray(CPU *c) {
    RET(no_device("cudaMemcpy2DToArray"));
}

void I_cudart64_40_17_dll_cudaBindTextureToArray(CPU *c) {
    RET(no_device("cudaBindTextureToArray"));
}

// ---- streams, events, launches and OpenGL interop ----

void I_cudart64_40_17_dll_cudaStreamCreate(CPU *c) {
    clear_output(A0);
    RET(cudaErrorNoDevice);
}

void I_cudart64_40_17_dll_cudaEventCreate(CPU *c) {
    clear_output(A0);
    RET(cudaErrorNoDevice);
}

void I_cudart64_40_17_dll_cudaStreamDestroy(CPU *c) {
    RET(cudaSuccess);
}

void I_cudart64_40_17_dll_cudaEventDestroy(CPU *c) {
    RET(cudaSuccess);
}

void I_cudart64_40_17_dll_cudaEventRecord(CPU *c) {
    RET(no_device("cudaEventRecord"));
}

void I_cudart64_40_17_dll_cudaEventQuery(CPU *c) {
    RET(no_device("cudaEventQuery"));
}

void I_cudart64_40_17_dll_cudaEventSynchronize(CPU *c) {
    RET(no_device("cudaEventSynchronize"));
}

void I_cudart64_40_17_dll_cudaEventElapsedTime(CPU *c) {
    if (A0)
        *(float *)PTR(A0) = 0;
    RET(cudaErrorNoDevice);
}

void I_cudart64_40_17_dll_cudaConfigureCall(CPU *c) {
    RET(no_device("cudaConfigureCall"));
}

void I_cudart64_40_17_dll_cudaSetupArgument(CPU *c) {
    RET(no_device("cudaSetupArgument"));
}

void I_cudart64_40_17_dll_cudaLaunch(CPU *c) {
    RET(no_device("cudaLaunch"));
}

void I_cudart64_40_17_dll_cudaGraphicsGLRegisterBuffer(CPU *c) {
    clear_output(A0);
    RET(cudaErrorNoDevice);
}

void I_cudart64_40_17_dll_cudaGraphicsMapResources(CPU *c) {
    RET(no_device("cudaGraphicsMapResources"));
}

void I_cudart64_40_17_dll_cudaGraphicsUnmapResources(CPU *c) {
    RET(no_device("cudaGraphicsUnmapResources"));
}

void I_cudart64_40_17_dll_cudaGraphicsResourceGetMappedPointer(CPU *c) {
    clear_output(A0);
    RET(cudaErrorNoDevice);
}
