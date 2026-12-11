#include <mach/mach.h>
#include <mach/mach_time.h>
#include <time.h>
#include <math.h>
// mac32: the native macOS host for a recompiled 32-bit Mac game. Replaces the original app's Cocoa glue (window,
// OpenGL view, event loop) and drives the engine through the game32_* hooks (game32.h).
//   App bundle: finds the user's copy of the original game (remembered choice, Steam, else asks), logs to
//               ~/Library/Logs/<log_name>.log.
//   Development: <binary> ORIG_BINARY RESOURCES_DIR
// Testing: RT32_SHOT=frame[,frame...] writes shot_<frame>.png (to RT32_SHOT_DIR); RT32_EXIT_AFTER=n quits after n
// frames; RT32_INPUT="frame:move:x,y;frame:click;frame:down;frame:up;frame:key:c" scripts input (the real mouse and
// keyboard are then ignored).
#define GL_SILENCE_DEPRECATION
#import <Cocoa/Cocoa.h>
#include <os/lock.h>
#include <CommonCrypto/CommonDigest.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <MetalFX/MetalFX.h>
#import <IOSurface/IOSurface.h>
#import <OpenGL/CGLIOSurface.h>
#import <OpenGL/gl.h>
#include <pthread.h>
#import <OpenGL/glext.h>
#define GL_DO_NOT_WARN_IF_MULTI_GL_VERSION_HEADERS_INCLUDED
#import <OpenGL/gl3.h>
#include "rt.h"
#include "tables.h"
#include "host/dialog.h"
#include "host/mouse.h"
#include "game32.h"

void steam_set_app_id(uint32_t id);
// gl.c: engine viewport -> drawable mapping
extern float gl_win_scale;
extern float gl_win_off_x;
extern float gl_win_off_y;

