// opengl32.dll / WGL / the GDI pixel-format calls, on macOS's OpenGL 4.1 core profile (CGL).
//
// Games written for Windows OpenGL get:
//   - wgl contexts as CGL 4.1 core contexts, all in one share group (so wglShareLists, which CGL cannot do after
//     creation, is a no-op that is already true). The guest may ask for a compatibility profile; macOS has none
//     above 2.1, so it gets core plus the fixups below.
//   - the window's default framebuffer emulated: each context has an FBO that stands in for framebuffer 0, its
//     color buffer an IOSurface-backed texture (three, rotated per frame) and a depth/stencil renderbuffer.
//     SwapBuffers shows the finished IOSurface in the window's CAMetalLayer with a Metal pass (no NSOpenGLView,
//     so the game may render from any thread). Every GL entry point that names framebuffer 0 or the window's
//     buffers (GL_BACK...) is translated.
//   - entry points: generated thunks for everything in gl3.h (tools/gen_gl.py -> gl_thunks.h), hand-written ones
//     here; wglGetProcAddress also maps ARB/EXT names to their core equivalents. Anything else is NULL, so the
//     game sees that extension as missing.
//   - GL_EXTENSIONS: the host's list plus every extension the 4.1 core profile subsumes (games check the strings).
//   - core-profile fixups: a default vertex array object for VAO 0, legacy enables and fixed-function calls
//     ignored, polygon mode faces, wide lines clamped.
//
// Environment: RT_GL_CHECK=1 checks glGetError after every call (logged once per function and error),
// RT_GL_SHADERS=dir dumps every shader source there.
#define GL_SILENCE_DEPRECATION 1
#import <OpenGL/OpenGL.h>
#import <OpenGL/gl3.h>
#import <OpenGL/gl3ext.h>
#import <OpenGL/CGLIOSurface.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <CoreGraphics/CoreGraphics.h>
#include <time.h>
#include <pthread.h>
#include <string.h>
#include "rt.h"
#include "game.h"

uint64_t rt_dc_window(uint64_t dc);   // user32.c
int rt_window_client_size(uint64_t hwnd, int *width, int *height);   // window.c
void *rt_window_metal_layer(uint64_t hwnd);   // window.c

#ifndef GL_TEXTURE_RECTANGLE
#define GL_TEXTURE_RECTANGLE 0x84F5
#endif
#define DRAWABLE_SURFACES 3

