// Native Metal renderer backend (mtl_render.h). One render thread drives state and draws; textures can be created
// and uploaded from any thread.
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>
#import <MetalFX/MetalFX.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include <string.h>
#include <stdlib.h>
#include "rt32.h"
#include "mtl_render.h"
#include "host/process.h"
#include "host/screen.h"

id<MTLDevice> rt_metal_device(void);
void *rt_window_layer(uint32_t hwnd);
void *rt_cocoa_create_window(uint32_t hwnd, const char *title, int w, int h);
int rt_cocoa_fullscreen_transitioning(void);
int rt_cocoa_fullscreen_generation(void);

// CAMetalLayer properties are configured on the main thread inside a disabled-actions CATransaction so they don't race
// with AppKit's fullscreen space transitions.
static void run_on_main_sync(void (^work)(void)) {
    if ([NSThread isMainThread])
        work();
    else
        dispatch_sync(dispatch_get_main_queue(), work);
}
static int layer_width;
static int layer_height;
static int layer_sync = -1;
static int layer_fullscreen_generation = -1;

#define FRAMES_IN_FLIGHT 3
#define UPLOAD_RING_SIZE (24u << 20)   // per-frame upload ring (constants)
// texture handles are never reused (a stale handle can then never name a newer texture); the table is zero pages
// until touched. BLR v1.40 makes about 75 textures a second, which used up 65536 handles in 15 minutes
#define MAX_TEXTURES (1u << 24)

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
#define MAX_RUNTIME_SHADERS 65536   // Unreal Engine 3 games create 10000+
static Sm3ShaderInfo *runtime_shaders;
static uint32_t runtime_shader_count;
// float constant registers each run-time shader reads (the highest cF.m[n] in its Metal source + 1; the whole block
// when it indexes dynamically, e.g. bone arrays): only those are uploaded per draw.
static uint16_t *runtime_shader_const_count;
static uint16_t count_consts(const char *msl, int is_vertex) {
    int full = is_vertex ? 256 : 224;
    int max = -1;
    for (const char *cursor = msl; (cursor = strstr(cursor, "cF.m["));) {
        cursor += 5;
        if (*cursor < '0' || *cursor > '9')
            return (uint16_t)full;
        int index = atoi(cursor);
        if (index > max)
            max = index;
    }
    return (uint16_t)(max + 1 > full ? full : max + 1);
}
static int feat(uint32_t flag) {   // rt_game.features (rt32.h RT_F_*)
    return (rt_game.features & flag) != 0;
}
static int feat2(uint32_t flag) {   // rt_game.features2 (rt32.h RT_F2_*)
    return (rt_game.features2 & flag) != 0;
}
// The run-time shader cache folder. It was shader_cache_v2 until the converted vertex shaders started reading their
// attribute scales as a float4 per input (sm3msl scale_inputs; a float each before, which scaled the z and w that
// Metal fills in for a SHORT2): a shader cached under the old name has the old signature and would read the scales
// wrongly, so the folder has a new name and those shaders are converted again. It is apart for each precision too, so
// a game that changes RT_F_PP_FULL never reads the other kind: full precision is shader_cache_v4, 16-bit (the
// default) shader_cache_v4_pp16.
static void shader_cache_dir(char *dir, size_t size) {
    snprintf(dir, size, "%s/shader_cache_v4%s", rt_data_dir, feat(RT_F_PP_FULL) ? "" : "_pp16");
}
static uint32_t shader_nconst(const Sm3ShaderInfo *shader, int stage) {
    // trimmed uploads only with RT_F_METAL_STATE_CACHE; RT_METAL_FULL_CONSTS (measuring) turns them off
    static int full = -1;
    if (full < 0)
        full = getenv("RT_METAL_FULL_CONSTS") != NULL || !feat(RT_F_METAL_STATE_CACHE);
    if (!full && runtime_shaders && runtime_shader_const_count && shader >= runtime_shaders &&
        shader < runtime_shaders + MAX_RUNTIME_SHADERS) {
        uint32_t count = runtime_shader_const_count[shader - runtime_shaders];
        return count ? count : 1;
    }
    return stage ? 224 : 256;
}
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
// the pixel function specialized for its alpha test on or off (function constant SM3_FC_ALPHA_TEST): Metal can't build a
// pipeline from a function that declares function constants without specializing it, optional ones included
static NSMutableDictionary<NSString *, id<MTLFunction>> *with_alpha;
static id<MTLFunction> function_alpha(const Sm3ShaderInfo *shader, bool on) {
    id<MTLFunction> base = function(shader);
    if (!base || ![base.functionConstantsDictionary objectForKey:@"rn_alpha_test_fc"])
        return base;   // not guarded: as is
    NSString *name = @(shader->function);
    pthread_mutex_lock(&shaders_mutex);
    if (!no_alpha)
        no_alpha = [NSMutableDictionary new];
    if (!with_alpha)
        with_alpha = [NSMutableDictionary new];
    NSMutableDictionary<NSString *, id<MTLFunction>> *cache = on ? with_alpha : no_alpha;
    id<MTLFunction> found = cache[name];
    id<MTLLibrary> library = runtime_libraries[name] ?: batch_library[name] ?: shader_library;
    NSString *qualified_name = batch_function_name[name] ?: name;
    pthread_mutex_unlock(&shaders_mutex);
    if (found)
        return found;
    MTLFunctionConstantValues *constants = [MTLFunctionConstantValues new];
    bool value = on;
    [constants setConstantValue:&value type:MTLDataTypeBool atIndex:SM3_FC_ALPHA_TEST];
    NSError *error = nil;
    found = [library newFunctionWithName:qualified_name constantValues:constants error:&error];
    if (!found) {
        rt_log("[mtl] %s with alpha test %s: %s", shader->function, on ? "on" : "off",
               error.localizedDescription.UTF8String);
        return base;
    }
    pthread_mutex_lock(&shaders_mutex);
    cache[name] = found;
    pthread_mutex_unlock(&shaders_mutex);
    return found;
}
// a shader the build didn't convert: SM3 -> MSL (sm3msl), compiled in the background, kept in <data dir>/shader_cache;
// its bytecode also goes to <data dir>/shaders, so the next `make shaders` builds it into the metallib
static NSMutableDictionary<NSString *, id<MTLLibrary>> *g_cache_libs;   // function name -> its cache library
// The options run-time shaders are compiled with. A game built with SHADER_INVARIANCE=1 (sm3msl.mk, which defines
// RT_SHADER_INVARIANCE) draws the same geometry with different vertex shaders and depth test EQUAL (multipass
// lighting): positions must come out bit-identical, so [[invariant]] positions are honoured, as in its offline build
// (Metal ignores them otherwise).
static MTLCompileOptions *shader_compile_options(void) {
    MTLCompileOptions *options = [MTLCompileOptions new];
#ifdef RT_SHADER_INVARIANCE
    options.preserveInvariance = YES;
#endif
    return options;
}
uint32_t mtlr_shader_add(const uint32_t *tokens, uint32_t ntokens) {
    uint32_t hash = sm3_hash(tokens, ntokens);
    if (!active || mtlr_shader_info(hash))
        return hash;
    char cache_folder[1100];
    char path[1200];
    shader_cache_dir(cache_folder, sizeof cache_folder);
    mkdir(cache_folder, 0755);
    sm3msl_pp_full = feat(RT_F_PP_FULL);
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
        sm3msl_check_inputs(msl, &info);   // inputs a shader model 1 shader's stored information may lack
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
    {   // debugging: RT_MSL_DUMP=<dir>: every shader's MSL there as it's added
        static const char *dump_folder = (const char *)-1;
        if (dump_folder == (const char *)-1)
            dump_folder = getenv("RT_MSL_DUMP");
        if (dump_folder) {
            char dump_path[1200];
            mkdir(dump_folder, 0755);
            snprintf(dump_path, sizeof dump_path, "%s/%s.metal", dump_folder, name);
            if (access(dump_path, F_OK))
                [@(msl) writeToFile:@(dump_path) atomically:YES encoding:NSUTF8StringEncoding error:nil];
        }
    }
    NSString *function_name = @(name);
    NSString *source = @(msl);
    uint16_t const_count = count_consts(msl, is_vertex);
    free(msl);
    pthread_mutex_lock(&shaders_mutex);
    if (!runtime_shaders) {
        runtime_shader_const_count = calloc(MAX_RUNTIME_SHADERS, sizeof *runtime_shader_const_count);
        runtime_shaders = calloc(MAX_RUNTIME_SHADERS, sizeof *runtime_shaders);
    }
    if (!pending)
        pending = [NSMutableDictionary new];
    int added = 0;
    if (runtime_shader_count < MAX_RUNTIME_SHADERS / 2) {
        uint32_t slot = hash & (MAX_RUNTIME_SHADERS - 1);
        while (runtime_shaders[slot].function && runtime_shaders[slot].hash != hash)
            slot = (slot + 1) & (MAX_RUNTIME_SHADERS - 1);
        if (!runtime_shaders[slot].function) {
            pending[function_name] = @1;
            runtime_shader_const_count[slot] = const_count;
            runtime_shaders[slot] = info;
            runtime_shaders[slot].function = strdup(name);
            runtime_shader_count++;
            added = 1;
        }
    }
    pthread_mutex_unlock(&shaders_mutex);
    // shader_cache_v4/shaders_*.metallib (sm3msl.mk: make shader-cache-lib) hold the cached shaders compiled offline (in
    // batches: one library of 10000 shaders takes metallib hours to link): taken from there, a shader costs no Metal
    // compile at all.
    static NSMutableDictionary<NSString *, id<MTLLibrary>> *cache_libs;
    static dispatch_once_t cache_once;
    NSString *cache_folder_path = @(cache_folder);
    dispatch_once(&cache_once, ^{
        cache_libs = [NSMutableDictionary new];
        int library_count = 0;
        for (NSString *file_name in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:cache_folder_path
                                                                                        error:nil]) {
            if (![file_name hasPrefix:@"shaders"] || ![file_name hasSuffix:@".metallib"])
                continue;
            NSError *error = nil;
            NSURL *url = [NSURL fileURLWithPath:[cache_folder_path stringByAppendingPathComponent:file_name]];
            id<MTLLibrary> library = [device newLibraryWithURL:url error:&error];
            if (!library) {
                rt_log("[mtl] %s: %s", file_name.UTF8String, error.localizedDescription.UTF8String);
                continue;
            }
            for (NSString *library_function in library.functionNames)
                cache_libs[library_function] = library;
            library_count++;
        }
        if (library_count)
            rt_log("[mtl] shader cache: %d libraries, %lu shaders", library_count, (unsigned long)cache_libs.count);
        g_cache_libs = cache_libs;
    });
    id<MTLLibrary> cache_library = added ? cache_libs[function_name] : nil;
    if (cache_library) {
        id<MTLFunction> compiled = [cache_library newFunctionWithName:function_name];
        if (compiled) {
            pthread_mutex_lock(&shaders_mutex);
            functions[function_name] = compiled;
            if (!runtime_libraries)
                runtime_libraries = [NSMutableDictionary new];
            runtime_libraries[function_name] = cache_library;
            [pending removeObjectForKey:function_name];
            pthread_cond_broadcast(&shader_compiled);
            pthread_mutex_unlock(&shaders_mutex);
            added = 0;
        }
    }
    if (added)
        [device newLibraryWithSource:source
                             options:shader_compile_options()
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
    // frames the CPU may queue ahead of the GPU: 2 by default (RT_METAL_FRAMES=1..3). With 3 a GPU-bound game ran 2-3
    // frames ahead: occlusion results the game asks for a frame later weren't done (lens flares through walls), and
    // input took a frame longer to show.
    if (!frames_in_flight) {
        const char *setting = getenv("RT_METAL_FRAMES");
        int count = setting ? atoi(setting) : feat(RT_F_METAL_2_FRAMES) ? 2 : FRAMES_IN_FLIGHT;
        if (count < 1 || count > FRAMES_IN_FLIGHT)
            count = count < 1 ? 1 : FRAMES_IN_FLIGHT;
        frames_in_flight = dispatch_semaphore_create(count);
    }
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
    if (layer) {
        CAMetalLayer *target = layer;
        run_on_main_sync(^{
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            target.device = device;
            target.pixelFormat = MTLPixelFormatBGRA8Unorm;
            target.opaque = YES;
            target.framebufferOnly = NO;
            // the game's colors are sRGB (D3D9-era content): tagged so, macOS converts them for the display. Untagged,
            // they were taken as the display's own color space: on a wide-gamut (P3, HDR) display, oversaturated
            if (feat(RT_F_SRGB_LAYER)) {
                CGColorSpaceRef srgb_space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
                target.colorspace = srgb_space;
                CGColorSpaceRelease(srgb_space);
            }
            target.drawableSize = CGSizeMake(width, height);
            [CATransaction commit];
        });
        layer_width = width;
        layer_height = height;
        layer_sync = -1;
        layer_fullscreen_generation = rt_cocoa_fullscreen_generation();
    }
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
// Frame timing (RT_METAL_TIMING=1): every 120 frames, per frame: the command buffers committed, the GPU's busy time and
// its share of the wall time, and how long the encoding thread waited for a command buffer to come free (frames in
// flight). Tells a busy GPU from one the CPU only waits on.
static int timing_on = -1, timing_waits, timing_command_buffers;
// timing_gpu_busy_ms under gpu_mutex (completion handlers)
static double timing_wait_ms, timing_start_ms, timing_gpu_busy_ms, timing_drawable_ms;
static pthread_mutex_t gpu_mutex = PTHREAD_MUTEX_INITIALIZER;
static void ensure_command_buffer(void) {
    if (command_buffer)
        return;
    encoding_thread = pthread_self();
    if (timing_on < 0) {
        const char *setting = getenv("RT_METAL_TIMING");
        timing_on = setting && atoi(setting) > 0;
    }
    double wait_start = timing_on ? now_ms_early() : 0;
    dispatch_semaphore_wait(frames_in_flight, DISPATCH_TIME_FOREVER);
    if (timing_on) {
        double waited = now_ms_early() - wait_start;
        timing_wait_ms += waited;
        if (waited > 0.05)
            timing_waits++;
    }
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
    if (ring_pos + size > UPLOAD_RING_SIZE) {   // more constants than a frame's ring holds (a loading screen drawing
        // thousands of times between presents): a fresh buffer; the command buffer keeps the full one alive.
        rings[ring_frame] =
            [device newBufferWithLength:UPLOAD_RING_SIZE
                                options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];
        ring_pos = 0;
        static int overflow_count;
        if (overflow_count++ < 3)
            rt_log("[mtl] constant ring full: another %u MiB", UPLOAD_RING_SIZE >> 20);
    }
    memcpy((uint8_t *)rings[ring_frame].contents + ring_pos, data, size);
    uint32_t offset = ring_pos;
    ring_pos += size;
    return offset;
}

static id<MTLRenderPipelineState> blit_pso_for(MTLPixelFormat f);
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
// MetalFX upscaling: when the game renders below the window's pixel size, the frame is enlarged by MetalFX's spatial
// scaler (edge-aware, sharper than the compositor's bilinear stretch) into a drawable of the window's own pixel size,
// keeping the game's aspect. On by default; RT_METALFX=0 turns it off, Cmd+Shift+U (cocoa32.m) switches it while
// running. Lowering the game's resolution then buys frame rate at a small cost in sharpness.
int mtlr_fx_on = -1;
static id<MTLFXSpatialScaler> fx;
static id<MTLTexture> fx_out;
static uint32_t fx_iw, fx_ih, fx_ow, fx_oh;
// pixels per point of the main display (the first screen host_screens lists)
static CGFloat main_screen_scale(void) {
    HostScreen screen;
    if (host_screens(&screen, 1) < 1)
        return 1;
    return screen.backing_scale;
}
// the size to present at: the window's pixels, fitted to the game's aspect (the game's own size when not upscaling)
static CGSize fx_target(uint32_t w, uint32_t h) {
    // RT_F_METALFX_PRESENT turns it on by default; RT_METALFX=0/1 overrides either way
    if (mtlr_fx_on < 0) {
        const char *e = getenv("RT_METALFX");
        mtlr_fx_on = e && *e ? *e != '0' : feat(RT_F_METALFX_PRESENT);
    }
    if (!mtlr_fx_on || !layer)
        return CGSizeMake(w, h);
    extern float rt_cocoa_win_scale, rt_cocoa_panel_ratio;   // cocoa32.m: the game window's screen
    CGFloat scale = rt_cocoa_win_scale > 0 ? rt_cocoa_win_scale : main_screen_scale();
    if (scale < 1)
        scale = 1;
    CGFloat pw = layer.bounds.size.width * scale, ph = layer.bounds.size.height * scale;
    // a scaled display mode drawn larger than its panel (a 3840x2160 panel at "looks like 2560x1440" is drawn at
    // 5120x2880): a frame that already has the panel's pixels is presented as it is, since MetalFX would only enlarge it
    // for macOS to shrink it back. Smaller frames are still upscaled to the window's pixels.
    CGFloat r = rt_cocoa_panel_ratio;
    if (r < 0.99f && MIN(pw * r / w, ph * r / h) < 1.05)
        return CGSizeMake(w, h);
    CGFloat k = MIN(pw / w, ph / h);
    if (k < 1.05)
        return CGSizeMake(w, h);   // (nearly) native already
    return CGSizeMake(floor(w * k), floor(h * k));
}
// scales src into the drawable texture dst (through the gamma ramp when one is set); 0 when MetalFX can't
static int fx_scale(id<MTLTexture> dst, id<MTLTexture> src);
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
    // larger than the game's frame when MetalFX upscales it
    CGSize want = fx_target(back_texture->desc.width, back_texture->desc.height);
    int want_width = (int)want.width;
    int want_height = (int)want.height;
    int sync = interval != 0 ? 1 : 0;
    int generation = rt_cocoa_fullscreen_generation();
    if (want_width == layer_width && want_height == layer_height && sync == layer_sync &&
        generation == layer_fullscreen_generation)
        return;
    int rebind_sync = generation != layer_fullscreen_generation;
    CAMetalLayer *target = layer;
    run_on_main_sync(^{
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        if (!CGSizeEqualToSize(target.drawableSize, want))
            target.drawableSize = want;
        // Re-assert displaySyncEnabled after a fullscreen space transition so Core Animation re-binds to the display's
        // VSync cadence cleanly.
        if (rebind_sync && sync)
            target.displaySyncEnabled = NO;
        if (target.displaySyncEnabled != (sync != 0))
            target.displaySyncEnabled = sync != 0;
        [CATransaction commit];
    });
    layer_width = want_width;
    layer_height = want_height;
    layer_sync = sync;
    layer_fullscreen_generation = generation;
}

