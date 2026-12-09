// Native Metal renderer backend (mtl_render.h). One render thread drives state and draws; textures can be created
// and uploaded from any thread.
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include <string.h>
#include <stdlib.h>
#include "rt32.h"
#include "mtl_render.h"

id<MTLDevice> rt_metal_device(void);
void *rt_window_layer(uint32_t hwnd);
void *rt_cocoa_create_window(uint32_t hwnd, const char *title, int w, int h);

#define FRAMES_IN_FLIGHT 3
#define UPLOAD_RING_SIZE (24u << 20)   // per-frame upload ring (constants)
#define MAX_TEXTURES 65536

static id<MTLDevice> device;
static int tex_live, tex_made, tex_freed;   // textures (stats line)
static id<MTLCommandQueue> queue;
static id<MTLBuffer> guest;   // the whole guest window
static int active;
static int shadow_on = -1;
static id<MTLLibrary> shader_library, builtin_library;
static const Sm3ShaderInfo *shaders;
static int shader_count;
static NSMutableDictionary<NSString *, id<MTLFunction>> *functions;

// ---------------- init ----------------
static void wrap_guest(void *base, uint64_t size) {
    device = rt_metal_device();
    if (!device)
        return;
    guest = [device newBufferWithBytesNoCopy:base
                                      length:size
                                     options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked
                                 deallocator:nil];
    if (!guest) {
        rt_log("[mtl] couldn't wrap the guest window as a Metal buffer");
        return;
    }
    queue = [device newCommandQueueWithMaxCommandBufferCount:16];
    active = 1;
    rt_log("[mtl] %s, guest window wrapped (%llu MiB max buffer)", device.name.UTF8String,
           (unsigned long long)(device.maxBufferLength >> 20));
}
void mtlr_init(void) {
    rt_guest_window_hook = wrap_guest;
}
// only the device, for tools that load shaders without running a game (an installer compiling them once)
int mtlr_init_shaders_only(void) {
    device = rt_metal_device();
    if (!device)
        return 0;
    active = 1;
    return 1;
}
int mtlr_active(void) {
    return active;
}
int mtlr_shadow(void) {
    if (shadow_on < 0) {
        const char *setting = getenv("RT_METAL_SHADOW");
        shadow_on = setting && *setting && *setting != '0';
#ifdef RT_NO_D3D9_BRIDGE
        if (shadow_on)
            rt_log("[mtl] RT_METAL_SHADOW needs the d3d9 bridge (D3D9_BACKEND=dxvk): ignored");
        shadow_on = 0;
#endif
    }
    return shadow_on;
}

static const char *builtin_src =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "struct CV { float4 p [[position]]; };\n"
    "vertex CV clear_vs(uint v [[vertex_id]], constant float &z [[buffer(0)]]) {"
    "  float2 q = float2((v << 1) & 2, v & 2); CV o; o.p = float4(q * float2(2, -2) + float2(-1, 1), z, 1); return o; "
    "}\n"
    "struct CF { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; float4 c2 [[color(2)]]; float4 c3 [[color(3)]]; };\n"
    "fragment CF clear_ps(CV i [[stage_in]], constant float4 &c [[buffer(0)]]) { CF o; o.c0 = o.c1 = o.c2 = o.c3 = c; "
    "return o; }\n"
    "struct BV { float4 p [[position]]; float2 t; };\n"
    "vertex BV blit_vs(uint v [[vertex_id]], constant float4 &r [[buffer(0)]]) {"
    "  float2 q = float2((v << 1) & 2, v & 2); BV o; o.p = float4(q * float2(2, -2) + float2(-1, 1), 0, 1);"
    "  o.t = mix(r.xy, r.zw, q); return o; }\n"
    "fragment float4 red_ps() { return float4(1, 0, 0, 1); }\n"
    "fragment float4 gamma_ps(BV i [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], constant "
    "float4 *lut [[buffer(0)]]) {"
    "  float4 c = t.sample(s, i.t); float3 x = saturate(c.rgb) * 255.0; float3 f = fract(x); uint3 k = uint3(x);"
    "  uint3 k1 = min(k + 1, uint3(255));"
    "  return float4(mix(lut[k.r].r, lut[k1.r].r, f.r), mix(lut[k.g].g, lut[k1.g].g, f.g), mix(lut[k.b].b, "
    "lut[k1.b].b, f.b), c.a); }\n"
    "fragment float4 blit_ps(BV i [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return "
    "t.sample(s, i.t); }\n";

static void load_source_batches(const char *dir);
static NSMutableDictionary<NSString *, id<MTLLibrary>> *batch_library;
static NSMutableDictionary<NSString *, NSString *> *batch_function_name;
static int batches_pending;
void mtlr_load_shaders(const char *path, const Sm3ShaderInfo *table, int count) {
    if (!active)
        return;
    NSError *error = nil;
    BOOL is_folder = NO;
    if ([[NSFileManager defaultManager] fileExistsAtPath:@(path) isDirectory:&is_folder] && is_folder)
        load_source_batches(path);
    else {
        shader_library = [device newLibraryWithURL:[NSURL fileURLWithPath:@(path)] error:&error];
        if (!shader_library)
            rt_fatal("[mtl] can't load %s: %s", path, error.localizedDescription.UTF8String);
    }
    builtin_library = [device newLibraryWithSource:@(builtin_src) options:nil error:&error];
    if (!builtin_library)
        rt_fatal("[mtl] builtin shaders: %s", error.localizedDescription.UTF8String);
    Sm3ShaderInfo *sorted = malloc(sizeof *sorted * (size_t)count);
    memcpy(sorted, table, sizeof *sorted * (size_t)count);
    qsort_b(sorted, (size_t)count, sizeof *sorted, ^int(const void *left, const void *right) {
        uint32_t left_hash = ((const Sm3ShaderInfo *)left)->hash;
        uint32_t right_hash = ((const Sm3ShaderInfo *)right)->hash;
        return left_hash < right_hash ? -1 : left_hash > right_hash;
    });
    shaders = sorted;
    shader_count = count;
    functions = [NSMutableDictionary new];
    rt_log("[mtl] %d shaders from %s", count, path);
}
// shaders converted while the game runs (not in the build's metallib): open-addressed by hash
#define MAX_RUNTIME_SHADERS 16384
static Sm3ShaderInfo *runtime_shaders;
static uint32_t runtime_shader_count;
static pthread_mutex_t shaders_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t shader_compiled = PTHREAD_COND_INITIALIZER;   // a run-time compile finished
static NSMutableDictionary<NSString *, NSNumber *> *pending;   // run-time compiles in flight
static NSMutableDictionary<NSString *, id<MTLLibrary>>
    *runtime_libraries;   // the library of each run-time compiled shader
static NSMutableDictionary<NSString *, id<MTLFunction>> *no_alpha;   // pixel functions specialized without alpha test
static double now_ms_early(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1e3 + now.tv_nsec / 1e6;
}
// Shaders as Metal source (no offline Metal compiler at build time: tools/msl_batches.py): a folder of batch_*.metal,
// each holding many shaders in namespaces of their own (their functions are "bN::<name>"). They're compiled in the
// background at startup, all batches at once; a function waits only while batches are still compiling. macOS caches
// compiled source, so this costs about a minute once (an installer can do it: mtlr_wait_shaders) and nothing after.
// batch_library: plain function name -> its batch's library; batch_function_name: -> "bN::name"
static double batches_start_ms;
static void load_source_batches(const char *folder) {
    NSArray *files = [[[NSFileManager defaultManager] contentsOfDirectoryAtPath:@(folder) error:nil]
        sortedArrayUsingSelector:@selector(compare:)];
    batch_library = [NSMutableDictionary new];
    batch_function_name = [NSMutableDictionary new];
    batches_start_ms = now_ms_early();
    NSMutableArray<NSString *> *batches = [NSMutableArray new];
    NSMutableArray<NSString *> *names = [NSMutableArray new];
    for (NSString *file_name in files) {
        if (![file_name hasPrefix:@"batch_"] || ![file_name hasSuffix:@".metal"])
            continue;
        NSString *source = [NSString stringWithContentsOfFile:[@(folder) stringByAppendingPathComponent:file_name]
                                                     encoding:NSUTF8StringEncoding
                                                        error:nil];
        if (source) {
            [batches addObject:source];
            [names addObject:file_name];
        }
    }
    pthread_mutex_lock(&shaders_mutex);
    batches_pending = (int)batches.count;
    // all counted before the first compile starts: a cached batch finishes at once
    pthread_mutex_unlock(&shaders_mutex);
    rt_log("[mtl] compiling %d shader source batches from %s", batches_pending, folder);
    for (NSUInteger i = 0; i < batches.count; i++) {
        NSString *source = batches[i];
        NSString *file_name = names[i];
        [device newLibraryWithSource:source
                             options:[MTLCompileOptions new]
                   completionHandler:^(id<MTLLibrary> library, NSError *error) {
                       pthread_mutex_lock(&shaders_mutex);
                       if (library)
                           for (NSString *qualified in library.functionNames) {
                               NSRange separator = [qualified rangeOfString:@"::" options:NSBackwardsSearch];
                               NSString *plain = separator.location == NSNotFound
                                                     ? qualified
                                                     : [qualified substringFromIndex:separator.location + 2];
                               batch_library[plain] = library;
                               batch_function_name[plain] = qualified;
                           }
                       else
                           rt_log("[mtl] %s: %s", file_name.UTF8String, error.localizedDescription.UTF8String);
                       if (--batches_pending == 0)
                           rt_log("[mtl] shader sources compiled (%.1f s)", (now_ms_early() - batches_start_ms) / 1000);
                       pthread_cond_broadcast(&shader_compiled);
                       pthread_mutex_unlock(&shaders_mutex);
                   }];
    }
}
void mtlr_wait_shaders(void) {
    pthread_mutex_lock(&shaders_mutex);
    while (batches_pending > 0)
        pthread_cond_wait(&shader_compiled, &shaders_mutex);
    pthread_mutex_unlock(&shaders_mutex);
}
const Sm3ShaderInfo *mtlr_shader_info(uint32_t hash) {
    int low = 0, high = shader_count - 1;   // sorted by hash at load
    while (low <= high) {
        int middle = (low + high) / 2;
        if (shaders[middle].hash == hash)
            return &shaders[middle];
        if (shaders[middle].hash < hash)
            low = middle + 1;
        else
            high = middle - 1;
    }
    if (!runtime_shaders)
        return NULL;
    for (uint32_t slot = hash & (MAX_RUNTIME_SHADERS - 1), probes = 0; probes < MAX_RUNTIME_SHADERS;
         slot = (slot + 1) & (MAX_RUNTIME_SHADERS - 1), probes++) {
        if (!runtime_shaders[slot].function)
            return NULL;
        if (runtime_shaders[slot].hash == hash)
            return &runtime_shaders[slot];
    }
    return NULL;
}
static id<MTLFunction> function(const Sm3ShaderInfo *shader) {
    NSString *name = @(shader->function);
    pthread_mutex_lock(&shaders_mutex);
    id<MTLFunction> found = functions[name];
    if (!found && shader_library) {
        found = [shader_library newFunctionWithName:name];
        if (found)
            functions[name] = found;
    }
    while (!found && batch_library) {   // source batches: its batch may still be compiling
        if (batch_library[name]) {
            found = [batch_library[name] newFunctionWithName:batch_function_name[name]];
            if (found)
                functions[name] = found;
            break;
        }
        if (batches_pending <= 0)
            break;
        pthread_cond_wait(&shader_compiled, &shaders_mutex);
    }
    while (!found && functions[name] == nil && pending[name]) {   // compiling
        pthread_cond_wait(&shader_compiled, &shaders_mutex);
        found = functions[name];
    }
    pthread_mutex_unlock(&shaders_mutex);
    if (!found) {
        static int logged;
        if (logged++ < 20)
            rt_log("[mtl] no function %s", shader->function);
    }
    return found;
}
// a pixel function without its alpha test (function constant SM3_FC_ALPHA_TEST = false: no discard_fragment)
static id<MTLFunction> function_no_alpha(const Sm3ShaderInfo *shader) {
    id<MTLFunction> base = function(shader);
    if (!base || ![base.functionConstantsDictionary objectForKey:@"rn_alpha_test_fc"])
        return base;   // not guarded: as is
    NSString *name = @(shader->function);
    pthread_mutex_lock(&shaders_mutex);
    if (!no_alpha)
        no_alpha = [NSMutableDictionary new];
    id<MTLFunction> found = no_alpha[name];
    id<MTLLibrary> library = runtime_libraries[name] ?: batch_library[name] ?: shader_library;
    NSString *qualified_name = batch_function_name[name] ?: name;
    pthread_mutex_unlock(&shaders_mutex);
    if (found)
        return found;
    MTLFunctionConstantValues *constants = [MTLFunctionConstantValues new];
    bool off = false;
    [constants setConstantValue:&off type:MTLDataTypeBool atIndex:SM3_FC_ALPHA_TEST];
    NSError *error = nil;
    found = [library newFunctionWithName:qualified_name constantValues:constants error:&error];
    if (!found) {
        rt_log("[mtl] %s without alpha test: %s", shader->function, error.localizedDescription.UTF8String);
        return base;
    }
    pthread_mutex_lock(&shaders_mutex);
    no_alpha[name] = found;
    pthread_mutex_unlock(&shaders_mutex);
    return found;
}
// a shader the build didn't convert: SM3 -> MSL (sm3msl), compiled in the background, kept in <data dir>/shader_cache;
// its bytecode also goes to <data dir>/shaders, so the next `make shaders` builds it into the metallib
uint32_t mtlr_shader_add(const uint32_t *tokens, uint32_t ntokens) {
    uint32_t hash = sm3_hash(tokens, ntokens);
    if (!active || mtlr_shader_info(hash))
        return hash;
    char cache_folder[1100];
    char path[1200];
    snprintf(cache_folder, sizeof cache_folder, "%s/shader_cache_v2", rt_data_dir);
    mkdir(cache_folder, 0755);
    int is_vertex = (tokens[0] >> 16) == 0xFFFE;
    snprintf(path, sizeof path, "%s/%s_%08x", cache_folder, is_vertex ? "vs" : "ps", hash);
    Sm3ShaderInfo info;
    char *msl = NULL;
    NSString *metal_path = [NSString stringWithFormat:@"%s.metal", path];
    NSString *info_path = [NSString stringWithFormat:@"%s.info", path];
    NSData *info_data = [NSData dataWithContentsOfFile:info_path];
    NSString *cached = info_data.length == sizeof info
                           ? [NSString stringWithContentsOfFile:metal_path encoding:NSUTF8StringEncoding error:nil]
                           : nil;
    char name[32];
    snprintf(name, sizeof name, "%s_%08x", is_vertex ? "vs" : "ps", hash);
    {   // the bytecode, for the next `make shaders`
        char bytecode_path[1200];
        snprintf(bytecode_path, sizeof bytecode_path, "%s/shaders", rt_data_dir);
        mkdir(bytecode_path, 0755);
        snprintf(bytecode_path, sizeof bytecode_path, "%s/shaders/%s.bin", rt_data_dir, name);
        if (access(bytecode_path, R_OK))
            [[NSData dataWithBytes:tokens length:ntokens * 4] writeToFile:@(bytecode_path) atomically:YES];
    }
    if (cached) {
        memcpy(&info, info_data.bytes, sizeof info);
        info.function = strdup(name);
        msl = strdup(cached.UTF8String);
    } else {
        char error_text[256] = "";
        msl = sm3msl_convert(tokens, ntokens, &info, error_text, sizeof error_text);
        if (!msl) {
            rt_log("[mtl] shader %s: conversion failed: %s", name, error_text);
            return hash;
        }
        [@(msl) writeToFile:metal_path atomically:YES encoding:NSUTF8StringEncoding error:nil];
        Sm3ShaderInfo disk = info;
        disk.function = NULL;
        [[NSData dataWithBytes:&disk length:sizeof disk] writeToFile:info_path atomically:YES];
    }
    NSString *function_name = @(name);
    NSString *source = @(msl);
    free(msl);
    pthread_mutex_lock(&shaders_mutex);
    if (!runtime_shaders)
        runtime_shaders = calloc(MAX_RUNTIME_SHADERS, sizeof *runtime_shaders);
    if (!pending)
        pending = [NSMutableDictionary new];
    int added = 0;
    if (runtime_shader_count < MAX_RUNTIME_SHADERS / 2) {
        uint32_t slot = hash & (MAX_RUNTIME_SHADERS - 1);
        while (runtime_shaders[slot].function && runtime_shaders[slot].hash != hash)
            slot = (slot + 1) & (MAX_RUNTIME_SHADERS - 1);
        if (!runtime_shaders[slot].function) {
            pending[function_name] = @1;
            runtime_shaders[slot] = info;
            runtime_shaders[slot].function = strdup(name);
            runtime_shader_count++;
            added = 1;
        }
    }
    pthread_mutex_unlock(&shaders_mutex);
    if (added)
        [device newLibraryWithSource:source
                             options:[MTLCompileOptions new]
                   completionHandler:^(id<MTLLibrary> library, NSError *error) {
                       id<MTLFunction> compiled = [library newFunctionWithName:function_name];
                       if (!compiled)
                           rt_log("[mtl] shader %s: Metal compile failed: %s", function_name.UTF8String,
                                  error.localizedDescription.UTF8String);
                       pthread_mutex_lock(&shaders_mutex);
                       if (compiled) {
                           functions[function_name] = compiled;
                           if (!runtime_libraries)
                               runtime_libraries = [NSMutableDictionary new];
                           runtime_libraries[function_name] = library;
                       }
                       [pending removeObjectForKey:function_name];
                       pthread_cond_broadcast(&shader_compiled);
                       pthread_mutex_unlock(&shaders_mutex);
                   }];
    static int logged;
    if (logged++ < 3 || logged % 100 == 0)
        rt_log("[mtl] %u shaders converted at run time (%s)", runtime_shader_count, cached ? "cached" : "new");
    return hash;
}

// ---------------- textures ----------------
typedef struct {
    id<MTLTexture> tex, sample, srgb, target_srgb;   // sample: swizzled view; srgb: sRGB sampling view
    MtlTexDesc desc;
    int is_depth;
} Texture;
static Texture *textures;
static uint32_t texture_count = 1;   // handles are not reused
static pthread_mutex_t textures_mutex = PTHREAD_MUTEX_INITIALIZER;