static CPU *game_cpu;
static char resources_dir[2048];
const char *host_resources_dir(void) {
    return resources_dir;
}
// GL profile the game expects (e.g. 0x3200 = 3.2 Core). A game32.c that needs a core context defines this symbol.
__attribute__((weak)) int game32_gl_profile = 0;
// The one real GL context. The game may render on its own thread: CGLSetCurrentContext / makeCurrentContext from the
// guest bind this context on the calling thread (see cf.c / objc.c), and presenting flushes it directly.
static CGLContextObj host_ctx;
void *host_cgl_context(void) {
    return host_ctx;
}
// Set once the guest binds the context on its own (render) thread: from then on the main thread must not use it.
static volatile int host_gl_offthread;
// Asked by gl.c: only once the game has moved rendering to its own thread do GL calls need the context lock.
int host_gl_is_offthread(void) {
    return host_gl_offthread;
}
void host_note_gl_bind(void) {
    if (!pthread_main_np() && !host_gl_offthread) {
        host_gl_offthread = 1;
        fprintf(stderr, "[host] the game renders on its own thread; main thread stops using GL\n");
    }
}
// window surface size in pixels (set by the main thread)
static volatile int host_back_w;
static volatile int host_back_h;
static void write_png(unsigned char *pixels, int width, int height, NSString *name) {
    @autoreleasepool {
        NSBitmapImageRep *bitmap = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL
                                                                           pixelsWide:width
                                                                           pixelsHigh:height
                                                                        bitsPerSample:8
                                                                      samplesPerPixel:4
                                                                             hasAlpha:YES
                                                                             isPlanar:NO
                                                                       colorSpaceName:NSDeviceRGBColorSpace
                                                                          bytesPerRow:width * 4
                                                                         bitsPerPixel:32];
        for (int y = 0; y < height; y++) {
            unsigned char *to_row = bitmap.bitmapData + (size_t)y * width * 4,
                          *from_row = pixels + (size_t)(height - 1 - y) * width * 4;
            memcpy(to_row, from_row, (size_t)width * 4);
            for (int x = 0; x < width; x++)
                to_row[4 * x + 3] = 255;
        }
        NSString *folder = getenv("RT32_SHOT_DIR") ? @(getenv("RT32_SHOT_DIR")) : @".";
        NSString *path = [folder stringByAppendingPathComponent:name];
        [[bitmap representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:path atomically:YES];
        fprintf(stderr, "[host] wrote %s (%dx%d)\n", path.UTF8String, width, height);
    }
}
// size of an FBO's color attachment 0 (texture or renderbuffer); 0 if none
static void fbo_color_size(GLuint framebuffer, int *width, int *height) {
    *width = *height = 0;
    GLint type = 0;
    GLint object = 0;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
    glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                          GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type);
    glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                          GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &object);
    if (type == GL_TEXTURE) {
        GLint previous = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
        glBindTexture(GL_TEXTURE_2D, (GLuint)object);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, width);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, height);
        glBindTexture(GL_TEXTURE_2D, (GLuint)previous);
    } else if (type == GL_RENDERBUFFER) {
        GLint previous = 0;
        glGetIntegerv(GL_RENDERBUFFER_BINDING, &previous);
        glBindRenderbuffer(GL_RENDERBUFFER, (GLuint)object);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, width);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, height);
        glBindRenderbuffer(GL_RENDERBUFFER, (GLuint)previous);
    }
    fprintf(stderr, "[host] fbo %u color0: type 0x%x obj %d size %dx%d\n", framebuffer, type, object, *width, *height);
}
// RT32_SHOT_PRESENT="60,300": save the frame being presented (read on the presenting thread, which owns the context)
// RT32_SHOT_FBOS="1,4,5": also save color attachment 0 of these guest FBOs at the same frames
static void present_shot(int frame) {
    const char *shots = getenv("RT32_SHOT_PRESENT");
    if (!shots)
        return;
    char key[32];
    char list[512];
    snprintf(key, sizeof key, ",%d,", frame);
    snprintf(list, sizeof list, ",%s,", shots);
    if (!strstr(list, key))
        return;
    int width = host_back_w;
    int height = host_back_h;
    if (width <= 0 || height <= 0)
        return;
    GLint read_framebuffer = 0;
    GLint read_buffer = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_framebuffer);
    glGetIntegerv(GL_READ_BUFFER, &read_buffer);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glReadBuffer(GL_BACK);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    unsigned char *pixels = malloc((size_t)width * height * 4);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    write_png(pixels, width, height, [NSString stringWithFormat:@"present_%d.png", frame]);
    free(pixels);
    const char *fbo_list = getenv("RT32_SHOT_FBOS");
    for (const char *cursor = fbo_list; cursor && *cursor;) {
        GLuint framebuffer = (GLuint)strtoul(cursor, (char **)&cursor, 0);
        if (*cursor == ',')
            cursor++;
        int fbo_width;
        int fbo_height;
        fbo_color_size(framebuffer, &fbo_width, &fbo_height);
        if (fbo_width > 0 && fbo_height > 0 && fbo_width <= 8192 && fbo_height <= 8192) {
            glReadBuffer(GL_COLOR_ATTACHMENT0);
            unsigned char *fbo_pixels = calloc((size_t)fbo_width * fbo_height, 4);
            glReadPixels(0, 0, fbo_width, fbo_height, GL_RGBA, GL_UNSIGNED_BYTE, fbo_pixels);
            GLenum error = glGetError();
            if (error)
                fprintf(stderr, "[host] fbo %u readpixels error 0x%x\n", framebuffer, error);
            write_png(fbo_pixels, fbo_width, fbo_height,
                      [NSString stringWithFormat:@"present_%d_fbo%u.png", frame, framebuffer]);
            free(fbo_pixels);
        }
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)read_framebuffer);
    glReadBuffer((GLenum)read_buffer);
}
// ---- MetalFX spatial upscaling of the final image, presented through Metal ----
// When the engine resolution is smaller than the window surface, the engine's final blit to the window is taken over:
// backbuffer -> IOSurface A[i] (GL blit, flipped for Metal) -> MTLFXSpatialScaler -> texture B -> CAMetalLayer
// drawable. The picture is presented by a Metal layer view laid over the GL view; nothing waits for the GPU (the first
// version went back into GL and had to waitUntilCompleted: measured 17.0 -> 24.5 ms per frame). The GL swap is skipped
// for frames presented this way (host_present). On with rt32_game.metalfx; F9 switches back to the plain GL stretch,
// RT32_NO_METALFX=1 disables.
// GL -> Metal ordering relies on glFlush before the Metal commit (no explicit sync object between the two APIs).
//
// Vocabulary for the code below:
//   IOSurface      a block of graphics memory that two APIs can both use. Here OpenGL writes into it and Metal reads
//                  from it, so the frame crosses from one API to the other without passing through the CPU.
//   "A" textures   the small input frames (engine resolution). A ring of MFX_RING of them, so the frame Metal is still
//                  reading is never the one OpenGL is writing next.
//   "B" texture    the enlarged output of the scaler (window resolution), Metal-only.
//   drawable       the image a CAMetalLayer will show next; we copy B into it and present it.
// Each of the "A" surfaces is wrapped twice: as a GL texture attached to a GL framebuffer (so glBlitFramebuffer can
// write to it) and as a Metal texture (so the scaler can read it). Same memory, two handles.
#define MFX_RING 3
static int mfx_state;   // 0 = not tried, 1 = working, -1 = unavailable
// the engine's frame
static int mfx_input_width;
static int mfx_input_height;
// the window's drawable
static int mfx_output_width;
static int mfx_output_height;
static int mfx_ring_index;   // the "A" texture written last
static id<MTLDevice> mfx_device;
static id<MTLCommandQueue> mfx_queue;
static id mfx_scaler;
static id<MTLTexture> mfx_input_textures[MFX_RING], mfx_output_texture;
static IOSurfaceRef mfx_input_surfaces[MFX_RING];
static GLuint mfx_input_gl_textures[MFX_RING], mfx_input_framebuffers[MFX_RING];
// "on glass" timing, to verify adaptive sync. macOS reports the moment each frame presented through
// the Metal layer actually appeared on the screen. On a fixed-rate screen the gaps between frames can only be whole
// refresh periods (8.3, 16.7, 25 ms at 120 Hz); on a variable-refresh screen that is following the game they take
// in-between values and stay steady. One "[glass]" line per 100 frames says which of the two is happening.
volatile float host_screen_step_ms = 8.333f;   // shortest refresh period of the screen the window is on (main thread)
static os_unfair_lock glass_lock = OS_UNFAIR_LOCK_INIT;
static void glass_note(double when) {   // any thread; when = seconds, 0 if the frame was never shown
    static double last_shown;
    static double sum;
    static double sum_of_squares;
    static double shortest;
    static double longest;
    static int intervals;
    static int on_step[5];
    static int between;
    static int dropped;
    static int calls;
    os_unfair_lock_lock(&glass_lock);
    calls++;
    if (when <= 0) {
        dropped++;
    } else {
        if (last_shown > 0 && when > last_shown) {
            double interval = (when - last_shown) * 1000.0,
                   step = host_screen_step_ms > 1 ? host_screen_step_ms : 8.333;
            double steps = interval / step;
            int whole_steps = (int)(steps + 0.5);
            if (whole_steps >= 1 && whole_steps <= 4 && fabs(interval - whole_steps * step) < 0.6)
                on_step[whole_steps]++;
            else if (whole_steps > 4 && fabs(interval - whole_steps * step) < 0.6)
                on_step[0]++;
            else
                between++;
            if (!intervals || interval < shortest)
                shortest = interval;
            if (!intervals || interval > longest)
                longest = interval;
            sum += interval;
            sum_of_squares += interval * interval;
            intervals++;
        }
        last_shown = when;
    }
    if (calls >= 100 &&
        intervals < 50) {   // macOS is not reporting display times (seen after the window lost focus once)
        fprintf(stderr, "[glass] last %d frames: only %d came back with a display time, %d reported as never shown\n",
                calls, intervals, dropped);
        calls = intervals = between = dropped = 0;
        sum = sum_of_squares = 0;
        memset(on_step, 0, sizeof on_step);
    }
    if (intervals == 100) {
        calls = 0;
        double average = sum / intervals;
        double variance = sum_of_squares / intervals - average * average;
        fprintf(
            stderr,
            "[glass] last 100 frames on screen: every %.1f ms on average (shortest %.1f, longest %.1f, spread %.1f) | "
            "exactly on a %.1f ms refresh step: %d (x1 %d, x2 %d, x3 %d, x4 %d, more %d) | between steps: %d | never "
            "shown: %d\n",
            average, shortest, longest, variance > 0 ? sqrt(variance) : 0.0, (double)host_screen_step_ms,
            on_step[1] + on_step[2] + on_step[3] + on_step[4] + on_step[0], on_step[1], on_step[2], on_step[3],
            on_step[4], on_step[0], between, dropped);
        intervals = 0;
        sum = sum_of_squares = 0;
        between = dropped = 0;
        memset(on_step, 0, sizeof on_step);
    }
    os_unfair_lock_unlock(&glass_lock);
}
static CAMetalLayer *mfx_layer;
static NSView *mfx_view;   // created on the main thread (mfx_make_view)
static volatile int mfx_view_shown;
static volatile int mfx_frame_presented;
volatile int host_mfx_active;
volatile int host_mfx_off;
volatile uint32_t host_mfx_us;   // for the overlay
// Show or hide the Metal layer view. Called from the render thread; AppKit views may only be touched on the main
// thread, so the actual change is posted there. While hidden, the ordinary GL picture underneath is what you see.
static void mfx_show(int on) {
    if (mfx_view_shown == on)
        return;
    mfx_view_shown = on;
    dispatch_async(dispatch_get_main_queue(), ^{
        mfx_view.hidden = !mfx_view_shown;
    });
}
// One shareable BGRA image, width x height.
static IOSurfaceRef mfx_surface(int width, int height) {
    NSDictionary *properties = @{
        (id)kIOSurfaceWidth : @(width),
        (id)kIOSurfaceHeight : @(height),
        (id)kIOSurfaceBytesPerElement : @4,
        (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA')
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)properties);
}
// Give OpenGL a way to draw into an IOSurface: a rectangle texture backed by the surface, attached to a framebuffer.
// (Rectangle textures are the only kind macOS lets you back with an IOSurface.) Leaves that framebuffer bound.
static int mfx_gl_attach(IOSurfaceRef surface, int width, int height, GLuint *texture, GLuint *framebuffer) {
    glGenTextures(1, texture);
    glBindTexture(GL_TEXTURE_RECTANGLE, *texture);
    CGLError error = CGLTexImageIOSurface2D(CGLGetCurrentContext(), GL_TEXTURE_RECTANGLE, GL_RGBA, width, height,
                                            GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, surface, 0);
    if (error) {
        fprintf(stderr, "[mfx] CGLTexImageIOSurface2D failed: %d\n", (int)error);
        return 0;
    }
    glGenFramebuffers(1, framebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, *framebuffer);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, *texture, 0);
    GLenum status = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "[mfx] framebuffer incomplete: 0x%x\n", status);
        return 0;
    }
    return 1;
}
// (Re)build everything for one input size -> output size pair. A MetalFX scaler is fixed to its sizes, so this runs
// again whenever the game's resolution or the window size changes (e.g. entering/leaving fullscreen).
// Colour mode "perceptual" = the input is an ordinary gamma-encoded picture, which is what the game's final frame is.
// The GL state it disturbs is restored by the caller.
static int mfx_setup(int input_width, int input_height, int output_width, int output_height) {
    if (@available(macOS 13.0, *)) {
        if (!mfx_device || !mfx_layer) {
            fprintf(stderr, "[mfx] no Metal device/layer\n");
            return 0;
        }
        if (!mfx_queue)
            mfx_queue = [mfx_device newCommandQueue];
        for (int i = 0; i < MFX_RING; i++) {
            if (mfx_input_gl_textures[i]) {
                glDeleteFramebuffers(1, &mfx_input_framebuffers[i]);
                glDeleteTextures(1, &mfx_input_gl_textures[i]);
                mfx_input_gl_textures[i] = mfx_input_framebuffers[i] = 0;
            }
            mfx_input_textures[i] = nil;
            if (mfx_input_surfaces[i]) {
                CFRelease(mfx_input_surfaces[i]);
                mfx_input_surfaces[i] = NULL;
            }
        }
        mfx_output_texture = nil;
        mfx_scaler = nil;
        MTLFXSpatialScalerDescriptor *descriptor = [MTLFXSpatialScalerDescriptor new];
        descriptor.inputWidth = input_width;
        descriptor.inputHeight = input_height;
        descriptor.outputWidth = output_width;
        descriptor.outputHeight = output_height;
        descriptor.colorTextureFormat = MTLPixelFormatBGRA8Unorm;
        descriptor.outputTextureFormat = MTLPixelFormatBGRA8Unorm;
        descriptor.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;
        id<MTLFXSpatialScaler> scaler = [descriptor newSpatialScalerWithDevice:mfx_device];
        if (!scaler) {
            fprintf(stderr, "[mfx] MetalFX refused %dx%d -> %dx%d\n", input_width, input_height, output_width,
                    output_height);
            return 0;
        }
        MTLTextureDescriptor *input_descriptor =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:input_width
                                                              height:input_height
                                                           mipmapped:NO];
        input_descriptor.usage = scaler.colorTextureUsage | MTLTextureUsageShaderRead;
        for (int i = 0; i < MFX_RING; i++) {
            mfx_input_surfaces[i] = mfx_surface(input_width, input_height);
            if (!mfx_input_surfaces[i]) {
                fprintf(stderr, "[mfx] IOSurface creation failed\n");
                return 0;
            }
            mfx_input_textures[i] = [mfx_device newTextureWithDescriptor:input_descriptor
                                                               iosurface:mfx_input_surfaces[i]
                                                                   plane:0];
            if (!mfx_input_textures[i] || !mfx_gl_attach(mfx_input_surfaces[i], input_width, input_height,
                                                         &mfx_input_gl_textures[i], &mfx_input_framebuffers[i])) {
                fprintf(stderr, "[mfx] input texture setup failed\n");
                return 0;
            }
        }
        MTLTextureDescriptor *output_descriptor =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:output_width
                                                              height:output_height
                                                           mipmapped:NO];
        output_descriptor.usage = scaler.outputTextureUsage | MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        output_descriptor.storageMode = MTLStorageModePrivate;
        mfx_output_texture = [mfx_device newTextureWithDescriptor:output_descriptor];
        if (!mfx_output_texture) {
            fprintf(stderr, "[mfx] output texture creation failed\n");
            return 0;
        }
        mfx_scaler = scaler;
        mfx_input_width = input_width;
        mfx_input_height = input_height;
        mfx_output_width = output_width;
        mfx_output_height = output_height;
        fprintf(stderr, "[mfx] MetalFX spatial upscaling on (Metal present): %dx%d -> %dx%d (%.2fx)\n", input_width,
                input_height, output_width, output_height, (double)output_width / input_width);
        return 1;
    }
    fprintf(stderr, "[mfx] MetalFX needs macOS 13 or later\n");
    return 0;
}
// Called from glBlitFramebuffer when the destination is the window framebuffer (draw fb = 0, read fb = the
// engine's backbuffer). Rects: source in engine pixels, destination already mapped to window pixels.
// Returns 1 if it took the frame.
int host_mfx_blit(int sx0, int sy0, int sx1, int sy1, int dx0, int dy0, int dx1, int dy1) {
    if (host_mfx_off || mfx_state < 0) {
        host_mfx_active = 0;
        mfx_show(0);
        return 0;
    }
    if (mfx_state == 0 && (!rt32_game.metalfx || getenv("RT32_NO_METALFX"))) {
        mfx_state = -1;
        return 0;
    }
    int input_width = abs(sx1 - sx0);
    int input_height = abs(sy1 - sy0);
    int output_width = abs(dx1 - dx0);
    int output_height = abs(dy1 - dy0);
    int back_width = host_back_w;
    int back_height = host_back_h;
    if (input_width < 320 || input_height < 200 || output_width <= input_width || output_height <= input_height ||
        back_width < output_width || back_height < output_height) {
        host_mfx_active = 0;
        mfx_show(0);
        return 0;
    }
    int handled = 0;
    @autoreleasepool {
        if (@available(macOS 13.0, *)) {
            GLint read_framebuffer = 0;
            GLint rectangle_texture = 0;
            glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_framebuffer);
            glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &rectangle_texture);
            GLboolean scissor_on = glIsEnabled(GL_SCISSOR_TEST);
            if (scissor_on)
                glDisable(GL_SCISSOR_TEST);
            int ok = 1;
            if (!mfx_scaler || input_width != mfx_input_width || input_height != mfx_input_height ||
                output_width != mfx_output_width || output_height != mfx_output_height) {
                ok = mfx_setup(input_width, input_height, output_width, output_height);
                if (!ok) {
                    mfx_state = -1;
                    mfx_scaler = nil;
                    fprintf(stderr, "[mfx] disabled; using the plain stretch\n");
                } else
                    mfx_state = 1;
            }
            if (ok) {
                uint64_t started = mach_absolute_time();
                // Step 1: make the Metal layer's images the size of the window surface in pixels.
                CGSize drawable_size = mfx_layer.drawableSize;
                if ((int)drawable_size.width != back_width || (int)drawable_size.height != back_height)
                    mfx_layer.drawableSize = CGSizeMake(back_width, back_height);
                // Step 2 (OpenGL): copy the game's finished frame into the next "A" surface, then glFlush so the
                // GL driver actually submits that copy before Metal is asked to read the surface.
                int slot = mfx_ring_index = (mfx_ring_index + 1) % MFX_RING;
                // GL rows run bottom-up, Metal's top-down: flip here unless the engine's own blit already flips
                int engine_flips = ((sy1 - sy0) < 0) != ((dy1 - dy0) < 0);
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, mfx_input_framebuffers[slot]);
                if (engine_flips)
                    glBlitFramebuffer(sx0, sy0 < sy1 ? sy0 : sy1, sx1, sy0 < sy1 ? sy1 : sy0, 0, 0, input_width,
                                      input_height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
                else
                    glBlitFramebuffer(sx0, sy0 < sy1 ? sy0 : sy1, sx1, sy0 < sy1 ? sy1 : sy0, 0, input_height,
                                      input_width, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
                glFlush();
                uint64_t blit_done = mach_absolute_time();
                // Step 3 (Metal): get the image the layer will show next. This call can block until one is free;
                // that waiting is the display's pacing, not work, so it is timed separately (blit_done to
                // drawable_ready).
                id<CAMetalDrawable> drawable = [mfx_layer nextDrawable];
                uint64_t drawable_ready = mach_absolute_time();
                {
                    extern volatile uint64_t host_probe_wait_ticks;
                    // frame probe: time spent waiting for the display
                    host_probe_wait_ticks += drawable_ready - blit_done;
                }
                if (drawable) {
                    id<MTLFXSpatialScaler> scaler = mfx_scaler;
                    id<MTLCommandBuffer> commands = [mfx_queue commandBuffer];
                    // Step 4: queue the upscale A[slot] -> B.
                    scaler.colorTexture = mfx_input_textures[slot];
                    scaler.outputTexture = mfx_output_texture;
                    [scaler encodeToCommandBuffer:commands];
                    // Step 5: queue the copy of B into the drawable at the position the game's picture has in the
                    // window (origin_x, origin_y; Metal's y runs downward, GL's upward, hence back_height - top).
                    int origin_x = dx0 < dx1 ? dx0 : dx1, origin_y = back_height - (dy0 > dy1 ? dy0 : dy1);
                    // letterboxed: clear the bars
                    if (origin_x != 0 || origin_y != 0 || output_width != back_width || output_height != back_height) {
                        MTLRenderPassDescriptor *clear_pass = [MTLRenderPassDescriptor renderPassDescriptor];
                        clear_pass.colorAttachments[0].texture = drawable.texture;
                        clear_pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                        clear_pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                        clear_pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                        [[commands renderCommandEncoderWithDescriptor:clear_pass] endEncoding];
                    }
                    if (origin_x < 0)
                        origin_x = 0;
                    if (origin_y < 0)
                        origin_y = 0;
                    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
                    [blit copyFromTexture:mfx_output_texture
                              sourceSlice:0
                              sourceLevel:0
                             sourceOrigin:MTLOriginMake(0, 0, 0)
                               sourceSize:MTLSizeMake(output_width, output_height, 1)
                                toTexture:drawable.texture
                         destinationSlice:0
                         destinationLevel:0
                        destinationOrigin:MTLOriginMake(origin_x, origin_y, 0)];
                    [blit endEncoding];
                    // Step 6: show it and return immediately. Nothing here waits for the GPU; the first version did
                    // (waitUntilCompleted) and that alone cost about 7.5 ms per frame.
                    [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
                        glass_note(shown.presentedTime);
                    }];
                    [commands presentDrawable:drawable];
                    [commands commit];
                    handled = 1;
                    host_mfx_active = 1;
                    mfx_frame_presented = 1;
                    mfx_show(1);
                    static mach_timebase_info_data_t timebase;
                    if (!timebase.denom)
                        mach_timebase_info(&timebase);
                    static uint64_t work_microseconds;
                    static uint64_t wait_microseconds;
                    static int frames;
                    work_microseconds += ((blit_done - started) + (mach_absolute_time() - drawable_ready)) *
                                         timebase.numer / timebase.denom / 1000;
                    wait_microseconds += (drawable_ready - blit_done) * timebase.numer / timebase.denom / 1000;
                    frames++;
                    if (frames == 100) {
                        host_mfx_us = (uint32_t)(work_microseconds / frames);
                        static int reports;
                        if (reports++ % 10 == 0)
                            fprintf(stderr,
                                    "[mfx] per frame: %.2f ms work, %.2f ms waiting for a free drawable (vsync) (%dx%d "
                                    "-> %dx%d)\n",
                                    work_microseconds / frames / 1000.0, wait_microseconds / frames / 1000.0,
                                    input_width, input_height, output_width, output_height);
                        work_microseconds = wait_microseconds = 0;
                        frames = 0;
                    }
                } else {
                    static int warnings;
                    if (warnings++ < 5)
                        fprintf(stderr, "[mfx] no drawable this frame; plain stretch\n");
                }
            }
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)read_framebuffer);
            glBindTexture(GL_TEXTURE_RECTANGLE, (GLuint)rectangle_texture);
            if (scissor_on)
                glEnable(GL_SCISSOR_TEST);
        }
    }
    if (!handled) {
        host_mfx_active = 0;
        mfx_show(0);
    }
    return handled;
}
@interface RT32MetalView : NSView
@end
@implementation RT32MetalView
- (NSView *)hitTest:(NSPoint)point {   // mouse events go to the game view underneath
    return nil;
}
@end
// Create the Metal layer view once, as a hidden subview covering the whole GL view.
//   framebufferOnly = NO   we copy into the drawable with a blit, which needs it to be an ordinary texture
//   colorspace = nil       no colour management, the same as the GL view, so both paths show identical colours
static void mfx_make_view(NSView *parent) {   // main thread, at window creation
    if (!rt32_game.metalfx || getenv("RT32_NO_METALFX"))
        return;
    mfx_device = MTLCreateSystemDefaultDevice();
    if (!mfx_device)
        return;
    mfx_layer = [CAMetalLayer layer];
    mfx_layer.device = mfx_device;
    mfx_layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    mfx_layer.framebufferOnly = NO;
    mfx_layer.opaque = YES;
    mfx_layer.colorspace = nil;
    mfx_view = [[RT32MetalView alloc] initWithFrame:parent.bounds];
    mfx_view.layer = mfx_layer;
    mfx_view.wantsLayer = YES;
    mfx_view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    mfx_view.hidden = YES;
    [parent addSubview:mfx_view];
}

