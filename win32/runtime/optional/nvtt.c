// NVIDIA Texture Tools (nvtt.dll) that compresses nothing, for a game that imports it (FW_OPTIONAL += nvtt).
//
// The library's classes are thiscall with one private pointer: the constructors leave it NULL, the setters accept
// anything, and process() reports failure, so a game that compresses textures at run time keeps the ones it has.
// Each function pops its real argument count.
#include "rt32.h"

// a constructor: the object's private pointer is NULL; returns `this`
#define NVTT_CONSTRUCTOR(symbol)                                                                                       \
    SHIM(nvtt_##symbol, 0) {                                                                                           \
        wr32(c->ecx, 0);                                                                                               \
        return c->ecx;                                                                                                 \
    }
// any other method: does nothing and returns 0 (false from process(), a size of 0 from estimateSize())
#define NVTT_NOTHING(symbol, argument_count)                                                                           \
    SHIM(nvtt_##symbol, argument_count) {                                                                              \
        return 0;                                                                                                      \
    }

NVTT_CONSTRUCTOR(__0CompressionOptions_nvtt__QAE_XZ)
NVTT_CONSTRUCTOR(__0Compressor_nvtt__QAE_XZ)
NVTT_CONSTRUCTOR(__0InputOptions_nvtt__QAE_XZ)
NVTT_CONSTRUCTOR(__0OutputOptions_nvtt__QAE_XZ)
NVTT_NOTHING(__1CompressionOptions_nvtt__QAE_XZ, 0)
NVTT_NOTHING(__1Compressor_nvtt__QAE_XZ, 0)
NVTT_NOTHING(__1InputOptions_nvtt__QAE_XZ, 0)
NVTT_NOTHING(__1OutputOptions_nvtt__QAE_XZ, 0)
NVTT_NOTHING(_enableCudaAcceleration_Compressor_nvtt__QAEX_N_Z, 1)
NVTT_NOTHING(_estimateSize_Compressor_nvtt__QBEHABUInputOptions_2_ABUCompressionOptions_2__Z, 2)
NVTT_NOTHING(_process_Compressor_nvtt__QBE_NABUInputOptions_2_ABUCompressionOptions_2_ABUOutputOptions_2__Z, 3)
NVTT_NOTHING(_setColorWeights_CompressionOptions_nvtt__QAEXMMMM_Z, 4)
NVTT_NOTHING(_setErrorHandler_OutputOptions_nvtt__QAEXPAUErrorHandler_2__Z, 1)
NVTT_NOTHING(_setFormat_CompressionOptions_nvtt__QAEXW4Format_2__Z, 1)
NVTT_NOTHING(_setFormat_InputOptions_nvtt__QAEXW4InputFormat_2__Z, 1)
NVTT_NOTHING(_setGamma_InputOptions_nvtt__QAEXMM_Z, 2)
NVTT_NOTHING(_setMipmapData_InputOptions_nvtt__QAE_NPBXHHHHH_Z, 6)
NVTT_NOTHING(_setMipmapGeneration_InputOptions_nvtt__QAEX_NH_Z, 2)
NVTT_NOTHING(_setNormalMap_InputOptions_nvtt__QAEX_N_Z, 1)
NVTT_NOTHING(_setOutputHandler_OutputOptions_nvtt__QAEXPAUOutputHandler_2__Z, 1)
NVTT_NOTHING(_setOutputHeader_OutputOptions_nvtt__QAEX_N_Z, 1)
NVTT_NOTHING(_setQuality_CompressionOptions_nvtt__QAEXW4Quality_2__Z, 1)
NVTT_NOTHING(_setTextureLayout_InputOptions_nvtt__QAEXW4TextureType_2_HHH_Z, 4)
NVTT_NOTHING(_setWrapMode_InputOptions_nvtt__QAEXW4WrapMode_2__Z, 1)