// ---------------- debugging ----------------
static int gl_check = -1;
static void gl_check_err(const char *function) {
    GLenum error = glGetError();
    if (error == GL_NO_ERROR)
        return;
    static pthread_mutex_t seen_lock = PTHREAD_MUTEX_INITIALIZER;
    static struct {
        const char *function;
        GLenum error;
    } seen[512];
    static int seen_count;
    pthread_mutex_lock(&seen_lock);
    int known = 0;
    for (int i = 0; i < seen_count; i++)
        if (seen[i].function == function && seen[i].error == error)
            known = 1;
    if (!known && seen_count < 512) {
        seen[seen_count].function = function;
        seen[seen_count].error = error;
        seen_count++;
    }
    pthread_mutex_unlock(&seen_lock);
    if (!known)
        rt_log("[gl] %s -> error 0x%x\n", function, error);
}
// No current context: Windows' opengl32 ignores the call (and returns 0); Apple's GL would dereference NULL.
static __thread struct GLCtx *current_context;
static void gl_no_context(const char *function) {
    static int logged;
    if (logged < 20) {
        logged++;
        rt_log("[gl] %s called on thread %u with no current context: ignored\n", function, rt_thread_id());
    }
}
#define GL_PRE(function)                                                                                               \
    do {                                                                                                               \
        if (__builtin_expect(!current_context, 0)) {                                                                   \
            gl_no_context(#function);                                                                                  \
            RET(0);                                                                                                    \
            return;                                                                                                    \
        }                                                                                                              \
    } while (0)
#define GL_POST(function)                                                                                              \
    do {                                                                                                               \
        if (gl_check)                                                                                                  \
            gl_check_err(#function);                                                                                   \
    } while (0)

// ---------------- drawables (one per window) and contexts ----------------
typedef struct Drawable {
    uint64_t hwnd;
    int width;
    int height;
    int srgb;
    IOSurfaceRef surfaces[DRAWABLE_SURFACES];
    GLuint textures[DRAWABLE_SURFACES];
    GLuint depth;
    int current_surface;   // the one being drawn; the others are shown or waiting
    uint32_t generation;   // counts changes of the current surface or the buffers
    void *layer;
    int layer_width;   // the drawable size last set on the layer
    int layer_height;
} Drawable;

typedef struct GLCtx {
    uint64_t handle;
    CGLContextObj cgl;
    GLuint fbo;   // stand-in for framebuffer 0
    GLuint vao;   // default vertex array
    Drawable *drawable;
    uint32_t drawable_generation;   // what fbo's attachments show
    int alpha_test;
    int profile_mask;   // what the game asked for (GL_CONTEXT_PROFILE_MASK reports it back)
    GLuint *query_map;   // virtual query name -> this context's real query object (see below)
    uint32_t query_capacity;
    int cond_render;   // a conditional render is active (it had a real query)
} GLCtx;

#define MAX_CONTEXTS 64
#define MAX_DRAWABLES 16
static pthread_mutex_t gl_lock = PTHREAD_MUTEX_INITIALIZER;
static GLCtx *contexts[MAX_CONTEXTS];
static Drawable *drawables[MAX_DRAWABLES];
static CGLPixelFormatObj chosen_pixel_format;
static CGLContextObj share_root;
static __thread uint64_t current_dc;
static int swap_interval = 1;   // WGL: 0 off, n > 0 sync, n < 0 adaptive (WGL_EXT_swap_control_tear)
static NSMutableArray *mtl_textures;   // MTLTextures of the drawables (index: drawable * DRAWABLE_SURFACES + surface)
static id<MTLDevice> mtl_device;
static id<MTLCommandQueue> mtl_queue;
static id<MTLRenderPipelineState> mtl_pipeline;
static id<MTLCommandBuffer> mtl_pending[MAX_DRAWABLES][DRAWABLE_SURFACES];

#define CTX_BASE 0x474C0000ull   // guest HGLRC values: CTX_BASE + index + 1

static GLCtx *ctx_get(uint64_t handle) {
    if (handle <= CTX_BASE || handle > CTX_BASE + MAX_CONTEXTS)
        return NULL;
    return contexts[handle - CTX_BASE - 1];
}

static CGLPixelFormatObj pixel_format(void) {
    if (chosen_pixel_format)
        return chosen_pixel_format;
    CGLPixelFormatAttribute attributes[] = {
        kCGLPFAOpenGLProfile,        (CGLPixelFormatAttribute)kCGLOGLPVersion_GL4_Core,
        kCGLPFAAccelerated,          kCGLPFAColorSize,
        (CGLPixelFormatAttribute)24, kCGLPFAAlphaSize,
        (CGLPixelFormatAttribute)8,  kCGLPFAAllowOfflineRenderers,
        (CGLPixelFormatAttribute)0
    };
    GLint format_count = 0;
    CGLError error = CGLChoosePixelFormat(attributes, &chosen_pixel_format, &format_count);
    if (error || !chosen_pixel_format)
        rt_log("[gl] CGLChoosePixelFormat failed: %s\n", CGLErrorString(error));
    return chosen_pixel_format;
}

static uint64_t ctx_create(int profile_mask) {
    pthread_mutex_lock(&gl_lock);
    int i = 0;
    while (i < MAX_CONTEXTS && contexts[i])
        i++;
    if (i == MAX_CONTEXTS || !pixel_format()) {
        pthread_mutex_unlock(&gl_lock);
        return 0;
    }
    CGLContextObj cgl = NULL;
    CGLError error = CGLCreateContext(chosen_pixel_format, share_root, &cgl);
    if (error || !cgl) {
        pthread_mutex_unlock(&gl_lock);
        rt_log("[gl] CGLCreateContext failed: %s\n", CGLErrorString(error));
        return 0;
    }
    if (!share_root) {
        share_root = cgl;
        CGLRetainContext(cgl);
    }
    GLCtx *context = calloc(1, sizeof *context);
    context->cgl = cgl;
    context->handle = CTX_BASE + i + 1;
    context->profile_mask = profile_mask;
    contexts[i] = context;
    pthread_mutex_unlock(&gl_lock);
    if (gl_check < 0)
        gl_check = getenv("RT_GL_CHECK") != NULL;
    return context->handle;
}

// ---------------- Metal presentation ----------------
static void mtl_init(void) {
    if (mtl_device)
        return;
    mtl_device = MTLCreateSystemDefaultDevice();
    mtl_queue = [mtl_device newCommandQueue];
    mtl_textures = [NSMutableArray array];
    for (int i = 0; i < MAX_DRAWABLES * DRAWABLE_SURFACES; i++)
        [mtl_textures addObject:[NSNull null]];
    // full-screen triangle sampling the GL image; GL's bottom row is the IOSurface's first row, which Metal
    // samples at v = 0, so v grows upwards here and the picture comes out upright
    NSString *shader_source =
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "struct V { float4 p [[position]]; float2 uv; };\n"
         "vertex V vs(uint id [[vertex_id]]) { float2 q = float2((id << 1) & 2, id & 2); V o; o.p = float4(q * 2 - 1, "
         "0, 1); o.uv = q; return o; }\n"
         "fragment float4 fs(V i [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
         "  constexpr sampler s(filter::linear, address::clamp_to_edge); return float4(t.sample(s, i.uv).rgb, 1); }\n";
    NSError *error = nil;
    id<MTLLibrary> library = [mtl_device newLibraryWithSource:shader_source options:nil error:&error];
    if (!library) {
        rt_log("[gl] Metal present shader: %s\n", error.localizedDescription.UTF8String);
        return;
    }
    MTLRenderPipelineDescriptor *descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = [library newFunctionWithName:@"vs"];
    descriptor.fragmentFunction = [library newFunctionWithName:@"fs"];
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    mtl_pipeline = [mtl_device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    if (!mtl_pipeline)
        rt_log("[gl] Metal present pipeline: %s\n", error.localizedDescription.UTF8String);
}

static int drawable_index(Drawable *drawable) {
    for (int i = 0; i < MAX_DRAWABLES; i++)
        if (drawables[i] == drawable)
            return i;
    return -1;
}

// Adaptive vsync (a negative swap interval, WGL_EXT_swap_control_tear): a frame that arrives within a refresh
// period of the last one waits for the display as usual; a late one is shown at once instead of holding on to the
// next refresh, so a game that just misses 60 doesn't fall to 30.
static double refresh_period(void) {
    static double period;
    if (!period) {
        double hz = 0;
        CGDisplayModeRef mode = CGDisplayCopyDisplayMode(CGMainDisplayID());
        if (mode) {
            hz = CGDisplayModeGetRefreshRate(mode);
            CGDisplayModeRelease(mode);
        }
        period = 1.0 / (hz >= 24 && hz <= 500 ? hz : 60.0);
    }
    return period;
}
static int present_synced(void) {
    if (swap_interval >= 0)
        return swap_interval != 0;
    static double last;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double now = (double)ts.tv_sec + ts.tv_nsec / 1e9;
    double since_last = now - last;
    last = now;
    return since_last <= refresh_period() * 1.25;
}
static void present(Drawable *drawable, int surface) {
    @autoreleasepool {
        if (!mtl_pipeline)
            return;
        if (!drawable->layer)
            drawable->layer = rt_window_metal_layer(drawable->hwnd);
        CAMetalLayer *layer = (__bridge CAMetalLayer *)drawable->layer;
        if (!layer)
            return;
        if (layer.device != mtl_device) {
            layer.device = mtl_device;
            layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
            layer.framebufferOnly = YES;
            layer.opaque = YES;
        }
        // only when our size changes: an injected overlay or scaler may resize the drawable itself
        if (drawable->layer_width != drawable->width || drawable->layer_height != drawable->height) {
            layer.drawableSize = CGSizeMake(drawable->width, drawable->height);
            drawable->layer_width = drawable->width;
            drawable->layer_height = drawable->height;
        }
        layer.displaySyncEnabled = present_synced();
        id<CAMetalDrawable> metal_drawable = [layer nextDrawable];
        if (!metal_drawable)
            return;
        id<MTLCommandBuffer> command_buffer = [mtl_queue commandBuffer];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = metal_drawable.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> encoder = [command_buffer renderCommandEncoderWithDescriptor:pass];
        [encoder setRenderPipelineState:mtl_pipeline];
        [encoder setFragmentTexture:mtl_textures[drawable_index(drawable) * DRAWABLE_SURFACES + surface] atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        [command_buffer presentDrawable:metal_drawable];
        [command_buffer commit];
        mtl_pending[drawable_index(drawable)][surface] = command_buffer;
    }
}

// ---------------- the emulated default framebuffer ----------------
static Drawable *drawable_for(uint64_t hwnd) {
    pthread_mutex_lock(&gl_lock);
    Drawable *drawable = NULL;
    int free_slot = -1;
    for (int i = 0; i < MAX_DRAWABLES; i++) {
        if (drawables[i] && drawables[i]->hwnd == hwnd) {
            drawable = drawables[i];
            break;
        }
        if (!drawables[i] && free_slot < 0)
            free_slot = i;
    }
    if (!drawable && free_slot >= 0) {
        drawable = calloc(1, sizeof *drawable);
        drawable->hwnd = hwnd;
        drawables[free_slot] = drawable;
    }
    pthread_mutex_unlock(&gl_lock);
    return drawable;
}

// (re)create the drawable's buffers at the window's current size; the current context must be in the share group
static void drawable_alloc(Drawable *drawable, int w, int h) {
    mtl_init();
    int index = drawable_index(drawable);
    for (int i = 0; i < DRAWABLE_SURFACES; i++)
        if (mtl_pending[index][i]) {
            [mtl_pending[index][i] waitUntilCompleted];
            mtl_pending[index][i] = nil;
        }
    GLint old_tex;
    GLint old_renderbuffer;
    glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &old_tex);
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &old_renderbuffer);
    if (drawable->textures[0])
        glDeleteTextures(DRAWABLE_SURFACES, drawable->textures);
    if (drawable->depth)
        glDeleteRenderbuffers(1, &drawable->depth);
    for (int i = 0; i < DRAWABLE_SURFACES; i++)
        if (drawable->surfaces[i]) {
            CFRelease(drawable->surfaces[i]);
            drawable->surfaces[i] = NULL;
        }
    drawable->width = w;
    drawable->height = h;
    NSDictionary *surface_properties = @{
        (id)kIOSurfaceWidth : @(w),
        (id)kIOSurfaceHeight : @(h),
        (id)kIOSurfaceBytesPerElement : @4,
        (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA')
    };
    glGenTextures(DRAWABLE_SURFACES, drawable->textures);
    drawable->srgb = 1;
    for (int i = 0; i < DRAWABLE_SURFACES; i++) {
        drawable->surfaces[i] = IOSurfaceCreate((__bridge CFDictionaryRef)surface_properties);
        glBindTexture(GL_TEXTURE_RECTANGLE, drawable->textures[i]);
        // sRGB-capable like the WGL pixel format we report; plain RGBA8 if the driver refuses
        CGLError error = drawable->srgb
                             ? CGLTexImageIOSurface2D(CGLGetCurrentContext(), GL_TEXTURE_RECTANGLE, GL_SRGB8_ALPHA8, w,
                                                      h, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, drawable->surfaces[i], 0)
                             : kCGLBadValue;
        if (error) {
            if (drawable->srgb && i == 0)
                rt_log("[gl] sRGB IOSurface texture refused (%s), using RGBA8\n", CGLErrorString(error));
            drawable->srgb = 0;
            error = CGLTexImageIOSurface2D(CGLGetCurrentContext(), GL_TEXTURE_RECTANGLE, GL_RGBA8, w, h, GL_BGRA,
                                           GL_UNSIGNED_INT_8_8_8_8_REV, drawable->surfaces[i], 0);
            if (error)
                rt_log("[gl] CGLTexImageIOSurface2D failed: %s\n", CGLErrorString(error));
        }
        MTLTextureDescriptor *texture_descriptor =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:w
                                                              height:h
                                                           mipmapped:NO];
        texture_descriptor.usage = MTLTextureUsageShaderRead;
        texture_descriptor.storageMode = MTLStorageModeShared;
        mtl_textures[index * DRAWABLE_SURFACES + i] = [mtl_device newTextureWithDescriptor:texture_descriptor
                                                                                 iosurface:drawable->surfaces[i]
                                                                                     plane:0];
    }
    glGenRenderbuffers(1, &drawable->depth);
    glBindRenderbuffer(GL_RENDERBUFFER, drawable->depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
    glBindTexture(GL_TEXTURE_RECTANGLE, old_tex);
    glBindRenderbuffer(GL_RENDERBUFFER, old_renderbuffer);
    drawable->current_surface = 0;
    drawable->generation++;
    rt_log("[gl] window 0x%llx drawable %dx%d%s\n", (unsigned long long)drawable->hwnd, w, h,
           drawable->srgb ? " (sRGB)" : "");
}

static void drawable_check_size(Drawable *drawable) {
    int w = 0;
    int h = 0;
    if (!rt_window_client_size(drawable->hwnd, &w, &h) || w < 1 || h < 1) {
        w = drawable->width ? drawable->width : 640;
        h = drawable->height ? drawable->height : 480;
    }
    if (w != drawable->width || h != drawable->height || !drawable->textures[0])
        drawable_alloc(drawable, w, h);
}

// point the context's stand-in FBO at the drawable's current color surface
static void ctx_attach(GLCtx *context) {
    Drawable *drawable = context->drawable;
    if (!drawable || (context->drawable_generation == drawable->generation && context->fbo))
        return;
    GLint draw_framebuffer;
    GLint read_framebuffer;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_framebuffer);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_framebuffer);
    if (!context->fbo)
        glGenFramebuffers(1, &context->fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, context->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE,
                           drawable->textures[drawable->current_surface], 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, drawable->depth);
    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE)
        rt_log("[gl] default framebuffer incomplete: 0x%x\n", status);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_framebuffer);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read_framebuffer);
    context->drawable_generation = drawable->generation;
}