// The back buffer into the drawable: through the gamma ramp, as a copy when the two have one size, else scaled.
static void copy_backbuffer_to(id<CAMetalDrawable> drawable) {
    Texture *back_texture = texture_of(backbuffer);
    int larger = drawable.texture.width > back_texture->tex.width || drawable.texture.height > back_texture->tex.height;
    if (larger && fx_scale(drawable.texture, back_texture->tex)) {
        // upscaled by MetalFX
    } else if (gamma_on)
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

static int draw_time_fwd(void);
static uint64_t draw_ns_take(void);
// RT_METAL_TIMING: the last 120 frames' wall time, GPU busy time and waits, per frame
static void log_frame_timing(void) {
    double now = now_ms();
    double wall = timing_start_ms ? now - timing_start_ms : 0;
    timing_start_ms = now;
    pthread_mutex_lock(&gpu_mutex);
    double gpu_busy = timing_gpu_busy_ms;
    timing_gpu_busy_ms = 0;
    pthread_mutex_unlock(&gpu_mutex);
    if (wall > 0)
        rt_log("[mtl] timing, per frame: %.2f ms (%.0f fps); GPU busy %.2f ms (%.0f%%); %.1f command buffers; "
               "waited %.2f ms for a free command buffer (%d waits); waited %.2f ms for a drawable",
               wall / 120, 120e3 / wall, gpu_busy / 120, 100 * gpu_busy / wall, timing_command_buffers / 120.0,
               timing_wait_ms / 120, timing_waits, timing_drawable_ms / 120);
    timing_wait_ms = 0;
    timing_waits = 0;
    timing_command_buffers = 0;
    timing_drawable_ms = 0;
}

// Every 120 frames: what the renderer did in them, for the log.
static void log_frame_counts(void) {
    if (++debug_counts[6] % 120 == 0)
        rt_log("[mtl] last 120 frames: draws %d, no encoder %d, no pipeline %d, passes %d, clears %d+%d, loads skipped "
               "%d; textures live %d (made %d, freed %d)",
               debug_counts[0], debug_counts[1], debug_counts[2], debug_counts[3], debug_counts[4], debug_counts[5],
               debug_counts[7], tex_live, tex_made, tex_freed);
    if (debug_counts[6] % 120 == 0 && draw_time_fwd())
        rt_log("[mtl] draw encoding: %.2f ms per frame", (double)draw_ns_take() / 120e6);
    if (timing_on > 0 && debug_counts[6] % 120 == 0)
        log_frame_timing();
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
    // Wait out macOS's fullscreen space animation before presenting so drawables aren't queued into a migrating layer.
    if (rt_cocoa_fullscreen_transitioning()) {
        commit_command_buffer();
        log_frame_counts();
        usleep(8000);
        return;
    }
    set_up_layer(interval);
    double wait_started = now_ms();
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    frame_drawable_ms += now_ms() - wait_started;
    timing_drawable_ms += now_ms() - wait_started;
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
static int fx_scale(id<MTLTexture> dst, id<MTLTexture> src) {
    uint32_t iw = (uint32_t)src.width, ih = (uint32_t)src.height, ow = (uint32_t)dst.width, oh = (uint32_t)dst.height;
    if (!fx || fx_iw != iw || fx_ih != ih || fx_ow != ow || fx_oh != oh) {
        MTLFXSpatialScalerDescriptor *d = [MTLFXSpatialScalerDescriptor new];
        d.inputWidth = iw;
        d.inputHeight = ih;
        d.outputWidth = ow;
        d.outputHeight = oh;
        d.colorTextureFormat = src.pixelFormat;
        d.outputTextureFormat = MTLPixelFormatBGRA8Unorm;
        d.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;
        fx = [d newSpatialScalerWithDevice:device];
        fx_iw = iw;
        fx_ih = ih;
        fx_ow = ow;
        fx_oh = oh;
        fx_out = nil;
        if (fx) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:ow
                                                                                         height:oh
                                                                                      mipmapped:NO];
            td.usage = fx.outputTextureUsage | MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModePrivate;
            fx_out = [device newTextureWithDescriptor:td];
        }
        rt_log("[mtl] MetalFX upscaling %ux%u -> %ux%u%s", iw, ih, ow, oh,
               fx && fx_out ? "" : ": not available (plain stretch)");
    }
    if (!fx || !fx_out)
        return 0;
    fx.colorTexture = src;
    fx.outputTexture = fx_out;
    [fx encodeToCommandBuffer:command_buffer];
    if (gamma_on)
        gamma_to(dst, fx_out);
    else {
        id<MTLBlitCommandEncoder> e = [command_buffer blitCommandEncoder];
        [e copyFromTexture:fx_out toTexture:dst];
        [e endEncoding];
    }
    return 1;
}
// Scene upscaling (render scale, d3d9_metal.cpp): the scene, rendered small, enlarged with MetalFX into a full-size
// texture the game's own full-screen draw then samples, before the HUD is drawn over it: the 3D image upscaled, the
// HUD and menus drawn sharp at full size. Temporal (MTLFXTemporalScaler) when the game gives its camera: the scene
// is jittered by a sub-pixel offset each frame (d3d9_metal.cpp, through the viewport), and motion vectors come from
// the depth buffer reprojected by the camera's motion (reproj: last frame's clip from this frame's). Otherwise spatial
// (MTLFXSpatialScaler). RT_SCENE_FX=0: the game's plain bilinear stretch instead.
static id<MTLFXSpatialScaler> sfx;
static id<MTLFXTemporalScaler> tfx;
static MtlTex sfx_out;
static id<MTLTexture> tfx_motion;
static id<MTLComputePipelineState> motion_pso;
static uint32_t sfx_iw, sfx_ih, sfx_ow, sfx_oh;
static MTLPixelFormat sfx_fmt, sfx_dfmt;
static int sfx_temporal = -1;
static const char *motion_src =
    "#include <metal_stdlib>\n using namespace metal;\n"
    // dep: the world's depth; fp: the final depth, where something drawn after a mid-frame depth clear (a first-person
    // weapon, which moves with the camera) is nearer than 1: no motion there
    "kernel void motion(depth2d<float, access::read> dep [[texture(0)]], texture2d<half, access::write> mv "
    "[[texture(1)]],\n"
    "                   depth2d<float, access::read> fp [[texture(2)]], constant float4x4 &reproj [[buffer(0)]],\n"
    "                   constant uint &has_fp [[buffer(1)]], constant float2 &jit [[buffer(2)]], uint2 p "
    "[[thread_position_in_grid]]) {\n"
    "    uint w = mv.get_width(), h = mv.get_height(); if (p.x >= w || p.y >= h) return;\n"
    // the pixel's surface was drawn jittered: where it is unjittered (jit: the content's shift, in uv) is what moves
    "    float2 uv = (float2(p) + 0.5) / float2(w, h) - jit;\n"
    "    uint2 q = uint2(float2(p) * float2(dep.get_width(), dep.get_height()) / float2(w, h));\n"
    "    if (has_fp != 0 && fp.read(q) < 1.0) { mv.write(half4(0), p); return; }\n"
    "    float d = dep.read(q);\n"
    "    float4 c = reproj * float4(uv.x * 2 - 1, 1 - uv.y * 2, d, 1);\n"
    "    float2 prev = c.w > 1e-6 ? float2(c.x / c.w * 0.5 + 0.5, 0.5 - c.y / c.w * 0.5) : uv;\n"
    "    mv.write(half4(half2(prev - uv), 0, 0), p);\n"
    "}\n";