static int is_depth_format(MTLPixelFormat format) {
    return format == MTLPixelFormatDepth32Float || format == MTLPixelFormatDepth16Unorm ||
           format == MTLPixelFormatDepth32Float_Stencil8 || format == MTLPixelFormatStencil8;
}
static MTLPixelFormat srgb_of(MTLPixelFormat format) {
    switch (format) {
    case MTLPixelFormatBGRA8Unorm:
        return MTLPixelFormatBGRA8Unorm_sRGB;
    case MTLPixelFormatRGBA8Unorm:
        return MTLPixelFormatRGBA8Unorm_sRGB;
    case MTLPixelFormatBC1_RGBA:
        return MTLPixelFormatBC1_RGBA_sRGB;
    case MTLPixelFormatBC2_RGBA:
        return MTLPixelFormatBC2_RGBA_sRGB;
    case MTLPixelFormatBC3_RGBA:
        return MTLPixelFormatBC3_RGBA_sRGB;
    default:
        return format;
    }
}
static Texture *texture_of(MtlTex handle) {
    return handle && handle < texture_count ? &textures[handle] : NULL;
}

MtlTex mtlr_tex_create(const MtlTexDesc *desc) {
    @autoreleasepool {
        if (!active)
            return 0;
        MTLTextureDescriptor *descriptor = [MTLTextureDescriptor new];
        descriptor.textureType = desc->type == MTLR_TEX_CUBE ? MTLTextureTypeCube
                                 : desc->type == MTLR_TEX_3D ? MTLTextureType3D
                                 : desc->samples > 1         ? MTLTextureType2DMultisample
                                                             : MTLTextureType2D;
        descriptor.pixelFormat = (MTLPixelFormat)desc->format;
        descriptor.width = desc->width;
        descriptor.height = desc->height;
        descriptor.depth = desc->type == MTLR_TEX_3D ? desc->depth : 1;
        descriptor.mipmapLevelCount = desc->levels ? desc->levels : 1;
        descriptor.sampleCount = desc->samples > 1 ? desc->samples : 1;
        descriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView |
                           ((desc->usage & MTLR_USE_TARGET) ? MTLTextureUsageRenderTarget : 0);
        descriptor.storageMode =
            (desc->usage & MTLR_USE_TARGET) || desc->samples > 1 ? MTLStorageModePrivate : MTLStorageModeShared;
        id<MTLTexture> metal_texture = [device newTextureWithDescriptor:descriptor];
        if (metal_texture) {
            tex_live++;
            tex_made++;
        }
        if (!metal_texture) {
            rt_log("[mtl] texture %ux%u format %u failed", desc->width, desc->height, desc->format);
            return 0;
        }
        pthread_mutex_lock(&textures_mutex);
        if (!textures)
            textures = calloc(MAX_TEXTURES, sizeof *textures);
        uint32_t handle = texture_count++;
        if (handle >= MAX_TEXTURES)
            rt_fatal("[mtl] too many textures");
        Texture *texture = &textures[handle];
        texture->tex = metal_texture;
        texture->desc = *desc;
        texture->is_depth = is_depth_format(descriptor.pixelFormat);
        static const MTLTextureSwizzle SWIZZLES[][4] = {
            { MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha },
            { MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleOne },
            { MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleOne },
            { MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleGreen },
            { MTLTextureSwizzleZero, MTLTextureSwizzleZero, MTLTextureSwizzleZero, MTLTextureSwizzleRed },
        };
        if (desc->swizzle && desc->swizzle < 5) {
            const MTLTextureSwizzle *swizzle = SWIZZLES[desc->swizzle];
            texture->sample =
                [metal_texture newTextureViewWithPixelFormat:descriptor.pixelFormat
                                                 textureType:descriptor.textureType
                                                      levels:NSMakeRange(0, descriptor.mipmapLevelCount)
                                                      slices:NSMakeRange(0, desc->type == MTLR_TEX_CUBE ? 6 : 1)
                                                     swizzle:MTLTextureSwizzleChannelsMake(swizzle[0], swizzle[1],
                                                                                           swizzle[2], swizzle[3])];
        } else
            texture->sample = metal_texture;
        pthread_mutex_unlock(&textures_mutex);
        return handle;
    }
}
static void drop_pending_clears(MtlTex handle);
void mtlr_tex_destroy(MtlTex handle) {
    {
        Texture *texture = texture_of(handle);
        if (texture && texture->tex) {
            tex_live--;
            tex_freed++;
            // RT_RN_CREATES=1: log each texture destroyed
            if (getenv("RT_RN_CREATES")) {
                rt_log("[mtl] destroy texture %u %ux%u", handle, (unsigned)texture->desc.width,
                       (unsigned)texture->desc.height);
            }
        }
    }
    drop_pending_clears(handle);
    pthread_mutex_lock(&textures_mutex);
    Texture *texture = texture_of(handle);
    if (texture) {
        texture->tex = nil;
        texture->sample = nil;
        texture->srgb = nil;
        texture->target_srgb = nil;
    }
    pthread_mutex_unlock(&textures_mutex);
}
const MtlTexDesc *mtlr_tex_desc(MtlTex handle) {
    Texture *texture = texture_of(handle);
    return texture ? &texture->desc : NULL;
}

static int block_bytes(MTLPixelFormat format, int *block_width) {
    *block_width = 1;
    switch (format) {
    case MTLPixelFormatBC1_RGBA:
    case MTLPixelFormatBC1_RGBA_sRGB:
    case MTLPixelFormatBC4_RUnorm:
        *block_width = 4;
        return 8;
    case MTLPixelFormatBC2_RGBA:
    case MTLPixelFormatBC3_RGBA:
    case MTLPixelFormatBC2_RGBA_sRGB:
    case MTLPixelFormatBC3_RGBA_sRGB:
    case MTLPixelFormatBC5_RGUnorm:
        *block_width = 4;
        return 16;
    case MTLPixelFormatR8Unorm:
    case MTLPixelFormatA8Unorm:
    case MTLPixelFormatStencil8:
        return 1;
    case MTLPixelFormatRG8Unorm:
    case MTLPixelFormatR16Unorm:
    case MTLPixelFormatR16Float:
    case MTLPixelFormatB5G6R5Unorm:
    case MTLPixelFormatA1BGR5Unorm:
    case MTLPixelFormatBGR5A1Unorm:
    case MTLPixelFormatABGR4Unorm:
    case MTLPixelFormatDepth16Unorm:
        return 2;
    case MTLPixelFormatRGBA16Float:
    case MTLPixelFormatRGBA16Unorm:
    case MTLPixelFormatRG32Float:
        return 8;
    case MTLPixelFormatRGBA32Float:
        return 16;
    case MTLPixelFormatDepth32Float_Stencil8:
        return 8;
    default:
        return 4;
    }
}
uint32_t mtlr_tex_level_size(MtlTex handle, int level, uint32_t *pitch, uint32_t *rows) {
    Texture *texture = texture_of(handle);
    if (!texture)
        return 0;
    int block_width;
    int block_size = block_bytes((MTLPixelFormat)texture->desc.format, &block_width);
    uint32_t width = texture->desc.width >> level;
    uint32_t height = texture->desc.height >> level;
    uint32_t depth = texture->desc.type == MTLR_TEX_3D ? texture->desc.depth >> level : 1;
    if (!width)
        width = 1;
    if (!height)
        height = 1;
    if (!depth)
        depth = 1;
    uint32_t blocks_wide = (width + block_width - 1) / block_width;
    uint32_t blocks_high = (height + block_width - 1) / block_width;
    if (pitch)
        *pitch = blocks_wide * block_size;
    if (rows)
        *rows = blocks_high;
    return blocks_wide * block_size * blocks_high * depth;
}
// uploads are copied to a staging buffer now and become blits in the render command stream at the next pass
// (flush_uploads): the GPU applies them after the earlier work that reads the texture, as D3D orders an unlock,
// instead of writing a texture an in-flight frame may be sampling
typedef struct {
    __unsafe_unretained id<MTLTexture> tex;
    void *buffer;
    int face, level;
    MTLRegion region;
    uint32_t pitch, slice;
} PendingUpload;
static NSMutableArray *upload_textures, *upload_buffers;   // keep the textures and staging buffers alive until encoded
static PendingUpload *uploads;
static int upload_count, upload_capacity;
static pthread_mutex_t uploads_mutex = PTHREAD_MUTEX_INITIALIZER;
static void queue_upload(Texture *texture, int face, int level, MTLRegion region, const void *data, uint32_t pitch,
                         uint32_t slice, NSUInteger bytes) {
    id<MTLBuffer> staging = [device newBufferWithBytes:data length:bytes options:MTLResourceStorageModeShared];
    pthread_mutex_lock(&uploads_mutex);
    if (!upload_textures) {
        upload_textures = [NSMutableArray new];
        upload_buffers = [NSMutableArray new];
    }
    if (upload_count == upload_capacity) {
        upload_capacity = upload_capacity ? upload_capacity * 2 : 256;
        uploads = realloc(uploads, sizeof *uploads * (size_t)upload_capacity);
    }
    [upload_textures addObject:texture->tex];
    [upload_buffers addObject:staging];
    uploads[upload_count++] =
        (PendingUpload){ texture->tex, (__bridge void *)staging, face, level, region, pitch, slice };
    pthread_mutex_unlock(&uploads_mutex);
}
static int pending_clears_exist(void);
static void apply_pending_clears_before_uploads(void);
static void apply_pending_clears(MtlTex handle);
static void flush_uploads(id<MTLCommandBuffer> commands) {
    if (!__atomic_load_n(&upload_count, __ATOMIC_ACQUIRE))
        return;
    if (pending_clears_exist())
        apply_pending_clears_before_uploads();   // a pending clear of an upload's texture comes first
    pthread_mutex_lock(&uploads_mutex);
    if (upload_count) {
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        for (int i = 0; i < upload_count; i++) {
            PendingUpload *upload = &uploads[i];
            [blit copyFromBuffer:(__bridge id<MTLBuffer>)upload->buffer
                       sourceOffset:0
                  sourceBytesPerRow:upload->pitch
                sourceBytesPerImage:upload->slice
                         sourceSize:upload->region.size
                          toTexture:upload->tex
                   destinationSlice:upload->face
                   destinationLevel:upload->level
                  destinationOrigin:upload->region.origin];
        }
        [blit endEncoding];
        NSArray *keep_textures = upload_textures;
        NSArray *keep_buffers = upload_buffers;
        [commands addCompletedHandler:^(id<MTLCommandBuffer> done) {
            (void)keep_textures;
            (void)keep_buffers;
        }];
        upload_textures = [NSMutableArray new];
        upload_buffers = [NSMutableArray new];
        upload_count = 0;
    }
    pthread_mutex_unlock(&uploads_mutex);
}
void mtlr_tex_upload(MtlTex handle, int face, int level, const void *data, uint32_t pitch, uint32_t slice) {
    @autoreleasepool {
        Texture *texture = texture_of(handle);
        if (!texture || !texture->tex)
            return;
        uint32_t width = texture->desc.width >> level;
        uint32_t height = texture->desc.height >> level;
        uint32_t depth = texture->desc.type == MTLR_TEX_3D ? texture->desc.depth >> level : 1;
        if (!width)
            width = 1;
        if (!height)
            height = 1;
        if (!depth)
            depth = 1;
        uint32_t rows;
        mtlr_tex_level_size(handle, level, NULL, &rows);
        uint32_t image_bytes = texture->desc.type == MTLR_TEX_3D ? slice : pitch * rows;
        queue_upload(texture, texture->desc.type == MTLR_TEX_3D ? 0 : face, level,
                     MTLRegionMake3D(0, 0, 0, width, height, depth), data, pitch, image_bytes,
                     (NSUInteger)image_bytes * depth);
    }
}
// a sub-rectangle of a level (x, y, width, height in texels; block aligned for compressed formats); data at its
// first row
void mtlr_tex_upload_rect(MtlTex handle, int face, int level, int x, int y, int width, int height, const void *data,
                          uint32_t pitch) {
    @autoreleasepool {
        Texture *texture = texture_of(handle);
        if (!texture || !texture->tex || width <= 0 || height <= 0)
            return;
        int level_width = (int)(texture->desc.width >> level);
        int level_height = (int)(texture->desc.height >> level);
        if (level_width < 1)
            level_width = 1;
        if (level_height < 1)
            level_height = 1;
        if (x + width > level_width)
            width = level_width - x;
        if (y + height > level_height)
            height = level_height - y;
        if (width <= 0 || height <= 0)
            return;
        int block_width;
        block_bytes(texture->tex.pixelFormat, &block_width);
        NSUInteger rows = (NSUInteger)(height + block_width - 1) / (NSUInteger)block_width;
        queue_upload(texture, face, level, MTLRegionMake2D(x, y, width, height), data, pitch, (uint32_t)(pitch * rows),
                     pitch * rows);
    }
}
int mtlr_tex_texel_bytes(MtlTex handle, int *block) {
    Texture *texture = texture_of(handle);
    if (!texture) {
        *block = 1;
        return 4;
    }
    return block_bytes(texture->tex.pixelFormat, block);
}
static id<MTLTexture> sample_view(Texture *texture, int srgb) {
    if (srgb && srgb_of(texture->tex.pixelFormat) != texture->tex.pixelFormat) {
        if (!texture->srgb)
            texture->srgb = [texture->sample newTextureViewWithPixelFormat:srgb_of(texture->tex.pixelFormat)];
        return texture->srgb;
    }
    return texture->sample;
}

// ---------------- frames ----------------
static int debug_counts[8];   // draws prepared, no encoder, no pipeline, passes, clears (load), clears (quad), presents
static uint32_t window_hwnd;
static CAMetalLayer *layer;
static MtlTex backbuffer;
static id<MTLCommandBuffer> command_buffer;
static id<MTLRenderCommandEncoder> encoder;
static dispatch_semaphore_t frames_in_flight;
static id<MTLBuffer> rings[FRAMES_IN_FLIGHT];
static uint32_t ring_frame, ring_pos;
static id<MTLCommandBuffer> last_committed;

void mtlr_set_window(uint32_t hwnd, int width, int height) {
    if (!active)
        return;
    if (!frames_in_flight)
        frames_in_flight = dispatch_semaphore_create(FRAMES_IN_FLIGHT);
    if (mtlr_shadow()) {
        if (!layer)
            layer =
                (__bridge_transfer CAMetalLayer *)rt_cocoa_create_window(0xFFFF0001u, "Metal (shadow)", width, height);
    } else {
        window_hwnd = hwnd;
        layer = (__bridge CAMetalLayer *)rt_window_layer(hwnd);
    }
    rt_log("[mtl] output %dx%d on window %08x: layer %p%s", width, height, hwnd, (__bridge void *)layer,
           mtlr_shadow() ? " (shadow)" : "");
    if (!layer)
        rt_log("[mtl] no Metal layer for window %08x: nothing will be shown", hwnd);
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = NO;
    layer.drawableSize = CGSizeMake(width, height);
    MtlTexDesc desc = {
        MTLR_TEX_2D,      1, 1, MTLR_USE_TARGET | MTLR_USE_SAMPLE, 0, MTLPixelFormatBGRA8Unorm, (uint32_t)width,
        (uint32_t)height, 1
    };
    if (backbuffer)
        mtlr_tex_destroy(backbuffer);
    backbuffer = mtlr_tex_create(&desc);
    for (int i = 0; i < FRAMES_IN_FLIGHT; i++)
        if (!rings[i])
            rings[i] = [device newBufferWithLength:UPLOAD_RING_SIZE
                                           options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];
}
MtlTex mtlr_backbuffer(void) {
    return backbuffer;
}

// debug RT_METAL_PASSES=1: log the passes of one frame in 600 (attachments, draws, whether any draw used depth)
static int pass_log, pass_draws, pass_depth_used, pass_clear;
static char pass_desc[256];
static id<MTLCounterSampleBuffer> pass_counter_samples;
static int pass_count;
static char pass_descs[64][300];
static int getenv_cached_noclear_defer(void) {
    static int no_defer = -1;
    // RT_METAL_NO_CLEAR_DEFER=1: clear at once instead of deferring clears to the next pass
    if (no_defer < 0)
        no_defer = getenv("RT_METAL_NO_CLEAR_DEFER") != NULL;
    return no_defer;
}
static void depth_learn(void);
static void pass_depth_end(void);
static void end_encoder(void) {
    if (encoder) {
        [encoder endEncoding];
        encoder = nil;
        depth_learn();
        pass_depth_end();
        if (pass_log && pass_count > 0 && pass_count <= 64)
            snprintf(pass_descs[pass_count - 1], sizeof pass_descs[0], "%s draws %d depth-used %d clear %d", pass_desc,
                     pass_draws, pass_depth_used, pass_clear);
    }
}
static pthread_t encoding_thread;   // the thread encoding (ensure_command_buffer)
static void ensure_command_buffer(void) {
    if (command_buffer)
        return;
    encoding_thread = pthread_self();
    dispatch_semaphore_wait(frames_in_flight, DISPATCH_TIME_FOREVER);
    command_buffer = [queue commandBuffer];
    flush_uploads(command_buffer);
    dispatch_semaphore_t in_flight = frames_in_flight;
    [command_buffer addCompletedHandler:^(id<MTLCommandBuffer> done) {
        dispatch_semaphore_signal(in_flight);
    }];
    ring_frame = (ring_frame + 1) % FRAMES_IN_FLIGHT;
    ring_pos = 0;
}
static uint32_t ring_put(const void *data, uint32_t size) {
    ring_pos = (ring_pos + 255) & ~255u;
    if (ring_pos + size > UPLOAD_RING_SIZE)
        rt_fatal("[mtl] upload ring overflow");
    memcpy((uint8_t *)rings[ring_frame].contents + ring_pos, data, size);
    uint32_t offset = ring_pos;
    ring_pos += size;
    return offset;
}

static id<MTLRenderPipelineState> blit_pso;
static id<MTLSamplerState> blit_linear, blit_point;
static void blit_to(id<MTLTexture> dst, id<MTLTexture> src, const float rect[4], int linear, MTLLoadAction load);