static GLuint real_fb(GLuint fb) {
    return fb == 0 && current_context && current_context->fbo ? current_context->fbo : fb;
}
static GLint guest_fb(GLint fb) {
    return current_context && current_context->fbo && (GLuint)fb == current_context->fbo ? 0 : fb;
}
static int fb0_bound(GLenum which) {
    if (!current_context || !current_context->fbo)
        return 0;
    GLint bound;
    glGetIntegerv(which, &bound);
    return (GLuint)bound == current_context->fbo;
}
static GLenum window_buffer(GLenum buffer) {   // GL_BACK & co. on the stand-in FBO
    switch (buffer) {
    case GL_BACK:
    case GL_BACK_LEFT:
    case GL_FRONT:
    case GL_FRONT_LEFT:
    case GL_FRONT_AND_BACK:
    case GL_LEFT:
        return GL_COLOR_ATTACHMENT0;
    }
    return buffer;
}

// ---------------- extension strings ----------------
// what the 4.1 core profile subsumes, listed for games that check strings rather than the version
static const char *const core_exts[] = {
    "GL_ARB_multitexture",
    "GL_ARB_texture_compression",
    "GL_ARB_texture_cube_map",
    "GL_ARB_texture_border_clamp",
    "GL_ARB_depth_texture",
    "GL_ARB_shadow",
    "GL_ARB_texture_mirrored_repeat",
    "GL_ARB_point_parameters",
    "GL_ARB_occlusion_query",
    "GL_ARB_vertex_buffer_object",
    "GL_ARB_pixel_buffer_object",
    "GL_ARB_texture_non_power_of_two",
    "GL_ARB_draw_buffers",
    "GL_ARB_texture_rectangle",
    "GL_ARB_texture_float",
    "GL_ARB_half_float_pixel",
    "GL_ARB_half_float_vertex",
    "GL_ARB_color_buffer_float",
    "GL_ARB_depth_buffer_float",
    "GL_ARB_framebuffer_object",
    "GL_ARB_framebuffer_sRGB",
    "GL_ARB_map_buffer_range",
    "GL_ARB_texture_rg",
    "GL_ARB_vertex_array_object",
    "GL_ARB_texture_compression_rgtc",
    "GL_ARB_instanced_arrays",
    "GL_ARB_draw_instanced",
    "GL_ARB_copy_buffer",
    "GL_ARB_uniform_buffer_object",
    "GL_ARB_texture_buffer_object",
    "GL_ARB_draw_elements_base_vertex",
    "GL_ARB_provoking_vertex",
    "GL_ARB_seamless_cube_map",
    "GL_ARB_sync",
    "GL_ARB_texture_multisample",
    "GL_ARB_depth_clamp",
    "GL_ARB_fragment_coord_conventions",
    "GL_ARB_vertex_array_bgra",
    "GL_ARB_blend_func_extended",
    "GL_ARB_explicit_attrib_location",
    "GL_ARB_occlusion_query2",
    "GL_ARB_sampler_objects",
    "GL_ARB_shader_bit_encoding",
    "GL_ARB_texture_rgb10_a2ui",
    "GL_ARB_texture_swizzle",
    "GL_ARB_timer_query",
    "GL_ARB_vertex_type_2_10_10_10_rev",
    "GL_ARB_draw_indirect",
    "GL_ARB_gpu_shader5",
    "GL_ARB_gpu_shader_fp64",
    "GL_ARB_sample_shading",
    "GL_ARB_shader_subroutine",
    "GL_ARB_tessellation_shader",
    "GL_ARB_texture_buffer_object_rgb32",
    "GL_ARB_texture_cube_map_array",
    "GL_ARB_texture_gather",
    "GL_ARB_texture_query_lod",
    "GL_ARB_transform_feedback2",
    "GL_ARB_transform_feedback3",
    "GL_ARB_ES2_compatibility",
    "GL_ARB_get_program_binary",
    "GL_ARB_separate_shader_objects",
    "GL_ARB_shader_precision",
    "GL_ARB_vertex_attrib_64bit",
    "GL_ARB_viewport_array",
    "GL_EXT_framebuffer_object",
    "GL_EXT_framebuffer_blit",
    "GL_EXT_framebuffer_multisample",
    "GL_EXT_packed_depth_stencil",
    "GL_EXT_texture_sRGB",
    "GL_EXT_texture_array",
    "GL_EXT_texture_integer",
    "GL_EXT_draw_buffers2",
    "GL_EXT_transform_feedback",
    "GL_EXT_blend_func_separate",
    "GL_EXT_blend_equation_separate",
    "GL_EXT_blend_minmax",
    "GL_EXT_blend_subtract",
    "GL_EXT_blend_color",
    "GL_EXT_stencil_wrap",
    "GL_EXT_texture3D",
    "GL_EXT_texture_lod_bias",
    "GL_EXT_bgra",
    "GL_EXT_packed_float",
    "GL_EXT_texture_shared_exponent",
    "GL_EXT_texture_snorm",
    "GL_EXT_gpu_shader4",
    "GL_EXT_draw_range_elements",
    "GL_EXT_texture_swizzle",
    "GL_EXT_timer_query",
    "GL_EXT_provoking_vertex",
    "GL_EXT_texture_edge_clamp",
    "GL_EXT_draw_instanced",
    "GL_EXT_copy_texture",
    "GL_EXT_subtexture",
    "GL_EXT_texture_object",
    "GL_EXT_vertex_array_bgra",
    "GL_EXT_texture_rectangle",
};
static char *ext_string;
static const char **ext_list;
static int extension_count;
static void exts_build(void) {
    if (ext_string)
        return;
    GLint host_count = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &host_count);
    // the game's own additions (rt_game.gl_extensions), e.g. GL_ARB_vertex_program: not core, but its vertex-attribute
    // half is (glVertexAttrib*ARB); its assembly-program half is stubbed and logs if used
    char *extra = strdup(rt_game.gl_extensions ? rt_game.gl_extensions : "");
    int extra_count = 0;
    for (char *token = strtok(extra, " "); token; token = strtok(NULL, " "))
        extra_count++;
    free(extra);
    int capacity = host_count + (int)(sizeof core_exts / sizeof *core_exts) + extra_count;
    const char **list = calloc(capacity, sizeof *list);
    int count = 0;
    for (GLint i = 0; i < host_count; i++)
        list[count++] = (const char *)glGetStringi(GL_EXTENSIONS, i);
    for (size_t j = 0; j < sizeof core_exts / sizeof *core_exts; j++) {
        int already_listed = 0;
        for (int i = 0; i < count; i++)
            if (!strcmp(list[i], core_exts[j]))
                already_listed = 1;
        if (!already_listed)
            list[count++] = core_exts[j];
    }
    if (rt_game.gl_extensions) {
        char *extra_copy = strdup(rt_game.gl_extensions);   // kept: the list points into it
        for (char *token = strtok(extra_copy, " "); token; token = strtok(NULL, " "))
            list[count++] = token;
    }
    size_t length = 1;
    for (int i = 0; i < count; i++)
        length += strlen(list[i]) + 1;
    char *joined = malloc(length);
    joined[0] = 0;
    for (int i = 0; i < count; i++) {
        strcat(joined, list[i]);
        strcat(joined, " ");
    }
    ext_list = list;
    extension_count = count;
    __atomic_store_n(&ext_string, joined, __ATOMIC_RELEASE);
    rt_log("[gl] %s / %s / %s, %d extensions (%d from the host)\n", glGetString(GL_VENDOR), glGetString(GL_RENDERER),
           glGetString(GL_VERSION), count, host_count);
}

// ---------------- hand-written GL entry points ----------------
void I_opengl32_dll_glGetString(CPU *c) {
    GL_PRE(glGetString);
    if ((GLenum)A0 == GL_EXTENSIONS) {
        exts_build();
        RET(G(ext_string));
        return;
    }
    RET(G(glGetString((GLenum)A0)));
}
void I_opengl32_dll_glGetStringi(CPU *c) {
    GL_PRE(glGetStringi);
    if ((GLenum)A0 == GL_EXTENSIONS) {
        exts_build();
        RET((uint32_t)A1 < (uint32_t)extension_count ? G(ext_list[(uint32_t)A1]) : 0);
        return;
    }
    RET(G(glGetStringi((GLenum)A0, (GLuint)A1)));
}
// state queries: hide the stand-in FBO and default VAO, report the full extension count
static int fix_int(GLenum pname, int64_t *value) {
    switch (pname) {
    case GL_DRAW_FRAMEBUFFER_BINDING:
    case GL_READ_FRAMEBUFFER_BINDING:
        *value = guest_fb((GLint)*value);
        return 1;
    case GL_VERTEX_ARRAY_BINDING:
        if (current_context && (GLuint)*value == current_context->vao)
            *value = 0;
        return 1;
    case GL_NUM_EXTENSIONS:
        exts_build();
        *value = extension_count;
        return 1;
    case GL_DRAW_BUFFER:
    case GL_DRAW_BUFFER0:
        if (*value == GL_COLOR_ATTACHMENT0 && fb0_bound(GL_DRAW_FRAMEBUFFER_BINDING))
            *value = GL_BACK;
        return 1;
    case GL_READ_BUFFER:
        if (*value == GL_COLOR_ATTACHMENT0 && fb0_bound(GL_READ_FRAMEBUFFER_BINDING))
            *value = GL_BACK;
        return 1;
    case GL_CONTEXT_PROFILE_MASK:
        if (current_context)
            *value = current_context->profile_mask;
        return 1;   // what the game asked for
    }
    return 0;
}
void I_opengl32_dll_glGetIntegerv(CPU *c) {
    GL_PRE(glGetIntegerv);
    GLenum pname = (GLenum)A0;
    GLint *out = PTR(A1);
    glGetIntegerv(pname, out);
    int64_t value = *out;
    if (fix_int(pname, &value))
        *out = (GLint)value;
    GL_POST(glGetIntegerv);
}
void I_opengl32_dll_glGetInteger64v(CPU *c) {
    GL_PRE(glGetInteger64v);
    GLenum pname = (GLenum)A0;
    GLint64 *out = PTR(A1);
    glGetInteger64v(pname, out);
    int64_t value = *out;
    if (fix_int(pname, &value))
        *out = value;
    GL_POST(glGetInteger64v);
}
void I_opengl32_dll_glGetBooleanv(CPU *c) {
    GL_PRE(glGetBooleanv);
    glGetBooleanv((GLenum)A0, PTR(A1));
    GL_POST(glGetBooleanv);
}
void I_opengl32_dll_glGetFloatv(CPU *c) {
    GL_PRE(glGetFloatv);
    glGetFloatv((GLenum)A0, PTR(A1));
    GL_POST(glGetFloatv);
}
void I_opengl32_dll_glGetDoublev(CPU *c) {
    GL_PRE(glGetDoublev);
    glGetDoublev((GLenum)A0, PTR(A1));
    GL_POST(glGetDoublev);
}