static id host_pace_link;   // the CADisplayLink when RT32_PACE=display is in use (main thread)
static float host_pace_top;
// ---- frame probe: where each frame's time goes ----
// Answers "is a slow or uneven frame the GPU, the driver, or waiting for the display?" with four numbers per frame:
//   GPU        time the GPU spent on the frame (an OpenGL timer query around everything between two presents;
//              the result arrives a frame late, which is fine for averages)
//   GL calls   CPU time the render thread spent inside OpenGL calls (the driver's share of the CPU work)
//   wait       time blocked in the buffer swap / waiting for a drawable (that is the display's pacing, not work)
//   interval   time between presents, sorted into refresh-sized buckets to show how even the pacing is
// Printed as one "[frame]" line per 100 frames, and a "[hitch+]" line after each "[hitch]" line naming the slowest
// single GL call. RT32_NO_GPU_TIME=1 leaves the timer query out (the other numbers stay).
volatile float host_gpu_ms;   // latest GPU frame time, for the overlay
volatile uint64_t host_probe_wait_ticks;   // added to by whoever blocks for the display (swap, nextDrawable)
static GLuint gpu_time_queries[2];
static int gpu_time_query_active = -1;
static int gpu_time_query_state = 0;   // 0 untested, 1 working, -1 unavailable
static int gpu_time_query_ended[2];
static struct {
    int frames;
    int gpu_samples;
    int pacing[4];   // frames per interval bucket (<=18, 18-27, 27-36 ms, slower)
    // sums in ms over those frames
    double interval;
    double gpu;
    double gpu_max;   // the longest, not a sum
    double gl;
    double wait;
    double cpu;
} probe_totals;
static double probe_ms(uint64_t ticks) {
    static mach_timebase_info_data_t timebase;
    if (!timebase.denom)
        mach_timebase_info(&timebase);
    return (double)ticks * timebase.numer / timebase.denom / 1e6;
}
// Render thread, just before the frame is shown.
static void probe_before_swap(int present) {
    extern volatile uint64_t gl_ticks_total;
    extern volatile uint64_t gl_slow_ticks;
    extern const char *volatile gl_slow_name;
    static uint64_t last_present;
    static uint64_t last_gl_ticks;
    static uint64_t last_cpu;
    uint64_t now = mach_absolute_time();
    // CPU time this thread used per frame. Unlike the frame interval it is not hidden by a frame-rate cap, so it
    // shows small CPU savings (or costs) directly.
    uint64_t cpu_now = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    if (gpu_time_query_state == 0 && getenv("RT32_NO_GPU_TIME"))
        gpu_time_query_state = -1;
    if (gpu_time_query_state >= 0) {
        if (!gpu_time_queries[0]) {
            while (glGetError()) {
            }
            glGenQueries(2, gpu_time_queries);
        }
        if (gpu_time_query_active >= 0) {
            glEndQuery(GL_TIME_ELAPSED);
            gpu_time_query_ended[gpu_time_query_active] = 1;
        }
        int other = gpu_time_query_active < 0 ? 0 : 1 - gpu_time_query_active;
        if (gpu_time_query_ended[other]) {   // ended one present ago: its result should be ready
            GLint ready = 0;
            glGetQueryObjectiv(gpu_time_queries[other], GL_QUERY_RESULT_AVAILABLE, &ready);
            if (ready) {
                GLuint64 nanoseconds = 0;
                glGetQueryObjectui64v(gpu_time_queries[other], GL_QUERY_RESULT, &nanoseconds);
                double milliseconds = (double)nanoseconds / 1e6;
                host_gpu_ms = (float)milliseconds;
                probe_totals.gpu += milliseconds;
                probe_totals.gpu_samples++;
                if (milliseconds > probe_totals.gpu_max)
                    probe_totals.gpu_max = milliseconds;
            }
            gpu_time_query_ended[other] = 0;
        }
        if (gpu_time_query_state == 0 && present > 30) {   // decide once whether the driver really supports this
            GLenum error = glGetError();
            gpu_time_query_state = (error == GL_NO_ERROR && probe_totals.gpu_samples > 0) ? 1 : -1;
            fprintf(stderr, "[frame] GPU timer query: %s (GL error 0x%x, %d results so far)\n",
                    gpu_time_query_state > 0 ? "working" : "NOT available, GPU time will not be reported", error,
                    probe_totals.gpu_samples);
        }
    }
    if (last_present) {
        double interval_ms = probe_ms(now - last_present), gl_ms = probe_ms(gl_ticks_total - last_gl_ticks),
               wait_ms = probe_ms(host_probe_wait_ticks), slow_ms = probe_ms(gl_slow_ticks);
        probe_totals.frames++;
        probe_totals.interval += interval_ms;
        probe_totals.gl += gl_ms;
        probe_totals.wait += wait_ms;
        if (cpu_now >= last_cpu)
            probe_totals.cpu += (double)(cpu_now - last_cpu) / 1e6;
        probe_totals.pacing[interval_ms <= 18.0 ? 0 : interval_ms <= 27.0 ? 1 : interval_ms <= 36.0 ? 2 : 3]++;
        if (interval_ms > 50.0)
            fprintf(stderr,
                    "[hitch+] present #%d: GL calls %.1f ms of CPU, slowest single call %s %.1f ms | waiting for the "
                    "display %.1f ms | GPU (frame before) %.1f ms\n",
                    present, gl_ms, gl_slow_name, slow_ms, wait_ms, (double)host_gpu_ms);
        if (probe_totals.frames == 100) {
            fprintf(stderr,
                    "[frame] last 100 frames: interval %.1f ms | GPU avg %.1f max %.1f ms (%d samples) | GL calls %.1f "
                    "ms CPU | waiting for the display %.1f ms | pacing: %d at <=18 ms, %d at 18-27, %d at 27-36, %d "
                    "slower | render thread CPU %.2f ms\n",
                    probe_totals.interval / 100,
                    probe_totals.gpu_samples ? probe_totals.gpu / probe_totals.gpu_samples : 0.0, probe_totals.gpu_max,
                    probe_totals.gpu_samples, probe_totals.gl / 100, probe_totals.wait / 100, probe_totals.pacing[0],
                    probe_totals.pacing[1], probe_totals.pacing[2], probe_totals.pacing[3], probe_totals.cpu / 100);
            {
                extern volatile uint32_t gl_sh_new;
                extern volatile uint32_t gl_sh_repeat;
                extern volatile uint64_t gl_sh_new_ticks;
                extern volatile uint64_t gl_sh_repeat_ticks;
                static uint32_t shaders_reported;
                static uint32_t repeats_reported;
                // only when something was compiled since the last line
                if (gl_sh_new != shaders_reported || gl_sh_repeat != repeats_reported) {
                    shaders_reported = gl_sh_new;
                    repeats_reported = gl_sh_repeat;
                    fprintf(stderr,
                            "[shader] so far: %u first-time sources compiled in %.0f ms (%.2f ms each), %u repeats in "
                            "%.0f ms (%.2f ms each)\n",
                            shaders_reported, probe_ms(gl_sh_new_ticks),
                            shaders_reported ? probe_ms(gl_sh_new_ticks) / shaders_reported : 0.0, repeats_reported,
                            probe_ms(gl_sh_repeat_ticks),
                            repeats_reported ? probe_ms(gl_sh_repeat_ticks) / repeats_reported : 0.0);
                }
            }
            memset(&probe_totals, 0, sizeof probe_totals);
        }
    }
    last_present = now;
    last_gl_ticks = gl_ticks_total;
    last_cpu = cpu_now;
    host_probe_wait_ticks = 0;
    gl_slow_ticks = 0;
}
// Render thread, right after the frame was handed over: start timing the next one.
static void probe_after_swap(void) {
    if (gpu_time_query_state < 0 || !gpu_time_queries[0])
        return;
    int next = gpu_time_query_active < 0 ? 0 : 1 - gpu_time_query_active;
    glBeginQuery(GL_TIME_ELAPSED, gpu_time_queries[next]);
    gpu_time_query_active = next;
}