// gamma ramp (D3D9 SetGammaRamp: the game's brightness setting): applied when the frame goes to the window
static float gamma_lut[256][4];
static int gamma_on;
static id<MTLRenderPipelineState> gamma_pso;
void mtlr_set_gamma(const uint16_t ramp[768]) {
    int identity = 1;
    for (int i = 0; i < 256; i++) {
        for (int channel = 0; channel < 3; channel++) {
            gamma_lut[i][channel] = ramp[channel * 256 + i] / 65535.0f;
            if (abs((int)ramp[channel * 256 + i] - i * 257) > 256)
                identity = 0;
        }
        gamma_lut[i][3] = 1;
    }
    gamma_on = !identity;
}
static void gamma_to(id<MTLTexture> dst, id<MTLTexture> src) {
    if (!gamma_pso) {
        MTLRenderPipelineDescriptor *descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = [builtin_library newFunctionWithName:@"blit_vs"];
        descriptor.fragmentFunction = [builtin_library newFunctionWithName:@"gamma_ps"];
        descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        gamma_pso = [device newRenderPipelineStateWithDescriptor:descriptor error:nil];
    }
    float whole[4] = { 0, 0, 1, 1 };
    static id<MTLSamplerState> linear;
    if (!linear) {
        MTLSamplerDescriptor *sampler_descriptor = [MTLSamplerDescriptor new];
        sampler_descriptor.minFilter = sampler_descriptor.magFilter = MTLSamplerMinMagFilterLinear;
        linear = [device newSamplerStateWithDescriptor:sampler_descriptor];
    }
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = dst;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> pass_encoder = [command_buffer renderCommandEncoderWithDescriptor:pass];
    [pass_encoder setRenderPipelineState:gamma_pso];
    [pass_encoder setVertexBytes:whole length:16 atIndex:0];
    [pass_encoder setFragmentTexture:src atIndex:0];
    [pass_encoder setFragmentSamplerState:linear atIndex:0];
    [pass_encoder setFragmentBytes:gamma_lut length:sizeof gamma_lut atIndex:0];
    [pass_encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [pass_encoder endEncoding];
}
static uint32_t frame_no;
static void commit_command_buffer(void);
// per-frame cost counters (mtlr_frame_stats)
static double frame_pso_ms, frame_drawable_ms;
static int frame_pso_count;
static double now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1e3 + now.tv_nsec / 1e6;
}
void mtlr_frame_stats(double *pso_ms, int *pso_count, double *drawable_ms) {
    *pso_ms = frame_pso_ms;
    *pso_count = frame_pso_count;
    *drawable_ms = frame_drawable_ms;
    frame_pso_ms = frame_drawable_ms = 0;
    frame_pso_count = 0;
}
// The game's threads are plain threads with no autorelease pool, and Metal returns command buffers, encoders, pass
// descriptors and drawables autoreleased: without a pool drained now and then they all stay alive (a few GB in
// minutes). The thread that presents drains its pool once a frame, a thread that encodes calls mtlr_drain_pool after
// each frame's work, and entry points other threads call have their own.
static __thread void *frame_pool;
void *objc_autoreleasePoolPush(void);
void objc_autoreleasePoolPop(void *);
void mtlr_drain_pool(void) {   // the calling thread's pool: drained and started again (live objects are held strongly)
    if (frame_pool)
        objc_autoreleasePoolPop(frame_pool);
    frame_pool = objc_autoreleasePoolPush();
}
static void present_impl(int interval);
void mtlr_present(int interval) {
    if (!frame_pool)
        frame_pool = objc_autoreleasePoolPush();
    present_impl(interval);
    mtlr_drain_pool();
}
// Logs the GPU time of each pass of the frame logged last, from the timestamps its passes sampled. Its command
// buffers are done by now, or are waited for.
static void report_pass_times(void) {
    if (last_committed)
        [last_committed waitUntilCompleted];
    NSData *samples =
        pass_counter_samples
            ? [pass_counter_samples resolveCounterRange:NSMakeRange(0, 4 * (NSUInteger)MIN(pass_count, 64))]
            : nil;
    const MTLCounterResultTimestamp *stamps = samples ? samples.bytes : NULL;
    uint64_t base = UINT64_MAX;
    for (int i = 0; i < pass_count && i < 64 && stamps; i++)
        for (int j = 0; j < 4; j++)
            if (stamps[4 * i + j].timestamp != MTLCounterErrorValue && stamps[4 * i + j].timestamp &&
                stamps[4 * i + j].timestamp < base)
                base = stamps[4 * i + j].timestamp;
    for (int i = 0; i < pass_count && i < 64; i++) {
        double vertex_start = -1;
        double vertex_end = -1;
        double fragment_start = -1;
        double fragment_end = -1;
#define TIMESTAMP_MS(k, out)                                                                                           \
    if (stamps && stamps[4 * i + k].timestamp != MTLCounterErrorValue && stamps[4 * i + k].timestamp)                  \
    out = (double)(stamps[4 * i + k].timestamp - base) / 1000.0
        TIMESTAMP_MS(0, vertex_start);
        TIMESTAMP_MS(1, vertex_end);
        TIMESTAMP_MS(2, fragment_start);
        TIMESTAMP_MS(3, fragment_end);
#undef TIMESTAMP_MS
        rt_log("[pass] %2d vtx %7.0f-%7.0f frag %7.0f-%7.0f us (%5.0f)  %s", i, vertex_start, vertex_end,
               fragment_start, fragment_end, fragment_end - fragment_start, pass_descs[i]);
    }
    rt_log("[pass] ---- %d passes", pass_count);
}

// RT_METAL_PASSES: every 600th frame has its passes logged, with their GPU times in the frame after it.
static void log_passes_now_and_then(void) {
    static int frames;
    static int passes_on = -1;
    static int report;
    if (passes_on < 0)
        passes_on = getenv("RT_METAL_PASSES") != NULL;
    frames++;
    if (!passes_on)
        return;
    if (report) {
        report = 0;
        report_pass_times();
    }
    if (pass_log) {
        end_encoder();
        report = 1;
    }
    pass_log = frames % 600 == 0;
    if (pass_log)
        pass_count = 0;
}

// The layer for this present: its drawable stays the game's resolution (window resizes and fullscreen scale it in
// the compositor), and sync interval 0 (D3DPRESENT_INTERVAL_IMMEDIATE, vsync off) presents as soon as rendered.
static void set_up_layer(int interval) {
    Texture *back_texture = texture_of(backbuffer);
    CGSize want = CGSizeMake(back_texture->desc.width, back_texture->desc.height);
    if (!CGSizeEqualToSize(layer.drawableSize, want))
        layer.drawableSize = want;
    BOOL sync = interval != 0;
    if (layer.displaySyncEnabled != sync)
        layer.displaySyncEnabled = sync;
}

// The back buffer into the drawable: through the gamma ramp, as a copy when the two have one size, else scaled.
static void copy_backbuffer_to(id<CAMetalDrawable> drawable) {
    Texture *back_texture = texture_of(backbuffer);
    if (gamma_on)
        gamma_to(drawable.texture, back_texture->tex);
    else if (drawable.texture.width == back_texture->tex.width && drawable.texture.height == back_texture->tex.height) {
        id<MTLBlitCommandEncoder> blit = [command_buffer blitCommandEncoder];
        [blit copyFromTexture:back_texture->tex toTexture:drawable.texture];
        [blit endEncoding];
    } else {
        float whole[4] = { 0, 0, 1, 1 };
        blit_to(drawable.texture, back_texture->tex, whole, 1, MTLLoadActionDontCare);
    }
}

// Every 120 frames: what the renderer did in them, for the log.
static void log_frame_counts(void) {
    if (++debug_counts[6] % 120 == 0)
        rt_log("[mtl] last 120 frames: draws %d, no encoder %d, no pipeline %d, passes %d, clears %d+%d, loads skipped "
               "%d; textures live %d (made %d, freed %d)",
               debug_counts[0], debug_counts[1], debug_counts[2], debug_counts[3], debug_counts[4], debug_counts[5],
               debug_counts[7], tex_live, tex_made, tex_freed);
    if (debug_counts[6] % 120 == 0)
        memset(debug_counts, 0, sizeof debug_counts);
}

static void present_impl(int interval) {
    if (!active || !backbuffer)
        return;
    apply_pending_clears(backbuffer);
    frame_no++;
    log_passes_now_and_then();
    ensure_command_buffer();
    end_encoder();
    flush_uploads(command_buffer);
    set_up_layer(interval);
    double wait_started = now_ms();
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    frame_drawable_ms += now_ms() - wait_started;
    if (!drawable) {
        static int logged;
        if (logged++ < 5)
            rt_log("[mtl] present: no drawable (layer %p)", (__bridge void *)layer);
    }
    if (drawable) {
        copy_backbuffer_to(drawable);
        [command_buffer presentDrawable:drawable];
    }
    commit_command_buffer();
    log_frame_counts();
}
// fences: a GPU sync point the CPU can poll (D3D event queries). Command buffers are numbered as committed.
static uint64_t committed_seq, completed_seq;
static pthread_mutex_t gpu_mutex = PTHREAD_MUTEX_INITIALIZER;
static double gpu_ms;   // GPU time of completed command buffers
double mtlr_gpu_ms(void) {
    pthread_mutex_lock(&gpu_mutex);
    double total = gpu_ms;
    gpu_ms = 0;
    pthread_mutex_unlock(&gpu_mutex);
    return total;
}
static void commit_command_buffer(void) {
    if (!command_buffer)
        return;
    end_encoder();
    uint64_t seq = ++committed_seq;
    [command_buffer addCompletedHandler:^(id<MTLCommandBuffer> done) {
        double milliseconds = (done.GPUEndTime - done.GPUStartTime) * 1e3;
        if (milliseconds > 0) {
            pthread_mutex_lock(&gpu_mutex);
            gpu_ms += milliseconds;
            pthread_mutex_unlock(&gpu_mutex);
        }
        uint64_t completed = __atomic_load_n(&completed_seq, __ATOMIC_ACQUIRE);
        while (completed < seq &&
               !__atomic_compare_exchange_n(&completed_seq, &completed, seq, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        }
    }];
    [command_buffer commit];
    last_committed = command_buffer;
    command_buffer = nil;
}
uint64_t mtlr_fence(void) {
    if (!active)
        return 0;
    commit_command_buffer();
    return committed_seq;
}
// buffer hazards: the command buffer being encoded gets seq committed_seq + 1
uint64_t mtlr_seq_now(void) {
    return committed_seq + 1;
}
void mtlr_wait_seq(uint64_t seq) {
    if (!active || !seq || mtlr_fence_done(seq))
        return;
    if (seq > committed_seq) {
        if (command_buffer && pthread_equal(pthread_self(), encoding_thread))
            commit_command_buffer();   // ours: send it now
        // else the encoding thread commits it at its next present
    }
    double started = now_ms();
    while (!mtlr_fence_done(seq)) {
        if (now_ms() - started > 200) {
            static int logged;
            if (logged++ < 5)
                rt_log("[mtl] buffer still in use by the GPU after 200 ms (seq %llu)", (unsigned long long)seq);
            return;
        }
        usleep(20);
    }
}
int mtlr_fence_done(uint64_t fence) {
    return __atomic_load_n(&completed_seq, __ATOMIC_ACQUIRE) >= fence;
}
void mtlr_wait_idle(void) {
    commit_command_buffer();
    if (last_committed)
        [last_committed waitUntilCompleted];
}

// ---------------- state ----------------
typedef struct {
    uint32_t addr, stride, rate;
} Stream;
static struct {
    MtlTarget color[4], depth;
    int targets_dirty;
    MTLViewport viewport;
    MTLScissorRect scissor;
    int viewport_dirty, scissor_dirty;
    MtlBlend blend[4];
    float blend_factor[4];
    MtlDepthStencil depth_stencil;
    MtlRaster raster;
    MtlTex tex[2][16];
    MtlSampler samplers[2][16];
    uint32_t vs, ps, layout;
    float consts[2][256 * 4];
    int consts_dirty[2];
    int alpha_func, alpha_ref;
    Stream streams[16];
    uint32_t index_addr;
    int index_bytes;
} bound;

void mtlr_set_targets(const MtlTarget color[4], MtlTarget depth) {
    if (memcmp(bound.color, color, sizeof bound.color) || memcmp(&bound.depth, &depth, sizeof depth)) {
        memcpy(bound.color, color, sizeof bound.color);
        bound.depth = depth;
        bound.targets_dirty = 1;
    }
}
void mtlr_set_viewport(float x, float y, float width, float height, float zmin, float zmax) {
    // D3D9 puts pixel centers on integer coordinates: shift by half a pixel
    bound.viewport = (MTLViewport){ x + 0.5, y + 0.5, width, height, zmin, zmax };
    bound.viewport_dirty = 1;
}
void mtlr_set_scissor(int x, int y, int width, int height) {
    bound.scissor = (MTLScissorRect){ (NSUInteger)x, (NSUInteger)y, (NSUInteger)width, (NSUInteger)height };
    bound.scissor_dirty = 1;
}
void mtlr_set_blend(const MtlBlend targets[4], const float factor[4]) {
    memcpy(bound.blend, targets, sizeof bound.blend);
    memcpy(bound.blend_factor, factor, sizeof bound.blend_factor);
}
void mtlr_set_depth_stencil(const MtlDepthStencil *state) {
    bound.depth_stencil = *state;
}
void mtlr_set_raster(const MtlRaster *state) {
    bound.raster = *state;
}
void mtlr_set_texture(int stage, int slot, MtlTex texture, const MtlSampler *sampler) {
    bound.tex[stage][slot] = texture;
    if (sampler)
        bound.samplers[stage][slot] = *sampler;
}
void mtlr_set_consts(int stage, int first, const float *values, int count) {
    if (first < 0 || first + count > 256)
        return;
    memcpy(&bound.consts[stage][first * 4], values, (size_t)count * 16);
    bound.consts_dirty[stage] = 1;
}
void mtlr_set_alpha_test(int func, int ref) {
    bound.alpha_func = func;
    bound.alpha_ref = ref;
}
void mtlr_set_stream(int index, uint32_t address, uint32_t stride, uint32_t rate) {
    bound.streams[index] = (Stream){ address, stride, rate };
}
void mtlr_set_indices(uint32_t address, int bytes) {
    bound.index_addr = address;
    bound.index_bytes = bytes;
}
void mtlr_set_shaders(uint32_t vs, uint32_t ps, uint32_t layout) {
    bound.vs = vs;
    bound.ps = ps;
    bound.layout = layout;
}

// vertex layouts
#define MAX_VERTEX_LAYOUTS 1024
static struct {
    int count;
    MtlVertexElement elements[32];
} layouts[MAX_VERTEX_LAYOUTS];
static int nlayouts = 1;
uint32_t mtlr_vertex_layout(const MtlVertexElement *elements, int count) {
    if (count > 32)
        count = 32;
    for (int i = 1; i < nlayouts; i++)
        if (layouts[i].count == count && !memcmp(layouts[i].elements, elements, sizeof *elements * (size_t)count))
            return (uint32_t)i;
    if (nlayouts >= MAX_VERTEX_LAYOUTS)
        rt_fatal("[mtl] too many vertex layouts");
    layouts[nlayouts].count = count;
    memcpy(layouts[nlayouts].elements, elements, sizeof *elements * (size_t)count);
    return (uint32_t)nlayouts++;
}

// ---------------- caches ----------------
typedef struct {
    uint64_t hash;
    const void *key;
    uint32_t key_size;
    void *value;
} MapEntry;
typedef struct {
    MapEntry *entries;
    uint32_t capacity, count;
} Map;
static uint64_t fnv1a(const void *data, size_t size) {
    const uint8_t *bytes = data;
    uint64_t hash = 1469598103934665603ull;
    for (size_t i = 0; i < size; i++)
        hash = (hash ^ bytes[i]) * 1099511628211ull;
    return hash;
}
static void *map_get(Map *map, const void *key, uint32_t key_size, uint64_t hash) {
    if (!map->capacity)
        return NULL;
    for (uint32_t slot = (uint32_t)hash & (map->capacity - 1);; slot = (slot + 1) & (map->capacity - 1)) {
        MapEntry *entry = &map->entries[slot];
        if (!entry->key)
            return NULL;
        if (entry->hash == hash && entry->key_size == key_size && !memcmp(entry->key, key, key_size))
            return entry->value;
    }
}
static void map_put(Map *map, const void *key, uint32_t key_size, uint64_t hash, void *value) {
    if ((map->count + 1) * 2 > map->capacity) {
        Map old = *map;
        map->capacity = old.capacity ? old.capacity * 2 : 256;
        map->entries = calloc(map->capacity, sizeof *map->entries);
        map->count = 0;
        for (uint32_t slot = 0; slot < old.capacity; slot++)
            if (old.entries[slot].key)
                map_put(map, old.entries[slot].key, old.entries[slot].key_size, old.entries[slot].hash,
                        old.entries[slot].value);
        free(old.entries);
    }
    uint32_t slot = (uint32_t)hash & (map->capacity - 1);
    while (map->entries[slot].key)
        slot = (slot + 1) & (map->capacity - 1);
    void *key_copy = malloc(key_size);
    memcpy(key_copy, key, key_size);
    map->entries[slot] = (MapEntry){ hash, key_copy, key_size, value };
    map->count++;
}
static Map pso_map, dss_map, samp_map;

typedef struct {
    uint32_t vs, ps, layout;
    uint32_t color[4], depth;
    uint8_t samples, srgb_mask, alpha_test, pad;
    MtlBlend blend[4];
    uint32_t strides[16];
    uint8_t rates[16];   // strides: 1 = stream bound (the stride itself is dynamic, set per draw)
} PsoKey;

static MTLVertexFormat zero_attr_format(void) {
    return MTLVertexFormatFloat4;
}
// integer vertex formats are bound normalized and scaled back in the shader (sm3msl: rn_attr_scale)
static MTLVertexFormat bound_format(uint8_t format, float *scale) {
    *scale = 1;
    switch (format) {
    case MTLVertexFormatUChar4:
        *scale = 255;
        return MTLVertexFormatUChar4Normalized;
    case MTLVertexFormatShort2:
        *scale = 32767;
        return MTLVertexFormatShort2Normalized;
    case MTLVertexFormatShort4:
        *scale = 32767;
        return MTLVertexFormatShort4Normalized;
    case MTLVertexFormatUShort2:
        *scale = 65535;
        return MTLVertexFormatUShort2Normalized;
    case MTLVertexFormatUShort4:
        *scale = 65535;
        return MTLVertexFormatUShort4Normalized;
    }
    return (MTLVertexFormat)format;
}
static id<MTLBuffer> zero_buf;

static MTLRenderPipelineDescriptor *pipeline_descriptor(const PsoKey *key) {
    const Sm3ShaderInfo *vertex_shader = mtlr_shader_info(key->vs);
    const Sm3ShaderInfo *pixel_shader = mtlr_shader_info(key->ps);
    if (!vertex_shader || !pixel_shader)
        return nil;
    MTLRenderPipelineDescriptor *descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = function(vertex_shader);
    descriptor.fragmentFunction = key->alpha_test ? function(pixel_shader) : function_no_alpha(pixel_shader);
    if (!descriptor.vertexFunction || !descriptor.fragmentFunction)
        return nil;
    {   // debug: RT_METAL_RED=1 (all) or =<vertex shader hash>[,...]: solid red pixel shader (shading vs geometry)
        const char *red = getenv("RT_METAL_RED");
        if (red && (!strcmp(red, "1") || strstr(red, vertex_shader->function + 3)))
            descriptor.fragmentFunction = [builtin_library newFunctionWithName:@"red_ps"];
    }
    MTLVertexDescriptor *vertex_descriptor = [MTLVertexDescriptor new];
    int used_streams = 0;
    int need_zero = 0;
    for (int i = 0; i < vertex_shader->ninputs; i++) {
        const Sm3Io *input = &vertex_shader->inputs[i];
        const MtlVertexElement *element = NULL;
        for (int j = 0; j < layouts[key->layout].count; j++) {
            const MtlVertexElement *candidate = &layouts[key->layout].elements[j];
            if (candidate->usage == input->usage && candidate->index == input->index) {
                element = candidate;
                break;
            }
        }
        MTLVertexAttributeDescriptor *attribute = vertex_descriptor.attributes[input->reg];
        if (element && key->strides[element->stream]) {
            float scale;
            attribute.format = bound_format(element->format, &scale);
            attribute.offset = element->offset;
            attribute.bufferIndex = element->stream;
            used_streams |= 1 << element->stream;
        } else {
            attribute.format = zero_attr_format();
            attribute.offset = 0;
            attribute.bufferIndex = 15;
            need_zero = 1;
            static int logged;
            if (logged < 40) {
                logged++;
                char element_list[512] = "";
                size_t length = 0;
                for (int j = 0; j < layouts[key->layout].count && length < 480; j++) {
                    const MtlVertexElement *candidate = &layouts[key->layout].elements[j];
                    length += (size_t)snprintf(element_list + length, sizeof element_list - length, " s%u+%u:%u.%u%s",
                                               candidate->stream, candidate->offset, candidate->usage, candidate->index,
                                               key->strides[candidate->stream] ? "" : "(no stream)");
                }
                rt_log("[mtl] %s input v%u (usage %u.%u) has no vertex element; layout %u:%s", vertex_shader->function,
                       input->reg, input->usage, input->index, key->layout, element_list);
            }
        }
    }
    for (int stream = 0; stream < 15; stream++)
        if (used_streams & (1 << stream)) {
            // dynamic: setVertexBuffer:...attributeStride: per draw
            vertex_descriptor.layouts[stream].stride = MTLBufferLayoutStrideDynamic;
            vertex_descriptor.layouts[stream].stepFunction =
                key->rates[stream] ? MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionPerVertex;
            vertex_descriptor.layouts[stream].stepRate = key->rates[stream] ? key->rates[stream] : 1;
        }
    if (need_zero) {
        vertex_descriptor.layouts[15].stride = 16;
        vertex_descriptor.layouts[15].stepFunction = MTLVertexStepFunctionConstant;
        vertex_descriptor.layouts[15].stepRate = 0;
    }
    descriptor.vertexDescriptor = vertex_descriptor;
    for (int i = 0; i < 4; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *attachment = descriptor.colorAttachments[i];
        attachment.pixelFormat = (MTLPixelFormat)key->color[i];
        if (!key->color[i])
            continue;
        const MtlBlend *blend = &key->blend[i];
        attachment.blendingEnabled = blend->enable;
        attachment.sourceRGBBlendFactor = blend->src;
        attachment.destinationRGBBlendFactor = blend->dst;
        attachment.rgbBlendOperation = blend->op;
        attachment.sourceAlphaBlendFactor = blend->src_a;
        attachment.destinationAlphaBlendFactor = blend->dst_a;
        attachment.alphaBlendOperation = blend->op_a;
        attachment.writeMask = blend->mask;
    }
    descriptor.depthAttachmentPixelFormat = (MTLPixelFormat)key->depth;
    if (key->depth == MTLPixelFormatDepth32Float_Stencil8)
        descriptor.stencilAttachmentPixelFormat = (MTLPixelFormat)key->depth;
    descriptor.rasterSampleCount = key->samples ? key->samples : 1;
    return descriptor;
}

// Pipeline cache. Building a pipeline compiles its shaders for the GPU (10-120 ms each, cold), so every key is also
// recorded in <data dir>/pipelines_v2.bin and the next launch builds them all in the background (mtlr_prewarm) before
// the game asks for them. pso_map is shared with the compile completion handlers (pso_mutex); pso_state marks keys
// built in the background: 1 queued, 3 compiling, 2 done.
typedef struct {
    PsoKey key;
    int32_t count;
    MtlVertexElement elements[32];
} PsoRecord;
static pthread_mutex_t pso_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pso_built = PTHREAD_COND_INITIALIZER;
static Map pso_state;
static FILE *pso_file;
static void map_set(Map *map, const void *key, uint32_t key_size, uint64_t hash, void *value) {
    for (uint32_t slot = map->capacity ? (uint32_t)hash & (map->capacity - 1) : 0;
         map->capacity && map->entries[slot].key; slot = (slot + 1) & (map->capacity - 1))
        if (map->entries[slot].hash == hash && map->entries[slot].key_size == key_size &&
            !memcmp(map->entries[slot].key, key, key_size)) {
            map->entries[slot].value = value;
            return;
        }
    map_put(map, key, key_size, hash, value);
}
static void pso_record(const PsoKey *key) {
    if (!pso_file) {
        char path[1100];
        snprintf(path, sizeof path, "%s/pipelines_v2.bin", rt_data_dir);
        if (!(pso_file = fopen(path, "ab")))
            return;
    }
    PsoRecord record;
    memset(&record, 0, sizeof record);
    record.key = *key;
    record.key.layout = 0;
    record.count = layouts[key->layout].count;
    memcpy(record.elements, layouts[key->layout].elements, sizeof *record.elements * (size_t)record.count);
    fwrite(&record, sizeof record, 1, pso_file);
    fflush(pso_file);
}
// compile a key in the background (no-op when it exists or is already being built); 1 when a compile was started
static int async_started, async_done;
static double async_batch_start_ms;
static int lookahead_builds;   // (pso_mutex) look-ahead builds running: the background queue waits for them
// Background builds run on one low-priority queue, a few at a time: the loading thread only queues them (building a
// descriptor can itself compile: the pixel function without alpha test), and the compiler's queue stays short, so a
// pipeline a draw needs right now isn't stuck behind thousands of speculative ones (a queued one it builds itself).
static dispatch_queue_t pso_queue;
static dispatch_semaphore_t pso_slots;
static void pso_finish(const PsoKey *key, uint64_t hash, id<MTLRenderPipelineState> pso) {
    pthread_mutex_lock(&pso_mutex);
    if (pso && !map_get(&pso_map, key, sizeof *key, hash))
        map_put(&pso_map, key, sizeof *key, hash, (__bridge_retained void *)pso);
    map_set(&pso_state, key, sizeof *key, hash, (void *)2);
    if (++async_done % 2000 == 0)
        rt_log("[mtl] background pipelines: %d of %d done, %.0f ms into the batch", async_done, async_started,
               now_ms() - async_batch_start_ms);
    if (async_done == async_started)
        rt_log("[mtl] background pipelines done: %d so far, last batch %.0f ms", async_done,
               now_ms() - async_batch_start_ms);
    pthread_cond_broadcast(&pso_built);
    pthread_mutex_unlock(&pso_mutex);
}
static int pso_async(const PsoKey *key) {
    uint64_t hash = fnv1a(key, sizeof *key);
    pthread_mutex_lock(&pso_mutex);
    int seen = map_get(&pso_map, key, sizeof *key, hash) || map_get(&pso_state, key, sizeof *key, hash);
    if (!seen) {
        map_set(&pso_state, key, sizeof *key, hash, (void *)1);
        if (async_started == async_done)
            async_batch_start_ms = now_ms();
        async_started++;
    }
    pthread_mutex_unlock(&pso_mutex);
    if (seen)
        return 0;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        pso_queue = dispatch_queue_create(
            "mtl.pipelines", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_BACKGROUND, 0));
        // light: leaves the compiler (and the CPU) to the game and look-ahead
        pso_slots = dispatch_semaphore_create(2);
    });
    PsoKey key_copy = *key;
    dispatch_async(pso_queue, ^{
        pthread_mutex_lock(&pso_mutex);
        int have = map_get(&pso_map, &key_copy, sizeof key_copy, hash) != NULL;   // a draw built it meanwhile
        pthread_mutex_unlock(&pso_mutex);
        MTLRenderPipelineDescriptor *descriptor = have ? nil : pipeline_descriptor(&key_copy);
        if (!descriptor) {
            pso_finish(&key_copy, hash, nil);
            return;
        }
        dispatch_semaphore_wait(pso_slots, DISPATCH_TIME_FOREVER);
        for (;;) {   // give the compiler to look-ahead builds (pipelines a frame needs now) first
            pthread_mutex_lock(&pso_mutex);
            int busy = lookahead_builds;
            pthread_mutex_unlock(&pso_mutex);
            if (!busy)
                break;
            usleep(1000);
        }
        pthread_mutex_lock(&pso_mutex);
        have = map_get(&pso_map, &key_copy, sizeof key_copy, hash) != NULL;
        if (!have)
            // compiling: a draw needing it waits for it
            map_set(&pso_state, &key_copy, sizeof key_copy, hash, (void *)3);
        pthread_mutex_unlock(&pso_mutex);
        if (have) {
            pso_finish(&key_copy, hash, nil);
            dispatch_semaphore_signal(pso_slots);
            return;
        }
        [device newRenderPipelineStateWithDescriptor:descriptor
                                   completionHandler:^(id<MTLRenderPipelineState> pso, NSError *error) {
                                       (void)error;
                                       pso_finish(&key_copy, hash, pso);
                                       dispatch_semaphore_signal(pso_slots);
                                   }];
    });
    return 1;
}
void mtlr_prewarm(void) {
    if (!active)
        return;
    char path[1100];
    snprintf(path, sizeof path, "%s/pipelines_v2.bin", rt_data_dir);
    FILE *file = fopen(path, "rb");
    if (!file)
        return;
    PsoRecord record;
    int queued = 0;
    int skipped = 0;
    while (fread(&record, sizeof record, 1, file) == 1) {
        if (record.count < 0 || record.count > 32 || !mtlr_shader_info(record.key.vs) ||
            !mtlr_shader_info(record.key.ps)) {
            skipped++;
            continue;
        }
        PsoKey key = record.key;
        key.layout = record.count ? mtlr_vertex_layout(record.elements, record.count) : 0;
        queued += pso_async(&key);
    }
    fclose(file);
    rt_log("[mtl] building %d recorded pipelines in the background (%d skipped)", queued, skipped);
}