void I_opengl32_dll_glBindFramebuffer(CPU *c) {
    GL_PRE(glBindFramebuffer);
    GLuint fb = (GLuint)A1;
    if (fb == 0 && current_context)
        ctx_attach(current_context);
    glBindFramebuffer((GLenum)A0, real_fb(fb));
    GL_POST(glBindFramebuffer);
}
void I_opengl32_dll_glDrawBuffer(CPU *c) {
    GL_PRE(glDrawBuffer);
    GLenum buffer = (GLenum)A0;
    glDrawBuffer(fb0_bound(GL_DRAW_FRAMEBUFFER_BINDING) ? window_buffer(buffer) : buffer);
    GL_POST(glDrawBuffer);
}
void I_opengl32_dll_glReadBuffer(CPU *c) {
    GL_PRE(glReadBuffer);
    GLenum buffer = (GLenum)A0;
    glReadBuffer(fb0_bound(GL_READ_FRAMEBUFFER_BINDING) ? window_buffer(buffer) : buffer);
    GL_POST(glReadBuffer);
}
void I_opengl32_dll_glDrawBuffers(CPU *c) {
    GL_PRE(glDrawBuffers);
    GLsizei count = (GLsizei)A0;
    const GLenum *buffers = PTR(A1);
    if (count > 0 && count <= 16 && fb0_bound(GL_DRAW_FRAMEBUFFER_BINDING)) {
        GLenum mapped[16];
        for (GLsizei i = 0; i < count; i++)
            mapped[i] = window_buffer(buffers[i]);
        glDrawBuffers(count, mapped);
    } else
        glDrawBuffers(count, buffers);
    GL_POST(glDrawBuffers);
}
void I_opengl32_dll_glGetFramebufferAttachmentParameteriv(CPU *c) {
    GL_PRE(glGetFramebufferAttachmentParameteriv);
    GLenum target = (GLenum)A0;
    GLenum attachment = (GLenum)A1;
    GLenum which = target == GL_READ_FRAMEBUFFER ? GL_READ_FRAMEBUFFER_BINDING : GL_DRAW_FRAMEBUFFER_BINDING;
    if (fb0_bound(which)) {
        if (attachment == 0x1801)
            attachment = GL_DEPTH_ATTACHMENT;   // GL_DEPTH
        else if (attachment == 0x1802)
            attachment = GL_STENCIL_ATTACHMENT;   // GL_STENCIL
        else
            attachment = window_buffer(attachment);
    }
    glGetFramebufferAttachmentParameteriv(target, attachment, (GLenum)A2, PTR(A3));
    GL_POST(glGetFramebufferAttachmentParameteriv);
}

void I_opengl32_dll_glBindVertexArray(CPU *c) {
    GL_PRE(glBindVertexArray);
    GLuint array = (GLuint)A0;
    glBindVertexArray(array == 0 && current_context ? current_context->vao : array);
    GL_POST(glBindVertexArray);
}
void I_opengl32_dll_glDeleteVertexArrays(CPU *c) {
    GL_PRE(glDeleteVertexArrays);
    glDeleteVertexArrays((GLsizei)A0, PTR(A1));
    GLint bound = 0;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &bound);
    if (!bound && current_context)
        glBindVertexArray(current_context->vao);   // deleting the bound array reverts to 0: ours
    GL_POST(glDeleteVertexArrays);
}
void I_opengl32_dll_glPolygonMode(CPU *c) {
    GL_PRE(glPolygonMode);
    glPolygonMode(GL_FRONT_AND_BACK, (GLenum)A1);
    GL_POST(glPolygonMode);
}
void I_opengl32_dll_glLineWidth(CPU *c) {   // core: wide lines are an error
    GL_PRE(glLineWidth);
    glLineWidth(1.0f);
    GL_POST(glLineWidth);
}

// capabilities the core profile removed: accepted and ignored
static int legacy_cap(GLenum cap) {
    switch (cap) {
    case 0x0BC0: /* ALPHA_TEST */
    case 0x0DE0: /* TEXTURE_1D */
    case 0x0DE1: /* TEXTURE_2D */
    case 0x8513: /* TEXTURE_CUBE_MAP */
    case 0x0B50: /* LIGHTING */
    case 0x0B60: /* FOG */
    case 0x0BA1: /* NORMALIZE */
    case 0x0B57: /* COLOR_MATERIAL */
    case 0x0B42: /* POLYGON_STIPPLE */
    case 0x0B24: /* LINE_STIPPLE */
    case 0x8861: /* POINT_SPRITE */
    case 0x8890: /* DEPTH_BOUNDS_TEST_EXT */
    case 0x0C60:
    case 0x0C61:
    case 0x0C62:
    case 0x0C63: /* TEXTURE_GEN_* */
    case 0x8620: /* VERTEX_PROGRAM_ARB */
    case 0x8804: /* FRAGMENT_PROGRAM_ARB */
    case 0x803A: /* RESCALE_NORMAL */
        return 1;
    }
    return 0;
}
void I_opengl32_dll_glEnable(CPU *c) {
    GL_PRE(glEnable);
    GLenum cap = (GLenum)A0;
    if (cap == 0x0BC0 && current_context)
        current_context->alpha_test = 1;
    if (!legacy_cap(cap))
        glEnable(cap);
    GL_POST(glEnable);
}
void I_opengl32_dll_glDisable(CPU *c) {
    GL_PRE(glDisable);
    GLenum cap = (GLenum)A0;
    if (cap == 0x0BC0 && current_context)
        current_context->alpha_test = 0;
    if (!legacy_cap(cap))
        glDisable(cap);
    GL_POST(glDisable);
}
void I_opengl32_dll_glIsEnabled(CPU *c) {
    GL_PRE(glIsEnabled);
    GLenum cap = (GLenum)A0;
    if (cap == 0x0BC0) {
        RET(current_context && current_context->alpha_test);
        return;
    }
    RET(legacy_cap(cap) ? 0 : glIsEnabled(cap));
    GL_POST(glIsEnabled);
}

// shaders: optional dump, and the compile / link log when it fails (the GLSL dialect is the likeliest gap)
static int shader_seq;
void I_opengl32_dll_glShaderSource(CPU *c) {
    GL_PRE(glShaderSource);
    GLuint shader = (GLuint)A0;
    GLsizei count = (GLsizei)A1;
    const GLchar *const *strings = PTR(A2);
    const GLint *lengths = PTR(A3);
    const char *dir = getenv("RT_GL_SHADERS");
    if (dir) {
        char path[1024];
        snprintf(path, sizeof path, "%s/%05d_%u.glsl", dir, __atomic_add_fetch(&shader_seq, 1, __ATOMIC_RELAXED),
                 shader);
        FILE *file = fopen(path, "w");
        if (file) {
            for (GLsizei i = 0; i < count; i++)
                fwrite(strings[i], 1, lengths && lengths[i] >= 0 ? (size_t)lengths[i] : strlen(strings[i]), file);
            fclose(file);
        }
    }
    glShaderSource(shader, count, strings, lengths);
    GL_POST(glShaderSource);
}
void I_opengl32_dll_glCompileShader(CPU *c) {
    GL_PRE(glCompileShader);
    GLuint shader = (GLuint)A0;
    glCompileShader(shader);
    GLint compiled = 1;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (!compiled) {
        static int logged;
        if (logged++ < 20) {
            char log[2048] = "", source[600] = "";
            GLsizei length;
            glGetShaderInfoLog(shader, sizeof log, &length, log);
            glGetShaderSource(shader, sizeof source, &length, source);
            rt_log("[gl] shader %u failed to compile:\n%s\n--- source begins:\n%s\n---\n", shader, log, source);
        }
    }
    GL_POST(glCompileShader);
}
void I_opengl32_dll_glLinkProgram(CPU *c) {
    GL_PRE(glLinkProgram);
    GLuint program = (GLuint)A0;
    glLinkProgram(program);
    GLint linked = 1;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
        static int logged;
        if (logged++ < 20) {
            char log[2048] = "";
            GLsizei length;
            glGetProgramInfoLog(program, sizeof log, &length, log);
            rt_log("[gl] program %u failed to link:\n%s\n", program, log);
        }
    }
    GL_POST(glLinkProgram);
}
void I_opengl32_dll_glGetError(CPU *c) {
    GL_PRE(glGetError);
    RET(glGetError());
}
void I_opengl32_dll_glFlush(CPU *c) {
    GL_PRE(glFlush);
    glFlush();
}
void I_opengl32_dll_glFinish(CPU *c) {
    GL_PRE(glFinish);
    glFinish();
}