volatile int host_present_count;
// Bytes the game read from disk since the last [perf] line (summed from the per-frame hitch counter).
volatile uint64_t rt_perf_io_bytes;
// backslash arms; the next Return or click captures 3 frames (RT32_DUMP_TARGETS)
volatile int host_capture_request;
volatile int host_capture_at[12];
static int capture_armed;
static int gl_samples_active_prev_check(void) {
    extern volatile int gl_samples_active;
    return gl_samples_active;
}
extern volatile uint32_t gl_calls_frame;
extern volatile uint32_t gl_draws_frame;
extern volatile uint64_t rt_hitch_shader_ticks;
extern volatile uint64_t rt_hitch_bink_ticks;
extern volatile uint64_t rt_hitch_io_ticks;
extern volatile uint64_t rt_hitch_io_bytes;
extern volatile uint64_t rt_hitch_unmap_ticks;
extern volatile uint32_t rt_hitch_shader_n;
extern volatile uint32_t rt_hitch_faults;

// What the frame timer keeps from one present to the next. The totals are of the frames since the last [perf] line.
static double timer_last_ms;
static double timer_total_ms;
static double timer_worst_ms;
static uint64_t timer_total_calls;
static uint64_t timer_total_draws;
static int timer_frames;
static int timer_hitches;

static double ticks_to_ms(uint64_t ticks) {
    static mach_timebase_info_data_t timebase;
    if (!timebase.denom)
        mach_timebase_info(&timebase);
    return (double)ticks * timebase.numer / timebase.denom / 1e6;
}

// The overlay's numbers: the average and the slowest frame time of each 30 frames.
static void update_overlay_frame_times(double interval) {
    extern volatile float host_hud_ms;
    extern volatile float host_hud_worst;
    static double total;
    static double slowest;
    static int count;
    total += interval;
    count++;
    if (interval > slowest)
        slowest = interval;
    if (count == 30) {
        host_hud_ms = (float)(total / count);
        host_hud_worst = (float)slowest;
        total = 0;
        slowest = 0;
        count = 0;
    }
}

// A frame of more than 50 ms: where its time went, from the counters the runtime kept during it.
static void log_hitch(int present, double interval) {
    timer_hitches++;
    fprintf(stderr,
            "[hitch] present #%d: %.1f ms | shaders %.1f ms (%u) | movie %.1f ms | file I/O %.1f ms (%.2f "
            "MB) | unmap %.1f ms, %u page faults | %u draws\n",
            present, interval, ticks_to_ms(rt_hitch_shader_ticks), rt_hitch_shader_n, ticks_to_ms(rt_hitch_bink_ticks),
            ticks_to_ms(rt_hitch_io_ticks), rt_hitch_io_bytes / 1e6, ticks_to_ms(rt_hitch_unmap_ticks), rt_hitch_faults,
            gl_draws_frame);
}

// The per-frame hitch counters start again; the bytes read are kept for the [perf] line.
static void reset_hitch_counters(void) {
    rt_perf_io_bytes += rt_hitch_io_bytes;
    rt_hitch_io_ticks = 0;
    rt_hitch_io_bytes = 0;
    rt_hitch_unmap_ticks = 0;
    rt_hitch_faults = 0;
    rt_hitch_shader_ticks = 0;
    rt_hitch_bink_ticks = 0;
    rt_hitch_shader_n = 0;
}

// Every tenth [perf] report (1000 frames): the process's memory and the game's heap.
static void log_memory_now_and_then(int present) {
    static int reports;
    if ((reports++ % 10) != 0)
        return;
    task_vm_info_data_t vm_info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm_info, &count) != KERN_SUCCESS)
        return;
    extern uint32_t rt_heap_used_mb(void);
    fprintf(stderr, "[mem] present #%d: physical footprint %.0f MB, game heap reached %u MB of its 3328 MB limit\n",
            present, (double)vm_info.phys_footprint / 1048576.0, rt_heap_used_mb());
}

// The [perf] lines for the last 100 frames, after which the timer's totals start again.
static void log_perf_report(int present) {
    extern volatile uint64_t gl_map_count;
    extern volatile uint64_t gl_readback_bytes;
    extern volatile uint64_t gl_unmap_bytes;
    extern volatile uint64_t gl_flush_bytes;
    extern volatile uint32_t gl_tex_comp;
    extern volatile uint32_t gl_tex_plain;
    extern volatile uint32_t gl_tex_gen;
    extern volatile uint32_t gl_tex_del;
    static uint64_t maps_before;
    static uint64_t readback_before;
    static uint64_t unmap_before;
    static uint64_t flush_before;
    int frames = timer_frames;
    fprintf(stderr,
            "[perf] present #%d: %.1f ms/frame (%.1f fps), %llu GL calls, %llu draws per frame | per frame: "
            "%llu maps, %.2f MB read back, %.2f MB unmap upload, %.2f MB flushed\n",
            present, timer_total_ms / frames, 1000.0 * frames / timer_total_ms,
            (unsigned long long)(timer_total_calls / frames), (unsigned long long)(timer_total_draws / frames),
            (unsigned long long)((gl_map_count - maps_before) / frames),
            (gl_readback_bytes - readback_before) / 1e6 / frames, (gl_unmap_bytes - unmap_before) / 1e6 / frames,
            (gl_flush_bytes - flush_before) / 1e6 / frames);
    maps_before = gl_map_count;
    readback_before = gl_readback_bytes;
    unmap_before = gl_unmap_bytes;
    flush_before = gl_flush_bytes;
    log_memory_now_and_then(present);
    fprintf(stderr,
            "[perf]   worst frame %.1f ms, %d frames over 50 ms | last 100 frames: %u compressed + %u "
            "plain texture uploads, %u textures created, %u deleted, %.1f MB read from disk\n",
            timer_worst_ms, timer_hitches, gl_tex_comp, gl_tex_plain, gl_tex_gen, gl_tex_del,
            (double)rt_perf_io_bytes / 1e6);
    gl_tex_comp = gl_tex_plain = gl_tex_gen = gl_tex_del = 0;
    rt_perf_io_bytes = 0;
    timer_worst_ms = 0;
    timer_hitches = 0;
    timer_total_ms = 0;
    timer_total_calls = timer_total_draws = 0;
    timer_frames = 0;
}

// The frame timer: the time since the last present goes to the overlay, to a [hitch] line when it is long, and to
// the [perf] lines printed every 100 presents.
static void time_frame(int present) {
    struct timespec clock;
    clock_gettime(CLOCK_MONOTONIC, &clock);
    double now = clock.tv_sec * 1e3 + clock.tv_nsec / 1e6;
    if (timer_last_ms > 0) {
        double interval = now - timer_last_ms;
        timer_total_ms += interval;
        timer_total_calls += gl_calls_frame;
        timer_total_draws += gl_draws_frame;
        timer_frames++;
        if (interval > timer_worst_ms)
            timer_worst_ms = interval;
        update_overlay_frame_times(interval);
        if (interval > 50.0)
            log_hitch(present, interval);
    }
    reset_hitch_counters();
    timer_last_ms = now;
    if (timer_frames == 100)
        log_perf_report(present);
}

// RT32_GL_HIST=n: log a histogram of the GL calls made in frame n
static void log_call_histogram(int present) {
    extern void gl_hist_dump(int), gl_hist_reset(void);
    static int histogram_frame = -2;
    if (histogram_frame == -2)
        histogram_frame = getenv("RT32_GL_HIST") ? atoi(getenv("RT32_GL_HIST")) : -1;
    if (present == histogram_frame)
        gl_hist_dump(present);
    gl_hist_reset();
}

// A float target's statistics per channel: NaN / Inf / negative counts, min / max, and a sample of "purple" texels.
static void log_float_statistics(const float *floats, GLint width, GLint height) {
    double lowest[4] = { 1e30, 1e30, 1e30, 1e30 };
    double highest[4] = { -1e30, -1e30, -1e30, -1e30 };
    size_t nan[4] = { 0 };
    size_t inf[4] = { 0 };
    size_t neg[4] = { 0 };
    size_t purple = 0;
    int shown = 0;
    for (size_t i = 0; i < (size_t)width * height; i++) {
        for (int channel = 0; channel < 4; channel++) {
            float value = floats[4 * i + channel];
            if (value != value) {
                nan[channel]++;
                continue;
            }
            if (isinf(value)) {
                inf[channel]++;
                continue;
            }
            if (value < 0)
                neg[channel]++;
            if (value < lowest[channel])
                lowest[channel] = value;
            if (value > highest[channel])
                highest[channel] = value;
        }
        float r = floats[4 * i];
        float g = floats[4 * i + 1];
        float b = floats[4 * i + 2];
        if (r > 0.45f && b > 0.45f && g < 0.6f * fminf(r, b)) {
            purple++;
            if (shown < 4 && (i % 997) == 0) {
                shown++;
                fprintf(stderr, "[host]     purple texel (%zu,%zu): %g %g %g\n", i % (size_t)width, i / (size_t)width,
                        r, g, b);
            }
        }
    }
    fprintf(stderr,
            "[host]     stats R %g..%g nan %zu inf %zu neg %zu | G %g..%g nan %zu inf %zu neg %zu | B "
            "%g..%g nan %zu inf %zu neg %zu | purple %zu\n",
            lowest[0], highest[0], nan[0], inf[0], neg[0], lowest[1], highest[1], nan[1], inf[1], neg[1], lowest[2],
            highest[2], nan[2], inf[2], neg[2], purple);
}