// Speculation: the target/blend setups of the pipelines built so far, by use. A shader pair the game loads is built
// against the most used ones in the background (mtlr_speculate), long before its first draw.
typedef struct {
    uint32_t color[4], depth;
    uint8_t samples, srgb_mask, alpha_test, pad;
    MtlBlend blend[4];
} FragmentSetup;
#define MAX_FRAGMENT_SETUPS 64
static struct {
    FragmentSetup setup;
    uint32_t uses;
} fragment_setups[MAX_FRAGMENT_SETUPS];
static int fragment_setup_count;   // pso_mutex
// the depth format doesn't change the shader binaries: setups that differ only in it are one
static int same_fragment_setup(const FragmentSetup *first, const FragmentSetup *second) {
    FragmentSetup left = *first;
    FragmentSetup right = *second;
    left.depth = right.depth = 0;
    return !memcmp(&left, &right, sizeof left);
}
static void count_fragment_setup(const FragmentSetup *setup, uint32_t weight) {
    for (int i = 0; i < fragment_setup_count; i++)
        if (same_fragment_setup(&fragment_setups[i].setup, setup)) {
            fragment_setups[i].uses += weight;
            return;
        }
    if (fragment_setup_count < MAX_FRAGMENT_SETUPS) {
        fragment_setups[fragment_setup_count].setup = *setup;
        fragment_setups[fragment_setup_count].uses = weight;
        fragment_setup_count++;
    }
}
static void fragment_setup_of(const PsoKey *key, FragmentSetup *setup) {
    memset(setup, 0, sizeof *setup);
    memcpy(setup->color, key->color, sizeof setup->color);
    setup->depth = key->depth;
    setup->samples = key->samples;
    setup->srgb_mask = key->srgb_mask;
    setup->alpha_test = key->alpha_test;
    memcpy(setup->blend, key->blend, sizeof setup->blend);
}
void mtlr_speculate_config(const uint32_t color[4], uint32_t depth, int alpha_test, const MtlBlend blend[4],
                           uint32_t weight) {
    FragmentSetup setup;
    memset(&setup, 0, sizeof setup);
    memcpy(setup.color, color, sizeof setup.color);
    setup.depth = depth;
    setup.samples = 1;
    setup.alpha_test = (uint8_t)alpha_test;
    for (int i = 0; i < 4; i++)
        if (color[i])
            setup.blend[i] = blend[i];
    pthread_mutex_lock(&pso_mutex);
    count_fragment_setup(&setup, weight);
    pthread_mutex_unlock(&pso_mutex);
}
static int speculated_count;
static Map speculated_pairs;   // debug (RT_RN_LEAD): shader pairs speculated
void mtlr_speculate(uint32_t vs, uint32_t ps, uint32_t layout, int rank) {
    @autoreleasepool {
        if (!active || !mtlr_shader_info(vs) || !mtlr_shader_info(ps) || layout >= (uint32_t)nlayouts)
            return;
        {
            uint32_t pair[2] = { vs, ps };
            pthread_mutex_lock(&pso_mutex);
            map_set(&speculated_pairs, pair, 8, fnv1a(pair, 8), (void *)(uintptr_t)(layout + 1));
            pthread_mutex_unlock(&pso_mutex);
        }
        FragmentSetup best[8];
        int best_count = 0;
        pthread_mutex_lock(&pso_mutex);
        {   // the setup of that rank by use (0: the most used)
            uint8_t used[MAX_FRAGMENT_SETUPS] = { 0 };
            int top = rank + 1;
            if (top > MAX_FRAGMENT_SETUPS)
                top = MAX_FRAGMENT_SETUPS;
            for (; best_count < top; best_count++) {
                int busiest = -1;
                for (int i = 0; i < fragment_setup_count; i++)
                    if (!used[i] && (busiest < 0 || fragment_setups[i].uses > fragment_setups[busiest].uses))
                        busiest = i;
                if (busiest < 0)
                    break;
                used[busiest] = 1;
                best[best_count] = fragment_setups[busiest].setup;
            }
        }
        pthread_mutex_unlock(&pso_mutex);
        for (int i = rank; i < best_count; i++) {
            PsoKey key;
            memset(&key, 0, sizeof key);
            key.vs = vs;
            key.ps = ps;
            key.layout = layout;
            memcpy(key.color, best[i].color, sizeof key.color);
            key.depth = best[i].depth;
            key.samples = best[i].samples;
            key.srgb_mask = best[i].srgb_mask;
            key.alpha_test = best[i].alpha_test;
            memcpy(key.blend, best[i].blend, sizeof key.blend);
            for (int j = 0; j < layouts[layout].count; j++)
                key.strides[layouts[layout].elements[j].stream] = 1;
            speculated_count += pso_async(&key);
        }
    }
}
int mtlr_speculated(void) {
    return speculated_count;
}

// Look-ahead: before a frame's packets are replayed for real, a look-ahead pass (mtlr_lookahead_begin/end) computes
// every draw's pipeline key and starts the missing ones at once, in parallel, at high priority; the real pass then
// waits for them together. A room's first frame needing 20+ new pipelines costs one parallel round instead of a
// serial sum.
static int lookahead, lookahead_count;
static __typeof__(bound) state_before_lookahead;
static void pso_prefetch(const PsoKey *key) {
    uint64_t hash = fnv1a(key, sizeof *key);
    pthread_mutex_lock(&pso_mutex);
    void *state = map_get(&pso_state, key, sizeof *key, hash);
    int skip = map_get(&pso_map, key, sizeof *key, hash) || state == (void *)3;
    if (!skip) {
        map_set(&pso_state, key, sizeof *key, hash, (void *)3);
        if (!state) {   // queued ones are counted
            if (async_started == async_done)
                async_batch_start_ms = now_ms();
            async_started++;
        }
        lookahead_builds++;
    }
    pthread_mutex_unlock(&pso_mutex);
    if (skip)
        return;
    lookahead_count++;
    if (!state)
        pso_record(key);
    PsoKey key_copy = *key;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
        MTLRenderPipelineDescriptor *descriptor = pipeline_descriptor(&key_copy);
        void (^done)(id<MTLRenderPipelineState>) = ^(id<MTLRenderPipelineState> pso) {
            pthread_mutex_lock(&pso_mutex);
            lookahead_builds--;
            pthread_mutex_unlock(&pso_mutex);
            pso_finish(&key_copy, hash, pso);
        };
        if (!descriptor) {
            done(nil);
            return;
        }
        [device newRenderPipelineStateWithDescriptor:descriptor
                                   completionHandler:^(id<MTLRenderPipelineState> pso, NSError *error) {
                                       (void)error;
                                       done(pso);
                                   }];
    });
}
void mtlr_lookahead_begin(void) {
    state_before_lookahead = bound;
    lookahead = 1;
    lookahead_count = 0;
}
int mtlr_lookahead_end(void) {
    bound = state_before_lookahead;
    lookahead = 0;
    return lookahead_count;
}