// ---- legacy texture formats: ALPHA / LUMINANCE / LUMINANCE_ALPHA / INTENSITY (removed from core) ----
// stored as R / RG textures with a swizzle that gives back the old channel meaning
enum { SW_NONE, SW_ALPHA, SW_LUM, SW_LUMA, SW_INT };
static GLint legacy_internal(GLint format, int *swizzle) {
    *swizzle = SW_NONE;
    switch (format) {
    case 0x1906:
    case 0x803C:
        *swizzle = SW_ALPHA;
        return GL_R8;   // ALPHA, ALPHA8
    case 0x803E:
        *swizzle = SW_ALPHA;
        return GL_R16;   // ALPHA16
    case 0x881C:
        *swizzle = SW_ALPHA;
        return GL_R16F;   // ALPHA16F
    case 0x8816:
        *swizzle = SW_ALPHA;
        return GL_R32F;   // ALPHA32F
    case 1:
    case 0x1909:
    case 0x8040:
        *swizzle = SW_LUM;
        return GL_R8;   // LUMINANCE, LUMINANCE8
    case 0x8042:
        *swizzle = SW_LUM;
        return GL_R16;   // LUMINANCE16
    case 0x881E:
        *swizzle = SW_LUM;
        return GL_R16F;   // LUMINANCE16F
    case 0x8818:
        *swizzle = SW_LUM;
        return GL_R32F;   // LUMINANCE32F
    case 2:
    case 0x190A:
    case 0x8045:
        *swizzle = SW_LUMA;
        return GL_RG8;   // LUMINANCE_ALPHA, LUMINANCE8_ALPHA8
    case 0x8048:
        *swizzle = SW_LUMA;
        return GL_RG16;   // LUMINANCE16_ALPHA16
    case 0x881F:
        *swizzle = SW_LUMA;
        return GL_RG16F;   // LUMINANCE_ALPHA16F
    case 0x8819:
        *swizzle = SW_LUMA;
        return GL_RG32F;   // LUMINANCE_ALPHA32F
    case 0x8049:
    case 0x804B:
        *swizzle = SW_INT;
        return GL_R8;   // INTENSITY, INTENSITY8
    case 0x804D:
        *swizzle = SW_INT;
        return GL_R16;   // INTENSITY16
    case 0x881D:
        *swizzle = SW_INT;
        return GL_R16F;   // INTENSITY16F
    case 0x8817:
        *swizzle = SW_INT;
        return GL_R32F;   // INTENSITY32F
    case 3:
        return GL_RGB8;
    case 4:
        return GL_RGBA8;
    }
    return format;
}
static GLenum legacy_format(GLenum format) {
    switch (format) {
    case 0x1906:
    case 0x1909:
        return GL_RED;   // ALPHA, LUMINANCE
    case 0x190A:
        return GL_RG;   // LUMINANCE_ALPHA
    }
    return format;
}
static GLenum param_target(GLenum target) {   // cube faces take their parameters on the cube map
    return target >= GL_TEXTURE_CUBE_MAP_POSITIVE_X && target <= GL_TEXTURE_CUBE_MAP_NEGATIVE_Z ? GL_TEXTURE_CUBE_MAP
                                                                                                : target;
}
static void set_swizzle(GLenum target, int swizzle) {
    static const GLint swizzles[5][4] = { { GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA },
                                          { GL_ZERO, GL_ZERO, GL_ZERO, GL_RED },
                                          { GL_RED, GL_RED, GL_RED, GL_ONE },
                                          { GL_RED, GL_RED, GL_RED, GL_GREEN },
                                          { GL_RED, GL_RED, GL_RED, GL_RED } };
    if (target == 0x8063 || target == 0x8064 || target == 0x8070 || target == 0x8C1B /* proxies */)
        return;
    glTexParameteriv(param_target(target), GL_TEXTURE_SWIZZLE_RGBA, swizzles[swizzle]);
}
// glTexImage*D: (target, level, internalformat, w[, h[, d]], border, format, type, pixels)
void I_opengl32_dll_glTexImage1D(CPU *c) {
    GL_PRE(glTexImage1D);
    int swizzle;
    GLint internal_format = legacy_internal((GLint)A2, &swizzle);
    glTexImage1D((GLenum)A0, (GLint)A1, internal_format, (GLsizei)A3, (GLint)AN(4), legacy_format((GLenum)AN(5)),
                 (GLenum)AN(6), PTR(AN(7)));
    if ((GLint)A1 == 0)
        set_swizzle((GLenum)A0, swizzle);
    GL_POST(glTexImage1D);
}
void I_opengl32_dll_glTexImage2D(CPU *c) {
    GL_PRE(glTexImage2D);
    int swizzle;
    GLint internal_format = legacy_internal((GLint)A2, &swizzle);
    glTexImage2D((GLenum)A0, (GLint)A1, internal_format, (GLsizei)A3, (GLsizei)AN(4), (GLint)AN(5),
                 legacy_format((GLenum)AN(6)), (GLenum)AN(7), PTR(AN(8)));
    if ((GLint)A1 == 0)
        set_swizzle((GLenum)A0, swizzle);
    GL_POST(glTexImage2D);
}
void I_opengl32_dll_glTexImage3D(CPU *c) {
    GL_PRE(glTexImage3D);
    int swizzle;
    GLint internal_format = legacy_internal((GLint)A2, &swizzle);
    glTexImage3D((GLenum)A0, (GLint)A1, internal_format, (GLsizei)A3, (GLsizei)AN(4), (GLsizei)AN(5), (GLint)AN(6),
                 legacy_format((GLenum)AN(7)), (GLenum)AN(8), PTR(AN(9)));
    if ((GLint)A1 == 0)
        set_swizzle((GLenum)A0, swizzle);
    GL_POST(glTexImage3D);
}
// glTexSubImage*D: (target, level, x[, y[, z]], w[, h[, d]], format, type, pixels)
void I_opengl32_dll_glTexSubImage1D(CPU *c) {
    GL_PRE(glTexSubImage1D);
    glTexSubImage1D((GLenum)A0, (GLint)A1, (GLint)A2, (GLsizei)A3, legacy_format((GLenum)AN(4)), (GLenum)AN(5),
                    PTR(AN(6)));
    GL_POST(glTexSubImage1D);
}
void I_opengl32_dll_glTexSubImage2D(CPU *c) {
    GL_PRE(glTexSubImage2D);
    glTexSubImage2D((GLenum)A0, (GLint)A1, (GLint)A2, (GLint)A3, (GLsizei)AN(4), (GLsizei)AN(5),
                    legacy_format((GLenum)AN(6)), (GLenum)AN(7), PTR(AN(8)));
    GL_POST(glTexSubImage2D);
}
void I_opengl32_dll_glTexSubImage3D(CPU *c) {
    GL_PRE(glTexSubImage3D);
    glTexSubImage3D((GLenum)A0, (GLint)A1, (GLint)A2, (GLint)A3, (GLint)AN(4), (GLsizei)AN(5), (GLsizei)AN(6),
                    (GLsizei)AN(7), legacy_format((GLenum)AN(8)), (GLenum)AN(9), PTR(AN(10)));
    GL_POST(glTexSubImage3D);
}
// glReadPixels(x, y, w, h, format, type, data) / glGetTexImage(target, level, format, type, pixels)
void I_opengl32_dll_glReadPixels(CPU *c) {
    GL_PRE(glReadPixels);
    glReadPixels((GLint)A0, (GLint)A1, (GLsizei)A2, (GLsizei)A3, legacy_format((GLenum)AN(4)), (GLenum)AN(5),
                 PTR(AN(6)));
    GL_POST(glReadPixels);
}
void I_opengl32_dll_glGetTexImage(CPU *c) {
    GL_PRE(glGetTexImage);
    glGetTexImage((GLenum)A0, (GLint)A1, legacy_format((GLenum)A2), (GLenum)A3, PTR(AN(4)));
    GL_POST(glGetTexImage);
}