// One sampled colour target as tex_f<frame>_<order>_<id>.png, with its statistics in the log.
static void save_sampled_target(int present, int target) {
    extern uint32_t gl_samp_tex[64], gl_samp_prog[64];
    GLint width = 0;
    GLint height = 0;
    GLint format = 0;
    glBindTexture(GL_TEXTURE_2D, gl_samp_tex[target]);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
    if (width <= 0 || height <= 0 || width > 4096 || height > 4096)
        return;
    float *floats = malloc((size_t)width * height * 16);
    unsigned char *pixels = malloc((size_t)width * height * 4);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_FLOAT, floats);
    for (size_t i = 0; i < (size_t)width * height * 4; i++) {
        float value = floats[i];
        value = value < 0 ? 0 : value > 1 ? 1 : value;
        if (value != value)
            value = 1;
        pixels[i] = (unsigned char)(value * 255.0f + 0.5f);
    }
    log_float_statistics(floats, width, height);
    write_png(pixels, width, height,
              [NSString stringWithFormat:@"tex_f%d_%02d_%u.png", present, target, gl_samp_tex[target]]);
    fprintf(stderr, "[host] target %d: tex %u %dx%d fmt 0x%x (first drawn by prog %u)\n", target, gl_samp_tex[target],
            width, height, format, gl_samp_prog[target]);
    free(floats);
    free(pixels);
}

// The frame about to be presented, as capture_f<frame>.png.
static void save_presented_frame(int present) {
    int width = host_back_w;
    int height = host_back_h;
    if (width <= 0 || height <= 0)
        return;
    GLint read_framebuffer = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_framebuffer);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glReadBuffer(GL_BACK);
    unsigned char *pixels = malloc((size_t)width * height * 4);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    write_png(pixels, width, height, [NSString stringWithFormat:@"capture_f%d.png", present]);
    free(pixels);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)read_framebuffer);
}

// An RT32_GL_SAMPLES frame just ended (with RT32_DUMP_TARGETS): save every colour target it drew into, in draw
// order, and the frame itself.
static void save_sampled_frame(int present) {
    extern int gl_samp_ntex;
    if (!gl_samp_ntex || gl_samples_active_prev_check() || !getenv("RT32_DUMP_TARGETS"))
        return;
    GLint previous_texture = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);
    GLint pack_buffer = 0;
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack_buffer);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    for (int target = 0; target < gl_samp_ntex; target++)
        save_sampled_target(present, target);
    glBindTexture(GL_TEXTURE_2D, (GLuint)previous_texture);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, (GLuint)pack_buffer);
    gl_samp_ntex = 0;
    save_presented_frame(present);
}

// Whether the next frame is sampled: it is the RT32_GL_SAMPLES frame, or one of an armed capture's. A capture that
// was just triggered samples every 3rd frame from +3 to +36 (the selection light effect is brief).
static void choose_sampled_frame(int present) {
    extern volatile int gl_samples_active;
    static int sample_frame = -2;
    if (sample_frame == -2)
        sample_frame = getenv("RT32_GL_SAMPLES") ? atoi(getenv("RT32_GL_SAMPLES")) : -1;
    if (host_capture_request) {
        host_capture_request = 0;
        for (int k = 0; k < 12; k++)
            host_capture_at[k] = present + 3 * (k + 1);
        fprintf(stderr, "[host] capture triggered at frame %d: 12 captures, %d..%d\n", present, host_capture_at[0],
                host_capture_at[11]);
    }
    for (int k = 0; k < 12; k++)
        if (host_capture_at[k] && host_capture_at[k] == present + 1) {
            sample_frame = present + 1;
            host_capture_at[k] = 0;
            fprintf(stderr, "[host] capturing frame %d\n", sample_frame);
        }
    gl_samples_active = (present + 1 == sample_frame);
}

// The frame reaches the screen: it already went out through the Metal layer, or the GL back buffer is swapped.
static void swap_buffers(CGLContextObj context) {
    if (mfx_frame_presented) {
        mfx_frame_presented = 0;
        glFlush();
    } else if (context) {   // serialised with main-thread -update
        uint64_t wait_started = mach_absolute_time();
        CGLLockContext(context);
        CGLFlushDrawable(context);
        CGLUnlockContext(context);
        host_probe_wait_ticks += mach_absolute_time() - wait_started;
    }
}

void host_present(void) {
    static int present;
    present++;
    host_present_count = present;
    CGLContextObj context = host_ctx ? host_ctx : CGLGetCurrentContext();
    GLenum error = glGetError();
    if (present == 1 || present % 300 == 0 || (error && present < 20))
        fprintf(stderr, "[host] present #%d: %u GL calls, %u draws this frame, glGetError=0x%x\n", present,
                gl_calls_frame, gl_draws_frame, error);
    time_frame(present);
    gl_calls_frame = gl_draws_frame = 0;
    log_call_histogram(present);
    save_sampled_frame(present);
    choose_sampled_frame(present);
    present_shot(present);
    // gl.c: publish the output resolution the game used this frame (drives window resizing in frameStep)
    extern void gl_frame_publish(void);
    gl_frame_publish();
    probe_before_swap(present);
    swap_buffers(context);
    probe_after_swap();
}

static BOOL game_wants_system_cursor;   // set by the game through host_show_cursor
static NSView *game_view;

// ---- performance overlay ----
// Apple's Metal HUD does not attach to an OpenGL game, so this is our own: a small click-through child window in the
// top-left corner. RT32_HUD=1 shows it at launch; with RT32_HUD set (to any value), F12 toggles it.
// It is a separate borderless window attached to the game window (a "child window"), not something drawn by the game:
// that way it costs the renderer nothing and cannot disturb the game's GL state. A timer refreshes it twice a second.
// Line 1: fps and frame time averaged over the last 30 frames, and the slowest of those 30 (host_present fills these).
//         "GPU" = how long the graphics chip worked on the latest frame (frame probe above).
// Line 2: the game's resolution, and how it reaches the window: "native", "MetalFX" (+ CPU-side cost) or "stretch".
// Line 3: the process's memory footprint, and the game heap's high-water mark out of its 3328 MB address-space limit.
volatile float host_hud_ms;
volatile float host_hud_worst;
static NSWindow *hud_win;
static NSTextField *hud_label;
static NSTimer *hud_timer;
// Refresh the text and keep the overlay pinned to the top-left of the game window's content area (main thread).
static void hud_update(void) {
    NSWindow *parent = game_view.window;
    if (!hud_win || !parent)
        return;
    extern volatile int gl_engine_w;
    extern volatile int gl_engine_h;
    extern volatile int host_mfx_active;
    extern volatile uint32_t host_mfx_us;
    extern uint32_t rt_heap_used_mb(void);
    double footprint_gb = 0;
    task_vm_info_data_t vm_info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm_info, &count) == KERN_SUCCESS)
        footprint_gb = (double)vm_info.phys_footprint / 1073741824.0;
    float frame_ms = host_hud_ms;
    int back_width = host_back_w;
    int back_height = host_back_h;
    int engine_width = gl_engine_w;
    int engine_height = gl_engine_h;
    NSString *resolution =
        (engine_width == back_width && engine_height == back_height)
            ? [NSString stringWithFormat:@"%dx%d native", engine_width, engine_height]
        : host_mfx_active ? [NSString stringWithFormat:@"%dx%d -> %dx%d MetalFX (%.1f ms)", engine_width, engine_height,
                                                       back_width, back_height, host_mfx_us / 1000.0]
                          : [NSString stringWithFormat:@"%dx%d -> %dx%d stretch", engine_width, engine_height,
                                                       back_width, back_height];
    hud_label.stringValue = [NSString
        stringWithFormat:
            @" %3.0f fps   %.1f ms   worst %.0f ms   GPU %.1f ms \n %@ \n memory %.1f GB   game heap %u / 3328 MB ",
            frame_ms > 0 ? 1000.0 / frame_ms : 0.0, frame_ms, host_hud_worst, (double)host_gpu_ms, resolution,
            footprint_gb, rt_heap_used_mb()];
    [hud_label sizeToFit];
    NSRect content = [parent contentRectForFrameRect:parent.frame];   // screen coordinates
    NSSize label_size = hud_label.frame.size;
    [hud_win setFrame:NSMakeRect(content.origin.x + 12, content.origin.y + content.size.height - label_size.height - 12,
                                 label_size.width, label_size.height)
              display:YES];
}
// Create and attach the overlay, or remove it if it exists (main thread).
static void hud_toggle(void) {
    NSWindow *parent = game_view.window;
    if (!parent)
        return;
    if (hud_win) {
        [hud_timer invalidate];
        hud_timer = nil;
        [parent removeChildWindow:hud_win];
        [hud_win orderOut:nil];
        hud_win = nil;
        hud_label = nil;
        fprintf(stderr, "[hud] off\n");
        return;
    }
    hud_win = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 300, 60)
                                          styleMask:NSWindowStyleMaskBorderless
                                            backing:NSBackingStoreBuffered
                                              defer:NO];
    hud_win.opaque = NO;
    hud_win.backgroundColor = [NSColor clearColor];
    hud_win.ignoresMouseEvents = YES;
    hud_win.hasShadow = NO;
    hud_win.releasedWhenClosed = NO;
    hud_win.collectionBehavior = NSWindowCollectionBehaviorFullScreenAuxiliary | NSWindowCollectionBehaviorIgnoresCycle;
    hud_label = [NSTextField labelWithString:@""];
    hud_label.font = [NSFont monospacedSystemFontOfSize:13 weight:NSFontWeightMedium];
    hud_label.textColor = [NSColor whiteColor];
    hud_label.drawsBackground = YES;
    hud_label.backgroundColor = [NSColor colorWithCalibratedWhite:0 alpha:0.6];
    hud_label.maximumNumberOfLines = 0;
    hud_win.contentView = hud_label;
    [parent addChildWindow:hud_win ordered:NSWindowAbove];
    hud_update();
    hud_timer = [NSTimer timerWithTimeInterval:0.5
                                       repeats:YES
                                         block:^(NSTimer *t) {
                                             hud_update();
                                         }];
    [[NSRunLoop mainRunLoop] addTimer:hud_timer forMode:NSRunLoopCommonModes];
    fprintf(stderr, "[hud] on (F12 toggles)\n");
}
static NSCursor *blank_cursor(void) {
    static NSCursor *cursor;
    if (!cursor) {
        NSImage *image = [[NSImage alloc] initWithSize:NSMakeSize(16, 16)];
        [image lockFocus];
        [[NSColor clearColor] set];
        NSRectFill(NSMakeRect(0, 0, 16, 16));
        [image unlockFocus];
        cursor = [[NSCursor alloc] initWithImage:image hotSpot:NSZeroPoint];
    }
    return cursor;
}
extern void rt_hid_key_event(uint16_t mac_keycode, int down);
extern void rt_hid_pump(CPU *c);
extern void rt_carbon_key(uint16_t keycode, uint8_t ch, uint32_t mods, int down);
extern void rt_carbon_mouse(uint32_t kind, float lx, float ly, float dx, float dy, int button, int clicks, int wheel,
                            uint32_t mods);
extern void rt_mouse_state(float lx, float ly, uint32_t buttons);
// last mouse position in engine coordinates (for button and wheel events)
static float last_lx;
static float last_ly;
// NSEvent modifier flags -> Carbon modifiers (cmdKey 0x100, shiftKey 0x200, alphaLock 0x400, optionKey
// 0x800, controlKey 0x1000)
static uint32_t carbon_mods(NSEventModifierFlags flags) {
    return (flags & NSEventModifierFlagCommand ? 0x100u : 0) | (flags & NSEventModifierFlagShift ? 0x200u : 0) |
           (flags & NSEventModifierFlagCapsLock ? 0x400u : 0) | (flags & NSEventModifierFlagOption ? 0x800u : 0) |
           (flags & NSEventModifierFlagControl ? 0x1000u : 0);
}
static BOOL scripted(void) {
    return getenv("RT32_INPUT") != NULL;
}
void host_show_cursor(int show) {
    if (game_wants_system_cursor == (BOOL)show)
        return;
    game_wants_system_cursor = (BOOL)show;
    dispatch_async(dispatch_get_main_queue(), ^{
        [game_view.window invalidateCursorRectsForView:game_view];
    });
}