static id<MTLRenderPipelineState> pipeline(const PsoKey *key) {
    uint64_t hash = fnv1a(key, sizeof *key);
    pthread_mutex_lock(&pso_mutex);
    id<MTLRenderPipelineState> pso = (__bridge id<MTLRenderPipelineState>)map_get(&pso_map, key, sizeof *key, hash);
    void *state = pso ? NULL : map_get(&pso_state, key, sizeof *key, hash);
    double started = now_ms();
    if (!pso) {
        FragmentSetup setup;
        fragment_setup_of(key, &setup);
        count_fragment_setup(&setup, 1);
    }
    // being built in the background: wait for it, but not behind a long queue (then build it here as well)
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 1;   // a whole look-ahead batch can be compiling at once
    while (!pso && state == (void *)3) {   // only when compiling; merely queued: build it here now
        if (pthread_cond_timedwait(&pso_built, &pso_mutex, &deadline))
            break;
        pso = (__bridge id<MTLRenderPipelineState>)map_get(&pso_map, key, sizeof *key, hash);
        state = map_get(&pso_state, key, sizeof *key, hash);
    }
    pthread_mutex_unlock(&pso_mutex);
    if (pso) {
        if (state) {
            double waited = now_ms() - started;
            if (waited > 0.05) {
                frame_pso_ms += waited;
                frame_pso_count++;
            }
        }
        return pso;
    }
    MTLRenderPipelineDescriptor *descriptor = pipeline_descriptor(key);
    if (!descriptor)
        return nil;
    NSError *error = nil;
    pso = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    if (!pso) {
        rt_log("[mtl] pipeline %08x/%08x: %s", key->vs, key->ps, error.localizedDescription.UTF8String);
        return nil;
    }
    pthread_mutex_lock(&pso_mutex);
    id<MTLRenderPipelineState> other = (__bridge id<MTLRenderPipelineState>)map_get(&pso_map, key, sizeof *key, hash);
    if (other)
        pso = other;
    else
        map_put(&pso_map, key, sizeof *key, hash, (__bridge_retained void *)pso);
    pthread_mutex_unlock(&pso_mutex);
    if (!state)
        pso_record(key);
    frame_pso_ms += now_ms() - started;
    frame_pso_count++;
    if (getenv("RT_RN_LEAD")) {
        uint32_t pair[2] = { key->vs, key->ps };
        pthread_mutex_lock(&pso_mutex);
        uintptr_t speculated_layout = (uintptr_t)map_get(&speculated_pairs, pair, 8, fnv1a(pair, 8));
        pthread_mutex_unlock(&pso_mutex);
        char stream_list[96] = "";
        for (int stream = 0; stream < 16; stream++)
            if (key->strides[stream]) {
                size_t length = strlen(stream_list);
                snprintf(stream_list + length, sizeof stream_list - length, "%d%s ", stream,
                         key->rates[stream] ? "i" : "");
            }
        rt_log("[mtl] new pipeline %08x/%08x %.1f ms%s: pair %s (layout %u, spec layout %d) color %u,%u depth %u alpha "
               "%u srgb %u blend %u,%u,%u,%u,%u,%u,%u,%u streams %s",
               key->vs, key->ps, now_ms() - started, state ? " (was being built)" : "",
               speculated_layout ? "speculated" : "not loaded", key->layout, (int)speculated_layout - 1, key->color[0],
               key->color[1], key->depth, key->alpha_test, key->srgb_mask, key->blend[0].enable, key->blend[0].src,
               key->blend[0].dst, key->blend[0].op, key->blend[0].src_a, key->blend[0].dst_a, key->blend[0].op_a,
               key->blend[0].mask, stream_list);
    }
    return pso;
}
static id<MTLDepthStencilState> depth_state(const MtlDepthStencil *state, int has_depth, int has_stencil) {
    MtlDepthStencil key = *state;
    static int no_depth = -1;
    // RT_METAL_NODEPTH=1: draw with the depth and stencil tests off
    if (no_depth < 0)
        no_depth = getenv("RT_METAL_NODEPTH") != NULL;
    if (no_depth) {
        key.depth_test = 0;
        key.stencil = 0;
    }
    if (!has_depth) {
        key.depth_test = 0;
        key.depth_write = 0;
    }
    if (!has_stencil)
        key.stencil = 0;
    if (!key.stencil) {
        memset(&key.front, 0, sizeof key.front);
        memset(&key.back, 0, sizeof key.back);
        key.read_mask = key.write_mask = 0;
    }
    key.ref = 0;
    uint64_t hash = fnv1a(&key, sizeof key);
    id<MTLDepthStencilState> cached = (__bridge id<MTLDepthStencilState>)map_get(&dss_map, &key, sizeof key, hash);
    if (cached)
        return cached;
    MTLDepthStencilDescriptor *descriptor = [MTLDepthStencilDescriptor new];
    descriptor.depthCompareFunction = key.depth_test ? (MTLCompareFunction)key.depth_func : MTLCompareFunctionAlways;
    descriptor.depthWriteEnabled = key.depth_test && key.depth_write;
    if (key.stencil) {
        MTLStencilDescriptor *front = [MTLStencilDescriptor new];
        MTLStencilDescriptor *back = [MTLStencilDescriptor new];
        front.stencilFailureOperation = key.front.fail;
        front.depthFailureOperation = key.front.zfail;
        front.depthStencilPassOperation = key.front.pass;
        front.stencilCompareFunction = key.front.func;
        front.readMask = key.read_mask;
        front.writeMask = key.write_mask;
        back.stencilFailureOperation = key.back.fail;
        back.depthFailureOperation = key.back.zfail;
        back.depthStencilPassOperation = key.back.pass;
        back.stencilCompareFunction = key.back.func;
        back.readMask = key.read_mask;
        back.writeMask = key.write_mask;
        descriptor.frontFaceStencil = front;
        descriptor.backFaceStencil = back;
    }
    cached = [device newDepthStencilStateWithDescriptor:descriptor];
    map_put(&dss_map, &key, sizeof key, hash, (__bridge_retained void *)cached);
    return cached;
}
static id<MTLSamplerState> sampler(const MtlSampler *state) {
    MtlSampler key = *state;
    key.srgb = 0;
    uint64_t hash = fnv1a(&key, sizeof key);
    id<MTLSamplerState> cached = (__bridge id<MTLSamplerState>)map_get(&samp_map, &key, sizeof key, hash);
    if (cached)
        return cached;
    MTLSamplerDescriptor *descriptor = [MTLSamplerDescriptor new];
    descriptor.minFilter = key.min;
    descriptor.magFilter = key.mag;
    descriptor.mipFilter = key.mip;
    descriptor.maxAnisotropy = key.aniso > 1 ? key.aniso : 1;
    descriptor.sAddressMode = key.u;
    descriptor.tAddressMode = key.v;
    descriptor.rAddressMode = key.w;
    descriptor.borderColor = key.border;
    descriptor.lodMinClamp = key.max_level;
    descriptor.lodMaxClamp = FLT_MAX;
    if (@available(macOS 26.0, *))
        descriptor.lodBias = key.lod_bias;
    cached = [device newSamplerStateWithDescriptor:descriptor];
    map_put(&samp_map, &key, sizeof key, hash, (__bridge_retained void *)cached);
    return cached;
}

// ---------------- encoding ----------------
static MtlTarget enc_color[4], enc_depth;
static void target_size(uint32_t *width, uint32_t *height) {
    Texture *texture = texture_of(bound.color[0].tex);
    if (!texture)
        texture = texture_of(bound.depth.tex);
    *width = texture ? texture->desc.width >>
                           (texture == texture_of(bound.color[0].tex) ? bound.color[0].level : bound.depth.level)
                     : 1;
    *height = texture ? texture->desc.height >>
                            (texture == texture_of(bound.color[0].tex) ? bound.color[0].level : bound.depth.level)
                      : 1;
}
static id<MTLTexture> target_view(const MtlTarget *target, Texture *texture) {
    if (target->srgb && srgb_of(texture->tex.pixelFormat) != texture->tex.pixelFormat) {
        if (!texture->target_srgb)
            texture->target_srgb = [texture->tex newTextureViewWithPixelFormat:srgb_of(texture->tex.pixelFormat)];
        return texture->target_srgb;
    }
    return texture->tex;
}

