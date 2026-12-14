// How a D3DCompile call becomes a vkd3d-shader compile, and the key a compile's result is cached under. Shared by
// the runtime (d3dcompiler32.c, compiling when the game asks) and the build tool (tools/hlsl_precompile.c, compiling
// ahead of time into the app's cache), so the two always compile the same way and agree on keys.
//
// Plain C over vkd3d_shader.h: no runtime types, so the host tool includes it as it is.
#pragma once
#include <stdint.h>
#include <string.h>
#include <vkd3d_shader.h>

// D3DCOMPILE_* flags this file reads (d3dcompiler.h)
#define HLSL_D3DCOMPILE_DEBUG 0x1u
#define HLSL_D3DCOMPILE_PACK_MATRIX_ROW_MAJOR 0x8u
#define HLSL_D3DCOMPILE_PACK_MATRIX_COLUMN_MAJOR 0x10u
#define HLSL_D3DCOMPILE_ENABLE_BACKWARDS_COMPATIBILITY 0x1000u
#define HLSL_D3DCOMPILE_EFFECT_CHILD_EFFECT 0x1u   // effect flags (Flags2)

// the vkd3d API this file and d3dcompiler32.c are written against (vkd3d keeps older behaviour for older versions)
#define HLSL_VKD3D_API_VERSION VKD3D_SHADER_API_VERSION_1_19

// The target a profile compiles to: shader model 1-3 profiles to D3D bytecode, effects to FX, the rest (4.0 and up) to
// DXBC. Returns 0 for the fx_4_x effects, which also need a DXBC container (not supported here).
static inline enum vkd3d_shader_target_type hlsl_target(const char *profile) {
    static const char *const bytecode[] = { "vs_1_", "vs_2_", "vs_3_", "ps_1_", "ps_2_", "ps_3_",
                                            "vs.1.", "vs.2.", "vs.3.", "ps.1.", "ps.2.", "ps.3.", "tx_1_" };
    for (unsigned k = 0; k < sizeof bytecode / sizeof *bytecode; k++)
        if (!strncmp(profile, bytecode[k], strlen(bytecode[k])))
            return VKD3D_SHADER_TARGET_D3D_BYTECODE;
    if (!strcmp(profile, "fx_2_0") || !strcmp(profile, "fx_5_0"))
        return VKD3D_SHADER_TARGET_FX;
    if (!strncmp(profile, "fx_4_", 5))
        return 0;
    return VKD3D_SHADER_TARGET_DXBC_TPF;
}

// The compile options for D3DCompile's Flags1 and Flags2, as d3dcompiler_43 (version 43) maps them onto vkd3d.
// `options` has room for HLSL_MAX_OPTIONS; returns how many were filled.
#define HLSL_MAX_OPTIONS 5
static inline unsigned hlsl_options(uint32_t flags, uint32_t effect_flags,
                                    struct vkd3d_shader_compile_option *options) {
    unsigned count = 0;
    options[count++] = (struct vkd3d_shader_compile_option){ VKD3D_SHADER_COMPILE_OPTION_API_VERSION,
                                                             HLSL_VKD3D_API_VERSION };
    if (!(flags & HLSL_D3DCOMPILE_DEBUG))
        options[count++] = (struct vkd3d_shader_compile_option){ VKD3D_SHADER_COMPILE_OPTION_STRIP_DEBUG, 1 };
    if (flags & (HLSL_D3DCOMPILE_PACK_MATRIX_ROW_MAJOR | HLSL_D3DCOMPILE_PACK_MATRIX_COLUMN_MAJOR))
        options[count++] = (struct vkd3d_shader_compile_option){
            VKD3D_SHADER_COMPILE_OPTION_PACK_MATRIX_ORDER, (flags & HLSL_D3DCOMPILE_PACK_MATRIX_ROW_MAJOR)
                                                               ? VKD3D_SHADER_COMPILE_OPTION_PACK_MATRIX_ROW_MAJOR
                                                               : VKD3D_SHADER_COMPILE_OPTION_PACK_MATRIX_COLUMN_MAJOR
        };
    if (flags & HLSL_D3DCOMPILE_ENABLE_BACKWARDS_COMPATIBILITY)
        options[count++] = (struct vkd3d_shader_compile_option){
            VKD3D_SHADER_COMPILE_OPTION_BACKWARD_COMPATIBILITY,
            VKD3D_SHADER_COMPILE_OPTION_BACKCOMPAT_MAP_SEMANTIC_NAMES
        };
    if (effect_flags & HLSL_D3DCOMPILE_EFFECT_CHILD_EFFECT)
        options[count++] = (struct vkd3d_shader_compile_option){ VKD3D_SHADER_COMPILE_OPTION_CHILD_EFFECT, 1 };
    return count;
}

// ---- the cache key: FNV-1a (64-bit) over everything that decides the compiled bytes ----
// The source name is left out: with debug information stripped it doesn't reach the result. A cache built by a
// different vkd3d (or with different settings in this file) must not be used: HLSL_CACHE_VERSION names this file's
// settings, and the cache file also records the vkd3d version that compiled it.
#define HLSL_CACHE_MAGIC "HLSLCACHE"
#define HLSL_CACHE_VERSION 1u

static inline uint64_t hlsl_hash(uint64_t hash, const void *data, size_t size) {
    const uint8_t *bytes = data;
    for (size_t k = 0; k < size; k++)
        hash = (hash ^ bytes[k]) * 0x100000001b3ull;
    return hash;
}
static inline uint64_t hlsl_hash_string(uint64_t hash, const char *text) {
    return hlsl_hash(hash, text ? text : "", (text ? strlen(text) : 0) + 1);   // with its terminator
}
// macros: `count` name/value pairs, in the order given
static inline uint64_t hlsl_key(const void *source, size_t size, const char *entry, const char *profile,
                                uint32_t flags, uint32_t effect_flags, const struct vkd3d_shader_macro *macros,
                                unsigned count) {
    uint64_t hash = 0xcbf29ce484222325ull;
    uint32_t sizes[2] = { (uint32_t)size, count };
    hash = hlsl_hash(hash, sizes, sizeof sizes);
    hash = hlsl_hash(hash, source, size);
    hash = hlsl_hash_string(hash, entry);
    hash = hlsl_hash_string(hash, profile);
    uint32_t words[3] = { flags, effect_flags, HLSL_CACHE_VERSION };
    hash = hlsl_hash(hash, words, sizeof words);
    for (unsigned k = 0; k < count; k++) {
        hash = hlsl_hash_string(hash, macros[k].name);
        hash = hlsl_hash_string(hash, macros[k].value);
    }
    return hash;
}

// Cache file: HLSL_CACHE_MAGIC (9 bytes), u32 HLSL_CACHE_VERSION, a NUL-terminated vkd3d version string, u32 entry
// count, then per entry: u64 key, u32 size, `size` bytes of compiled shader. Little-endian.