// From the cameras themselves: depth -> distance along the view direction -> a position relative to this frame's
// camera -> last frame's camera (its offset: delta) -> its screen. Inverting the world-to-clip matrix instead is
// numerically fragile: with a far plane thousands of times the near one its depth and w rows differ by 1e-5, and in
// 32-bit floats the recovered distances wobbled frame to frame (ground flicker while walking, not while turning).
// cam: this frame's dir, up, right, l, r, t, b, n, f (15 floats), last frame's the same, delta (3)
// Reactive mask (MetalFX: per pixel, how much to favour this frame over the history). Motion vectors from the camera
// are right only for what stood still; something that moves by itself smears. Characters and creatures are what moves
// most: d3d9_metal.cpp (mark_skin) sets stencil bit 0x80 of the scene's depth where skinned meshes were drawn, and the
// kernel marks those pixels, and any within RT_TAA_REACTIVE_RADIUS pixels (default 6: the trail behind something
// moving), at strength RT_TAA_REACTIVE_VALUE (default 0.8). The first-person arms and weapon (fp) are left out.
// RT_TAA_REACTIVE=0: no mask.
// (Tried first: comparing each pixel's distance with last frame's. Thin static things (fences, wires) got marked while
// the camera turned, and someone walking across the view keeps nearly the same distance, so only their edges showed.)
static const char *motion_cam_src =
    "#include <metal_stdlib>\n using namespace metal;\n"
    "struct Cam { float c[15]; float p[15]; float d[3]; };\n"
    "kernel void motion_cam(depth2d<float, access::read> dep [[texture(0)]], texture2d<half, access::write> mv "
    "[[texture(1)]],\n"
    "                   depth2d<float, access::read> fp [[texture(2)]], texture2d<half, access::write> react "
    "[[texture(3)]],\n"
    "                   texture2d<uint, access::read> stn [[texture(4)]], constant Cam &k [[buffer(0)]],\n"
    "                   constant uint &has_fp [[buffer(1)]], constant float2 &jit [[buffer(2)]], constant uint "
    "&mask_on [[buffer(3)]],\n"
    "                   constant float &rval [[buffer(4)]], constant int &rad [[buffer(5)]],\n"
    "                   uint2 p [[thread_position_in_grid]]) {\n"
    "    uint w = mv.get_width(), h = mv.get_height(); if (p.x >= w || p.y >= h) return;\n"
    "    float2 uv = (float2(p) + 0.5) / float2(w, h) - jit;\n"
    "    uint2 q = uint2(float2(p) * float2(dep.get_width(), dep.get_height()) / float2(w, h));\n"
    "    if (has_fp != 0 && fp.read(q) < 1.0) { mv.write(half4(0), p); react.write(half4(0), p); return; }\n"
    "    half m = 0;\n"
    "    if (mask_on != 0) {\n"
    "        int2 qi = int2(q), lim = int2(stn.get_width() - 1, stn.get_height() - 1);\n"
    "        bool hit = (stn.read(q).r & 0x80u) != 0;\n"
    "        for (int i = 0; i < 8 && !hit && rad > 0; i++) {\n"
    "            float a = float(i) * 0.785398;\n"
    "            int2 s = clamp(qi + int2(round(float2(cos(a), sin(a)) * float(rad))), int2(0), lim);\n"
    "            hit = (stn.read(uint2(s)).r & 0x80u) != 0;\n"
    "        }\n"
    "        if (hit) m = half(rval);\n"
    "    }\n"
    "    react.write(half4(m, 0, 0, 0), p);\n"
    "    float z = dep.read(q);\n"
    "    float3 D = float3(k.c[0], k.c[1], k.c[2]), U = float3(k.c[3], k.c[4], k.c[5]), R = float3(k.c[6], k.c[7], "
    "k.c[8]);\n"
    "    float l = k.c[9], r = k.c[10], t = k.c[11], b = k.c[12], n = k.c[13], f = k.c[14];\n"
    "    float ff = f / (f - n), den = 1.0 - z / ff;\n"
    "    float dv = den > n / f * 0.5 ? n / den : f;\n"
    "    float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2);\n"
    "    float tx = l + (ndc.x + 1) * 0.5 * (r - l), ty = b + (ndc.y + 1) * 0.5 * (t - b);\n"
    "    float3 v = dv * D + dv * tx * R + dv * ty * U + float3(k.d[0], k.d[1], k.d[2]);\n"
    "    float3 D2 = float3(k.p[0], k.p[1], k.p[2]), U2 = float3(k.p[3], k.p[4], k.p[5]), R2 = float3(k.p[6], k.p[7], "
    "k.p[8]);\n"
    "    float l2 = k.p[9], r2 = k.p[10], t2 = k.p[11], b2 = k.p[12];\n"
    "    float d2 = dot(v, D2);\n"
    "    if (d2 < 1e-4) { mv.write(half4(0), p); return; }\n"
    "    float2 n2 = float2(2 * (dot(v, R2) / d2 - l2) / (r2 - l2) - 1, 2 * (dot(v, U2) / d2 - b2) / (t2 - b2) - 1);\n"
    "    float2 prev = float2(n2.x * 0.5 + 0.5, 0.5 - n2.y * 0.5);\n"
    "    mv.write(half4(half2(prev - uv), 0, 0), p);\n"
    "}\n";