@interface RT32View : NSOpenGLView
@property(strong) NSTimer *timer;
@end

@implementation RT32View
- (BOOL)acceptsFirstResponder {
    return YES;
}

- (void)prepareOpenGL {
    [super prepareOpenGL];
    GLint swap = 1;
    [[self openGLContext] setValues:&swap forParameter:NSOpenGLContextParameterSwapInterval];
    [[self openGLContext] makeCurrentContext];
    host_ctx = [[self openGLContext] CGLContextObj];
    fprintf(stderr, "[host] GL %s / %s\n", glGetString(GL_VERSION), glGetString(GL_RENDERER));
    // Start the engine from the run loop, not from here: AppKit calls prepareOpenGL from -[NSOpenGLContext
    // setView:] with the context's CGL lock held, and engine Init can wait on its render thread, whose
    // CGLSetParameter/flush calls need that same lock (deadlock seen with a startup movie playing).
    [self performSelector:@selector(startEngine) withObject:nil afterDelay:0];
}

- (void)startEngine {
    [[self openGLContext] makeCurrentContext];
    if (!game32_start(game_cpu)) {
        fprintf(stderr, "[host] the game failed to start\n");
        [NSApp terminate:nil];
        return;
    }
    float width = 0;
    float height = 0;
    game32_window_size(game_cpu, &width, &height);
    fprintf(stderr, "[host] engine started, window %gx%g\n", width, height);
    if (width > 0 && height > 0)
        [self fitWindowToEngineWidth:width height:height];
    [[self window] center];
    // frame pacing. Default: a 60 Hz timer starts each game frame, so 60 fps is the ceiling
    // on any display and frames are not lined up with the screen's refresh. RT32_PACE=display lets the display start
    // the frames instead, through a display link asked for "anything from 30 fps up to the screen's maximum".
    // Measured once, 30 minutes fullscreen on a 48-120 Hz variable-refresh monitor with MetalFX presenting: the game
    // ran at up to 120 fps (99.7 average at low settings), 59% of frames were shown for exactly one refresh and 39%
    // landed between the fixed refresh steps, i.e. the display was following the game. Still opt-in until it has
    // been tried on more displays (a fixed 60 Hz screen, a laptop's built-in ProMotion screen).
    const char *pace = getenv("RT32_PACE");
    if (pace && !strcmp(pace, "display")) {
        if (@available(macOS 14.0, *)) {
            CADisplayLink *link = [self displayLinkWithTarget:self selector:@selector(tick:)];
            float top = (float)(self.window.screen ?: [NSScreen mainScreen]).maximumFramesPerSecond;
            if (top < 60)
                top = 60;
            link.preferredFrameRateRange = CAFrameRateRangeMake(30, top, top);
            host_pace_link = link;   // the range is refreshed in frameStep when the window moves to another screen
            host_pace_top = top;
            [link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
            fprintf(stderr, "[host] frame pacing: display link, up to %.0f fps on this screen\n", top);
            return;
        }
        fprintf(stderr, "[host] RT32_PACE=display needs macOS 14 or later; using the 60 Hz timer\n");
    }
    self.timer = [NSTimer scheduledTimerWithTimeInterval:1.0 / 60.0
                                                  target:self
                                                selector:@selector(tick:)
                                                userInfo:nil
                                                 repeats:YES];
    [[NSRunLoop currentRunLoop] addTimer:self.timer forMode:NSEventTrackingRunLoopMode];
}

// Once the game renders on its own thread, run frames straight from the timer instead of through
// setNeedsDisplay: AppKit's layer display touches (and locks) the shared GL context on the main thread,
// which races the render thread (driver crash in glBlitFramebuffer) or deadlocks against it.
- (void)tick:(id)sender {   // called by the 60 Hz timer, or by the display link with RT32_PACE=display
    if (@available(macOS 14.0, *)) {
        if ([sender isKindOfClass:[CADisplayLink class]]) {   // how long the display says each refresh lasts
            CADisplayLink *link = sender;
            static double sum;
            static double shortest;
            static double longest;
            static int callbacks;
            double period = (link.targetTimestamp - link.timestamp) * 1000.0;
            if (!callbacks || period < shortest)
                shortest = period;
            if (!callbacks || period > longest)
                longest = period;
            sum += period;
            if (++callbacks == 200) {
                fprintf(stderr,
                        "[link] display link, last 200 callbacks: refresh period %.1f ms on average (shortest %.1f, "
                        "longest %.1f)\n",
                        sum / callbacks, shortest, longest);
                callbacks = 0;
                sum = 0;
            }
        }
    }
    if (host_gl_offthread)
        [self frameStep];
    else
        [self setNeedsDisplay:YES];
}

// Map the engine's resolution onto the real drawable (uniform scale, centered) and clear the bars.
- (void)updateSurfaceMapping {
    float engine_width = 0;
    float engine_height = 0;
    game32_window_size(game_cpu, &engine_width, &engine_height);
    if (engine_width < 1 || engine_height < 1)
        return;
    NSSize drawable = [self convertSizeToBacking:self.bounds.size];
    float scale = (float)MIN(drawable.width / engine_width, drawable.height / engine_height);
    gl_win_scale = scale;
    gl_win_off_x = (float)((drawable.width - engine_width * scale) / 2);
    gl_win_off_y = (float)((drawable.height - engine_height * scale) / 2);
    host_back_w = (int)drawable.width;
    host_back_h = (int)drawable.height;
    if (host_gl_offthread)
        return;   // the render thread owns the context: no GL from here
    // clear the bars without disturbing GL state the engine has cached
    GLint framebuffer = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
    GLint viewport[4];
    glGetIntegerv(GL_VIEWPORT, viewport);
    GLfloat clear_color[4];
    glGetFloatv(GL_COLOR_CLEAR_VALUE, clear_color);
    GLboolean scissor_on = glIsEnabled(GL_SCISSOR_TEST), color_mask[4];
    glGetBooleanv(GL_COLOR_WRITEMASK, color_mask);
    if (framebuffer)
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(1, 1, 1, 1);
    glViewport(0, 0, (GLsizei)drawable.width, (GLsizei)drawable.height);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glClearColor(clear_color[0], clear_color[1], clear_color[2], clear_color[3]);
    glColorMask(color_mask[0], color_mask[1], color_mask[2], color_mask[3]);
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    if (scissor_on)
        glEnable(GL_SCISSOR_TEST);
    if (framebuffer)
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)framebuffer);
}

// Follow the game's own fullscreen setting (only when it changes, so the green button keeps working).
- (void)followEngineFullscreen {
    static int last_windowed = -1;
    int windowed = game32_windowed(game_cpu);
    if (windowed == last_windowed)
        return;
    BOOL is_fullscreen = (self.window.styleMask & NSWindowStyleMaskFullScreen) != 0;
    if (last_windowed != -1 && windowed == is_fullscreen)
        [self.window toggleFullScreen:nil];
    else if (last_windowed == -1 && !windowed && !is_fullscreen)
        [self.window toggleFullScreen:nil];
    last_windowed = windowed;
}

// The engine's resolution is in backing pixels: on a Retina display the window is half that in points.
// If it still does not fit the screen, scale it down (keeping aspect): the engine's viewport is mapped onto the
// smaller surface.
- (void)fitWindowToEngineWidth:(float)width height:(float)height {
    NSWindow *window = [self window];
    window.contentAspectRatio = NSMakeSize(width, height);
    if (window.styleMask & NSWindowStyleMaskFullScreen)
        return;   // fullscreen: the mapping handles it
    CGFloat scale = window.backingScaleFactor > 0 ? window.backingScaleFactor : 1;
    NSSize points = NSMakeSize(width / scale, height / scale);
    NSRect visible = (window.screen ?: [NSScreen mainScreen]).visibleFrame;
    NSRect frame = [window frameRectForContentRect:NSMakeRect(0, 0, points.width, points.height)];
    CGFloat chrome = frame.size.height - points.height;
    CGFloat shrink = MIN(1.0, MIN(visible.size.width / points.width, (visible.size.height - chrome) / points.height));
    points.width *= shrink;
    points.height *= shrink;
    [window setContentSize:points];
    if (shrink < 1)
        fprintf(stderr, "[host] %gx%g does not fit the screen; window scaled by %.2f\n", width, height, shrink);
    [window center];
    // tell the GL context its surface changed size now (locked override below), not at some later moment
    [self update];
    [self updateTrackingAreas];
    [window invalidateCursorRectsForView:self];
}