// ---- query objects: one name space for all contexts ----
// Query objects are not shared between GL contexts, but Windows drivers share them across wglShareLists'd
// contexts and engines rely on it (id Tech 5 creates its occlusion queries on the main thread's context and
// issues them on the renderer's). The guest gets virtual names from one counter; each context makes its own real
// object for a name the first time it uses it. A name read on a context that never issued it reads as finished
// and visible (draw rather than cull).
static pthread_mutex_t query_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t next_query_name = 1;   // next virtual name
static uint8_t *query_live;
static uint32_t query_live_capacity;   // 1 = generated and not deleted
static GLuint real_query(GLuint name, int create) {
    if (!name || !current_context)
        return 0;
    if (name >= current_context->query_capacity) {
        if (!create)
            return 0;
        uint32_t capacity = current_context->query_capacity ? current_context->query_capacity : 1024;
        while (capacity <= name)
            capacity *= 2;
        current_context->query_map = realloc(current_context->query_map, capacity * sizeof *current_context->query_map);
        memset(current_context->query_map + current_context->query_capacity, 0,
               (capacity - current_context->query_capacity) * sizeof *current_context->query_map);
        current_context->query_capacity = capacity;
    }
    if (!current_context->query_map[name] && create)
        glGenQueries(1, &current_context->query_map[name]);
    return current_context->query_map[name];
}
static void query_trace(const char *function, GLenum target, GLuint id) {
    if (!gl_check)
        return;
    GLenum error = glGetError();
    if (error == GL_NO_ERROR)
        return;
    static int logged;
    if (logged >= 40)
        return;
    logged++;
    rt_log("[gl] %s(target 0x%x, query %u) -> 0x%x on ctx 0x%llx thread %u\n", function, target, id, error,
           (unsigned long long)(current_context ? current_context->handle : 0), rt_thread_id());
}
void I_opengl32_dll_glGenQueries(CPU *c) {
    GL_PRE(glGenQueries);
    GLsizei count = (GLsizei)A0;
    uint64_t out = A1;
    pthread_mutex_lock(&query_lock);
    for (GLsizei i = 0; i < count; i++) {
        uint32_t name = next_query_name++;
        if (name >= query_live_capacity) {
            uint32_t capacity = query_live_capacity ? query_live_capacity * 2 : 4096;
            while (capacity <= name)
                capacity *= 2;
            query_live = realloc(query_live, capacity);
            memset(query_live + query_live_capacity, 0, capacity - query_live_capacity);
            query_live_capacity = capacity;
        }
        query_live[name] = 1;
        wr32(out + 4ull * i, name);
    }
    pthread_mutex_unlock(&query_lock);
}
void I_opengl32_dll_glDeleteQueries(CPU *c) {
    GL_PRE(glDeleteQueries);
    GLsizei count = (GLsizei)A0;
    uint64_t ids = A1;
    for (GLsizei i = 0; i < count; i++) {
        GLuint name = rd32(ids + 4ull * i);
        GLuint real = real_query(name, 0);
        if (real) {   // other contexts' objects for this name are left (small leak)
            glDeleteQueries(1, &real);
            current_context->query_map[name] = 0;
        }
        pthread_mutex_lock(&query_lock);
        if (name < query_live_capacity)
            query_live[name] = 0;
        pthread_mutex_unlock(&query_lock);
    }
}
void I_opengl32_dll_glIsQuery(CPU *c) {
    GLuint name = (GLuint)A0;
    pthread_mutex_lock(&query_lock);
    RET(name && name < query_live_capacity && query_live[name]);
    pthread_mutex_unlock(&query_lock);
}
void I_opengl32_dll_glBeginQuery(CPU *c) {
    GL_PRE(glBeginQuery);
    GLuint name = (GLuint)A1;
    glBeginQuery((GLenum)A0, real_query(name, 1));
    query_trace("glBeginQuery", (GLenum)A0, name);
}
void I_opengl32_dll_glBeginQueryIndexed(CPU *c) {
    GL_PRE(glBeginQueryIndexed);
    GLuint name = (GLuint)A2;
    glBeginQueryIndexed((GLenum)A0, (GLuint)A1, real_query(name, 1));
    query_trace("glBeginQueryIndexed", (GLenum)A0, name);
}
void I_opengl32_dll_glEndQuery(CPU *c) {
    GL_PRE(glEndQuery);
    glEndQuery((GLenum)A0);
    query_trace("glEndQuery", (GLenum)A0, 0);
}
void I_opengl32_dll_glQueryCounter(CPU *c) {
    GL_PRE(glQueryCounter);
    GLuint name = (GLuint)A0;
    glQueryCounter(real_query(name, 1), (GLenum)A1);
    query_trace("glQueryCounter", (GLenum)A1, name);
}
// result of a name this context never issued: finished, and (for occlusion) visible
static int unissued_query_result(GLenum pname, uint64_t out, int wide) {
    uint64_t value = pname == GL_QUERY_RESULT_AVAILABLE ? 1 : pname == GL_QUERY_RESULT ? 1 : 0;
    if (wide)
        wr64(out, value);
    else
        wr32(out, (uint32_t)value);
    return 1;
}
#define Q_GET(fn, T, wide)                                                                                             \
    void I_opengl32_dll_##fn(CPU *c) {                                                                                 \
        GL_PRE(fn);                                                                                                    \
        GLuint name = (GLuint)A0;                                                                                      \
        GLuint real = real_query(name, 0);                                                                             \
        if (!real) {                                                                                                   \
            unissued_query_result((GLenum)A1, A2, wide);                                                               \
            return;                                                                                                    \
        }                                                                                                              \
        fn(real, (GLenum)A1, (T *)PTR(A2));                                                                            \
        query_trace(#fn, (GLenum)A1, name);                                                                            \
    }
Q_GET(glGetQueryObjectuiv, GLuint, 0)
Q_GET(glGetQueryObjectiv, GLint, 0)
Q_GET(glGetQueryObjectui64v, GLuint64, 1)
Q_GET(glGetQueryObjecti64v, GLint64, 1)
// conditional rendering on a name this context never issued: draw unconditionally
void I_opengl32_dll_glBeginConditionalRender(CPU *c) {
    GL_PRE(glBeginConditionalRender);
    GLuint real = real_query((GLuint)A0, 0);
    current_context->cond_render = real != 0;
    if (real)
        glBeginConditionalRender(real, (GLenum)A1);
    GL_POST(glBeginConditionalRender);
}
void I_opengl32_dll_glEndConditionalRender(CPU *c) {
    GL_PRE(glEndConditionalRender);
    if (current_context->cond_render)
        glEndConditionalRender();
    current_context->cond_render = 0;
    GL_POST(glEndConditionalRender);
}

// fixed-function calls the core profile does not have
void I_opengl32_dll_glShadeModel(CPU *c) {
}
void I_opengl32_dll_glAlphaFunc(CPU *c) {
}
void I_opengl32_dll_glColor4f(CPU *c) {
}
void I_opengl32_dll_glMatrixMode(CPU *c) {
}
void I_opengl32_dll_glLoadIdentity(CPU *c) {
}
void I_opengl32_dll_glTexEnvi(CPU *c) {
}

// ARB_vertex_program's assembly programs: no core equivalent. Logged so a real use shows up.
static void arbprog_used(const char *function) {
    static int logged;
    if (logged < 10) {
        logged++;
        rt_log("[gl] %s (ARB assembly program) called: not supported\n", function);
    }
}
void I_opengl32_dll_glGenProgramsARB(CPU *c) {
    static uint32_t next_id = 1;
    arbprog_used("glGenProgramsARB");
    for (int i = 0; i < (int)A0; i++)
        wr32(A1 + 4 * i, next_id++);
}
void I_opengl32_dll_glDeleteProgramsARB(CPU *c) {
}
void I_opengl32_dll_glBindProgramARB(CPU *c) {
    if (A1)
        arbprog_used("glBindProgramARB");
}
void I_opengl32_dll_glProgramStringARB(CPU *c) {
    arbprog_used("glProgramStringARB");
}
void I_opengl32_dll_glIsProgramARB(CPU *c) {
    RET(0);
}
void I_opengl32_dll_glProgramParameterARB(CPU *c) {   // glProgram{Env,Local}Parameter4{f,d}[v]ARB
}
void I_opengl32_dll_glGetProgramARB(CPU *c) {   // glGetProgram{iv,String,EnvParameter*,LocalParameter*}ARB
}

#include "gl_thunks.h"

static const struct {
    const char *name;
    gfn fn;
} gl_legacy[] = {
    { "glShadeModel", I_opengl32_dll_glShadeModel },
    { "glAlphaFunc", I_opengl32_dll_glAlphaFunc },
    { "glColor4f", I_opengl32_dll_glColor4f },
    { "glMatrixMode", I_opengl32_dll_glMatrixMode },
    { "glLoadIdentity", I_opengl32_dll_glLoadIdentity },
    { "glTexEnvi", I_opengl32_dll_glTexEnvi },
    { "glGenProgramsARB", I_opengl32_dll_glGenProgramsARB },
    { "glDeleteProgramsARB", I_opengl32_dll_glDeleteProgramsARB },
    { "glBindProgramARB", I_opengl32_dll_glBindProgramARB },
    { "glProgramStringARB", I_opengl32_dll_glProgramStringARB },
    { "glIsProgramARB", I_opengl32_dll_glIsProgramARB },
    { "glProgramEnvParameter4dARB", I_opengl32_dll_glProgramParameterARB },
    { "glProgramEnvParameter4dvARB", I_opengl32_dll_glProgramParameterARB },
    { "glProgramEnvParameter4fARB", I_opengl32_dll_glProgramParameterARB },
    { "glProgramEnvParameter4fvARB", I_opengl32_dll_glProgramParameterARB },
    { "glProgramLocalParameter4dARB", I_opengl32_dll_glProgramParameterARB },
    { "glProgramLocalParameter4dvARB", I_opengl32_dll_glProgramParameterARB },
    { "glProgramLocalParameter4fARB", I_opengl32_dll_glProgramParameterARB },
    { "glProgramLocalParameter4fvARB", I_opengl32_dll_glProgramParameterARB },
    { "glGetProgramivARB", I_opengl32_dll_glGetProgramARB },
    { "glGetProgramStringARB", I_opengl32_dll_glGetProgramARB },
    { "glGetProgramEnvParameterdvARB", I_opengl32_dll_glGetProgramARB },
    { "glGetProgramEnvParameterfvARB", I_opengl32_dll_glGetProgramARB },
    { "glGetProgramLocalParameterdvARB", I_opengl32_dll_glGetProgramARB },
    { "glGetProgramLocalParameterfvARB", I_opengl32_dll_glGetProgramARB },
};