static id<MTLComputePipelineState> motion_cam_pso;
static id<MTLTexture> tfx_react;
static int tfx_reactive = -1;
const float *mtlr_motion_cam;   // set by d3d9_metal.cpp for the next mtlr_scene_upscale: 33 floats (see motion_cam_src)
static void scratch_depth_is_read(MtlTex t);
// the content shift the scene was drawn with this frame (pixels), for the motion vectors (d3d9_metal.cpp)
float mvj_x, mvj_y;
// Scalers for configurations the scene left, kept for when it comes back. A game can alternate between two (FNV draws
// some frames to an 8-bit target and the rest to 16-bit float, e.g. under a damage effect), and a new temporal scaler
// takes ~115 ms to build on macOS 26 (it sets up a neural network): rebuilt at every switch, that was a stall each time.
typedef struct {
    int used;
    uint32_t iw, ih, ow, oh;
    MTLPixelFormat fmt, dfmt;
    int temporal;
    id<MTLFXSpatialScaler> sfx;
    id<MTLFXTemporalScaler> tfx;
    id<MTLTexture> motion, react;
    MtlTex out;
} SceneFxKept;
#define SFX_KEEP 3
static SceneFxKept sfx_kept[SFX_KEEP];
static int sfx_kept_next;
MtlTex mtlr_scene_upscale(MtlTex src, uint32_t ow, uint32_t oh, MtlTex depth, MtlTex fp_depth, const float reproj[16],
                          float jx, float jy, int reset) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RT_SCENE_FX");
        on = !(e && *e == '0');
    }
    Texture *a = texture_of(src), *z = texture_of(depth), *zf = texture_of(fp_depth);
    if (!on || !active || !a || !a->tex)
        return 0;
    id<MTLTexture> in = a->tex, dt = z && reproj ? z->tex : nil;
    int temporal = dt != nil;
    uint32_t iw = (uint32_t)in.width, ih = (uint32_t)in.height;
    if (iw != sfx_iw || ih != sfx_ih || ow != sfx_ow || oh != sfx_oh || in.pixelFormat != sfx_fmt ||
        temporal != sfx_temporal || (temporal && dt.pixelFormat != sfx_dfmt)) {
        MTLPixelFormat want_dfmt = dt ? dt.pixelFormat : MTLPixelFormatInvalid;
        int hit = -1;
        for (int i = 0; i < SFX_KEEP; i++) {
            SceneFxKept *k = &sfx_kept[i];
            if (k->used && k->iw == iw && k->ih == ih && k->ow == ow && k->oh == oh && k->fmt == in.pixelFormat &&
                k->temporal == temporal && (!temporal || k->dfmt == want_dfmt)) {
                hit = i;
                break;
            }
        }
        SceneFxKept leaving = { sfx_temporal >= 0 && (sfx || tfx) && sfx_out,
                                sfx_iw,
                                sfx_ih,
                                sfx_ow,
                                sfx_oh,
                                sfx_fmt,
                                sfx_dfmt,
                                sfx_temporal,
                                sfx,
                                tfx,
                                tfx_motion,
                                tfx_react,
                                sfx_out };
        int slot = hit;
        if (slot < 0) {   // a free slot, or the oldest kept one goes
            for (int i = 0; i < SFX_KEEP && slot < 0; i++)
                if (!sfx_kept[i].used)
                    slot = i;
            if (slot < 0) {
                slot = sfx_kept_next;
                sfx_kept_next = (sfx_kept_next + 1) % SFX_KEEP;
            }
            if (sfx_kept[slot].used && sfx_kept[slot].out)
                mtlr_tex_destroy(sfx_kept[slot].out);
        }
        SceneFxKept back = hit >= 0 ? sfx_kept[hit] : (SceneFxKept){ 0 };
        sfx_kept[slot] = leaving;
        if (!leaving.used) {
            if (sfx_out)
                mtlr_tex_destroy(sfx_out);
            sfx_kept[slot] = (SceneFxKept){ 0 };
        }
        sfx_out = 0;
        sfx = nil;
        tfx = nil;
        tfx_motion = nil;
        tfx_react = nil;
        reset = 1;
        sfx_iw = iw;
        sfx_ih = ih;
        sfx_ow = ow;
        sfx_oh = oh;
        sfx_fmt = in.pixelFormat;
        sfx_dfmt = want_dfmt;
        sfx_temporal = temporal;
        if (hit >= 0) {   // a kept scaler: its history starts again (reset)
            sfx = back.sfx;
            tfx = back.tfx;
            tfx_motion = back.motion;
            tfx_react = back.react;
            sfx_out = back.out;
            goto scaler_ready;
        }
        MTLTextureUsage out_usage = 0;
        if (temporal) {
            MTLFXTemporalScalerDescriptor *d = [MTLFXTemporalScalerDescriptor new];
            d.inputWidth = iw;
            d.inputHeight = ih;
            d.outputWidth = ow;
            d.outputHeight = oh;
            d.colorTextureFormat = in.pixelFormat;
            d.outputTextureFormat = in.pixelFormat;
            d.depthTextureFormat = dt.pixelFormat;
            d.motionTextureFormat = MTLPixelFormatRG16Float;
            d.autoExposureEnabled = NO;
            if (tfx_reactive < 0) {
                const char *e = getenv("RT_TAA_REACTIVE");
                tfx_reactive = !(e && *e == '0');
            }
            if (@available(macOS 14.4, *)) {
                if (tfx_reactive) {
                    d.reactiveMaskTextureEnabled = YES;
                    d.reactiveMaskTextureFormat = MTLPixelFormatR8Unorm;
                }
            } else
                tfx_reactive = 0;
            tfx = [d newTemporalScalerWithDevice:device];
            tfx_react = nil;
            if (tfx && tfx_reactive) {
                MTLTextureDescriptor *rd =
                    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                       width:iw
                                                                      height:ih
                                                                   mipmapped:NO];
                rd.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
                rd.storageMode = MTLStorageModePrivate;
                tfx_react = [device newTextureWithDescriptor:rd];
                if (tfx_react)
                    rt_log("[mtl] temporal upscaling: reactive mask for skinned meshes");
            }
            if (tfx) {
                out_usage = tfx.outputTextureUsage;
                MTLTextureDescriptor *m =
                    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Float
                                                                       width:iw
                                                                      height:ih
                                                                   mipmapped:NO];
                m.usage = tfx.motionTextureUsage | MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
                m.storageMode = MTLStorageModePrivate;
                tfx_motion = [device newTextureWithDescriptor:m];
                if (!motion_pso) {
                    NSError *err = nil;
                    id<MTLLibrary> l = [device newLibraryWithSource:@(motion_src) options:nil error:&err];
                    id<MTLFunction> f = [l newFunctionWithName:@"motion"];
                    motion_pso = f ? [device newComputePipelineStateWithFunction:f error:&err] : nil;
                    if (!motion_pso)
                        rt_log("[mtl] motion vector kernel: %s", err.localizedDescription.UTF8String);
                }
                if (!tfx_motion || !motion_pso)
                    tfx = nil;
            }
        }
        if (!tfx) {
            MTLFXSpatialScalerDescriptor *d = [MTLFXSpatialScalerDescriptor new];
            d.inputWidth = iw;
            d.inputHeight = ih;
            d.outputWidth = ow;
            d.outputHeight = oh;
            d.colorTextureFormat = in.pixelFormat;
            d.outputTextureFormat = in.pixelFormat;
            d.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;
            sfx = [d newSpatialScalerWithDevice:device];
            if (sfx)
                out_usage = sfx.outputTextureUsage;
        }
        if (tfx || sfx) {
            MtlTexDesc td;
            memset(&td, 0, sizeof td);
            td.type = MTLR_TEX_2D;
            td.levels = 1;
            td.samples = 1;
            td.usage = MTLR_USE_SAMPLE | MTLR_USE_TARGET;
            td.format = (uint32_t)in.pixelFormat;
            td.width = ow;
            td.height = oh;
            td.depth = 1;
            sfx_out = mtlr_tex_create(&td);
            Texture *o = texture_of(sfx_out);
            if (o) {   // MetalFX writes its output: the texture again, with the usage it asks for
                MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:in.pixelFormat
                                                                                             width:ow
                                                                                            height:oh
                                                                                         mipmapped:NO];
                x.usage = out_usage | MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget |
                          MTLTextureUsagePixelFormatView;
                x.storageMode = MTLStorageModePrivate;
                id<MTLTexture> t = [device newTextureWithDescriptor:x];
                if (t) {
                    o->tex = t;
                    o->sample = t;
                    o->srgb = nil;
                    o->target_srgb = nil;
                }
            }
        }
        rt_log("[mtl] scene upscaling %ux%u -> %ux%u: %s", iw, ih, ow, oh,
               tfx   ? "MetalFX temporal"
               : sfx ? "MetalFX spatial"
                     : "not available (bilinear)");
    }
