// cudart32_41_22.dll (the CUDA 4.1 runtime) with no CUDA device, for a game that imports it (FW_OPTIONAL += cuda).
//
// PhysX can run its simulation on an NVIDIA GPU. A Mac has no CUDA device, so this is a runtime that finds none, and
// PhysX keeps its CPU path, as on a PC without an NVIDIA GPU. The static initializers of the DLL that uses it register
// their kernels, textures and variables, so registration has to succeed; everything after that reports
// cudaErrorNoDevice. The functions are stdcall and pop their real argument count.
#include <string.h>
#include "rt32.h"

#define cudaErrorNoDevice 38
#define CUDA_CHANNEL_FORMAT_DESC_SIZE 20   // cudaChannelFormatDesc: x, y, z, w, kind

// ---- static registration (the using DLL's initializers) ----

// the handle its initializers pass back to the other registration calls: any non-NULL block will do
SHIM(cudart32_41_22___cudaRegisterFatBinary, 1) {
    static uint32_t handle;
    if (!handle)
        handle = gcalloc(1, 16);
    return handle;
}
SHIM(cudart32_41_22___cudaUnregisterFatBinary, 1) {
    return 0;
}
SHIM(cudart32_41_22___cudaRegisterFunction, 10) {
    return 0;
}
SHIM(cudart32_41_22___cudaRegisterVar, 8) {
    return 0;
}
SHIM(cudart32_41_22___cudaRegisterTexture, 7) {
    return 0;
}

// ---- errors ----

SHIM(cudart32_41_22_cudaGetLastError, 0) {
    return cudaErrorNoDevice;
}
SHIM(cudart32_41_22_cudaGetErrorString, 1) {
    static uint32_t message;
    if (!message)
        message = gstrdup("no CUDA-capable device is detected");
    return message;
}

// cudaCreateChannelDesc(x, y, z, w, kind) returns a struct: the caller's result pointer comes first. An empty
// descriptor, since nothing will be bound with it.
SHIM(cudart32_41_22_cudaCreateChannelDesc, 6) {
    uint32_t result = ARG(0);
    if (result)
        memset(G2H(result), 0, CUDA_CHANNEL_FORMAT_DESC_SIZE);
    return result;
}

// ---- everything else: no device ----

#define CUDA_NO_DEVICE(name, argument_count)                                                                           \
    SHIM(cudart32_41_22_##name, argument_count) {                                                                      \
        return cudaErrorNoDevice;                                                                                      \
    }
CUDA_NO_DEVICE(cudaBindTexture, 5)
CUDA_NO_DEVICE(cudaConfigureCall, 8)
CUDA_NO_DEVICE(cudaEventCreate, 1)
CUDA_NO_DEVICE(cudaEventElapsedTime, 3)
CUDA_NO_DEVICE(cudaEventQuery, 1)
CUDA_NO_DEVICE(cudaEventRecord, 2)
CUDA_NO_DEVICE(cudaEventSynchronize, 1)
CUDA_NO_DEVICE(cudaFree, 1)
CUDA_NO_DEVICE(cudaFreeHost, 1)
CUDA_NO_DEVICE(cudaGetDeviceProperties, 2)
CUDA_NO_DEVICE(cudaLaunch, 1)
CUDA_NO_DEVICE(cudaMalloc, 2)
CUDA_NO_DEVICE(cudaMallocHost, 2)
CUDA_NO_DEVICE(cudaMemcpy, 4)
CUDA_NO_DEVICE(cudaMemcpyAsync, 5)
CUDA_NO_DEVICE(cudaMemcpyToSymbolAsync, 6)
CUDA_NO_DEVICE(cudaMemset, 3)
CUDA_NO_DEVICE(cudaSetupArgument, 3)
CUDA_NO_DEVICE(cudaThreadSynchronize, 0)
CUDA_NO_DEVICE(cudaUnbindTexture, 1)