// ---------------- WGL ----------------
static void make_current(uint64_t dc, GLCtx *context) {
    if (!context) {
        CGLSetCurrentContext(NULL);
        current_context = NULL;
        current_dc = 0;
        return;
    }
    CGLSetCurrentContext(context->cgl);
    current_context = context;
    current_dc = dc;
    uint64_t hwnd = rt_dc_window(dc);
    int first = !context->vao;
    if (first) {
        glGenVertexArrays(1, &context->vao);
        glBindVertexArray(context->vao);
    }
    if (hwnd) {
        Drawable *drawable = drawable_for(hwnd);
        if (drawable) {
            drawable_check_size(drawable);
            if (context->drawable != drawable) {
                context->drawable = drawable;
                context->drawable_generation = 0;
            }
            ctx_attach(context);
        }
    }
    if (first && context->fbo)
        glBindFramebuffer(GL_FRAMEBUFFER, context->fbo);   // a new context starts on framebuffer 0
}

void I_opengl32_dll_wglCreateContext(CPU *c) {
    uint64_t handle = ctx_create(2);   // a legacy context is a compatibility one
    if (gl_check > 0)
        rt_log("[gl] wglCreateContext(dc 0x%llx) -> 0x%llx on thread %u\n", (unsigned long long)A0,
               (unsigned long long)handle, rt_thread_id());
    RET(handle);
}
void I_opengl32_dll_wglDeleteContext(CPU *c) {
    GLCtx *context = ctx_get(A0);
    if (!context) {
        RET(0);
        return;
    }
    if (current_context == context)
        make_current(0, NULL);
    pthread_mutex_lock(&gl_lock);
    contexts[A0 - CTX_BASE - 1] = NULL;
    pthread_mutex_unlock(&gl_lock);
    CGLReleaseContext(context->cgl);   // the share root keeps its own reference
    free(context);
    RET(1);
}
void I_opengl32_dll_wglMakeCurrent(CPU *c) {
    if (gl_check > 0)
        rt_log("[gl] wglMakeCurrent(dc 0x%llx, ctx 0x%llx) on thread %u\n", (unsigned long long)A0,
               (unsigned long long)A1, rt_thread_id());
    if (!A1) {
        make_current(0, NULL);
        RET(1);
        return;
    }
    GLCtx *context = ctx_get(A1);
    if (!context) {   // ERROR_INVALID_PIXEL_FORMAT
        set_last_error(2000);
        RET(0);
        return;
    }
    make_current(A0, context);
    RET(1);
}
void I_opengl32_dll_wglGetCurrentContext(CPU *c) {
    RET(current_context ? current_context->handle : 0);
}
void I_opengl32_dll_wglGetCurrentDC(CPU *c) {
    RET(current_context ? current_dc : 0);
}
void I_opengl32_dll_wglShareLists(CPU *c) {   // every context is in one share group already
    RET(1);
}

// RT_GL_SCREENSHOT=n: frame n of the window to RT_GL_SCREENSHOT_FILE (default /tmp/gl_frame.ppm), as GL drew it
static void screenshot(Drawable *drawable, int surface) {
    const char *path = getenv("RT_GL_SCREENSHOT_FILE");
    if (!path)
        path = "/tmp/gl_frame.ppm";
    FILE *file = fopen(path, "wb");
    if (!file)
        return;
    IOSurfaceLock(drawable->surfaces[surface], kIOSurfaceLockReadOnly, NULL);
    const uint8_t *base = IOSurfaceGetBaseAddress(drawable->surfaces[surface]);
    size_t stride = IOSurfaceGetBytesPerRow(drawable->surfaces[surface]);
    fprintf(file, "P6\n%d %d\n255\n", drawable->width, drawable->height);
    uint8_t *row = malloc((size_t)drawable->width * 3);
    for (int y = drawable->height - 1; y >= 0; y--) {   // GL rows are bottom-up
        const uint8_t *pixels = base + (size_t)y * stride;
        for (int x = 0; x < drawable->width; x++) {
            row[3 * x] = pixels[4 * x + 2];
            row[3 * x + 1] = pixels[4 * x + 1];
            row[3 * x + 2] = pixels[4 * x];
        }
        fwrite(row, 3, (size_t)drawable->width, file);
    }
    free(row);
    IOSurfaceUnlock(drawable->surfaces[surface], kIOSurfaceLockReadOnly, NULL);
    fclose(file);
    rt_log("[gl] frame saved to %s (%dx%d)\n", path, drawable->width, drawable->height);
}
static void frame_stats(Drawable *drawable, int surface) {
    static uint64_t frames;
    static uint64_t window_start;
    static uint64_t worst;
    static uint64_t last;
    static int shot_frame = -2;
    static int log_fps = -1;
    if (shot_frame == -2) {
        const char *setting = getenv("RT_GL_SCREENSHOT");
        shot_frame = setting ? atoi(setting) : -1;
        // RT_FPS=1: log the frame rate
        log_fps = getenv("RT_FPS") != NULL;
    }
    frames++;
    if ((int64_t)frames == shot_frame)
        screenshot(drawable, surface);
    if (!log_fps)
        return;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    if (!window_start) {
        window_start = last = now;
        return;
    }
    if (now - last > worst)
        worst = now - last;
    last = now;
    if (now - window_start >= 5000000000ull) {
        static uint64_t window_start_frames;
        uint64_t window_frames = frames - window_start_frames;
        window_start_frames = frames;
        rt_log("[gl] %.1f fps, worst frame %.1f ms (%dx%d)\n", window_frames * 1e9 / (double)(now - window_start),
               worst / 1e6, drawable->width, drawable->height);
        window_start = now;
        worst = 0;
    }
}

static void swap(void) {
    GLCtx *context = current_context;
    if (!context || !context->drawable)
        return;
    Drawable *drawable = context->drawable;
    GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
    glDeleteSync(fence);
    frame_stats(drawable, drawable->current_surface);
    present(drawable, drawable->current_surface);
    int index = drawable_index(drawable);
    drawable->current_surface = (drawable->current_surface + 1) % DRAWABLE_SURFACES;
    drawable->generation++;
    drawable_check_size(drawable);
    if (mtl_pending[index][drawable->current_surface]) {
        [mtl_pending[index][drawable->current_surface] waitUntilCompleted];
        mtl_pending[index][drawable->current_surface] = nil;
    }
    ctx_attach(context);
}
void I_gdi32_dll_SwapBuffers(CPU *c) {
    swap();
    RET(1);
}
void I_opengl32_dll_wglSwapBuffers(CPU *c) {
    swap();
    RET(1);
}
void I_opengl32_dll_wglSwapLayerBuffers(CPU *c) {
    swap();
    RET(1);
}

// one pixel format: 32-bit RGBA, 24-bit depth, 8-bit stencil, double-buffered, sRGB-capable
void I_gdi32_dll_ChoosePixelFormat(CPU *c) {
    RET(1);
}
void I_gdi32_dll_SetPixelFormat(CPU *c) {
    RET(1);
}
void I_gdi32_dll_GetPixelFormat(CPU *c) {
    RET(1);
}
// PIXELFORMATDESCRIPTOR (40 bytes)
#define PFD_SIZE_FIELD 0
#define PFD_VERSION 2
#define PFD_FLAGS 4
#define PFD_PIXEL_TYPE 8
#define PFD_COLOR_BITS 9
#define PFD_RED_BITS 10
#define PFD_RED_SHIFT 11
#define PFD_GREEN_BITS 12
#define PFD_GREEN_SHIFT 13
#define PFD_BLUE_BITS 14
#define PFD_BLUE_SHIFT 15
#define PFD_ALPHA_BITS 16
#define PFD_ALPHA_SHIFT 17
#define PFD_DEPTH_BITS 23
#define PFD_STENCIL_BITS 24
#define PFD_STRUCT_SIZE 40
#define PFD_DOUBLEBUFFER 0x1
#define PFD_DRAW_TO_WINDOW 0x4
#define PFD_SUPPORT_OPENGL 0x20
#define PFD_TYPE_RGBA 0
void I_gdi32_dll_DescribePixelFormat(CPU *c) {
    uint64_t descriptor = A3;   // DescribePixelFormat(hdc, format, size, pfd)
    if (descriptor && (uint32_t)A2 >= PFD_STRUCT_SIZE) {
        uint8_t *bytes = PTR(descriptor);
        memset(bytes, 0, PFD_STRUCT_SIZE);
        wr16(descriptor + PFD_SIZE_FIELD, PFD_STRUCT_SIZE);
        wr16(descriptor + PFD_VERSION, 1);
        wr32(descriptor + PFD_FLAGS, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER);
        bytes[PFD_PIXEL_TYPE] = PFD_TYPE_RGBA;
        bytes[PFD_COLOR_BITS] = 32;
        bytes[PFD_RED_BITS] = 8;
        bytes[PFD_RED_SHIFT] = 16;
        bytes[PFD_GREEN_BITS] = 8;
        bytes[PFD_GREEN_SHIFT] = 8;
        bytes[PFD_BLUE_BITS] = 8;
        bytes[PFD_BLUE_SHIFT] = 0;
        bytes[PFD_ALPHA_BITS] = 8;
        bytes[PFD_ALPHA_SHIFT] = 24;
        bytes[PFD_DEPTH_BITS] = 24;
        bytes[PFD_STENCIL_BITS] = 8;
    }
    RET(1);
}
void I_opengl32_dll_wglChoosePixelFormat(CPU *c) {
    RET(1);
}
void I_opengl32_dll_wglSetPixelFormat(CPU *c) {
    RET(1);
}
void I_opengl32_dll_wglDescribePixelFormat(CPU *c) {
    I_gdi32_dll_DescribePixelFormat(c);
}