scaler_ready:
    if ((!sfx && !tfx) || !sfx_out)
        return 0;
    apply_pending_clears(src);
    apply_pending_clears(sfx_out);
    scratch_depth_is_read(src);
    if (tfx) {
        apply_pending_clears(depth);
        scratch_depth_is_read(depth);
        if (zf) {
            apply_pending_clears(fp_depth);
            scratch_depth_is_read(fp_depth);
        }
    }
    ensure_command_buffer();
    end_encoder();
    flush_uploads(command_buffer);
    id<MTLTexture> out = texture_of(sfx_out)->tex;
    if (tfx) {
        float m[16];
        memcpy(m, reproj, sizeof m);   // row-major (clip = M p); Metal's float4x4 is column-major
        simd_float4x4 r = { { { m[0], m[4], m[8], m[12] },
                              { m[1], m[5], m[9], m[13] },
                              { m[2], m[6], m[10], m[14] },
                              { m[3], m[7], m[11], m[15] } } };
        if (mtlr_motion_cam && !motion_cam_pso) {
            NSError *err = nil;
            id<MTLLibrary> l = [device newLibraryWithSource:@(motion_cam_src) options:nil error:&err];
            id<MTLFunction> f = [l newFunctionWithName:@"motion_cam"];
            motion_cam_pso = f ? [device newComputePipelineStateWithFunction:f error:&err] : nil;
            if (!motion_cam_pso)
                rt_log("[mtl] camera motion vector kernel: %s", err.localizedDescription.UTF8String);
        }
        int by_cam = mtlr_motion_cam && motion_cam_pso;
        // the stencil of the depth the motion vectors read: skinned meshes' bit (d3d9_metal.cpp mark_skin)
        static id<MTLTexture> stn_of, stn_view, dummy_stn, dummy_react;
        if (dt != stn_of) {
            stn_of = dt;
            stn_view = dt.pixelFormat == MTLPixelFormatDepth32Float_Stencil8
                           ? [dt newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8]
                           : nil;
        }
        if (!dummy_stn) {
            MTLTextureDescriptor *x = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Uint
                                                                                         width:1
                                                                                        height:1
                                                                                     mipmapped:NO];
            x.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            x.storageMode = MTLStorageModePrivate;
            dummy_stn = [device newTextureWithDescriptor:x];
            x.pixelFormat = MTLPixelFormatR8Unorm;
            dummy_react = [device newTextureWithDescriptor:x];
        }
        int react_on = by_cam && tfx_react && stn_view;
        id<MTLComputeCommandEncoder> ce = [command_buffer computeCommandEncoder];
        [ce setComputePipelineState:by_cam ? motion_cam_pso : motion_pso];
        uint32_t has_fp = zf && zf->tex ? 1 : 0;
        [ce setTexture:dt atIndex:0];
        [ce setTexture:tfx_motion atIndex:1];
        [ce setTexture:has_fp ? zf->tex : dt atIndex:2];
        float jit_uv[2] = { mvj_x / (float)iw, mvj_y / (float)ih };
        if (by_cam)
            [ce setBytes:mtlr_motion_cam length:33 * sizeof(float) atIndex:0];
        else
            [ce setBytes:&r length:sizeof r atIndex:0];
        [ce setBytes:&has_fp length:4 atIndex:1];
        [ce setBytes:jit_uv length:8 atIndex:2];
        if (by_cam) {   // the reactive mask (the kernel always has its inputs bound)
            static float rval = -1;
            static int rad = -1;
            if (rval < 0) {
                const char *e = getenv("RT_TAA_REACTIVE_VALUE");
                rval = e ? (float)atof(e) : 0.8f;
            }
            if (rad < 0) {
                const char *e = getenv("RT_TAA_REACTIVE_RADIUS");
                rad = e ? atoi(e) : 6;
            }
            uint32_t mask_on = react_on ? 1 : 0;
            [ce setTexture:react_on ? tfx_react : dummy_react atIndex:3];
            [ce setTexture:react_on ? stn_view : dummy_stn atIndex:4];
            [ce setBytes:&mask_on length:4 atIndex:3];
            [ce setBytes:&rval length:4 atIndex:4];
            [ce setBytes:&rad length:4 atIndex:5];
        }
        [ce dispatchThreads:MTLSizeMake(iw, ih, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        if (@available(macOS 14.4, *))
            tfx.reactiveMaskTexture = react_on ? tfx_react : nil;
        tfx.colorTexture = in;
        tfx.depthTexture = dt;
        tfx.motionTexture = tfx_motion;
        tfx.outputTexture = out;
        tfx.inputContentWidth = iw;
        tfx.inputContentHeight = ih;
        tfx.motionVectorScaleX = (float)iw;
        tfx.motionVectorScaleY = (float)ih;
        tfx.jitterOffsetX = jx;
        tfx.jitterOffsetY = jy;
        tfx.depthReversed = NO;
        tfx.reset = reset ? YES : NO;
        [tfx encodeToCommandBuffer:command_buffer];
    } else {
        sfx.colorTexture = in;
        sfx.outputTexture = out;
        [sfx encodeToCommandBuffer:command_buffer];
    }
    return sfx_out;
}
// fences: a GPU sync point the CPU can poll (D3D event queries). Command buffers are numbered as committed.
static uint64_t committed_seq, completed_seq;
static double gpu_ms;   // GPU time of completed command buffers (under gpu_mutex)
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
    timing_command_buffers++;
    [command_buffer addCompletedHandler:^(id<MTLCommandBuffer> done) {
        double milliseconds = (done.GPUEndTime - done.GPUStartTime) * 1e3;
        if (milliseconds > 0) {
            pthread_mutex_lock(&gpu_mutex);
            gpu_ms += milliseconds;
            timing_gpu_busy_ms += milliseconds;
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
    int consts_lo[2];   // the lowest register changed since the last upload (INT32_MAX: none)
    int alpha_func, alpha_ref;
    uint32_t bools[2][16];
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
    if (first < bound.consts_lo[stage])
        bound.consts_lo[stage] = first;
}
void mtlr_set_bools(int stage, const uint32_t b[16]) {
    memcpy(bound.bools[stage], b, sizeof bound.bools[stage]);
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
static pthread_mutex_t layouts_mutex = PTHREAD_MUTEX_INITIALIZER;   // the game thread and the prewarm thread
uint32_t mtlr_vertex_layout(const MtlVertexElement *elements, int count) {
    if (count > 32)
        count = 32;
    pthread_mutex_lock(&layouts_mutex);
    for (int i = 1; i < nlayouts; i++)
        if (layouts[i].count == count && !memcmp(layouts[i].elements, elements, sizeof *elements * (size_t)count)) {
            pthread_mutex_unlock(&layouts_mutex);
            return (uint32_t)i;
        }
    if (nlayouts >= MAX_VERTEX_LAYOUTS)
        rt_fatal("[mtl] too many vertex layouts");
    layouts[nlayouts].count = count;
    memcpy(layouts[nlayouts].elements, elements, sizeof *elements * (size_t)count);
    uint32_t layout = (uint32_t)nlayouts++;
    pthread_mutex_unlock(&layouts_mutex);
    return layout;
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
static id<MTLBinaryArchive> archive_read;   // the pipeline archive pipelines are looked up in (below)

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
    descriptor.fragmentFunction = function_alpha(pixel_shader, key->alpha_test);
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
        if ((used_streams & (1 << stream)) && key->rates[stream] == 0xFF) {   // stride 0: one element for all
            vertex_descriptor.layouts[stream].stride = 4;
            vertex_descriptor.layouts[stream].stepFunction = MTLVertexStepFunctionConstant;
            vertex_descriptor.layouts[stream].stepRate = 0;
        } else if (used_streams & (1 << stream)) {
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
    if (archive_read)
        descriptor.binaryArchives = @[ archive_read ];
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
// Compiled pipelines are kept in a Metal binary archive (<data dir>/pipelines_v3.metalarchive): a pipeline found there
// is created without compiling anything, whatever the state of macOS's own shader cache. One instance, loaded at
// start and never changed, is what pipeline descriptors look in; a second one collects the pipelines new in this run
// on a serial queue and is written out (to a temporary file, then renamed) once additions have stopped for a while.
// RT_METAL_NO_ARCHIVE=1 turns it off.
static id<MTLBinaryArchive> archive_write;
static dispatch_queue_t archive_queue;
static int archive_generation, archive_dirty, archive_fresh, archive_added;
static NSString *archive_path(void) {
    return [NSString stringWithFormat:@"%s/pipelines_v3.metalarchive", rt_data_dir];
}
static void archive_init(void) {
    if (archive_queue || !feat(RT_F_METAL_PIPELINE_ARCHIVE) || getenv("RT_METAL_NO_ARCHIVE"))
        return;
    archive_queue = dispatch_queue_create(
        "mtl.archive", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
    MTLBinaryArchiveDescriptor *descriptor = [MTLBinaryArchiveDescriptor new];
    NSError *error = nil;
    if ([[NSFileManager defaultManager] fileExistsAtPath:archive_path()]) {
        descriptor.url = [NSURL fileURLWithPath:archive_path()];
        archive_read = [device newBinaryArchiveWithDescriptor:descriptor error:&error];
        if (archive_read)
            archive_write = [device newBinaryArchiveWithDescriptor:descriptor error:&error];
        if (!archive_read || !archive_write) {   // another macOS or GPU: start over
            rt_log("[mtl] pipeline archive not usable (%s): rebuilding it", error.localizedDescription.UTF8String);
            archive_read = nil;
            archive_write = nil;
            [[NSFileManager defaultManager] removeItemAtPath:archive_path() error:nil];
        }
    }
    if (!archive_write) {
        descriptor.url = nil;
        archive_write = [device newBinaryArchiveWithDescriptor:descriptor error:&error];
        archive_fresh = 1;
    }
    rt_log("[mtl] pipeline archive: %s", archive_read ? "loaded" : archive_write ? "new" : "unavailable");
}
static void archive_save(void) {   // on archive_queue
    if (!archive_dirty || !archive_write)
        return;
    double start_ms = now_ms_early();
    NSString *temporary = [archive_path() stringByAppendingString:@".tmp"];
    NSError *error = nil;
    [[NSFileManager defaultManager] removeItemAtPath:temporary error:nil];
    if ([archive_write serializeToURL:[NSURL fileURLWithPath:temporary] error:&error] &&
        rename(temporary.UTF8String, archive_path().UTF8String) == 0) {
        rt_log("[mtl] pipeline archive saved: %d pipelines added this run (%.0f ms)", archive_added,
               now_ms_early() - start_ms);
        archive_dirty = 0;
    } else
        rt_log("[mtl] pipeline archive not saved: %s", error ? error.localizedDescription.UTF8String : "rename failed");
}
static MTLRenderPipelineDescriptor *pipeline_descriptor(const PsoKey *key);
static void archive_add(const PsoKey *key) {
    if (!archive_write)
        return;
    PsoKey key_copy = *key;
    dispatch_async(archive_queue, ^{
        @autoreleasepool {
            MTLRenderPipelineDescriptor *descriptor = pipeline_descriptor(&key_copy);
            if (!descriptor)
                return;
            descriptor.binaryArchives = nil;
            NSError *error = nil;
            if ([archive_write addRenderPipelineFunctionsWithDescriptor:descriptor error:&error]) {
                archive_dirty = 1;
                archive_added++;
            }
            int generation = ++archive_generation;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC), archive_queue, ^{
                if (generation == archive_generation)
                    archive_save();
            });
        }
    });
}
static void pso_record(const PsoKey *key) {
    archive_add(key);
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
// a pipeline keyed with a constant-step stream (rate 0xFF: RT_F2_METAL_CONSTANT_STREAMS)
static int has_constant_stream(const PsoKey *key) {
    for (int stream = 0; stream < 15; stream++)
        if (key->rates[stream] == 0xFF)
            return 1;
    return 0;
}
void mtlr_prewarm(void) {
    if (!active)
        return;
    archive_init();
    atexit_b(^{
        if (archive_queue)
            dispatch_sync(archive_queue, ^{
                archive_save();
            });
    });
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
        if (!feat2(RT_F2_METAL_CONSTANT_STREAMS) && has_constant_stream(&record.key)) {
            skipped++;   // recorded with RT_F2_METAL_CONSTANT_STREAMS on: a draw without it never asks for this one
            continue;
        }
        PsoKey key = record.key;
        key.layout = record.count ? mtlr_vertex_layout(record.elements, record.count) : 0;
        if (archive_fresh)
            archive_add(&key);   // no archive yet (or a rebuilt one): everything recorded goes into it
        queued += pso_async(&key);
    }
    fclose(file);
    rt_log("[mtl] building %d recorded pipelines in the background (%d skipped)", queued, skipped);
}

// shaders seen in earlier runs (<data dir>/shaders): converted (or read from shader_cache_v4) and compiled now, on a
// background thread, then the pipelines recorded by earlier runs are built from them.
#include <dirent.h>
// Shaders converted while the game ran that no cache library has yet (new materials, a new map) are compiled into
// one more library in the background, at low priority, when Apple's Metal Toolchain is installed (xcrun metal): from
// the next launch they load like the rest. Without the toolchain they keep being compiled from source when first used
// (macOS caches that). RT_METAL_NO_AUTOCACHE=1 turns it off.
static void cache_new_shaders(void) {
    if (getenv("RT_METAL_NO_AUTOCACHE"))
        return;
    char cache_folder[1100];
    shader_cache_dir(cache_folder, sizeof cache_folder);
    NSString *folder = @(cache_folder);
    NSMutableArray<NSString *> *missing = [NSMutableArray new];
    for (NSString *file_name in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:folder error:nil]) {
        if (![file_name hasSuffix:@".metal"])
            continue;
        NSString *function_name = [file_name stringByDeletingPathExtension];
        if (!g_cache_libs[function_name])
            [missing addObject:function_name];
    }
    if (!missing.count)
        return;
    if (host_run_shell("xcrun -sdk macosx -f metal >/dev/null 2>&1") != 0) {
        rt_log("[mtl] %lu shaders not in the shader cache; no Metal Toolchain (xcrun metal) to add them: they compile "
               "at run time",
               (unsigned long)missing.count);
        return;
    }
    long stamp = (long)time(NULL);
    NSString *list = [folder stringByAppendingPathComponent:[NSString stringWithFormat:@"new_%ld.txt", stamp]];
    [[[missing componentsJoinedByString:@"\n"] stringByAppendingString:@"\n"] writeToFile:list
                                                                               atomically:YES
                                                                                 encoding:NSUTF8StringEncoding
                                                                                    error:nil];
    // the offline build's flag (sm3msl.mk SHADER_INVARIANCE), so these match the shaders compiled at run time
#ifdef RT_SHADER_INVARIANCE
    const char *metal_flags = "-fpreserve-invariance";
#else
    const char *metal_flags = "";
#endif
    // compile (parallel, skipping AIR that is newer than its source), link in batches of 250 (metallib slows down
    // badly with thousands of inputs), and rename into place only when complete
    char shell_command[4096];
    snprintf(shell_command, sizeof shell_command,
             "cd '%s' && mkdir -p air && "
             "nice -n 15 xargs -P $(sysctl -n hw.ncpu) -I{} sh -c 'test air/{}.air -nt {}.metal || xcrun -sdk macosx "
             "metal %s -c {}.metal -o air/{}.air 2>/dev/null' < new_%ld.txt; "
             "split -l 250 new_%ld.txt air/new_%ld_ && for p in air/new_%ld_*; do "
             "nice -n 15 xcrun -sdk macosx metallib $(sed 's|.*|air/&.air|' $p | while read a; do test -f $a && echo "
             "$a; done) "
             "-o shaders_rt%ld_${p##*_}.metallib.tmp 2>/dev/null && mv shaders_rt%ld_${p##*_}.metallib.tmp "
             "shaders_rt%ld_${p##*_}.metallib; rm -f $p; done; rm -f new_%ld.txt",
             folder.UTF8String, metal_flags, stamp, stamp, stamp, stamp, stamp, stamp, stamp, stamp);
    double started = now_ms();
    rt_log("[mtl] adding %lu new shaders to the shader cache in the background", (unsigned long)missing.count);
    int status = host_run_shell(shell_command);
    rt_log("[mtl] shader cache: %lu new shaders added (%.0f s, exit status %d); used from the next launch",
           (unsigned long)missing.count, (now_ms() - started) / 1000, status);
}
static void *preload_main(void *arg) {
    (void)arg;
    @autoreleasepool {
        char dir[1100];
        snprintf(dir, sizeof dir, "%s/shaders", rt_data_dir);
        DIR *d = opendir(dir);
        int n = 0;
        double t0 = now_ms();
        if (d) {
            struct dirent *e;
            while ((e = readdir(d))) {
                size_t l = strlen(e->d_name);
                if (l < 5 || strcmp(e->d_name + l - 4, ".bin"))
                    continue;
                char p[1400];
                snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
                NSData *b = [NSData dataWithContentsOfFile:@(p)];
                if (b.length < 8 || b.length % 4)
                    continue;
                @autoreleasepool {
                    mtlr_shader_add((const uint32_t *)b.bytes, (uint32_t)(b.length / 4));
                }
                n++;
            }
            closedir(d);
        }
        rt_log("[mtl] %d dumped shaders queued for compiling (%.0f ms)", n, now_ms() - t0);
        mtlr_prewarm();
        cache_new_shaders();
    }
    return NULL;
}
void mtlr_preload_dumped_shaders(void) {
    if (!active)
        return;
    pthread_t th;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_create(&th, &a, preload_main, NULL);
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

// How long a draw waits for its pipeline while it compiles in the background: a whole look-ahead batch can be compiling
// at once, so a second. RT_F2_METAL_SHORT_PIPELINE_WAIT: 30 ms, then the draw builds it itself, because background
// builds stuck behind a busy compiler made draws wait the full second (1-second frames).
static void pipeline_wait_deadline(struct timespec *deadline) {
    clock_gettime(CLOCK_REALTIME, deadline);
    if (!feat2(RT_F2_METAL_SHORT_PIPELINE_WAIT)) {
        deadline->tv_sec += 1;
        return;
    }
    deadline->tv_nsec += 30 * 1000000L;
    if (deadline->tv_nsec >= 1000000000L) {
        deadline->tv_sec++;
        deadline->tv_nsec -= 1000000000L;
    }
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
    pipeline_wait_deadline(&deadline);
    int waited_for_build = 0;
    while (!pso && state == (void *)3) {   // only when compiling; merely queued: build it here now
        waited_for_build = 1;
        if (pthread_cond_timedwait(&pso_built, &pso_mutex, &deadline))
            break;
        pso = (__bridge id<MTLRenderPipelineState>)map_get(&pso_map, key, sizeof *key, hash);
        state = map_get(&pso_state, key, sizeof *key, hash);
    }
    if (waited_for_build && !pso && feat2(RT_F2_METAL_SHORT_PIPELINE_WAIT)) {
        static int logged;
        if (logged++ < 20 || logged % 100 == 0)
            rt_log("[mtl] pipeline %08x/%08x still compiling in the background after 30 ms: building it here (%d)",
                   key->vs, key->ps, logged);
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
    if (key.compare)
        descriptor.compareFunction = (MTLCompareFunction)(key.compare - 1);
    descriptor.lodMaxClamp = FLT_MAX;
    if (@available(macOS 26.0, *))
        descriptor.lodBias = key.lod_bias;
    cached = [device newSamplerStateWithDescriptor:descriptor];
    map_put(&samp_map, &key, sizeof key, hash, (__bridge_retained void *)cached);
    return cached;
}

// ---------------- encoding ----------------
static MtlTarget enc_color[4], enc_depth;
// What the open encoder already has set: a draw only sends what differs (a D3D9 engine sets nearly the same state
// for thousands of draws a frame). Cleared when an encoder is opened and after anything else encodes into it.
static struct {
    __unsafe_unretained id<MTLRenderPipelineState> pso;
    PsoKey key;
    int key_set;
    struct {
        MtlDepthStencil ds;
        int hd, hs;
    } dsk;
    int ds_set;
    int sref_set;
    uint8_t sref;
    int bf_set;
    float bf[4];
    int rs_set;
    MtlRaster rs;
    int sc_set;
    MTLScissorRect sc;
    uint8_t vset[15];
    uint32_t vaddr[15], vstride[15];   // vset: 1 dynamic stride, 2 constant step
    int zero;
    int scale_set;
    uint32_t scale_vs, scale_layout;
    __unsafe_unretained id<MTLBuffer> cbuf[2];
    uint32_t coff[2];
    uint8_t bools_set[2];
    uint32_t bools[2][16];
    int at_set;
    Sm3AlphaTest at;
    uint8_t clip_set[2], point_set[2];
    uint32_t texk[2][16];   // texture handle * 2 + sRGB view, + 1 (0: nothing set)
    uint8_t samp_set[2][16];
    MtlSampler samp[2][16];
    uint8_t ss_set[2];
    Sm3SamplerState ss[2][16];
    int vis;   // visibility counting: 0 off, 1 on for the active query, 2 on for an ended one
} ec;
static void ec_reset(void) {
    memset(&ec, 0, sizeof ec);
}
// the cache only with RT_F_METAL_STATE_CACHE (RT_METAL_NO_STATE_CACHE turns it off): otherwise every draw sets all its
// state
static int ec_off(void) {
    static int off = -1;
    if (off < 0)
        off = getenv("RT_METAL_NO_STATE_CACHE") != NULL || !feat(RT_F_METAL_STATE_CACHE);
    return off;
}

// ---- visibility (occlusion) queries: counted into 8-byte slots of one shared buffer every pass attaches ----
// slots are numbered without wrapping (slot % VIS_N is the place in the buffer): a result read after its place was
// reused (the engine reads some queries many frames later) is recognized as lost, not taken as "0 visible"
// Metal ignores visibility offsets past its limit (64 KiB on some GPUs, 256 KiB on others): the GPU never wrote
// counts beyond it and every read found the 0 put there at encode time ("hidden" everywhere: black regions online).
// 8192 slots (64 KiB) are a few frames of queries.
#define VIS_N (1u << 13)
static id<MTLBuffer> vis_buf;
static uint32_t vis_next;
static int vis_on;
static uint32_t *vis_slots;
static int *vis_n, vis_max;
void mtlr_vis_begin(uint32_t *slots, int max, int *n) {
    vis_slots = slots;
    vis_max = max;
    vis_n = n;
    *n = 0;
    vis_on = 1;
    if (ec.vis)
        ec.vis = 2;   // the encoder still counts into the previous query's slot
}
void mtlr_vis_end(void) {
    vis_on = 0;
    vis_slots = NULL;
    vis_n = NULL;
}
uint64_t mtlr_vis_read(const uint32_t *slots, int n) {
    uint64_t visible = 0;
    for (int i = 0; i < n; i++)
        if (!vis_buf || vis_next - slots[i] >= VIS_N / 2)
            return UINT64_MAX;   // lost: treat as visible
    for (int i = 0; i < n; i++)
        visible += ((const uint64_t *)vis_buf.contents)[slots[i] % VIS_N];
    return visible;
}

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
    if (!vis_buf)
        vis_buf = [device newBufferWithLength:VIS_N * 8 options:MTLResourceStorageModeShared];
    pass.visibilityResultBuffer = vis_buf;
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
    ec_reset();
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
    if (ec.sc_set && !memcmp(&ec.sc, &scissor, sizeof scissor))
        return;
    [encoder setScissorRect:scissor];
    ec.sc = scissor;
    ec.sc_set = 1;
}

// RT_METAL_DRAW_TIME=1: the CPU time spent encoding draws, in the "last 120 frames" line (ms per frame)
static uint64_t draw_ns;
static int draw_time_on(void) {
    static int on = -1;
    if (on < 0)
        on = getenv("RT_METAL_DRAW_TIME") != NULL;
    return on;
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
        if (stream >= 15)
            continue;
        if (feat2(RT_F2_METAL_CONSTANT_STREAMS)) {
            // a bound stream with stride 0 (D3D9: every vertex reads the same element, e.g. a default vertex color)
            // is a constant-step layout: rate 0xFF.
            key->strides[stream] = bound.streams[stream].addr != 0;
            key->rates[stream] = bound.streams[stream].stride ? (uint8_t)bound.streams[stream].rate : 0xFF;
        } else {
            // a stream with stride 0 counts as unbound: its inputs read the buffer of zeros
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

// The pipeline for key, set on the encoder unless it has it already (ec); nil when it can't be built.
static id<MTLRenderPipelineState> set_pipeline(const PsoKey *key) {
    if (ec.key_set && !memcmp(&ec.key, key, sizeof *key))
        return ec.pso;
    id<MTLRenderPipelineState> pso = pipeline(key);
    if (!pso)
        return nil;
    [encoder setRenderPipelineState:pso];
    ec.pso = pso;
    ec.key = *key;
    ec.key_set = 1;
    return pso;
}

static void stop_visibility_counting(void) {
    if (ec.vis) {
        [encoder setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
        ec.vis = 0;
    }
}
// occlusion query: count the samples of the draws between its begin and end
static void count_visibility(void) {
    if (!vis_on) {
        stop_visibility_counting();
        return;
    }
    if (*vis_n < 0)
        stop_visibility_counting();   // gave up: "visible"
    else if (ec.vis != 1 && vis_buf && *vis_n >= vis_max) {
        // spans more passes than it has slots: its count would be incomplete
        *vis_n = -1;
        stop_visibility_counting();
    } else if (ec.vis != 1 && vis_buf) {
        uint32_t slot = vis_next++;
        ((uint64_t *)vis_buf.contents)[slot % VIS_N] = 0;
        vis_slots[(*vis_n)++] = slot;
        [encoder setVisibilityResultMode:MTLVisibilityResultModeCounting offset:(slot % VIS_N) * 8];
        ec.vis = 1;
    }
}

// The fixed-function state of the draw: depth and stencil, blend colour, culling, fill, depth bias, viewport and
// scissor; each only when it differs from what the encoder has (ec).
static void bind_fixed_state(Texture *depth_texture) {
    int has_depth = depth_texture != NULL;
    int has_stencil = depth_texture && depth_texture->tex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8;
    MtlDepthStencil depth_key = bound.depth_stencil;
    depth_key.ref = 0;
    if (!ec.ds_set || ec.dsk.hd != has_depth || ec.dsk.hs != has_stencil ||
        memcmp(&ec.dsk.ds, &depth_key, sizeof depth_key)) {
        [encoder setDepthStencilState:depth_state(&bound.depth_stencil, has_depth, has_stencil)];
        ec.dsk.ds = depth_key;
        ec.dsk.hd = has_depth;
        ec.dsk.hs = has_stencil;
        ec.ds_set = 1;
    }
    if (!ec.sref_set || ec.sref != bound.depth_stencil.ref) {
        [encoder setStencilReferenceValue:bound.depth_stencil.ref];
        ec.sref = bound.depth_stencil.ref;
        ec.sref_set = 1;
    }
    if (!ec.bf_set || memcmp(ec.bf, bound.blend_factor, sizeof ec.bf)) {
        [encoder setBlendColorRed:bound.blend_factor[0]
                            green:bound.blend_factor[1]
                             blue:bound.blend_factor[2]
                            alpha:bound.blend_factor[3]];
        memcpy(ec.bf, bound.blend_factor, sizeof ec.bf);
        ec.bf_set = 1;
    }
    if (!ec.rs_set || memcmp(&ec.rs, &bound.raster, sizeof ec.rs)) {
        [encoder setCullMode:(MTLCullMode)bound.raster.cull];
        [encoder setFrontFacingWinding:bound.raster.ccw_front ? MTLWindingCounterClockwise : MTLWindingClockwise];
        [encoder setTriangleFillMode:(MTLTriangleFillMode)bound.raster.fill];
        [encoder setDepthBias:bound.raster.depth_bias slopeScale:bound.raster.slope_bias clamp:0];
        ec.rs = bound.raster;
        ec.rs_set = 1;
    }
    apply_rect_state();
}

// The vertex streams the pipeline reads, straight from guest memory, and the buffer of zeros in slot 15.
static void bind_vertex_streams(const PsoKey *key) {
    for (int stream = 0; stream < 15; stream++) {
        if (!key->strides[stream])
            continue;
        uint32_t address = bound.streams[stream].addr;
        uint32_t stride = bound.streams[stream].stride;
        if (key->rates[stream] == 0xFF) {   // constant step: no stride
            if (ec.vset[stream] == 2) {
                if (ec.vaddr[stream] != address)
                    [encoder setVertexBufferOffset:address atIndex:stream];
            } else
                [encoder setVertexBuffer:guest offset:address atIndex:stream];
            ec.vset[stream] = 2;
        } else {
            if (ec.vset[stream] == 1) {
                if (ec.vaddr[stream] != address || ec.vstride[stream] != stride)
                    [encoder setVertexBufferOffset:address attributeStride:stride atIndex:stream];
            } else
                [encoder setVertexBuffer:guest offset:address attributeStride:stride atIndex:stream];
            ec.vset[stream] = 1;
        }
        ec.vaddr[stream] = address;
        ec.vstride[stream] = stride;
    }
    if (!ec.zero) {
        if (!zero_buf)
            zero_buf = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
        [encoder setVertexBuffer:zero_buf offset:0 atIndex:15];
        ec.zero = 1;
    }
}

// per-attribute scale for integer formats (see bound_format)
static void bind_attribute_scales(const Sm3ShaderInfo *vertex_info) {
    if (ec.scale_set && ec.scale_vs == bound.vs && ec.scale_layout == bound.layout)
        return;
    // float4 per attribute: two-component formats leave z, w (the 0, 1 Metal fills in) unscaled
    float scale[16][4];
    for (int i = 0; i < 16; i++)
        scale[i][0] = scale[i][1] = scale[i][2] = scale[i][3] = 1;
    for (int i = 0; vertex_info && i < vertex_info->ninputs; i++)
        for (int j = 0; j < layouts[bound.layout].count; j++) {
            const MtlVertexElement *element = &layouts[bound.layout].elements[j];
            if (element->usage == vertex_info->inputs[i].usage && element->index == vertex_info->inputs[i].index &&
                vertex_info->inputs[i].reg < 16) {
                float element_scale;
                bound_format(element->format, &element_scale);
                float *input_scale = scale[vertex_info->inputs[i].reg];
                int two = element->format == MTLVertexFormatShort2 || element->format == MTLVertexFormatUShort2;
                input_scale[0] = input_scale[1] = element_scale;
                input_scale[2] = input_scale[3] = two ? 1 : element_scale;
                break;
            }
        }
    [encoder setVertexBytes:scale length:sizeof scale atIndex:SM3_ATTR_SCALE_BUFFER];
    ec.scale_set = 1;
    ec.scale_vs = bound.vs;
    ec.scale_layout = bound.layout;
}

// One stage's float constants: only the registers the shader reads, and only when one of those changed since the
// copy uploaded last (into this command buffer's ring)
static void bind_stage_floats(int stage, const Sm3ShaderInfo *shader) {
    static uint32_t last_offset[2], last_count[2];
    static __unsafe_unretained id<MTLBuffer> last_ring[2];
    uint32_t count = shader_nconst(shader, stage);
    uint32_t offset;
    if (!ec_off() && last_ring[stage] == rings[ring_frame] && last_count[stage] >= count &&
        bound.consts_lo[stage] >= (int)count)
        offset = last_offset[stage];
    else {
        offset = ring_put(bound.consts[stage], count * 16);
        last_offset[stage] = offset;
        last_count[stage] = count;
        last_ring[stage] = rings[ring_frame];
        bound.consts_lo[stage] = INT32_MAX;
    }
    id<MTLBuffer> ring = rings[ring_frame];
    if (ec.cbuf[stage] == ring) {
        if (ec.coff[stage] != offset) {
            if (stage)
                [encoder setFragmentBufferOffset:offset atIndex:SM3_BUFFER_BASE + SM3_CBV_FLOAT];
            else
                [encoder setVertexBufferOffset:offset atIndex:SM3_BUFFER_BASE + SM3_CBV_FLOAT];
        }
    } else if (stage)
        [encoder setFragmentBuffer:ring offset:offset atIndex:SM3_BUFFER_BASE + SM3_CBV_FLOAT];
    else
        [encoder setVertexBuffer:ring offset:offset atIndex:SM3_BUFFER_BASE + SM3_CBV_FLOAT];
    ec.cbuf[stage] = ring;
    ec.coff[stage] = offset;
}

// One stage's constants and the legacy blocks its shader reads (sm3msl.h). stage: 0 vertex, 1 fragment.
static void bind_stage_constants(int stage, const Sm3ShaderInfo *shader) {
    if (shader->cbv_mask & (1 << SM3_CBV_FLOAT))
        bind_stage_floats(stage, shader);
    if ((shader->cbv_mask & (1 << SM3_CBV_BOOL)) &&
        (!ec.bools_set[stage] || memcmp(ec.bools[stage], bound.bools[stage], sizeof ec.bools[stage]))) {
        if (stage)
            [encoder setFragmentBytes:bound.bools[stage]
                               length:sizeof bound.bools[stage]
                              atIndex:SM3_BUFFER_BASE + SM3_CBV_BOOL];
        else
            [encoder setVertexBytes:bound.bools[stage]
                             length:sizeof bound.bools[stage]
                            atIndex:SM3_BUFFER_BASE + SM3_CBV_BOOL];
        memcpy(ec.bools[stage], bound.bools[stage], sizeof ec.bools[stage]);
        ec.bools_set[stage] = 1;
    }
    if (shader->cbv_mask & (1 << SM3_CBV_ALPHA_TEST)) {
        Sm3AlphaTest alpha = { (uint32_t)bound.alpha_func, 0, (uint32_t)bound.alpha_ref };
        if (!ec.at_set || memcmp(&ec.at, &alpha, sizeof alpha)) {
            [encoder setFragmentBytes:&alpha length:sizeof alpha atIndex:SM3_BUFFER_BASE + SM3_CBV_ALPHA_TEST];
            ec.at = alpha;
            ec.at_set = 1;
        }
    }
    if ((shader->cbv_mask & (1 << SM3_CBV_CLIP_PLANES)) && !ec.clip_set[stage]) {
        Sm3ClipPlanes planes = { 0 };
        if (stage)
            [encoder setFragmentBytes:&planes length:sizeof planes atIndex:SM3_BUFFER_BASE + SM3_CBV_CLIP_PLANES];
        else
            [encoder setVertexBytes:&planes length:sizeof planes atIndex:SM3_BUFFER_BASE + SM3_CBV_CLIP_PLANES];
        ec.clip_set[stage] = 1;
    }
    if ((shader->cbv_mask & (1 << SM3_CBV_POINT_ARGS)) && !ec.point_set[stage]) {
        Sm3PointArgs point_args = { 0, 1, 1, 64 };
        if (stage)
            [encoder setFragmentBytes:&point_args
                               length:sizeof point_args
                              atIndex:SM3_BUFFER_BASE + SM3_CBV_POINT_ARGS];
        else
            [encoder setVertexBytes:&point_args length:sizeof point_args atIndex:SM3_BUFFER_BASE + SM3_CBV_POINT_ARGS];
        ec.point_set[stage] = 1;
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
        const MtlSampler *sampler_setup = &bound.samplers[stage][unit];
        if (sampler_setup->compare && texture->is_depth) {
            sampler_states[unit].use_dref = 1;
            sampler_states[unit].dref_clamp = 1;
            sampler_states[unit].dref_scale = 1;
        }
        // handles are never reused
        uint32_t texture_key = ((bound.tex[stage][unit] << 1) | (sampler_setup->srgb ? 1 : 0)) + 1;
        if (ec.texk[stage][unit] != texture_key) {
            id<MTLTexture> view = sample_view(texture, sampler_setup->srgb);
            if (stage)
                [encoder setFragmentTexture:view atIndex:unit];
            else
                [encoder setVertexTexture:view atIndex:unit];
            ec.texk[stage][unit] = texture_key;
        }
        if (!ec.samp_set[stage][unit] || memcmp(&ec.samp[stage][unit], sampler_setup, sizeof *sampler_setup)) {
            id<MTLSamplerState> sampler_state = sampler(sampler_setup);
            if (stage)
                [encoder setFragmentSamplerState:sampler_state atIndex:unit];
            else
                [encoder setVertexSamplerState:sampler_state atIndex:unit];
            ec.samp[stage][unit] = *sampler_setup;
            ec.samp_set[stage][unit] = 1;
        }
    }
    if ((shader->cbv_mask & (1 << SM3_CBV_SAMPLER_STATE)) &&
        (!ec.ss_set[stage] || memcmp(ec.ss[stage], sampler_states, sizeof sampler_states))) {
        if (stage)
            [encoder setFragmentBytes:sampler_states
                               length:sizeof sampler_states
                              atIndex:SM3_BUFFER_BASE + SM3_CBV_SAMPLER_STATE];
        else
            [encoder setVertexBytes:sampler_states
                             length:sizeof sampler_states
                            atIndex:SM3_BUFFER_BASE + SM3_CBV_SAMPLER_STATE];
        memcpy(ec.ss[stage], sampler_states, sizeof sampler_states);
        ec.ss_set[stage] = 1;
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
    if (ec_off()) {   // (the open query's counting stays as it is)
        int vis = ec.vis;
        ec_reset();
        ec.vis = vis;
    }
    id<MTLRenderPipelineState> pso = set_pipeline(&key);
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
    count_visibility();
    bind_fixed_state(depth_texture);
    bind_vertex_streams(&key);
    const Sm3ShaderInfo *infos[2] = { mtlr_shader_info(bound.vs), mtlr_shader_info(bound.ps) };
    bind_attribute_scales(infos[0]);
    for (int stage = 0; stage < 2; stage++) {
        bind_stage_constants(stage, infos[stage]);
        bind_stage_textures(stage, infos[stage]);
    }
    return 1;
}
static int draw_time_fwd(void) {
    return draw_time_on();
}
static uint64_t draw_ns_take(void) {
    uint64_t total = draw_ns;
    draw_ns = 0;
    return total;
}
void mtlr_draw(int prim, uint32_t first, uint32_t count, uint32_t inst) {
    draw_first = first;
    draw_count = count;
    draw_indexed = 0;
    uint64_t started = draw_time_on() ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
    if (count && prepare_draw())
        [encoder drawPrimitives:(MTLPrimitiveType)prim
                    vertexStart:first
                    vertexCount:count
                  instanceCount:inst ? inst : 1];
    if (started)
        draw_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - started;
}
void mtlr_draw_indexed(int prim, uint32_t first, uint32_t count, int32_t base, uint32_t inst) {
    draw_indexed = 1;
    uint64_t started = draw_time_on() ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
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
    if (started)
        draw_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - started;
}

static id<MTLRenderPipelineState> clear_pso_for(int write_color) {
    static Map cache;
    uint32_t key[7] = { 0 };
    key[6] = (uint32_t)write_color;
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
    for (int i = 0; i < 4; i++) {
        descriptor.colorAttachments[i].pixelFormat = (MTLPixelFormat)key[i];
        if (!write_color)
            descriptor.colorAttachments[i].writeMask = MTLColorWriteMaskNone;   // depth/stencil only
    }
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
    {   // this quad sets its own state
        int vis = ec.vis;
        ec_reset();
        ec.vis = vis;
    }
    // RT_F2_METAL_DEPTH_CLEARS: a clear of depth or stencil alone leaves the colour targets as they are, as in D3D9.
    // Without it the clear pipeline writes every colour target (zeros when no colour was given).
    int write_color = (flags & MTLR_CLEAR_COLOR) != 0 || !feat2(RT_F2_METAL_DEPTH_CLEARS);
    [encoder setRenderPipelineState:clear_pso_for(write_color)];
    set_clear_depth_stencil(flags, stencil);
    [encoder setCullMode:MTLCullModeNone];
    [encoder setViewport:clear_rect_of(viewport)];
    bound.viewport_dirty = 1;
    [encoder setScissorRect:(MTLScissorRect){ 0, 0, width, height }];
    float z = depth;
    float clear_color[4] = { color ? color[0] : 0, color ? color[1] : 0, color ? color[2] : 0, color ? color[3] : 0 };
    [encoder setVertexBytes:&z length:4 atIndex:0];
    [encoder setFragmentBytes:clear_color length:16 atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
}

// Whether a clear of this viewport clears the whole target. RT_F2_METAL_DEPTH_CLEARS: give or take a pixel, because
// temporal upscaling's jitter moves the scene's viewport by a fraction of one.
static int viewport_is_whole_target(MTLViewport viewport, uint32_t width, uint32_t height) {
    double left = viewport.originX - 0.5;
    double top = viewport.originY - 0.5;
    double right = left + viewport.width;
    double bottom = top + viewport.height;
    if (feat2(RT_F2_METAL_DEPTH_CLEARS))
        return left < 1 && top < 1 && right > width - 1 && bottom > height - 1;
    return left <= 0 && top <= 0 && right >= width && bottom >= height;
}
void mtlr_clear(int flags, const float color[4], float depth, uint8_t stencil) {
    if (!active || lookahead)
        return;
    uint32_t width, height;
    target_size(&width, &height);
    MTLViewport viewport = bound.viewport;
    int full = viewport_is_whole_target(viewport, width, height);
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

// the copy pipeline for each destination format (StretchRect copies into any color format)
static id<MTLRenderPipelineState> blit_pso_for(MTLPixelFormat format) {
    static NSMutableDictionary<NSNumber *, id<MTLRenderPipelineState>> *psos;
    if (!psos) {
        psos = [NSMutableDictionary new];
        MTLSamplerDescriptor *sampler_descriptor = [MTLSamplerDescriptor new];
        sampler_descriptor.minFilter = sampler_descriptor.magFilter = MTLSamplerMinMagFilterLinear;
        blit_linear = [device newSamplerStateWithDescriptor:sampler_descriptor];
        sampler_descriptor.minFilter = sampler_descriptor.magFilter = MTLSamplerMinMagFilterNearest;
        blit_point = [device newSamplerStateWithDescriptor:sampler_descriptor];
    }
    id<MTLRenderPipelineState> pso = psos[@(format)];
    if (!pso) {
        MTLRenderPipelineDescriptor *descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = [builtin_library newFunctionWithName:@"blit_vs"];
        descriptor.fragmentFunction = [builtin_library newFunctionWithName:@"blit_ps"];
        descriptor.colorAttachments[0].pixelFormat = format;
        NSError *error = nil;
        pso = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
        if (!pso) {
            rt_log("[mtl] copy pipeline for format %lu: %s", (unsigned long)format,
                   error.localizedDescription.UTF8String);
            return nil;
        }
        psos[@(format)] = pso;
    }
    return pso;
}
static void blit_to(id<MTLTexture> dst, id<MTLTexture> src, const float rect[4], int linear, MTLLoadAction load) {
    id<MTLRenderPipelineState> blit_pso = blit_pso_for(dst.pixelFormat);
    if (!blit_pso)
        return;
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
// Multisample resolve (D3D9: StretchRect from an MSAA surface). The whole source is resolved by a render pass whose
// attachment resolves into the destination; when the rectangles aren't the whole of two same-sized textures, it is
// resolved into a scratch texture first and that is copied. Depth resolves take sample 0.
static MtlTex resolve_scratch(Texture *source) {
    static MtlTex scratch;
    static uint32_t width, height, format;
    if (scratch && width == source->desc.width && height == source->desc.height && format == source->desc.format)
        return scratch;
    if (scratch)
        mtlr_tex_destroy(scratch);
    MtlTexDesc desc = source->desc;
    desc.samples = 1;
    desc.levels = 1;
    desc.usage = MTLR_USE_SAMPLE | MTLR_USE_TARGET;
    desc.swizzle = 0;
    scratch = mtlr_tex_create(&desc);
    width = source->desc.width;
    height = source->desc.height;
    format = source->desc.format;
    return scratch;
}
static void resolve_pass(Texture *source, Texture *dest) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    if (source->is_depth) {
        pass.depthAttachment.texture = source->tex;
        pass.depthAttachment.loadAction = MTLLoadActionLoad;
        pass.depthAttachment.storeAction = MTLStoreActionStoreAndMultisampleResolve;
        pass.depthAttachment.resolveTexture = dest->tex;
        pass.depthAttachment.depthResolveFilter = MTLMultisampleDepthResolveFilterSample0;
    } else {
        pass.colorAttachments[0].texture = source->tex;
        pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
        pass.colorAttachments[0].storeAction = MTLStoreActionStoreAndMultisampleResolve;
        pass.colorAttachments[0].resolveTexture = dest->tex;
    }
    [[command_buffer renderCommandEncoderWithDescriptor:pass] endEncoding];
}
void mtlr_resolve(MtlTex source, const int source_rect[4], MtlTex dest, const int dest_rect[4]) {
    Texture *source_texture = texture_of(source);
    Texture *dest_texture = texture_of(dest);
    if (!active || !source_texture || !dest_texture || !source_texture->tex || !dest_texture->tex || lookahead)
        return;
    apply_pending_clears(source);
    apply_pending_clears(dest);
    scratch_depth_is_read(source);
    scratch_depth_is_read(dest);
    ensure_command_buffer();
    end_encoder();
    flush_uploads(command_buffer);
    int whole = source_rect[0] == 0 && source_rect[1] == 0 && source_rect[2] == (int)source_texture->desc.width &&
                source_rect[3] == (int)source_texture->desc.height && dest_rect[0] == 0 && dest_rect[1] == 0 &&
                dest_rect[2] == (int)dest_texture->desc.width && dest_rect[3] == (int)dest_texture->desc.height;
    if (whole && source_texture->desc.width == dest_texture->desc.width &&
        source_texture->desc.height == dest_texture->desc.height &&
        source_texture->tex.pixelFormat == dest_texture->tex.pixelFormat && dest_texture->desc.samples == 1) {
        resolve_pass(source_texture, dest_texture);
        return;
    }
    MtlTex scratch = resolve_scratch(source_texture);
    Texture *scratch_texture = texture_of(scratch);
    if (!scratch_texture)
        return;
    resolve_pass(source_texture, scratch_texture);
    mtlr_copy(scratch, source_rect, dest, dest_rect, 1);
}
int mtlr_max_samples(int want) {
    if (!active)
        return 1;
    for (int count = want; count > 1; count--)
        if ([device supportsTextureSampleCount:(NSUInteger)count])
            return count;
    return 1;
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
    if (source_texture->desc.samples > 1) {   // from a multisampled target: resolve (StretchRect of an MSAA surface)
        mtlr_resolve(source, source_rect, dest, dest_rect);
        return;
    }
    if (dest_texture->is_depth || source_texture->is_depth) {
        static int logged;
        if (logged++ < 3)
            rt_log("[mtl] scaled or converting depth copy not supported");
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