// ---------------- deferred clears ----------------
// A clear is recorded and applied when its texture is next a render target: as that pass's clear load action (a
// full clear) or as a quad at the start of the pass (a viewport-sized one). On a tile GPU a pass loads and stores its
// whole attachments, so a pass of its own for a clear costs a full read and write of the target (a partial clear of
// a large shadow atlas: milliseconds); deferred, it costs nothing extra, and a depth clear whose result no pass ever
// attaches costs nothing at all. Before a texture is read (sampled, copied, presented, read back, uploaded to), its
// clears are applied in a small pass of their own (apply_pending_clears).
typedef struct {
    MtlTex tex;
    int level, face, depth;   // depth: the depth/stencil texture (flags DEPTH and/or STENCIL)
    int flags, full;
    float color[4], z;
    uint8_t stencil;
    MTLViewport viewport;   // the cleared area (viewport, without the half-pixel offset)
} PendingClear;
#define MAX_PENDING_CLEARS 32
static PendingClear pending_clears[MAX_PENDING_CLEARS];
static int pending_clear_count;
static void remove_pending_clear(int i) {
    memmove(&pending_clears[i], &pending_clears[i + 1], sizeof *pending_clears * (size_t)(pending_clear_count - i - 1));
    pending_clear_count--;
}
static int pending_clear_matches(const PendingClear *queued, MtlTex texture, int level, int face, int depth) {
    return queued->tex == texture && queued->level == level && queued->face == face && queued->depth == depth;
}
static int add_pending_clear(const PendingClear *queued) {
    if (queued->full)
        for (int i = pending_clear_count - 1; i >= 0; i--)   // a full clear supersedes earlier ones it covers
            if (pending_clear_matches(&pending_clears[i], queued->tex, queued->level, queued->face, queued->depth) &&
                (pending_clears[i].flags & ~queued->flags) == 0)
                remove_pending_clear(i);
    if (pending_clear_count >= MAX_PENDING_CLEARS)
        return 0;
    pending_clears[pending_clear_count++] = *queued;
    if (pass_log) {
        Texture *texture = texture_of(queued->tex);
        rt_log("[pass] pending clear tex %u %ux%u %s flags %d full %d rect %.0f,%.0f %.0fx%.0f value %g/%g",
               queued->tex, texture ? (unsigned)texture->desc.width : 0, texture ? (unsigned)texture->desc.height : 0,
               queued->depth ? "depth" : "color", queued->flags, queued->full, queued->viewport.originX,
               queued->viewport.originY, queued->viewport.width, queued->viewport.height,
               queued->depth ? queued->z : queued->color[0], queued->color[3]);
    }
    return 1;
}
// a clear quad inside the open encoder: writes only the attachments in color_mask (color) / depth / stencil
static id<MTLRenderPipelineState> clear_quad_pso(const uint32_t color_formats[4], uint32_t depth_format, int samples,
                                                 uint8_t color_mask) {
    static Map cache;
    uint32_t key[7] = { color_formats[0], color_formats[1],  color_formats[2], color_formats[3],
                        depth_format,     (uint32_t)samples, color_mask };
    uint64_t hash = fnv1a(key, sizeof key);
    id<MTLRenderPipelineState> pso = (__bridge id<MTLRenderPipelineState>)map_get(&cache, key, sizeof key, hash);
    if (pso)
        return pso;
    MTLRenderPipelineDescriptor *descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = [builtin_library newFunctionWithName:@"clear_vs"];
    descriptor.fragmentFunction = [builtin_library newFunctionWithName:@"clear_ps"];
    for (int i = 0; i < 4; i++) {
        descriptor.colorAttachments[i].pixelFormat = (MTLPixelFormat)color_formats[i];
        descriptor.colorAttachments[i].writeMask = (color_mask >> i) & 1 ? MTLColorWriteMaskAll : MTLColorWriteMaskNone;
    }
    descriptor.depthAttachmentPixelFormat = (MTLPixelFormat)depth_format;
    if (depth_format == MTLPixelFormatDepth32Float_Stencil8)
        descriptor.stencilAttachmentPixelFormat = (MTLPixelFormat)depth_format;
    descriptor.rasterSampleCount = samples ? samples : 1;
    pso = [device newRenderPipelineStateWithDescriptor:descriptor error:nil];
    map_put(&cache, key, sizeof key, hash, (__bridge_retained void *)pso);
    return pso;
}
static void clear_quad(id<MTLRenderCommandEncoder> pass_encoder, const uint32_t color_formats[4], uint32_t depth_format,
                       int samples, uint8_t color_mask, const PendingClear *queued, uint32_t width, uint32_t height) {
    [pass_encoder setRenderPipelineState:clear_quad_pso(color_formats, depth_format, samples, color_mask)];
    MtlDepthStencil state = { 0 };
    state.depth_test = queued->depth && (queued->flags & MTLR_CLEAR_DEPTH);
    state.depth_write = state.depth_test;
    state.depth_func = MTLCompareFunctionAlways;
    if (queued->depth && (queued->flags & MTLR_CLEAR_STENCIL)) {
        state.stencil = 1;
        state.front = state.back = (MtlStencilFace){ MTLStencilOperationReplace, MTLStencilOperationReplace,
                                                     MTLStencilOperationReplace, MTLCompareFunctionAlways };
        state.read_mask = state.write_mask = 0xFF;
    }
    [pass_encoder setDepthStencilState:depth_state(&state, depth_format != 0,
                                                   depth_format == MTLPixelFormatDepth32Float_Stencil8)];
    [pass_encoder setStencilReferenceValue:queued->stencil];
    [pass_encoder setCullMode:MTLCullModeNone];
    [pass_encoder setViewport:queued->viewport];
    [pass_encoder setScissorRect:(MTLScissorRect){ 0, 0, width, height }];
    float z = queued->z;
    [pass_encoder setVertexBytes:&z length:4 atIndex:0];
    [pass_encoder setFragmentBytes:queued->color length:16 atIndex:0];
    [pass_encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
}
static void end_encoder(void);
static void ensure_command_buffer(void);
// apply a texture's pending clears now, in a pass of their own (before it is read)
static void apply_pending_clears(MtlTex handle) {
    if (!pending_clear_count || !handle)
        return;
    int any = 0;
    for (int i = 0; i < pending_clear_count; i++)
        if (pending_clears[i].tex == handle)
            any = 1;
    if (!any)
        return;
    Texture *texture = texture_of(handle);
    if (!texture || !texture->tex) {
        for (int i = pending_clear_count - 1; i >= 0; i--)
            if (pending_clears[i].tex == handle)
                remove_pending_clear(i);
        return;
    }
    ensure_command_buffer();
    end_encoder();
    for (int i = 0; i < pending_clear_count;) {   // one pass per (level, face) of the texture
        if (pending_clears[i].tex != handle) {
            i++;
            continue;
        }
        int level = pending_clears[i].level;
        int face = pending_clears[i].face;
        int depth = pending_clears[i].depth;
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        uint32_t color_formats[4] = { 0 };
        uint32_t depth_format = 0;
        if (depth) {
            pass.depthAttachment.texture = texture->tex;
            pass.depthAttachment.level = level;
            pass.depthAttachment.slice = face;
            pass.depthAttachment.loadAction = MTLLoadActionLoad;
            pass.depthAttachment.storeAction = MTLStoreActionStore;
            if (texture->tex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) {
                pass.stencilAttachment.texture = texture->tex;
                pass.stencilAttachment.level = level;
                pass.stencilAttachment.slice = face;
                pass.stencilAttachment.loadAction = MTLLoadActionLoad;
                pass.stencilAttachment.storeAction = MTLStoreActionStore;
            }
            depth_format = (uint32_t)texture->tex.pixelFormat;
        } else {
            pass.colorAttachments[0].texture = texture->tex;
            pass.colorAttachments[0].level = level;
            pass.colorAttachments[0].slice = face;
            pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            color_formats[0] = (uint32_t)texture->tex.pixelFormat;
        }
        id<MTLRenderCommandEncoder> pass_encoder = [command_buffer renderCommandEncoderWithDescriptor:pass];
        uint32_t width = MAX(1u, (uint32_t)texture->tex.width >> level);
        uint32_t height = MAX(1u, (uint32_t)texture->tex.height >> level);
        for (int j = i; j < pending_clear_count;) {
            if (pending_clear_matches(&pending_clears[j], handle, level, face, depth)) {
                clear_quad(pass_encoder, color_formats, depth_format, texture->desc.samples, depth ? 0 : 1,
                           &pending_clears[j], width, height);
                remove_pending_clear(j);
            } else
                j++;
        }
        [pass_encoder endEncoding];
    }
    bound.targets_dirty = 1;
}
static void drop_pending_clears(MtlTex handle) {
    for (int i = pending_clear_count - 1; i >= 0; i--)
        if (pending_clears[i].tex == handle)
            remove_pending_clear(i);
}
static void apply_pending_clears_to_texture(id<MTLTexture> metal_texture) {   // by Metal texture (uploads)
    for (int i = 0; i < pending_clear_count; i++) {
        Texture *texture = texture_of(pending_clears[i].tex);
        if (texture && texture->tex == metal_texture) {
            apply_pending_clears(pending_clears[i].tex);
            i = -1;
        }
    }
}
static int pending_clears_exist(void) {
    return pending_clear_count;
}
static void apply_pending_clears_before_uploads(void) {
    pthread_mutex_lock(&uploads_mutex);
    int upload_total = upload_count;
    id<MTLTexture> upload_targets[64];
    int count = 0;
    for (int i = 0; i < upload_total && count < 64; i++)
        upload_targets[count++] = uploads[i].tex;
    pthread_mutex_unlock(&uploads_mutex);
    for (int i = 0; i < count; i++)
        apply_pending_clears_to_texture(upload_targets[i]);
}
// ---------------- scratch depth ----------------
// A depth buffer that is only ever tested inside regions cleared in the same pass (a shadow atlas: each tile cleared,
// then its casters drawn) and never read as a texture doesn't need its old contents, nor to be written back: after 30
// frames seen to qualify it is neither loaded nor stored (hundreds of MB a frame for a large atlas). One draw
// outside the cleared regions, or any read of the texture, puts it back to normal for good.
typedef struct {
    MtlTex texture;
    uint8_t bad, read;
    uint32_t clean, last;
} ScratchDepth;
static ScratchDepth scratch_depths[64];
static int scratch_depth_count;
static ScratchDepth *scratch_depth_of(MtlTex texture, int make) {
    for (int i = 0; i < scratch_depth_count; i++)
        if (scratch_depths[i].texture == texture)
            return &scratch_depths[i];
    if (!make || scratch_depth_count >= 64)
        return NULL;
    scratch_depths[scratch_depth_count] = (ScratchDepth){ texture, 0, 0, 0, 0xFFFFFFFFu };
    return &scratch_depths[scratch_depth_count++];
}
static void scratch_depth_is_read(MtlTex texture) {
    ScratchDepth *scratch = texture ? scratch_depth_of(texture, 0) : NULL;
    if (scratch && !scratch->read) {
        scratch->read = 1;
        rt_log("[mtl] depth %u is read (sampled/copied): not scratch", texture);
    }
}
static int pass_depth_tracked, pass_depth_cleared_whole, pass_depth_rect_count, pass_depth_clean, pass_depth_drawn,
    pass_depth_scratch;
static MtlTex pass_depth_texture;
static float pass_depth_rects[16][4];   // x0 y0 x1 y1 of the depth regions cleared in this pass
static void pass_depth_clear_rect(const MTLViewport *viewport) {
    if (pass_depth_rect_count < 16) {
        float *rect = pass_depth_rects[pass_depth_rect_count++];
        rect[0] = (float)viewport->originX;
        rect[1] = (float)viewport->originY;
        rect[2] = (float)(viewport->originX + viewport->width);
        rect[3] = (float)(viewport->originY + viewport->height);
    } else
        pass_depth_clean = 0;
}
// a draw that uses depth, over this area
static void pass_depth_draw(float x0, float y0, float x1, float y1) {
    pass_depth_drawn = 1;
    if (pass_depth_cleared_whole)
        return;
    for (int i = 0; i < pass_depth_rect_count; i++) {
        float *rect = pass_depth_rects[i];
        if (x0 >= rect[0] - 1 && y0 >= rect[1] - 1 && x1 <= rect[2] + 1 && y1 <= rect[3] + 1)
            return;
    }
    if (pass_depth_clean) {
        static int logged;
        if (logged++ < 6) {
            rt_log("[mtl] depth %u: draw %.0f,%.0f-%.0f,%.0f outside %d cleared regions%s", pass_depth_texture, x0, y0,
                   x1, y1, pass_depth_rect_count, pass_depth_rect_count ? ":" : "");
            for (int i = 0; i < pass_depth_rect_count && i < 6; i++)
                rt_log("[mtl]   cleared %.0f,%.0f-%.0f,%.0f", pass_depth_rects[i][0], pass_depth_rects[i][1],
                       pass_depth_rects[i][2], pass_depth_rects[i][3]);
        }
    }
    pass_depth_clean = 0;
}
static void pass_depth_end(void) {
    if (!pass_depth_tracked || !pass_depth_drawn) {
        pass_depth_tracked = 0;
        return;
    }
    ScratchDepth *scratch = scratch_depth_of(pass_depth_texture, 1);
    if (scratch) {
        if (!pass_depth_clean) {
            if (!scratch->bad && pass_depth_scratch)
                rt_log("[mtl] depth %u was used outside its cleared regions: loaded and stored again",
                       pass_depth_texture);
            scratch->bad = 1;
        } else if (scratch->last != frame_no) {
            scratch->last = frame_no;
            if (++scratch->clean == 30 && !scratch->bad && !scratch->read) {
                Texture *texture = texture_of(pass_depth_texture);
                rt_log("[mtl] depth %u (%ux%u) is scratch: not loaded or stored", pass_depth_texture,
                       texture ? (unsigned)texture->desc.width : 0, texture ? (unsigned)texture->desc.height : 0);
            }
        }
    }
    pass_depth_tracked = 0;
}
static int is_scratch_depth(MtlTex texture) {
    static int off = -1;
    // RT_METAL_NO_SCRATCH_DEPTH=1: always load and store depth buffers, never treat one as scratch
    if (off < 0)
        off = getenv("RT_METAL_NO_SCRATCH_DEPTH") != NULL;
    ScratchDepth *scratch = scratch_depth_of(texture, 0);
    return !off && scratch && !scratch->bad && !scratch->read && scratch->clean >= 30;
}

// ---------------- full-screen first draws ----------------
// A pass whose first draw replaces every pixel of its color target (a post-effect quad: at most 6 vertices spanning
// clip space, full viewport and scissor, no blending, all channels written, no alpha test or depth) doesn't need the
// target's old contents: it isn't loaded (on a tile GPU, a full read of the target saved).
// RT_METAL_NO_FULLSCREEN_SKIP=1 turns it off; RT_METAL_SKIP_CHECK=1 clears such targets to magenta instead, so a wrong
// guess shows on screen.
static uint32_t draw_first, draw_count;
static int draw_indexed, pass_first_full;
static int full_cover(uint32_t width, uint32_t height) {
    static int off = -1;
    if (off < 0)
        off = getenv("RT_METAL_NO_FULLSCREEN_SKIP") != NULL;
    if (off || draw_indexed || draw_count < 3 || draw_count > 6 || bound.alpha_func != 7) {
        // RT_METAL_SKIP_DEBUG=1: log why small draws were not skipped as full-screen passes (the first six)
        if (getenv("RT_METAL_SKIP_DEBUG") && !draw_indexed && draw_count <= 6) {
            static int logged;
            if (logged++ < 6)
                rt_log("[skip] rejected: count %u alpha %d", draw_count, bound.alpha_func);
        }
        return 0;
    }
    if (bound.viewport.originX - 0.5 > 0 || bound.viewport.originY - 0.5 > 0 || bound.viewport.width < width ||
        bound.viewport.height < height)
        return 0;
    if (bound.scissor.x > 0 || bound.scissor.y > 0 || bound.scissor.x + bound.scissor.width < width ||
        bound.scissor.y + bound.scissor.height < height)
        return 0;
    const MtlVertexElement *position = NULL;
    for (int j = 0; j < layouts[bound.layout].count; j++) {
        const MtlVertexElement *element = &layouts[bound.layout].elements[j];
        if ((element->usage == 0 || element->usage == 9) && element->index == 0) {
            position = element;
            break;
        }
    }
    if (getenv("RT_METAL_SKIP_DEBUG") && (!position || position->stream >= 15)) {
        static int logged;
        if (logged++ < 6) {
            char layout_text[200] = "";
            size_t length = 0;
            for (int j = 0; j < layouts[bound.layout].count && length < 180; j++)
                length +=
                    (size_t)snprintf(layout_text + length, sizeof layout_text - length, " %u.%u f%u",
                                     layouts[bound.layout].elements[j].usage, layouts[bound.layout].elements[j].index,
                                     layouts[bound.layout].elements[j].format);
            rt_log("[skip] no position: layout%s", layout_text);
        }
    }
    if (!position || position->stream >= 15 ||
        (position->format != MTLVertexFormatFloat2 && position->format != MTLVertexFormatFloat3 &&
         position->format != MTLVertexFormatFloat4))
        return 0;
    const Stream *stream = &bound.streams[position->stream];
    if (!stream->addr || !stream->stride || stream->rate)
        return 0;
    if (getenv("RT_METAL_SKIP_DEBUG")) {
        static int logged;
        if (logged++ < 12) {
            const float *coords = (const float *)G2H(stream->addr + draw_first * stream->stride + position->offset);
            rt_log("[skip] %ux%u vp %.1f,%.1f %.0fx%.0f fmt %u count %u v0 %g %g %g %g", width, height,
                   bound.viewport.originX, bound.viewport.originY, bound.viewport.width, bound.viewport.height,
                   position->format, draw_count, coords[0], coords[1],
                   position->format >= MTLVertexFormatFloat3 ? coords[2] : 0,
                   position->format == MTLVertexFormatFloat4 ? coords[3] : 0);
        }
    }
    float x0 = 1e9f;
    float y0 = 1e9f;
    float x1 = -1e9f;
    float y1 = -1e9f;
    for (uint32_t vertex = draw_first; vertex < draw_first + draw_count; vertex++) {
        const float *coords = (const float *)G2H(stream->addr + vertex * stream->stride + position->offset);
        if (position->format == MTLVertexFormatFloat4 && coords[3] != 0.0f &&
            (coords[3] < 0.999f || coords[3] > 1.001f))
            return 0;   // w 0 (the shader sets it) or 1
        x0 = MIN(x0, coords[0]);
        x1 = MAX(x1, coords[0]);
        y0 = MIN(y0, coords[1]);
        y1 = MAX(y1, coords[1]);
    }
    return x0 <= -0.999f && x1 >= 0.999f && y0 <= -0.999f && y1 >= 0.999f;   // clip space, the whole of it
}

// depth attachment decisions: per (color target 0, depth target, the pass's first draw's shaders), whether the pass
// needed depth last time (it is learned at the end of each pass)
static int enc_has_depth, pass_want_depth, pass_needed_depth;
static uint32_t pass_first_vs, pass_first_ps;
static struct {
    uint32_t color, depth, vs, ps;
    uint8_t used, want;
} depth_wanted_cache[1024];
static uint32_t depth_wanted_slot(uint32_t vs, uint32_t ps) {
    uint32_t key[4] = { bound.color[0].tex, bound.depth.tex, vs, ps };
    return (uint32_t)fnv1a(key, sizeof key) & 1023;
}
static int depth_wanted(uint32_t vs, uint32_t ps) {
    uint32_t slot = depth_wanted_slot(vs, ps);
    return depth_wanted_cache[slot].used && depth_wanted_cache[slot].color == bound.color[0].tex &&
           depth_wanted_cache[slot].depth == bound.depth.tex && depth_wanted_cache[slot].vs == vs &&
           depth_wanted_cache[slot].ps == ps && depth_wanted_cache[slot].want;
}
static void depth_learn(void) {   // at the end of a pass (bound still holds its targets unless they changed: use enc_*)
    if (!enc_depth.tex)
        return;
    uint32_t key[4] = { enc_color[0].tex, enc_depth.tex, pass_first_vs, pass_first_ps };
    uint32_t slot = (uint32_t)fnv1a(key, sizeof key) & 1023;
    depth_wanted_cache[slot].used = 1;
    depth_wanted_cache[slot].color = enc_color[0].tex;
    depth_wanted_cache[slot].depth = enc_depth.tex;
    depth_wanted_cache[slot].vs = pass_first_vs;
    depth_wanted_cache[slot].ps = pass_first_ps;
    depth_wanted_cache[slot].want = (uint8_t)pass_needed_depth;
}
// The pass's first draw covers the whole of this color attachment and blends nothing (pass_first_full), so its old
// contents are never seen: they aren't loaded, and the clears still pending for it are dropped.
static void skip_color_load(MTLRenderPassColorAttachmentDescriptor *attachment, const MtlTarget *target) {
    static int check = -1;
    if (check < 0)
        check = getenv("RT_METAL_SKIP_CHECK") != NULL;
    for (int j = pending_clear_count - 1; j >= 0; j--)
        if (pending_clear_matches(&pending_clears[j], target->tex, target->level, target->face, 0))
            remove_pending_clear(j);   // overwritten too
    if (check) {
        attachment.loadAction = MTLLoadActionClear;
        attachment.clearColor = MTLClearColorMake(1, 0, 1, 1);
    } else
        attachment.loadAction = MTLLoadActionDontCare;
    debug_counts[7]++;
}

// The clears pending for this color attachment, in order: superseded when the pass clears it anyway, and a full one
// becomes the pass's load action. Stops at the first partial one, which is drawn as a quad once the pass is open
// (with any after it).
static void take_pending_color_clears(MTLRenderPassColorAttachmentDescriptor *attachment, const MtlTarget *target,
                                      int pass_clears_color) {
    for (int j = 0; j < pending_clear_count;) {
        PendingClear *queued = &pending_clears[j];
        if (!pending_clear_matches(queued, target->tex, target->level, target->face, 0)) {
            j++;
            continue;
        }
        if (pass_clears_color) {
            remove_pending_clear(j);
            continue;
        }
        if (queued->full && attachment.loadAction == MTLLoadActionLoad) {
            attachment.loadAction = MTLLoadActionClear;
            attachment.clearColor =
                MTLClearColorMake(queued->color[0], queued->color[1], queued->color[2], queued->color[3]);
            remove_pending_clear(j);
            continue;
        }
        break;
    }
}

// Color target `i` as the pass's attachment (nothing when none is bound there).
static void set_color_attachment(MTLRenderPassDescriptor *pass, int i, int clear, const float color[4]) {
    const MtlTarget *target = &bound.color[i];
    Texture *texture = texture_of(target->tex);
    if (!texture)
        return;
    MTLRenderPassColorAttachmentDescriptor *attachment = pass.colorAttachments[i];
    attachment.texture = target_view(target, texture);
    attachment.level = target->level;
    attachment.slice = target->face;
    attachment.loadAction = (clear & MTLR_CLEAR_COLOR) ? MTLLoadActionClear : MTLLoadActionLoad;
    if (clear & MTLR_CLEAR_COLOR)
        attachment.clearColor = MTLClearColorMake(color[0], color[1], color[2], color[3]);
    attachment.storeAction = MTLStoreActionStore;
    if (pass_first_full && !(clear & MTLR_CLEAR_COLOR) && !bound.blend[i].enable && bound.blend[i].mask == 15) {
        skip_color_load(attachment, target);
        return;
    }
    take_pending_color_clears(attachment, target, clear & MTLR_CLEAR_COLOR);
}

// The clears pending for the depth target, as for color: superseded by the pass's own clear, or a full one becomes
// the load action of depth and of stencil.
static void take_pending_depth_clears(MTLRenderPassDescriptor *pass, int clear, int has_stencil) {
    for (int j = 0; j < pending_clear_count;) {
        PendingClear *queued = &pending_clears[j];
        if (!pending_clear_matches(queued, bound.depth.tex, bound.depth.level, bound.depth.face, 1)) {
            j++;
            continue;
        }
        int need = (queued->flags & MTLR_CLEAR_DEPTH ? MTLR_CLEAR_DEPTH : 0) |
                   (has_stencil && (queued->flags & MTLR_CLEAR_STENCIL) ? MTLR_CLEAR_STENCIL : 0);
        if ((clear & need) == need) {
            remove_pending_clear(j);
            continue;
        }
        if (queued->full && !(clear & (MTLR_CLEAR_DEPTH | MTLR_CLEAR_STENCIL)) &&
            pass.depthAttachment.loadAction == MTLLoadActionLoad) {
            if (queued->flags & MTLR_CLEAR_DEPTH) {
                pass.depthAttachment.loadAction = MTLLoadActionClear;
                pass.depthAttachment.clearDepth = queued->z;
                pass_depth_cleared_whole = 1;
            }
            if (has_stencil && (queued->flags & MTLR_CLEAR_STENCIL)) {
                pass.stencilAttachment.loadAction = MTLLoadActionClear;
                pass.stencilAttachment.clearStencil = queued->stencil;
            }
            remove_pending_clear(j);
            continue;
        }
        break;
    }
}

// A scratch depth buffer's old contents are never needed and its new ones never read: keep it on chip.
static void keep_depth_on_chip(MTLRenderPassDescriptor *pass) {
    if (pass.depthAttachment.loadAction == MTLLoadActionLoad)
        pass.depthAttachment.loadAction = MTLLoadActionDontCare;
    pass.depthAttachment.storeAction = MTLStoreActionDontCare;
    if (pass.stencilAttachment.texture) {
        if (pass.stencilAttachment.loadAction == MTLLoadActionLoad)
            pass.stencilAttachment.loadAction = MTLLoadActionDontCare;
        pass.stencilAttachment.storeAction = MTLStoreActionDontCare;
    }
}

// The bound depth target as the pass's depth (and stencil) attachment, and the pass's depth tracking started.
static void set_depth_attachment(MTLRenderPassDescriptor *pass, Texture *depth_texture, int clear, float depth,
                                 uint8_t stencil) {
    pass.depthAttachment.texture = depth_texture->tex;
    pass.depthAttachment.level = bound.depth.level;
    pass.depthAttachment.loadAction = (clear & MTLR_CLEAR_DEPTH) ? MTLLoadActionClear : MTLLoadActionLoad;
    pass.depthAttachment.clearDepth = depth;
    pass.depthAttachment.storeAction = MTLStoreActionStore;
    int has_stencil = depth_texture->tex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8;
    if (has_stencil) {
        pass.stencilAttachment.texture = depth_texture->tex;
        pass.stencilAttachment.level = bound.depth.level;
        pass.stencilAttachment.loadAction = (clear & MTLR_CLEAR_STENCIL) ? MTLLoadActionClear : MTLLoadActionLoad;
        pass.stencilAttachment.clearStencil = stencil;
        pass.stencilAttachment.storeAction = MTLStoreActionStore;
    }
    pass_depth_tracked = 1;
    pass_depth_texture = bound.depth.tex;
    pass_depth_rect_count = 0;
    pass_depth_clean = 1;
    pass_depth_drawn = 0;
    pass_depth_cleared_whole = (clear & MTLR_CLEAR_DEPTH) != 0;
    take_pending_depth_clears(pass, clear, has_stencil);
    // partial pending depth clears become quads at the start of this pass: regions the draws may use
    for (int j = 0; j < pending_clear_count; j++)
        if (pending_clear_matches(&pending_clears[j], bound.depth.tex, bound.depth.level, bound.depth.face, 1) &&
            (pending_clears[j].flags & MTLR_CLEAR_DEPTH))
            pass_depth_clear_rect(&pending_clears[j].viewport);
    pass_depth_scratch = is_scratch_depth(bound.depth.tex);
    if (pass_depth_scratch)
        keep_depth_on_chip(pass);
}

// The pass log (pass_log): GPU timestamps at the start and end of the pass's vertex and fragment stages, for the
// first 64 passes of the frame.
static void time_pass(MTLRenderPassDescriptor *pass) {
    if (!pass_counter_samples) {
        id<MTLCounterSet> timestamps = nil;
        for (id<MTLCounterSet> counter_set in device.counterSets)
            if ([counter_set.name isEqualToString:MTLCommonCounterSetTimestamp])
                timestamps = counter_set;
        if (timestamps && [device supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary]) {
            MTLCounterSampleBufferDescriptor *counter_descriptor = [MTLCounterSampleBufferDescriptor new];
            counter_descriptor.counterSet = timestamps;
            counter_descriptor.storageMode = MTLStorageModeShared;
            counter_descriptor.sampleCount = 64 * 4;
            pass_counter_samples = [device newCounterSampleBufferWithDescriptor:counter_descriptor error:nil];
        }
    }
    if (pass_counter_samples && pass_count < 64) {
        MTLRenderPassSampleBufferAttachmentDescriptor *attachment = pass.sampleBufferAttachments[0];
        attachment.sampleBuffer = pass_counter_samples;
        attachment.startOfVertexSampleIndex = 4 * pass_count;
        attachment.endOfVertexSampleIndex = 4 * pass_count + 1;
        attachment.startOfFragmentSampleIndex = 4 * pass_count + 2;
        attachment.endOfFragmentSampleIndex = 4 * pass_count + 3;
    }
    pass_count++;
}

// The remaining (partial) pending clears of the open pass's attachments, in order, as quads.
static void draw_pending_clears(MTLRenderPassDescriptor *pass, Texture *depth_texture) {
    uint32_t color_formats[4] = { 0 };
    uint32_t width = 1;
    uint32_t height = 1;
    for (int i = 0; i < 4; i++)
        if (pass.colorAttachments[i].texture)
            color_formats[i] = (uint32_t)pass.colorAttachments[i].texture.pixelFormat;
    uint32_t depth_format = depth_texture ? (uint32_t)depth_texture->tex.pixelFormat : 0;
    target_size(&width, &height);
    int samples = 1;
    Texture *any = texture_of(bound.color[0].tex) ? texture_of(bound.color[0].tex) : depth_texture;
    if (any)
        samples = any->desc.samples;
    for (int j = 0; j < pending_clear_count;) {
        PendingClear *queued = &pending_clears[j];
        int hit = 0;
        uint8_t color_mask = 0;
        for (int i = 0; i < 4; i++)
            if (pass.colorAttachments[i].texture &&
                pending_clear_matches(queued, bound.color[i].tex, bound.color[i].level, bound.color[i].face, 0)) {
                color_mask |= (uint8_t)(1 << i);
                hit = 1;
            }
        if (depth_texture && pending_clear_matches(queued, bound.depth.tex, bound.depth.level, bound.depth.face, 1))
            hit = 1;
        if (hit) {
            clear_quad(encoder, color_formats, depth_format, samples, color_mask, queued, width, height);
            remove_pending_clear(j);
        } else
            j++;
    }
}

// The pass log (pass_log): the pass's attachments as text, and its counters started.
static void describe_pass(MTLRenderPassDescriptor *pass, Texture *depth_texture, int clear) {
    size_t length = 0;
    pass_desc[0] = 0;
    for (int i = 0; i < 4; i++)
        if (pass.colorAttachments[i].texture) {
            id<MTLTexture> attachment_texture = pass.colorAttachments[i].texture;
            length +=
                (size_t)snprintf(pass_desc + length, sizeof pass_desc - length, "c%d %lux%lu f%lu %s ", i,
                                 (unsigned long)attachment_texture.width, (unsigned long)attachment_texture.height,
                                 (unsigned long)attachment_texture.pixelFormat,
                                 pass.colorAttachments[i].loadAction == MTLLoadActionClear ? "clr" : "load");
        }
    if (depth_texture)
        snprintf(pass_desc + length, sizeof pass_desc - length, "d %lux%lu f%lu %s",
                 (unsigned long)depth_texture->tex.width, (unsigned long)depth_texture->tex.height,
                 (unsigned long)depth_texture->tex.pixelFormat,
                 pass.depthAttachment.loadAction == MTLLoadActionClear ? "clr" : "load");
    pass_draws = 0;
    pass_depth_used = 0;
    pass_clear = clear;
}

// begin a render pass on the current targets; clear = load actions for a full-target clear
static void begin_pass(int clear, const float color[4], float depth, uint8_t stencil) {
    ensure_command_buffer();
    end_encoder();
    flush_uploads(command_buffer);
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    for (int i = 0; i < 4; i++)
        set_color_attachment(pass, i, clear, color);
    Texture *depth_texture = texture_of(bound.depth.tex);
    // depth only when the pass uses it (a full-screen pass that never tests or writes it would load and store the
    // whole depth buffer for nothing): it clears it, its first draw needs it, or it did last time (depth_wanted)
    int have_color = pass.colorAttachments[0].texture || pass.colorAttachments[1].texture;
    if (depth_texture && have_color && !(clear & (MTLR_CLEAR_DEPTH | MTLR_CLEAR_STENCIL)) && !pass_want_depth)
        depth_texture = NULL;
    enc_has_depth = depth_texture != NULL;
    pass_needed_depth = (clear & (MTLR_CLEAR_DEPTH | MTLR_CLEAR_STENCIL)) != 0;
    if (depth_texture)
        set_depth_attachment(pass, depth_texture, clear, depth, stencil);
    if (!pass.colorAttachments[0].texture && !depth_texture) {
        static int logged;
        if (logged++ < 3) {
            Texture *color_texture = texture_of(bound.color[0].tex);
            rt_log("[mtl] no attachments: color0 %u (%s) depth %u", bound.color[0].tex,
                   color_texture ? (color_texture->tex ? "live" : "destroyed") : "none", bound.depth.tex);
        }
        return;
    }
    if (pass_log)
        time_pass(pass);
    encoder = [command_buffer renderCommandEncoderWithDescriptor:pass];
    debug_counts[3]++;
    if (pending_clear_count)
        draw_pending_clears(pass, depth_texture);
    if (pass_log)
        describe_pass(pass, depth_texture, clear);
    memcpy(enc_color, bound.color, sizeof enc_color);
    enc_depth = bound.depth;
    bound.targets_dirty = 0;
    bound.viewport_dirty = bound.scissor_dirty = 1;
    bound.consts_dirty[0] = bound.consts_dirty[1] = 1;
}
static void ensure_pass_for(int need_depth, uint32_t vs, uint32_t ps) {
    int depth_ok = !need_depth || enc_has_depth || !texture_of(bound.depth.tex);
    if (!encoder || bound.targets_dirty || !depth_ok) {
        if (encoder && depth_ok && !memcmp(enc_color, bound.color, sizeof enc_color) &&
            !memcmp(&enc_depth, &bound.depth, sizeof enc_depth)) {
            bound.targets_dirty = 0;
            return;
        }
        // a new pass (or the same targets again, now with depth: a draw needs it after all; then the pass being ended
        // is remembered as needing depth, so next time it starts with it and isn't split)
        if (encoder && !depth_ok)
            pass_needed_depth = 1;
        pass_want_depth = need_depth || depth_wanted(vs, ps);
        pass_first_vs = vs;
        pass_first_ps = ps;
        begin_pass(0, NULL, 0, 0);
        pass_want_depth = 0;
    }
}
static void ensure_pass(void) {
    ensure_pass_for(1, 0, 0);
}
static void apply_rect_state(void) {
    uint32_t width, height;
    target_size(&width, &height);
    if (bound.viewport_dirty) {
        [encoder setViewport:bound.viewport];
        bound.viewport_dirty = 0;
    }
    MTLScissorRect scissor = bound.scissor;
    if (scissor.x >= width || scissor.y >= height)
        scissor = (MTLScissorRect){ 0, 0, 0, 0 };
    else {
        if (scissor.x + scissor.width > width)
            scissor.width = width - scissor.x;
        if (scissor.y + scissor.height > height)
            scissor.height = height - scissor.y;
    }
    [encoder setScissorRect:scissor];
}

// The pipeline a draw with the bound state needs, but for its depth format, which depends on the pass.
static void fill_pso_key(PsoKey *key) {
    memset(key, 0, sizeof *key);
    key->vs = bound.vs;
    key->ps = bound.ps;
    key->layout = bound.layout;
    // 7 is MTLCompareFunctionAlways: the test is off -> the variant without discard
    key->alpha_test = bound.alpha_func != 7;
    for (int i = 0; i < 4; i++) {
        Texture *texture = texture_of(bound.color[i].tex);
        if (texture) {
            key->color[i] = (uint32_t)target_view(&bound.color[i], texture).pixelFormat;
            key->blend[i] = bound.blend[i];
            key->samples = texture->desc.samples;
        }
    }
    // only the streams the layout reads (as mtlr_speculate keys them)
    for (int j = 0; j < layouts[key->layout].count; j++) {
        int stream = layouts[key->layout].elements[j].stream;
        if (stream < 15) {
            key->strides[stream] = bound.streams[stream].addr && bound.streams[stream].stride;
            key->rates[stream] = (uint8_t)bound.streams[stream].rate;
        }
    }
}

// The textures the draw samples are about to be read: a clear pending for one happens first, and a scratch depth
// buffer among them isn't scratch any more.
static void ready_sampled_textures(void) {
    if (pending_clear_count)
        for (int stage = 0; stage < 2; stage++)
            for (int i = 0; i < 16; i++)
                if (bound.tex[stage][i])
                    apply_pending_clears(bound.tex[stage][i]);   // read: clear it first
    if (scratch_depth_count)
        for (int stage = 0; stage < 2; stage++)
            for (int i = 0; i < 16; i++)
                if (bound.tex[stage][i])
                    scratch_depth_is_read(bound.tex[stage][i]);
}

// Tells the pass's depth tracking the area this draw can touch: the viewport, cut to the scissor rect.
static void note_depth_draw_area(void) {
    float x0 = (float)(bound.viewport.originX - 0.5);
    float y0 = (float)(bound.viewport.originY - 0.5);
    float x1 = x0 + (float)bound.viewport.width;
    float y1 = y0 + (float)bound.viewport.height;
    float scissor_x0 = (float)bound.scissor.x;
    float scissor_y0 = (float)bound.scissor.y;
    float scissor_x1 = scissor_x0 + (float)bound.scissor.width;
    float scissor_y1 = scissor_y0 + (float)bound.scissor.height;
    if (scissor_x1 > scissor_x0 && scissor_y1 > scissor_y0) {
        x0 = MAX(x0, scissor_x0);
        y0 = MAX(y0, scissor_y0);
        x1 = MIN(x1, scissor_x1);
        y1 = MIN(y1, scissor_y1);
    }
    pass_depth_draw(x0, y0, x1, y1);
}

// The pipeline and the fixed-function state of the draw: depth and stencil, blend colour, culling, fill, depth bias,
// viewport and scissor.
static void bind_fixed_state(id<MTLRenderPipelineState> pso, Texture *depth_texture) {
    [encoder setRenderPipelineState:pso];
    [encoder setDepthStencilState:depth_state(&bound.depth_stencil, depth_texture != NULL,
                                              depth_texture && depth_texture->tex.pixelFormat ==
                                                                   MTLPixelFormatDepth32Float_Stencil8)];
    [encoder setStencilReferenceValue:bound.depth_stencil.ref];
    [encoder setBlendColorRed:bound.blend_factor[0]
                        green:bound.blend_factor[1]
                         blue:bound.blend_factor[2]
                        alpha:bound.blend_factor[3]];
    [encoder setCullMode:(MTLCullMode)bound.raster.cull];
    [encoder setFrontFacingWinding:bound.raster.ccw_front ? MTLWindingCounterClockwise : MTLWindingClockwise];
    [encoder setTriangleFillMode:(MTLTriangleFillMode)bound.raster.fill];
    [encoder setDepthBias:bound.raster.depth_bias slopeScale:bound.raster.slope_bias clamp:0];
    apply_rect_state();
}

// The vertex streams the pipeline reads, straight from guest memory, and the buffer of zeros in slot 15.
static void bind_vertex_streams(const PsoKey *key) {
    for (int stream = 0; stream < 15; stream++)
        if (key->strides[stream])
            [encoder setVertexBuffer:guest
                              offset:bound.streams[stream].addr
                     attributeStride:bound.streams[stream].stride
                             atIndex:stream];
    if (!zero_buf)
        zero_buf = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
    [encoder setVertexBuffer:zero_buf offset:0 atIndex:15];
}

// per-attribute scale for integer formats (see bound_format)
static void bind_attribute_scales(void) {
    float scale[16];
    for (int i = 0; i < 16; i++)
        scale[i] = 1;
    const Sm3ShaderInfo *vertex_info = mtlr_shader_info(bound.vs);
    for (int i = 0; vertex_info && i < vertex_info->ninputs; i++)
        for (int j = 0; j < layouts[bound.layout].count; j++) {
            const MtlVertexElement *element = &layouts[bound.layout].elements[j];
            if (element->usage == vertex_info->inputs[i].usage && element->index == vertex_info->inputs[i].index &&
                vertex_info->inputs[i].reg < 16) {
                bound_format(element->format, &scale[vertex_info->inputs[i].reg]);
                break;
            }
        }
    [encoder setVertexBytes:scale length:sizeof scale atIndex:SM3_ATTR_SCALE_BUFFER];
}

// One stage's constants and the legacy blocks its shader reads (sm3msl.h). stage: 0 vertex, 1 fragment.
static void bind_stage_constants(int stage, const Sm3ShaderInfo *shader) {
    id<MTLBuffer> ring = rings[ring_frame];
    if (shader->cbv_mask & (1 << SM3_CBV_FLOAT)) {
        uint32_t offset = ring_put(bound.consts[stage], stage ? 224 * 16 : 256 * 16);
        if (stage)
            [encoder setFragmentBuffer:ring offset:offset atIndex:SM3_BUFFER_BASE + SM3_CBV_FLOAT];
        else
            [encoder setVertexBuffer:ring offset:offset atIndex:SM3_BUFFER_BASE + SM3_CBV_FLOAT];
    }
    if (shader->cbv_mask & (1 << SM3_CBV_ALPHA_TEST)) {
        Sm3AlphaTest alpha = { (uint32_t)bound.alpha_func, 0, (uint32_t)bound.alpha_ref };
        [encoder setFragmentBytes:&alpha length:sizeof alpha atIndex:SM3_BUFFER_BASE + SM3_CBV_ALPHA_TEST];
    }
    if (shader->cbv_mask & (1 << SM3_CBV_CLIP_PLANES)) {
        Sm3ClipPlanes planes = { 0 };
        if (stage)
            [encoder setFragmentBytes:&planes length:sizeof planes atIndex:SM3_BUFFER_BASE + SM3_CBV_CLIP_PLANES];
        else
            [encoder setVertexBytes:&planes length:sizeof planes atIndex:SM3_BUFFER_BASE + SM3_CBV_CLIP_PLANES];
    }
    if (shader->cbv_mask & (1 << SM3_CBV_POINT_ARGS)) {
        Sm3PointArgs point_args = { 0, 1, 1, 64 };
        if (stage)
            [encoder setFragmentBytes:&point_args
                               length:sizeof point_args
                              atIndex:SM3_BUFFER_BASE + SM3_CBV_POINT_ARGS];
        else
            [encoder setVertexBytes:&point_args length:sizeof point_args atIndex:SM3_BUFFER_BASE + SM3_CBV_POINT_ARGS];
    }
}

// One stage's textures and samplers, and the block that tells its shader about them.
static void bind_stage_textures(int stage, const Sm3ShaderInfo *shader) {
    Sm3SamplerState sampler_states[16];
    memset(sampler_states, 0, sizeof sampler_states);
    for (int unit = 0; unit < 16; unit++) {
        if (!shader->sampler_type[unit])
            continue;
        Texture *texture = texture_of(bound.tex[stage][unit]);
        if (!texture || !texture->tex) {
            sampler_states[unit].is_null = 1;
            continue;
        }
        sampler_states[unit].texture_type = shader->sampler_type[unit];
        id<MTLTexture> view = sample_view(texture, bound.samplers[stage][unit].srgb);
        id<MTLSamplerState> sampler_state = sampler(&bound.samplers[stage][unit]);
        if (stage) {
            [encoder setFragmentTexture:view atIndex:unit];
            [encoder setFragmentSamplerState:sampler_state atIndex:unit];
        } else {
            [encoder setVertexTexture:view atIndex:unit];
            [encoder setVertexSamplerState:sampler_state atIndex:unit];
        }
    }
    if (shader->cbv_mask & (1 << SM3_CBV_SAMPLER_STATE)) {
        if (stage)
            [encoder setFragmentBytes:sampler_states
                               length:sizeof sampler_states
                              atIndex:SM3_BUFFER_BASE + SM3_CBV_SAMPLER_STATE];
        else
            [encoder setVertexBytes:sampler_states
                             length:sizeof sampler_states
                            atIndex:SM3_BUFFER_BASE + SM3_CBV_SAMPLER_STATE];
    }
}

// Everything a draw needs but the draw call itself: the pass, the pipeline, and the bound state on the encoder.
// Returns 0 when nothing is to be drawn (the renderer is off, a look-ahead pass, no pass or no pipeline yet).
static int prepare_draw(void) {
    if (!active)
        return 0;
    PsoKey key;
    fill_pso_key(&key);
    Texture *depth_texture = texture_of(bound.depth.tex);
    int need_depth = bound.depth_stencil.depth_test || bound.depth_stencil.depth_write || bound.depth_stencil.stencil;
    if (lookahead) {   // look-ahead pass: start what's missing, draw nothing (depth: as ensure_pass will likely decide)
        if (depth_texture && (need_depth || !key.color[0] || depth_wanted(bound.vs, bound.ps))) {
            key.depth = (uint32_t)depth_texture->tex.pixelFormat;
            key.samples = depth_texture->desc.samples;
        }
        pso_prefetch(&key);
        return 0;
    }
    ready_sampled_textures();
    {
        uint32_t width = 1, height = 1;
        target_size(&width, &height);
        pass_first_full = !need_depth && full_cover(width, height);
    }
    ensure_pass_for(need_depth, bound.vs, bound.ps);
    pass_first_full = 0;
    if (!encoder) {
        debug_counts[1]++;
        return 0;
    }
    if (!enc_has_depth)
        depth_texture = NULL;
    if (depth_texture) {
        key.depth = (uint32_t)depth_texture->tex.pixelFormat;
        key.samples = depth_texture->desc.samples;
    }
    if (need_depth)
        pass_needed_depth = 1;
    if (need_depth && depth_texture && pass_depth_tracked)
        note_depth_draw_area();
    id<MTLRenderPipelineState> pso = pipeline(&key);
    if (!pso) {
        debug_counts[2]++;
        return 0;
    }
    debug_counts[0]++;
    if (pass_log) {
        pass_draws++;
        if (bound.depth_stencil.depth_test || bound.depth_stencil.depth_write || bound.depth_stencil.stencil)
            pass_depth_used = 1;
    }
    bind_fixed_state(pso, depth_texture);
    bind_vertex_streams(&key);
    bind_attribute_scales();
    const Sm3ShaderInfo *infos[2] = { mtlr_shader_info(bound.vs), mtlr_shader_info(bound.ps) };
    for (int stage = 0; stage < 2; stage++) {
        bind_stage_constants(stage, infos[stage]);
        bind_stage_textures(stage, infos[stage]);
    }
    return 1;
}
void mtlr_draw(int prim, uint32_t first, uint32_t count, uint32_t inst) {
    draw_first = first;
    draw_count = count;
    draw_indexed = 0;
    if (!count || !prepare_draw())
        return;
    [encoder drawPrimitives:(MTLPrimitiveType)prim vertexStart:first vertexCount:count instanceCount:inst ? inst : 1];
}
void mtlr_draw_indexed(int prim, uint32_t first, uint32_t count, int32_t base, uint32_t inst) {
    draw_indexed = 1;
    if (!count || !bound.index_addr || !prepare_draw())
        return;
    [encoder drawIndexedPrimitives:(MTLPrimitiveType)prim
                        indexCount:count
                         indexType:bound.index_bytes == 4 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16
                       indexBuffer:guest
                 indexBufferOffset:bound.index_addr + first * (uint32_t)bound.index_bytes
                     instanceCount:inst ? inst : 1
                        baseVertex:base
                      baseInstance:0];
}

static id<MTLRenderPipelineState> clear_pso_for(void) {
    static Map cache;
    uint32_t key[6] = { 0 };
    for (int i = 0; i < 4; i++) {
        Texture *texture = texture_of(bound.color[i].tex);
        key[i] = texture ? (uint32_t)target_view(&bound.color[i], texture).pixelFormat : 0;
    }
    Texture *depth_texture = texture_of(bound.depth.tex);
    key[4] = depth_texture ? (uint32_t)depth_texture->tex.pixelFormat : 0;
    Texture *any = texture_of(bound.color[0].tex) ? texture_of(bound.color[0].tex) : depth_texture;
    key[5] = any ? any->desc.samples : 1;
    uint64_t hash = fnv1a(key, sizeof key);
    id<MTLRenderPipelineState> pso = (__bridge id<MTLRenderPipelineState>)map_get(&cache, key, sizeof key, hash);
    if (pso)
        return pso;
    MTLRenderPipelineDescriptor *descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = [builtin_library newFunctionWithName:@"clear_vs"];
    descriptor.fragmentFunction = [builtin_library newFunctionWithName:@"clear_ps"];
    for (int i = 0; i < 4; i++)
        descriptor.colorAttachments[i].pixelFormat = (MTLPixelFormat)key[i];
    descriptor.depthAttachmentPixelFormat = (MTLPixelFormat)key[4];
    if (key[4] == MTLPixelFormatDepth32Float_Stencil8)
        descriptor.stencilAttachmentPixelFormat = (MTLPixelFormat)key[4];
    descriptor.rasterSampleCount = key[5] ? key[5] : 1;
    pso = [device newRenderPipelineStateWithDescriptor:descriptor error:nil];
    map_put(&cache, key, sizeof key, hash, (__bridge_retained void *)pso);
    return pso;
}
// The viewport as the clear's rectangle on the target: D3D9's pixel centres are half a pixel from Metal's.
static MTLViewport clear_rect_of(MTLViewport viewport) {
    return (MTLViewport){ viewport.originX - 0.5, viewport.originY - 0.5, viewport.width, viewport.height, 0, 1 };
}

// No pass is open on the bound targets: the clear is recorded for each of them, and becomes the load action of
// the next pass on it (deferred clears). Returns 0 when there was no room to record it for every target.
static int defer_clear(int flags, const float color[4], float depth, uint8_t stencil, int full, MTLViewport viewport) {
    PendingClear queued;
    memset(&queued, 0, sizeof queued);
    queued.full = full;
    queued.z = depth;
    queued.stencil = stencil;
    if (color)
        memcpy(queued.color, color, sizeof queued.color);
    queued.viewport = clear_rect_of(viewport);
    int ok = 1;
    if (flags & MTLR_CLEAR_COLOR)
        for (int i = 0; i < 4; i++)
            if (texture_of(bound.color[i].tex)) {
                queued.tex = bound.color[i].tex;
                queued.level = bound.color[i].level;
                queued.face = bound.color[i].face;
                queued.depth = 0;
                queued.flags = MTLR_CLEAR_COLOR;
                ok &= add_pending_clear(&queued);
            }
    if ((flags & (MTLR_CLEAR_DEPTH | MTLR_CLEAR_STENCIL)) && texture_of(bound.depth.tex)) {
        queued.tex = bound.depth.tex;
        queued.level = bound.depth.level;
        queued.face = bound.depth.face;
        queued.depth = 1;
        queued.flags = flags & (MTLR_CLEAR_DEPTH | MTLR_CLEAR_STENCIL);
        ok &= add_pending_clear(&queued);
    }
    return ok;
}

// A clear of the whole of the targets: a new pass whose load action is the clear.
static void clear_whole_targets(int flags, const float color[4], float depth, uint8_t stencil) {
    debug_counts[4]++;
    pass_first_vs = pass_first_ps = 0;
    pass_want_depth = depth_wanted(0, 0);
    begin_pass(flags, color, depth, stencil);
    pass_want_depth = 0;
}

// The depth and stencil state of the quad that clears: it always passes, and writes what is being cleared.
static void set_clear_depth_stencil(int flags, uint8_t stencil) {
    MtlDepthStencil state = { 0 };
    state.depth_test = (flags & MTLR_CLEAR_DEPTH) != 0;
    state.depth_write = state.depth_test;
    state.depth_func = MTLCompareFunctionAlways;
    if (flags & MTLR_CLEAR_STENCIL) {
        state.stencil = 1;
        state.front = state.back = (MtlStencilFace){ MTLStencilOperationReplace, MTLStencilOperationReplace,
                                                     MTLStencilOperationReplace, MTLCompareFunctionAlways };
        state.read_mask = state.write_mask = 0xFF;
    }
    Texture *depth_texture = texture_of(bound.depth.tex);
    [encoder setDepthStencilState:depth_state(&state, depth_texture != NULL,
                                              depth_texture && depth_texture->tex.pixelFormat ==
                                                                   MTLPixelFormatDepth32Float_Stencil8)];
    [encoder setStencilReferenceValue:stencil];
}

// A clear of part of the targets (the viewport): a quad drawn over it in the open pass.
static void clear_viewport_with_quad(int flags, const float color[4], float depth, uint8_t stencil,
                                     MTLViewport viewport, uint32_t width, uint32_t height) {
    debug_counts[5]++;
    ensure_pass();   // with depth (the clear pipeline is made for the targets' depth format)
    if (!encoder)
        return;
    // a region the pass's later draws may use
    if ((flags & MTLR_CLEAR_DEPTH) && pass_depth_tracked && pass_depth_texture == bound.depth.tex) {
        MTLViewport rect = clear_rect_of(viewport);
        pass_depth_clear_rect(&rect);
    }
    [encoder setRenderPipelineState:clear_pso_for()];
    set_clear_depth_stencil(flags, stencil);
    [encoder setCullMode:MTLCullModeNone];
    [encoder setViewport:clear_rect_of(viewport)];
    bound.viewport_dirty = 1;
    [encoder setScissorRect:(MTLScissorRect){ 0, 0, width, height }];
    float z = depth;
    float clear_color[4] = { color ? color[0] : 0, color ? color[1] : 0, color ? color[2] : 0, color ? color[3] : 0 };
    [encoder setVertexBytes:&z length:4 atIndex:0];
    [encoder setFragmentBytes:clear_color length:16 atIndex:0];
    // A clear of depth or stencil alone draws the same quad: the clear pipeline writes every colour target, and a
    // draw can't be told to leave them, so such a clear also writes the colour (zeros when none was given).
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
}

void mtlr_clear(int flags, const float color[4], float depth, uint8_t stencil) {
    if (!active || lookahead)
        return;
    uint32_t width, height;
    target_size(&width, &height);
    MTLViewport viewport = bound.viewport;
    int full = viewport.originX - 0.5 <= 0 && viewport.originY - 0.5 <= 0 &&
               viewport.originX - 0.5 + viewport.width >= width && viewport.originY - 0.5 + viewport.height >= height;
    int open = encoder && !bound.targets_dirty && !memcmp(enc_color, bound.color, sizeof enc_color) &&
               !memcmp(&enc_depth, &bound.depth, sizeof enc_depth);
    if (!open && !getenv_cached_noclear_defer()) {
        if (defer_clear(flags, color, depth, stencil, full, viewport)) {
            debug_counts[4]++;
            return;
        }
        // out of room: apply everything pending for these targets and fall through to an immediate clear
        for (int i = 0; i < 4; i++)
            apply_pending_clears(bound.color[i].tex);
        apply_pending_clears(bound.depth.tex);
    }
    if (full)
        clear_whole_targets(flags, color, depth, stencil);
    else
        clear_viewport_with_quad(flags, color, depth, stencil, viewport, width, height);
}

static void blit_to(id<MTLTexture> dst, id<MTLTexture> src, const float rect[4], int linear, MTLLoadAction load) {
    if (!blit_pso) {
        MTLRenderPipelineDescriptor *descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = [builtin_library newFunctionWithName:@"blit_vs"];
        descriptor.fragmentFunction = [builtin_library newFunctionWithName:@"blit_ps"];
        descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        blit_pso = [device newRenderPipelineStateWithDescriptor:descriptor error:nil];
        MTLSamplerDescriptor *sampler_descriptor = [MTLSamplerDescriptor new];
        sampler_descriptor.minFilter = sampler_descriptor.magFilter = MTLSamplerMinMagFilterLinear;
        blit_linear = [device newSamplerStateWithDescriptor:sampler_descriptor];
        sampler_descriptor.minFilter = sampler_descriptor.magFilter = MTLSamplerMinMagFilterNearest;
        blit_point = [device newSamplerStateWithDescriptor:sampler_descriptor];
    }
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = dst;
    pass.colorAttachments[0].loadAction = load;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> pass_encoder = [command_buffer renderCommandEncoderWithDescriptor:pass];
    [pass_encoder setRenderPipelineState:blit_pso];
    [pass_encoder setVertexBytes:rect length:16 atIndex:0];
    [pass_encoder setFragmentTexture:src atIndex:0];
    [pass_encoder setFragmentSamplerState:linear ? blit_linear : blit_point atIndex:0];
    [pass_encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [pass_encoder endEncoding];
}
void mtlr_copy(MtlTex source, const int source_rect[4], MtlTex dest, const int dest_rect[4], int linear) {
    Texture *source_texture = texture_of(source);
    Texture *dest_texture = texture_of(dest);
    if (!active || !source_texture || !dest_texture || lookahead)
        return;
    apply_pending_clears(source);
    apply_pending_clears(dest);
    scratch_depth_is_read(source);
    scratch_depth_is_read(dest);
    ensure_command_buffer();
    end_encoder();
    flush_uploads(command_buffer);
    int source_width = source_rect[2] - source_rect[0];
    int source_height = source_rect[3] - source_rect[1];
    int dest_width = dest_rect[2] - dest_rect[0];
    int dest_height = dest_rect[3] - dest_rect[1];
    if (source_width == dest_width && source_height == dest_height &&
        source_texture->tex.pixelFormat == dest_texture->tex.pixelFormat &&
        source_texture->desc.samples == dest_texture->desc.samples) {
        id<MTLBlitCommandEncoder> blit = [command_buffer blitCommandEncoder];
        [blit copyFromTexture:source_texture->tex
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(source_rect[0], source_rect[1], 0)
                   sourceSize:MTLSizeMake(source_width, source_height, 1)
                    toTexture:dest_texture->tex
             destinationSlice:0
             destinationLevel:0
            destinationOrigin:MTLOriginMake(dest_rect[0], dest_rect[1], 0)];
        [blit endEncoding];
        return;
    }
    if (dest_texture->tex.pixelFormat != MTLPixelFormatBGRA8Unorm) {
        rt_log("[mtl] scaled copy to format %lu not supported yet", (unsigned long)dest_texture->tex.pixelFormat);
        return;
    }
    // scaled copy into the whole destination rect (a quad; the destination outside the rect is kept)
    float rect[4] = { (float)source_rect[0] / source_texture->desc.width,
                      (float)source_rect[1] / source_texture->desc.height,
                      (float)source_rect[2] / source_texture->desc.width,
                      (float)source_rect[3] / source_texture->desc.height };
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    (void)pass;
    blit_to(dest_texture->tex, source_texture->tex, rect, linear, MTLLoadActionLoad);
}

_Static_assert(MTLR_PF_BGRA8 == MTLPixelFormatBGRA8Unorm && MTLR_PF_BC3 == MTLPixelFormatBC3_RGBA &&
                   MTLR_PF_D32F_S8 == MTLPixelFormatDepth32Float_Stencil8 &&
                   MTLR_PF_RGBA16F == MTLPixelFormatRGBA16Float && MTLR_PF_A8 == MTLPixelFormatA8Unorm &&
                   MTLR_PF_RG8 == MTLPixelFormatRG8Unorm && MTLR_PF_B5G6R5 == MTLPixelFormatB5G6R5Unorm &&
                   MTLR_PF_BC5 == MTLPixelFormatBC5_RGUnorm && MTLR_PF_D16 == MTLPixelFormatDepth16Unorm &&
                   MTLR_PF_R32F == MTLPixelFormatR32Float && MTLR_PF_RG16F == MTLPixelFormatRG16Float &&
                   MTLR_PF_RGB10A2 == MTLPixelFormatRGB10A2Unorm,
               "pixel formats");
_Static_assert(MTLR_VF_UCHAR4N_BGRA == MTLVertexFormatUChar4Normalized_BGRA &&
                   MTLR_VF_FLOAT4 == MTLVertexFormatFloat4 && MTLR_VF_HALF4 == MTLVertexFormatHalf4 &&
                   MTLR_VF_SHORT4N == MTLVertexFormatShort4Normalized && MTLR_VF_UCHAR4 == MTLVertexFormatUChar4 &&
                   MTLR_VF_UINT1010102N == MTLVertexFormatUInt1010102Normalized &&
                   MTLR_VF_USHORT4N == MTLVertexFormatUShort4Normalized,
               "vertex formats");
_Static_assert(MTLBlendFactorBlendColor == 11 && MTLStencilOperationDecrementWrap == 7 &&
                   MTLSamplerAddressModeClampToBorderColor == 5 && MTLCompareFunctionAlways == 7 &&
                   MTLCullModeBack == 2 && MTLSamplerMipFilterLinear == 2,
               "enums");

// ---------------- debugging ----------------
// write every render target (8-bit and half-float color formats) to folder/rt_<handle>_<width>x<height>.ppm, after
// the GPU is idle
void mtlr_debug_dump(const char *folder) {
    mtlr_wait_idle();
    // RT_METAL_DUMP_BB=1: the render target dump writes only the back buffer
    int dumped = 0;
    int back_buffer_only = getenv("RT_METAL_DUMP_BB") != NULL;
    for (uint32_t handle = 1; handle < texture_count; handle++) {
        Texture *texture = &textures[handle];
        if (back_buffer_only && handle != backbuffer)
            continue;
        if (!texture->tex || !(texture->desc.usage & MTLR_USE_TARGET) || texture->desc.samples > 1 ||
            texture->desc.type != MTLR_TEX_2D)
            continue;
        MTLPixelFormat format = texture->tex.pixelFormat;
        int bytes_per_pixel = format == MTLPixelFormatBGRA8Unorm || format == MTLPixelFormatRGBA8Unorm ||
                                      format == MTLPixelFormatRGB10A2Unorm
                                  ? 4
                              : format == MTLPixelFormatRGBA16Float ? 8
                                                                    : 0;
        if (!bytes_per_pixel)
            continue;
        NSUInteger width = texture->tex.width;
        NSUInteger height = texture->tex.height;
        id<MTLBuffer> buffer = [device newBufferWithLength:width * height * bytes_per_pixel
                                                   options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        [blit copyFromTexture:texture->tex
                         sourceSlice:0
                         sourceLevel:0
                        sourceOrigin:MTLOriginMake(0, 0, 0)
                          sourceSize:MTLSizeMake(width, height, 1)
                            toBuffer:buffer
                   destinationOffset:0
              destinationBytesPerRow:width * bytes_per_pixel
            destinationBytesPerImage:width * height * bytes_per_pixel];
        [blit endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        char path[1300];
        snprintf(path, sizeof path, "%s/rt_%u_%lux%lu_f%lu.ppm", folder, handle, (unsigned long)width,
                 (unsigned long)height, (unsigned long)format);
        FILE *file = fopen(path, "wb");
        if (!file)
            continue;
        fprintf(file, "P6\n%lu %lu\n255\n", (unsigned long)width, (unsigned long)height);
        const uint8_t *pixels = buffer.contents;
        for (NSUInteger i = 0; i < width * height; i++) {
            uint8_t rgb[3];
            if (format == MTLPixelFormatBGRA8Unorm) {
                rgb[0] = pixels[i * 4 + 2];
                rgb[1] = pixels[i * 4 + 1];
                rgb[2] = pixels[i * 4];
            } else if (format == MTLPixelFormatRGBA8Unorm) {
                rgb[0] = pixels[i * 4];
                rgb[1] = pixels[i * 4 + 1];
                rgb[2] = pixels[i * 4 + 2];
            } else if (format == MTLPixelFormatRGB10A2Unorm) {
                uint32_t value;
                memcpy(&value, pixels + i * 4, 4);
                rgb[0] = (uint8_t)((value & 1023) >> 2);
                rgb[1] = (uint8_t)(((value >> 10) & 1023) >> 2);
                rgb[2] = (uint8_t)(((value >> 20) & 1023) >> 2);
            } else {
                const __fp16 *half_floats = (const __fp16 *)(pixels + i * 8);
                for (int channel = 0; channel < 3; channel++) {
                    float value = half_floats[channel];
                    value = value < 0 ? 0 : value > 1 ? 1 : value;
                    rgb[channel] = (uint8_t)(value * 255);
                }
            }
            fwrite(rgb, 1, 3, file);
        }
        fclose(file);
        dumped++;
    }
    rt_log("[mtl] dumped %d render targets to %s", dumped, folder);
}

// read a level back to host memory (waits for the GPU): render-target readback (screenshots, save thumbnails)
void mtlr_tex_download(MtlTex handle, int face, int level, void *dst, uint32_t pitch) {
    @autoreleasepool {
        Texture *texture = texture_of(handle);
        if (!texture || !texture->tex)
            return;
        apply_pending_clears(handle);
        scratch_depth_is_read(handle);
        ensure_command_buffer();
        end_encoder();
        flush_uploads(command_buffer);
        mtlr_wait_idle();
        NSUInteger width = MAX(1u, texture->desc.width >> level);
        NSUInteger height = MAX(1u, texture->desc.height >> level);
        int block_width;
        block_bytes(texture->tex.pixelFormat, &block_width);
        NSUInteger rows = (height + block_width - 1) / block_width;
        if (texture->tex.storageMode == MTLStorageModeShared) {
            [texture->tex getBytes:dst
                       bytesPerRow:pitch
                     bytesPerImage:0
                        fromRegion:MTLRegionMake2D(0, 0, width, height)
                       mipmapLevel:level
                             slice:face];
            return;
        }
        id<MTLBuffer> buffer = [device newBufferWithLength:pitch * rows options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        [blit copyFromTexture:texture->tex
                         sourceSlice:face
                         sourceLevel:level
                        sourceOrigin:MTLOriginMake(0, 0, 0)
                          sourceSize:MTLSizeMake(width, height, 1)
                            toBuffer:buffer
                   destinationOffset:0
              destinationBytesPerRow:pitch
            destinationBytesPerImage:pitch * rows];
        [blit endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        memcpy(dst, buffer.contents, pitch * rows);
    }
}