// ---- mouse ----
extern volatile int rt_mouse_detached;
// Mouse look: macOS does not reliably keep the pointer frozen while it is detached from the mouse (the game sets
// that from its own thread), so the hidden pointer drifts off the window and a click then lands on another app,
// which deactivates the game (pause menu) and makes menu clicks miss. While detached and active, pin the pointer
// to the window centre; movement still arrives through the event deltas.
static void confine_pointer(NSWindow *window) {
    if (!rt_mouse_detached || !window || ![window isKeyWindow] || ![NSApp isActive])
        return;
    static BOOL once;
    if (!once) {
        once = YES;
        CGEventSourceRef source = CGEventSourceCreate(kCGEventSourceStateCombinedSessionState);
        if (source) {
            CGEventSourceSetLocalEventsSuppressionInterval(source, 0.0);
            CFRelease(source);
        }
    }
    NSRect frame = [window frame];
    NSScreen *main_screen = [[NSScreen screens] firstObject];
    // still well inside
    if (NSPointInRect([NSEvent mouseLocation], NSInsetRect(frame, frame.size.width / 4, frame.size.height / 4)))
        return;
    // CG global coordinates: top-left origin
    CGPoint centre = CGPointMake(NSMidX(frame), NSMaxY([main_screen frame]) - NSMidY(frame));
    host_mouse_warp(centre.x, centre.y);
    host_mouse_follow(0);
}
- (void)moveTo:(NSEvent *)event {
    if (scripted())
        return;
    confine_pointer([self window]);
    NSPoint point = [self convertPoint:[event locationInWindow] fromView:nil];
    NSPoint pixel = [self convertPointToBacking:point];   // engine coordinates are backing pixels
    NSSize size = [self convertSizeToBacking:self.bounds.size];
    float lx = (float)((pixel.x - gl_win_off_x) / gl_win_scale),
          ly = (float)((size.height - pixel.y - gl_win_off_y) / gl_win_scale);
    game32_mouse_move(game_cpu, lx, ly);
    NSEventType type = [event type];
    if (type == NSEventTypeMouseMoved || type == NSEventTypeLeftMouseDragged || type == NSEventTypeRightMouseDragged ||
        type == NSEventTypeOtherMouseDragged)
        rt_carbon_mouse(type == NSEventTypeMouseMoved ? 5 : 6, lx, ly, (float)[event deltaX], (float)[event deltaY],
                        (int)[event buttonNumber], 0, 0, carbon_mods([event modifierFlags]));
    last_lx = lx;
    last_ly = ly;
    rt_mouse_state(lx, ly, (uint32_t)[NSEvent pressedMouseButtons] & 7);
}
- (void)mouseMoved:(NSEvent *)event {
    [self moveTo:event];
}
- (void)mouseDragged:(NSEvent *)event {
    [self moveTo:event];
}
- (void)rightMouseDragged:(NSEvent *)event {
    [self moveTo:event];
}
- (void)otherMouseDragged:(NSEvent *)event {
    [self moveTo:event];
}
- (void)button:(int)button down:(BOOL)down event:(NSEvent *)event {
    if (scripted())
        return;
    [self moveTo:event];
    if (down && capture_armed) {
        capture_armed = 0;
        host_capture_request = 1;
    }
    game32_mouse_button(game_cpu, button, down, (int)[event clickCount]);
    rt_carbon_mouse(down ? 1 : 2, last_lx, last_ly, 0, 0, button, (int)[event clickCount], 0,
                    carbon_mods([event modifierFlags]));
    {
        uint32_t bit = button == 0 ? 1 : button == 1 ? 2 : 4;
        static uint32_t buttons_down;
        buttons_down = down ? (buttons_down | bit) : (buttons_down & ~bit);
        rt_mouse_state(last_lx, last_ly, buttons_down);
    }
}
- (void)mouseDown:(NSEvent *)event {
    [self button:0 down:YES event:event];
}
- (void)mouseUp:(NSEvent *)event {
    [self button:0 down:NO event:event];
}
- (void)rightMouseDown:(NSEvent *)event {
    [self button:1 down:YES event:event];
}
- (void)rightMouseUp:(NSEvent *)event {
    [self button:1 down:NO event:event];
}
- (void)otherMouseDown:(NSEvent *)event {
    [self button:2 down:YES event:event];
}
- (void)otherMouseUp:(NSEvent *)event {
    [self button:2 down:NO event:event];
}
- (void)scrollWheel:(NSEvent *)event {
    if (scripted())
        return;
    float delta = (float)[event deltaY];
    if ((int)delta) {
        game32_wheel(game_cpu, (int)delta);
        rt_carbon_mouse(10, last_lx, last_ly, 0, 0, 0, 0, (int)delta, carbon_mods([event modifierFlags]));
    }
}
- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    for (NSTrackingArea *area in self.trackingAreas)
        [self removeTrackingArea:area];
    [self addTrackingArea:[[NSTrackingArea alloc] initWithRect:self.bounds
                                                       options:NSTrackingMouseEnteredAndExited | NSTrackingMouseMoved |
                                                               NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect
                                                         owner:self
                                                      userInfo:nil]];
}
// Games of this era draw their own cursor: over the game view the macOS pointer is invisible, unless the game
// asked for the system cursor (host_show_cursor). macOS restores the pointer outside the view.
- (void)resetCursorRects {
    [self addCursorRect:self.bounds cursor:game_wants_system_cursor ? [NSCursor arrowCursor] : blank_cursor()];
}

// ---- keyboard ----
- (uint32_t)keyChar:(NSEvent *)event {
    NSString *characters = [event charactersIgnoringModifiers];
    return characters.length ? (uint32_t)[characters characterAtIndex:0] : 0;
}
- (void)keyDown:(NSEvent *)event {
    if (scripted() || [event isARepeat])
        return;
    // F12 and F9 belong to the game unless the overlay (RT32_HUD set) or MetalFX (rt32_game.metalfx) is in use
    if ([event keyCode] == 111 && getenv("RT32_HUD")) {   // F12: performance overlay
        hud_toggle();
        return;
    }
    if ([event keyCode] == 101 && rt32_game.metalfx) {
        host_mfx_off = !host_mfx_off;
        fprintf(stderr, "[mfx] F9: switched to %s at present #%d\n", host_mfx_off ? "PLAIN STRETCH" : "METALFX",
                host_present_count);
        return;
    }
    // backslash: arm capture
    if ([event keyCode] == 42 && getenv("RT32_DUMP_TARGETS")) {
        capture_armed = 1;
        fprintf(stderr, "[host] capture armed (next Return or click)\n");
        NSBeep();
        return;
    }
    if (capture_armed && [event keyCode] == 36) {
        capture_armed = 0;
        host_capture_request = 1;
    }
    rt_hid_key_event([event keyCode], 1);
    {
        NSString *characters = [event characters];
        rt_carbon_key([event keyCode], characters.length ? (uint8_t)[characters characterAtIndex:0] : 0,
                      carbon_mods([event modifierFlags]), 1);
    }
    game32_key(game_cpu, 1, [self keyChar:event], (uint32_t)[event modifierFlags]);
}
- (void)keyUp:(NSEvent *)event {
    if (scripted())
        return;
    rt_hid_key_event([event keyCode], 0);
    {
        NSString *characters = [event characters];
        rt_carbon_key([event keyCode], characters.length ? (uint8_t)[characters characterAtIndex:0] : 0,
                      carbon_mods([event modifierFlags]), 0);
    }
    game32_key(game_cpu, 0, [self keyChar:event], (uint32_t)[event modifierFlags]);
}
- (void)flagsChanged:(NSEvent *)event {
    if (scripted())
        return;
    static BOOL was_down[3];
    NSEventModifierFlags flags = [event modifierFlags];
    const NSEventModifierFlags mask[3] = { NSEventModifierFlagShift, NSEventModifierFlagControl,
                                           NSEventModifierFlagOption };
    for (int i = 0; i < 3; i++) {
        BOOL now = (flags & mask[i]) != 0;
        if (now != was_down[i]) {
            game32_modifier(game_cpu, i, now);
            was_down[i] = now;
            rt_hid_key_event((uint16_t)[event keyCode], now);
        }
    }
}

// AppKit calls these on the main thread whenever the surface changes. Serialise with the render thread's GL calls.
- (void)update {
    if (host_ctx)
        CGLLockContext(host_ctx);
    [super update];
    if (host_ctx)
        CGLUnlockContext(host_ctx);
}
- (void)reshape {
    if (host_ctx)
        CGLLockContext(host_ctx);
    [super reshape];
    if (host_ctx)
        CGLUnlockContext(host_ctx);
}
- (void)drawRect:(NSRect)dirty_rect {
    if (!host_gl_offthread)
        [self frameStep];
}
- (void)frameStep {
    if (!host_gl_offthread)
        [[self openGLContext] makeCurrentContext];
    {   // tell the game when its window gains or loses focus (it enables mouse input only while active)
        extern void rt_carbon_window(int active);
        static int was_active = -1;
        // a scripted run (RT32_INPUT) counts as focused, so unattended measurement runs behave
        // the same whether or not macOS let the window come to the front.
        int active = scripted() || ([NSApp isActive] && [[self window] isKeyWindow]);
        if (active != was_active) {
            rt_carbon_window(active);
            was_active = active;
        }
    }
    if (game32_quit_requested(game_cpu)) {
        [NSApp terminate:nil];
        return;
    }
    {   // follow resolution changes made in the game's settings
        float width = 0;
        float height = 0;
        game32_window_size(game_cpu, &width, &height);
        static float last_width;
        static float last_height;
        if (width >= 320 && height >= 200 && (width != last_width || height != last_height)) {
            last_width = width;
            last_height = height;
            fprintf(stderr, "[host] engine resolution -> %gx%g\n", width, height);
            [self fitWindowToEngineWidth:width height:height];
        }
    }
    {
        static int frames;
        if ((frames++ % 60) == 0) {   // keep the refresh step of the window's current screen up to date
            NSScreen *screen = self.window.screen ?: [NSScreen mainScreen];
            if (@available(macOS 12.0, *)) {   // NSScreen's refresh interval exists from macOS 12
                if (screen.minimumRefreshInterval > 0)
                    host_screen_step_ms = (float)(screen.minimumRefreshInterval * 1000.0);
            }
            if (@available(macOS 14.0, *)) {
                float top = (float)screen.maximumFramesPerSecond;
                if (top < 60)
                    top = 60;
                if (host_pace_link && top != host_pace_top) {   // moved to a faster or slower screen
                    ((CADisplayLink *)host_pace_link).preferredFrameRateRange = CAFrameRateRangeMake(30, top, top);
                    host_pace_top = top;
                    fprintf(stderr, "[host] frame pacing: now up to %.0f fps (%s)\n", top,
                            screen.localizedName.UTF8String);
                }
            }
        }
    }
    [self updateSurfaceMapping];
    [self followEngineFullscreen];
    rt_hid_pump(game_cpu);   // keyboard as HID values, for games that read IOHIDManager
    game32_frame(game_cpu);
    if (game32_quit_requested(game_cpu))
        [NSApp terminate:nil];
    [self afterFrame];
}

- (void)scriptedInput:(int)frame {
    const char *spec = getenv("RT32_INPUT");
    if (!spec)
        return;
    char steps[1024];
    snprintf(steps, sizeof steps, "%s", spec);
    for (char *save = NULL, *step = strtok_r(steps, ";", &save); step; step = strtok_r(NULL, ";", &save)) {
        int at_frame = atoi(step);
        char *action = strchr(step, ':');
        if (at_frame != frame || !action)
            continue;
        action++;
        if (!strncmp(action, "move:", 5)) {
            float x = 0;
            float y = 0;
            sscanf(action + 5, "%f,%f", &x, &y);
            game32_mouse_move(game_cpu, x, y);
        } else if (!strcmp(action, "down"))
            game32_mouse_button(game_cpu, 0, 1, 1);
        else if (!strcmp(action, "up"))
            game32_mouse_button(game_cpu, 0, 0, 1);
        else if (!strcmp(action, "click")) {
            game32_mouse_button(game_cpu, 0, 1, 1);
            game32_mouse_button(game_cpu, 0, 0, 1);
        }
        // Carbon mouse move to engine coordinates x,y (with the delta from the last one)
        else if (!strncmp(action, "cmove:", 6)) {
            float x = 0;
            float y = 0;
            sscanf(action + 6, "%f,%f", &x, &y);
            rt_carbon_mouse(5, x, y, x - last_lx, y - last_ly, 0, 0, 0, 0);
            last_lx = x;
            last_ly = y;
            rt_mouse_state(x, y, 0);
        } else if (!strncmp(action, "cclick", 6)) {
            rt_carbon_mouse(1, last_lx, last_ly, 0, 0, 0, 1, 0, 0);
            rt_carbon_mouse(2, last_lx, last_ly, 0, 0, 0, 1, 0, 0);
        }
        // macOS virtual key code: held down for 6 frames (pollers need to see it)
        else if (!strncmp(action, "hidkey:", 7)) {
            static uint16_t held_key;
            held_key = (uint16_t)strtoul(action + 7, NULL, 0);
            rt_hid_key_event(held_key, 1);
            uint8_t character = held_key == 36 ? 13 : held_key == 49 ? ' ' : held_key == 53 ? 27 : 0;
            rt_carbon_key(held_key, character, 0, 1);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
                rt_hid_key_event(held_key, 0);
                rt_carbon_key(held_key, character, 0, 0);
            });
        } else if (!strncmp(action, "pad:", 4)) {
            // controller buttons (XInput bits, e.g. 0x1000 = A) held for 12 polls
            host_pad_script((uint16_t)strtoul(action + 4, NULL, 0), 12);
        } else if (!strncmp(action, "key:", 4)) {
            uint32_t key = (uint32_t)(action[4] == '#' ? strtoul(action + 5, NULL, 0) : (uint8_t)action[4]);
            game32_key(game_cpu, 1, key, 0);
            game32_key(game_cpu, 0, key, 0);
        }
        fprintf(stderr, "[host] frame %d: input %s\n", frame, action);
    }
}