static const char wgl_exts[] =
    "WGL_ARB_extensions_string WGL_EXT_extensions_string WGL_ARB_pixel_format WGL_ARB_create_context "
    "WGL_ARB_create_context_profile WGL_EXT_swap_control WGL_EXT_swap_control_tear WGL_ARB_framebuffer_sRGB "
    "WGL_EXT_framebuffer_sRGB";
static void wglGetExtensionsStringARB(CPU *c) {
    RET(G(wgl_exts));
}
static void wglGetExtensionsStringEXT(CPU *c) {
    RET(G(wgl_exts));
}
static int pf_attrib(int attribute) {
    switch (attribute) {
    case 0x2000:
        return 1;   // NUMBER_PIXEL_FORMATS
    case 0x2001:
    case 0x2010:
    case 0x2011:
        return 1;   // DRAW_TO_WINDOW, SUPPORT_OPENGL, DOUBLE_BUFFER
    case 0x2003:
        return 0x2027;   // ACCELERATION: FULL
    case 0x2007:
        return 0x2028;   // SWAP_METHOD: EXCHANGE
    case 0x2013:
        return 0x202B;   // PIXEL_TYPE: RGBA
    case 0x2014:
        return 32;   // COLOR_BITS
    case 0x2015:
    case 0x2017:
    case 0x2019:
    case 0x201B:
        return 8;   // RED/GREEN/BLUE/ALPHA_BITS
    case 0x2016:
        return 16;
    case 0x2018:
        return 8;
    case 0x201A:
        return 0;
    case 0x201C:
        return 24;   // shifts
    case 0x2022:
        return 24;
    case 0x2023:
        return 8;   // DEPTH_BITS, STENCIL_BITS
    case 0x20A9:
        return 1;   // FRAMEBUFFER_SRGB_CAPABLE
    }
    return 0;
}
// wglChoosePixelFormatARB(hdc, iattribs, fattribs, max, formats, nformats)
static void wglChoosePixelFormatARB(CPU *c) {
    uint64_t formats = AN(4);
    uint64_t count_out = AN(5);
    if ((uint32_t)A3 && formats)
        wr32(formats, 1);
    if (count_out)
        wr32(count_out, 1);
    RET(1);
}
// wglGetPixelFormatAttribivARB(hdc, format, layer, n, attribs, values)
static void wglGetPixelFormatAttribivARB(CPU *c) {
    uint32_t count = (uint32_t)A3;
    uint64_t attributes = AN(4);
    uint64_t out = AN(5);
    for (uint32_t i = 0; i < count; i++)
        wr32(out + 4 * i, (uint32_t)pf_attrib((int)rd32(attributes + 4 * i)));
    RET(1);
}
static void wglGetPixelFormatAttribfvARB(CPU *c) {
    uint32_t count = (uint32_t)A3;
    uint64_t attributes = AN(4);
    uint64_t out = AN(5);
    for (uint32_t i = 0; i < count; i++) {
        float value = (float)pf_attrib((int)rd32(attributes + 4 * i));
        wr32(out + 4 * i, *(uint32_t *)&value);
    }
    RET(1);
}
// wglCreateContextAttribsARB(hdc, share, attribs): any version / profile request gets the 4.1 core context
#define WGL_CONTEXT_MAJOR_VERSION_ARB 0x2091
#define WGL_CONTEXT_MINOR_VERSION_ARB 0x2092
#define WGL_CONTEXT_FLAGS_ARB 0x2094
#define WGL_CONTEXT_PROFILE_MASK_ARB 0x9126
#define ATTRIB_KEY 0   // the attribute list is { key, value } pairs ending in a 0 key
#define ATTRIB_VALUE 4
#define ATTRIB_PAIR_SIZE 8
static void wglCreateContextAttribsARB(CPU *c) {
    uint64_t attribute = A2;
    int major = 0;
    int minor = 0;
    int profile = 0;
    int flags = 0;
    for (; attribute && rd32(attribute + ATTRIB_KEY); attribute += ATTRIB_PAIR_SIZE) {
        uint32_t key = rd32(attribute + ATTRIB_KEY);
        uint32_t value = rd32(attribute + ATTRIB_VALUE);
        if (key == WGL_CONTEXT_MAJOR_VERSION_ARB)
            major = value;
        else if (key == WGL_CONTEXT_MINOR_VERSION_ARB)
            minor = value;
        else if (key == WGL_CONTEXT_FLAGS_ARB)
            flags = value;
        else if (key == WGL_CONTEXT_PROFILE_MASK_ARB)
            profile = value;
    }
    // no profile attribute: core for 3.2+ requests, else (legacy) compatibility, as WGL_ARB_create_context_profile says
    uint64_t handle = ctx_create(profile ? profile : (major > 3 || (major == 3 && minor >= 2) ? 1 : 2));
    rt_log("[gl] wglCreateContextAttribsARB(%d.%d, profile %d, flags 0x%x) -> 0x%llx (4.1 core)\n", major, minor,
           profile, flags, (unsigned long long)handle);
    RET(handle);
}
static void wglSwapIntervalEXT(CPU *c) {
    int interval = (int)A0;
    if (interval != swap_interval)
        rt_log("[gl] swap interval %d (%s)\n", interval,
               interval > 0   ? "vsync"
               : interval < 0 ? "adaptive vsync"
                              : "off");
    swap_interval = interval;
    RET(1);
}
static void wglGetSwapIntervalEXT(CPU *c) {
    RET(swap_interval);
}

static const struct {
    const char *name;
    gfn fn;
} wgl_procs[] = {
    { "wglGetExtensionsStringARB", wglGetExtensionsStringARB },
    { "wglGetExtensionsStringEXT", wglGetExtensionsStringEXT },
    { "wglChoosePixelFormatARB", wglChoosePixelFormatARB },
    { "wglGetPixelFormatAttribivARB", wglGetPixelFormatAttribivARB },
    { "wglGetPixelFormatAttribfvARB", wglGetPixelFormatAttribfvARB },
    { "wglCreateContextAttribsARB", wglCreateContextAttribsARB },
    { "wglSwapIntervalEXT", wglSwapIntervalEXT },
    { "wglGetSwapIntervalEXT", wglGetSwapIntervalEXT },
};
// extension names whose core function is not simply the name without the suffix
static const struct {
    const char *ext;
    const char *core;
} aliases[] = {
    { "glColorMaskIndexedEXT", "glColorMaski" },
    { "glEnableIndexedEXT", "glEnablei" },
    { "glDisableIndexedEXT", "glDisablei" },
    { "glIsEnabledIndexedEXT", "glIsEnabledi" },
    { "glGetIntegerIndexedvEXT", "glGetIntegeri_v" },
    { "glGetBooleanIndexedvEXT", "glGetBooleani_v" },
    { "glVertexAttribDivisorARB", "glVertexAttribDivisor" },
};

static gfn find_proc(const char *name) {
    for (size_t i = 0; i < sizeof gl_procs / sizeof *gl_procs; i++)
        if (!strcmp(gl_procs[i].name, name))
            return gl_procs[i].fn;
    for (size_t i = 0; i < sizeof gl_legacy / sizeof *gl_legacy; i++)
        if (!strcmp(gl_legacy[i].name, name))
            return gl_legacy[i].fn;
    for (size_t i = 0; i < sizeof wgl_procs / sizeof *wgl_procs; i++)
        if (!strcmp(wgl_procs[i].name, name))
            return wgl_procs[i].fn;
    return NULL;
}
void I_opengl32_dll_wglGetProcAddress(CPU *c) {
    const char *name = PTR(A0);
    if (!name) {
        RET(0);
        return;
    }
    gfn function = find_proc(name);
    if (!function)
        for (size_t i = 0; i < sizeof aliases / sizeof *aliases; i++)
            if (!strcmp(aliases[i].ext, name))
                function = find_proc(aliases[i].core);
    size_t length = strlen(name);
    if (!function && length > 3 && length < 128 &&
        (!strcmp(name + length - 3, "ARB") || !strcmp(name + length - 3, "EXT"))) {
        char core[128];
        memcpy(core, name, length - 3);
        core[length - 3] = 0;
        function = find_proc(core);
    }
    if (!function && gl_check > 0)
        rt_log("[gl] wglGetProcAddress(%s): not available\n", name);
    RET(function ? rt_host_fn(function, strdup(name)) : 0);
}