- (void)afterFrame {
    static int frame = 0;
    frame++;
    [self scriptedInput:frame];
    if (getenv("RT32_TRACE_GL"))
        fprintf(stderr, "[host] ---- end of frame %d ----\n", frame);
    const char *shots = getenv("RT32_SHOT");
    if (shots) {
        char key[32];
        snprintf(key, sizeof key, ",%d,", frame);
        char list[512];
        snprintf(list, sizeof list, ",%s,", shots);
        if (strstr(list, key)) {
            NSSize size = [self convertSizeToBacking:self.bounds.size];
            int width = (int)size.width, height = (int)size.height;
            unsigned char *pixels = malloc((size_t)width * height * 4);
            glReadBuffer(GL_FRONT);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
            NSBitmapImageRep *bitmap = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL
                                                                               pixelsWide:width
                                                                               pixelsHigh:height
                                                                            bitsPerSample:8
                                                                          samplesPerPixel:4
                                                                                 hasAlpha:YES
                                                                                 isPlanar:NO
                                                                           colorSpaceName:NSDeviceRGBColorSpace
                                                                              bytesPerRow:width * 4
                                                                             bitsPerPixel:32];
            for (int y = 0; y < height; y++) {   // flip and force opaque
                unsigned char *to_row = bitmap.bitmapData + (size_t)y * width * 4,
                              *from_row = pixels + (size_t)(height - 1 - y) * width * 4;
                memcpy(to_row, from_row, (size_t)width * 4);
                for (int x = 0; x < width; x++)
                    to_row[4 * x + 3] = 255;
            }
            NSString *path = [NSString stringWithFormat:@"shot_%d.png", frame];
            NSString *folder = getenv("RT32_SHOT_DIR") ? @(getenv("RT32_SHOT_DIR")) : @".";
            [[bitmap representationUsingType:NSBitmapImageFileTypePNG
                                  properties:@{}] writeToFile:[folder stringByAppendingPathComponent:path]
                                                   atomically:YES];
            fprintf(stderr, "[host] wrote %s (%dx%d)\n", path.UTF8String, width, height);
            free(pixels);
        }
    }
    const char *exit_after = getenv("RT32_EXIT_AFTER");
    if (exit_after && frame >= atoi(exit_after)) {
        fprintf(stderr, "[host] exiting after %d frames\n", frame);
        exit(0);
    }
}
@end

@interface RT32AppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property(strong) NSWindow *window;
@end
@implementation RT32AppDelegate
- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    NSOpenGLPixelFormatAttribute attributes[] = { NSOpenGLPFAOpenGLProfile,
                                                  game32_gl_profile ? (NSOpenGLPixelFormatAttribute)game32_gl_profile
                                                                    : NSOpenGLProfileVersionLegacy,
                                                  NSOpenGLPFADoubleBuffer,
                                                  NSOpenGLPFAAccelerated,
                                                  NSOpenGLPFAColorSize,
                                                  24,
                                                  NSOpenGLPFAAlphaSize,
                                                  8,
                                                  NSOpenGLPFADepthSize,
                                                  24,
                                                  NSOpenGLPFAStencilSize,
                                                  8,
                                                  0 };
    NSOpenGLPixelFormat *pixel_format = [[NSOpenGLPixelFormat alloc] initWithAttributes:attributes];
    NSRect frame =
        NSMakeRect(0, 0, rt32_game.width > 0 ? rt32_game.width : 1024, rt32_game.height > 0 ? rt32_game.height : 768);
    self.window = [[NSWindow alloc]
        initWithContentRect:frame
                  styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable
                    backing:NSBackingStoreBuffered
                      defer:NO];
    self.window.title = @(rt32_game.name ? rt32_game.name : "Game");
    self.window.delegate = self;
    self.window.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
    self.window.styleMask |= NSWindowStyleMaskResizable;
    RT32View *view = [[RT32View alloc] initWithFrame:frame pixelFormat:pixel_format];
    view.wantsBestResolutionOpenGLSurface = YES;   // full-resolution GL surface; engine sizes are backing pixels
    self.window.contentView = view;
    [self.window center];
    [self.window makeKeyAndOrderFront:nil];
    [self.window makeFirstResponder:view];
    game_view = view;
    mfx_make_view(view);
    {
        const char *hud = getenv("RT32_HUD");
        if (hud && atoi(hud))
            hud_toggle();
    }
    self.window.acceptsMouseMovedEvents = YES;
    [NSApp activateIgnoringOtherApps:YES];
}
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)application {
    return YES;
}
@end

// The user's copy of the original Mac game. Remembered once chosen.
static NSString *bundle_exe(NSString *app_path) {
    return [app_path
        stringByAppendingPathComponent:[@"Contents/MacOS" stringByAppendingPathComponent:@(rt32_game.exe_name)]];
}
static BOOL valid_game(NSString *app_path) {
    return [[NSFileManager defaultManager] fileExistsAtPath:bundle_exe(app_path)];
}
static NSString *find_game(void) {
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    NSString *saved = [defaults stringForKey:@"GamePath"];
    if (saved && valid_game(saved))
        return saved;
    if (rt32_game.steam_folder) {
        NSString *relative = [NSString stringWithFormat:@"Library/Application Support/Steam/steamapps/common/%s/%s",
                                                        rt32_game.steam_folder, rt32_game.app_bundle];
        NSString *steam = [NSHomeDirectory() stringByAppendingPathComponent:relative];
        if (valid_game(steam)) {
            [defaults setObject:steam forKey:@"GamePath"];
            return steam;
        }
    }
    char title[256];
    char text[512];
    snprintf(title, sizeof title, "Locate %s", rt32_game.name);
    snprintf(text, sizeof text, "Choose %s from your installation of %s.", rt32_game.app_bundle, rt32_game.name);
    HostAlert locate = { .title = title, .text = text };
    host_alert(&locate);
    char *chosen = host_choose_file("app", 0);
    if (!chosen)
        return nil;
    NSString *path = [NSString stringWithUTF8String:chosen];
    free(chosen);
    if (!valid_game(path)) {
        snprintf(title, sizeof title, "That is not the Mac version of %s.", rt32_game.name);
        HostAlert wrong = { .title = title };
        host_alert(&wrong);
        return nil;
    }
    [defaults setObject:path forKey:@"GamePath"];
    return path;
}

// version check. A recompiled port only fits the exact executable it was generated from: the
// translated code, the function list and every hard-coded address are positions inside that file. With any other
// build (another store's version, a patch) it would start and then fail in confusing ways, so compare the file's
// SHA-256 with the one the game project declares (rt32_game.exe_sha256) and stop with a clear message if it differs.
// Returns 1 to continue. RT32_SKIP_VERSION_CHECK=1 skips it (for experiments with other builds).
static int check_game_binary(const char *path, BOOL interactive) {
    if (!rt32_game.exe_sha256 || getenv("RT32_SKIP_VERSION_CHECK"))
        return 1;
    FILE *file = fopen(path, "rb");
    if (!file)
        return 1;   // not readable: the loader reports that in its own words
    CC_SHA256_CTX hash;
    CC_SHA256_Init(&hash);
    static unsigned char block[1 << 20];
    size_t got;
    unsigned long long total = 0;
    while ((got = fread(block, 1, sizeof block, file)) > 0) {
        CC_SHA256_Update(&hash, block, (CC_LONG)got);
        total += got;
    }
    fclose(file);
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &hash);
    char hex[2 * CC_SHA256_DIGEST_LENGTH + 1];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++)
        snprintf(hex + 2 * i, 3, "%02x", digest[i]);
    const char *version = rt32_game.exe_version ? rt32_game.exe_version : rt32_game.name;
    if (!strcasecmp(hex, rt32_game.exe_sha256)) {
        fprintf(stderr, "[host] game executable verified: %s (sha256 %.16s..., %llu bytes)\n", version, hex, total);
        return 1;
    }
    fprintf(stderr,
            "[host] WRONG GAME VERSION: %s\n[host]   this port was built for: %s\n[host]   expected sha256 %s\n"
            "[host]   found    sha256 %s (%llu bytes)\n[host]   RT32_SKIP_VERSION_CHECK=1 starts it anyway (it will "
            "very likely crash)\n",
            path, version, rt32_game.exe_sha256, hex, total);
    if (interactive) {
        char title[256];
        char text[4096];
        snprintf(title, sizeof title, "This copy of %s is a different version", rt32_game.name);
        snprintf(text, sizeof text,
                 "This port only works with one exact build of the game:\n%s\n\nThe copy at\n%s\nis a different "
                 "build (another store's version, or a newer or older patch), so the port cannot run it.\n\n"
                 "Details are in the log file.",
                 version, path);
        HostAlert alert = { .style = HOST_ALERT_CRITICAL,
                            .title = title,
                            .text = text,
                            .buttons = (const char *const[]){ "Quit" },
                            .button_count = 1 };
        host_alert(&alert);
        [[NSUserDefaults standardUserDefaults] removeObjectForKey:@"GamePath"];   // ask again next time
    }
    return 0;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        const char *binary = argc > 2 && argv[1][0] != '-' ? argv[1] : NULL;
        const char *resources = argc > 2 && argv[1][0] != '-' ? argv[2] : NULL;
        static char binary_path[2048];
        if (!binary || !resources) {
            // Launched as an app: log to ~/Library/Logs and locate the user's copy of the game.
            if (!isatty(2)) {
                NSString *log = [NSHomeDirectory()
                    stringByAppendingPathComponent:[NSString stringWithFormat:@"Library/Logs/%s.log",
                                                                              rt32_game.log_name ? rt32_game.log_name
                                                                                                 : "recomp32"]];
                freopen(log.UTF8String, "w", stderr);
                freopen(log.UTF8String, "a", stdout);
                // a freeze must not lose the last lines
                setvbuf(stdout, NULL, _IONBF, 0);
                setvbuf(stderr, NULL, _IONBF, 0);
            }
            NSString *game = find_game();
            if (!game)
                return 1;
            snprintf(binary_path, sizeof binary_path, "%s", bundle_exe(game).UTF8String);
            snprintf(resources_dir, sizeof resources_dir, "%s/Contents/Resources", game.UTF8String);
            binary = binary_path;
        } else
            snprintf(resources_dir, sizeof resources_dir, "%s", resources);
        if (!check_game_binary(binary, argc <= 2 || argv[1][0] == '-'))
            return 1;
        game_cpu = rt_init(binary);
        if (chdir(resources_dir)) {
            perror(resources_dir);
            return 1;
        }
        // Steam games ship steam_appid.txt next to the executable
        char appid_path[2048];
        snprintf(appid_path, sizeof appid_path, "%s/../MacOS/steam_appid.txt", resources_dir);
        FILE *file = fopen(appid_path, "r");
        unsigned id = 0;
        if (file) {
            if (fscanf(file, "%u", &id) != 1)
                id = 0;
            fclose(file);
        }
        steam_set_app_id(id);
        for (int i = 0; i < ngmodinit; i++) {
            uint32_t arguments[4] = { 0, 0, 0, 0 };
            guest_call(game_cpu, gmodinit[i], 4, arguments);
        }

        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        RT32AppDelegate *delegate = [RT32AppDelegate new];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
