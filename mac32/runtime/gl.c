#include <math.h>
#include <unistd.h>
#define GL_DO_NOT_WARN_IF_MULTI_GL_VERSION_HEADERS_INCLUDED
// Hand-written OpenGL shims: pointer translation, buffer mapping, strings, CGL/AGL queries,
// and the renderer's Objective-C bridge (Present / VRAM).
#define GL_SILENCE_DEPRECATION
#include "rt.h"
#include "tables.h"
#include "game32.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <OpenGL/gl.h>
#include <OpenGL/glext.h>
#include <OpenGL/gl3.h>
#include <OpenGL/OpenGL.h>

#define RET(v) (c->eax = (uint32_t)(v))

static int gl_tracing = -1;
volatile uint32_t gl_calls_frame;
volatile uint32_t gl_draws_frame;
// per-frame histogram of GL entry points (RT32_GL_HIST=<present#>: printed at that present)
static const char *gl_hist_name[512];
static uint32_t gl_hist_calls[512];
static uint64_t gl_hist_ticks[512];
static int gl_hist_cur = -1;
#include "host/time.h"
void gl_hist_dump(int frame) {   // sorted by host time spent inside the call (generated wrappers only)
    HostTickLength tick_length = host_tick_length();
    int order[512];
    int count = 0;
    for (int i = 0; i < 512; i++)
        if (gl_hist_name[i] && gl_hist_calls[i])
            order[count++] = i;
    for (int rank = 0; rank < count; rank++)
        for (int other = rank + 1; other < count; other++)
            if (gl_hist_ticks[order[other]] > gl_hist_ticks[order[rank]]) {
                int swap = order[rank];
                order[rank] = order[other];
                order[other] = swap;
            }
    double total_ms = 0;
    for (int rank = 0; rank < count; rank++)
        total_ms += (double)gl_hist_ticks[order[rank]] * tick_length.numer / tick_length.denom / 1e6;
    fprintf(stderr, "[glhist] frame %d: %.2f ms inside generated GL calls\n", frame, total_ms);
    for (int rank = 0; rank < count; rank++) {
        int i = order[rank];
        double ms = (double)gl_hist_ticks[i] * tick_length.numer / tick_length.denom / 1e6;
        fprintf(stderr, "[glhist] %6u calls %8.3f ms %7.2f us/call  %s\n", gl_hist_calls[i], ms,
                ms * 1000.0 / gl_hist_calls[i], gl_hist_name[i]);
    }
}
void gl_hist_reset(void) {
    memset(gl_hist_calls, 0, sizeof gl_hist_calls);
    memset(gl_hist_ticks, 0, sizeof gl_hist_ticks);
}
// RT32_GL_CHECK=1: report GL errors (attributed to the previous call) and incomplete draw framebuffers
static int gl_check = -1;
static const char *gl_prev;
static void gl_check_step(const char *name) {
    if (gl_check < 0)
        gl_check = getenv("RT32_GL_CHECK") != NULL;
    if (!gl_check)
        return;
    static int budget = 300;
    if (gl_prev && budget > 0) {
        GLenum error = glGetError();
        if (error) {
            budget--;
            fprintf(stderr, "[glerr] 0x%x after %s\n", error, gl_prev);
        }
    }
    if (name[2] == 'D' && name[3] == 'r' && (name[6] == 'E' || name[6] == 'A') && budget > 0) {
        GLenum status = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER);
        if (status != GL_FRAMEBUFFER_COMPLETE) {
            GLint framebuffer = 0;
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
            budget--;
            GLint color_type = 0;
            GLint color_object = 0;
            GLint depth_type = 0;
            GLint depth_object = 0;
            if (framebuffer) {
                glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                                      GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &color_type);
                glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                                      GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &color_object);
                glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                                      GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &depth_type);
                glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                                      GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &depth_object);
            }
            fprintf(stderr,
                    "[glfbo] %s with draw fbo %d status 0x%x (color0 type 0x%x obj %d, depth type 0x%x obj %d)\n", name,
                    framebuffer, status, color_type, color_object, depth_type, depth_object);
            glGetError();
        }
    }
    gl_prev = name;
}
// RT32_GL_SAMPLES=<present#>: during the frame that ends with that present, wrap every draw in a
// GL_SAMPLES_PASSED query and log (draw, fbo, program, samples): tells "pixels written" from "geometry lost"
volatile int gl_samples_active;
uint32_t gl_samp_tex[64];
uint32_t gl_samp_prog[64];
int gl_samp_ntex;
static GLuint samp_query;
static int samp_pending;
static int samp_draw;   // number of draws sampled so far
static const char *samp_name;
static GLint samp_framebuffer;
static GLint samp_prog;
static GLint samp_color0;
static GLint samp_viewport[4];
static void gl_samples_step(const char *name) {
    if (samp_pending) {
        glEndQuery(GL_SAMPLES_PASSED);
        GLuint samples_passed = 0;
        glGetQueryObjectuiv(samp_query, GL_QUERY_RESULT, &samples_passed);
        GLenum error = glGetError();
        fprintf(stderr, "[samples] #%d %s fbo %d color0 %d vp %d,%d %dx%d prog %d -> %u%s\n", samp_draw, samp_name,
                samp_framebuffer, samp_color0, samp_viewport[0], samp_viewport[1], samp_viewport[2], samp_viewport[3],
                samp_prog, samples_passed, error ? " (query error)" : "");
        // RT32_GL_PROBE="x,y" (GL coordinates in the target): after each sampled draw, read that texel of colour
        // attachment 0 and log it when it changed, i.e. which draw last wrote that pixel and with what colour
        static int probe_x = -2;
        static int probe_y;
        if (probe_x == -2) {
            probe_x = -1;
            const char *spec = getenv("RT32_GL_PROBE");
            if (spec)
                sscanf(spec, "%d,%d", &probe_x, &probe_y);
        }
        if (probe_x >= 0 && samp_framebuffer && samples_passed) {
            GLint read_framebuffer = 0;
            GLint read_buffer = 0;
            glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_framebuffer);
            glGetIntegerv(GL_READ_BUFFER, &read_buffer);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)samp_framebuffer);
            glReadBuffer(GL_COLOR_ATTACHMENT0);
            GLint pack_buffer = 0;
            glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack_buffer);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            float texel[4] = { 0 };
            glReadPixels(probe_x, probe_y, 1, 1, GL_RGBA, GL_FLOAT, texel);
            glGetError();
            glBindBuffer(GL_PIXEL_PACK_BUFFER, (GLuint)pack_buffer);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)read_framebuffer);
            glReadBuffer((GLenum)read_buffer);
            static float last_texel[4];
            static GLint last_framebuffer;
            if (last_framebuffer != samp_framebuffer || memcmp(last_texel, texel, sizeof texel)) {
                fprintf(stderr, "[probe] #%d prog %d target tex %d: (%g, %g, %g, %g)\n", samp_draw, samp_prog,
                        samp_color0, texel[0], texel[1], texel[2], texel[3]);
                memcpy(last_texel, texel, sizeof texel);
                last_framebuffer = samp_framebuffer;
            }
        }
        // RT32_DIAG_FILMSTRIP=1 (diagnostic only): on the first sampled frame, after each draw into the scene
        // colour target (R11F_G11F_B10F, >= 1000 px wide) that changed pixels and used a different program
        // than the last snapshot, save that target at 1/3 size as film_f<frame>_<draw>_p<prog>.ppm in
        // RT32_SHOT_DIR, and log blend state.
        {
            static int film = -1;
            if (film < 0)
                film = getenv("RT32_DIAG_FILMSTRIP") != NULL;
            extern volatile int host_present_count;
            static int film_frame = -1;
            static GLint film_last_prog = -1;
            // a later capture films again
            if (film > 0 && film_frame >= 0 && host_present_count > film_frame + 60) {
                film_frame = -1;
                film_last_prog = -1;
            }
            if (film > 0 && samp_framebuffer && samples_passed && samp_color0 &&
                (film_frame < 0 || film_frame == host_present_count)) {
                GLint read_framebuffer = 0;
                GLint read_buffer = 0;
                glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_framebuffer);
                glGetIntegerv(GL_READ_BUFFER, &read_buffer);
                glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)samp_framebuffer);
                glReadBuffer(GL_COLOR_ATTACHMENT0);
                GLint red_bits = 0;
                GLint blue_bits = 0;
                GLint w = 0;
                GLint h = 0;
                glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                                      GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE, &red_bits);
                glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                                      GL_FRAMEBUFFER_ATTACHMENT_BLUE_SIZE, &blue_bits);
                w = samp_viewport[2];
                h = samp_viewport[3];
                if (red_bits == 11 && blue_bits == 10 && w >= 1000 && samp_prog != film_last_prog) {
                    if (film_frame < 0)
                        film_frame = host_present_count;
                    film_last_prog = samp_prog;
                    GLint pack_buffer = 0;
                    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack_buffer);
                    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
                    float *pixels = malloc((size_t)w * h * 12);
                    glPixelStorei(GL_PACK_ALIGNMENT, 1);
                    glReadPixels(samp_viewport[0], samp_viewport[1], w, h, GL_RGB, GL_FLOAT, pixels);
                    glGetError();
                    glBindBuffer(GL_PIXEL_PACK_BUFFER, (GLuint)pack_buffer);
                    int out_w = w / 3;
                    int out_h = h / 3;
                    char path[600];
                    // RT32_SHOT_DIR=folder: where screenshots and film strips are written (default: the current folder)
                    const char *dir = getenv("RT32_SHOT_DIR") ? getenv("RT32_SHOT_DIR") : ".";
                    snprintf(path, sizeof path, "%s/film_f%d_%05d_p%d.ppm", dir, film_frame, samp_draw, samp_prog);
                    FILE *file = fopen(path, "wb");
                    if (file) {
                        fprintf(file, "P6\n%d %d\n255\n", out_w, out_h);
                        for (int y = out_h - 1; y >= 0; y--)
                            for (int x = 0; x < out_w; x++) {
                                const float *source = pixels + ((size_t)(y * 3) * w + x * 3) * 3;
                                for (int ch = 0; ch < 3; ch++) {
                                    float value = source[ch];
                                    value = value / (1.0f + value);
                                    value = value < 0 ? 0 : value;
                                    value = sqrtf(value);
                                    fputc((int)(value * 255.0f + 0.5f), file);
                                }
                            }
                        fclose(file);
                    }
                    free(pixels);
                    GLint blend_enabled = glIsEnabled(GL_BLEND);
                    GLint src_rgb = 0;
                    GLint dst_rgb = 0;
                    GLint src_alpha = 0;
                    GLint dst_alpha = 0;
                    GLint equation_rgb = 0;
                    GLint equation_alpha = 0;
                    GLboolean color_mask[4] = { 0 };
                    glGetIntegerv(GL_BLEND_SRC_RGB, &src_rgb);
                    glGetIntegerv(GL_BLEND_DST_RGB, &dst_rgb);
                    glGetIntegerv(GL_BLEND_SRC_ALPHA, &src_alpha);
                    glGetIntegerv(GL_BLEND_DST_ALPHA, &dst_alpha);
                    glGetIntegerv(GL_BLEND_EQUATION_RGB, &equation_rgb);
                    glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &equation_alpha);
                    glGetBooleanv(GL_COLOR_WRITEMASK, color_mask);
                    fprintf(stderr,
                            "[film] f%d draw #%d prog %d (%u px) blend %d src %#x dst %#x srcA %#x dstA %#x eq %#x/%#x "
                            "mask %d%d%d%d\n",
                            film_frame, samp_draw, samp_prog, samples_passed, blend_enabled, src_rgb, dst_rgb,
                            src_alpha, dst_alpha, equation_rgb, equation_alpha, color_mask[0], color_mask[1],
                            color_mask[2], color_mask[3]);
                }
                glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)read_framebuffer);
                glReadBuffer((GLenum)read_buffer);
            }
        }
        samp_pending = 0;
    }
    if (!gl_samples_active)
        return;
    if (name[2] == 'D' && name[3] == 'r' && (name[6] == 'E' || name[6] == 'A')) {
        if (!samp_query)
            glGenQueries(1, &samp_query);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &samp_framebuffer);
        glGetIntegerv(GL_CURRENT_PROGRAM, &samp_prog);
        samp_color0 = 0;
        glGetIntegerv(GL_VIEWPORT, samp_viewport);
        if (samp_framebuffer)
            glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                                  GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &samp_color0);
        // remember each colour target drawn this frame, in first-use order (dumped by the host at present)
        if (samp_framebuffer) {
            GLint attachment_type = 0;
            glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                                  GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &attachment_type);
            if (attachment_type == GL_TEXTURE && samp_color0) {
                int seen = 0;
                for (int k = 0; k < gl_samp_ntex; k++)
                    if (gl_samp_tex[k] == (uint32_t)samp_color0)
                        seen = 1;
                if (!seen && gl_samp_ntex < 64) {
                    gl_samp_prog[gl_samp_ntex] = (uint32_t)samp_prog;
                    gl_samp_tex[gl_samp_ntex++] = (uint32_t)samp_color0;
                }
            }
        }
        glGetError();
        glBeginQuery(GL_SAMPLES_PASSED, samp_query);
        if (glGetError())
            return;
        samp_pending = 1;
        samp_draw++;
        samp_name = name;
        // RT32_GL_UBODUMP=<program>: at that program's draws, print its uniform blocks' current contents
        static int ubo_dump_program = -2;
        if (ubo_dump_program == -2)
            ubo_dump_program = getenv("RT32_GL_UBODUMP") ? atoi(getenv("RT32_GL_UBODUMP")) : -1;
        if (samp_prog == ubo_dump_program) {
            glEndQuery(GL_SAMPLES_PASSED);
            GLint block_count = 0;
            glGetProgramiv((GLuint)samp_prog, GL_ACTIVE_UNIFORM_BLOCKS, &block_count);
            for (GLint block = 0; block < block_count; block++) {
                char block_name[64] = "";
                glGetActiveUniformBlockName((GLuint)samp_prog, block, sizeof block_name, NULL, block_name);
                GLint binding = 0;
                GLint block_size = 0;
                GLint buf = 0;
                GLint start = 0;
                glGetActiveUniformBlockiv((GLuint)samp_prog, block, GL_UNIFORM_BLOCK_BINDING, &binding);
                glGetActiveUniformBlockiv((GLuint)samp_prog, block, GL_UNIFORM_BLOCK_DATA_SIZE, &block_size);
                glGetIntegeri_v(GL_UNIFORM_BUFFER_BINDING, binding, &buf);
                glGetIntegeri_v(GL_UNIFORM_BUFFER_START, binding, &start);
                fprintf(stderr, "[ubo] draw #%d prog %d block %d '%s' binding %d size %d -> buffer %d start %d\n",
                        samp_draw, samp_prog, block, block_name, binding, block_size, buf, start);
                if (buf && block_size > 0 && block_size <= 4096) {
                    GLint old_binding = 0;
                    glGetIntegerv(GL_UNIFORM_BUFFER_BINDING, &old_binding);
                    float values[1024];
                    glBindBuffer(GL_UNIFORM_BUFFER, buf);
                    glGetBufferSubData(GL_UNIFORM_BUFFER, start, block_size, values);
                    glBindBuffer(GL_UNIFORM_BUFFER, old_binding);
                    for (int k = 0; k < block_size / 16; k++)
                        fprintf(stderr, "[ubo]   [%d] %g %g %g %g\n", k, values[4 * k], values[4 * k + 1],
                                values[4 * k + 2], values[4 * k + 3]);
                }
            }
            GLint active_unit = 0;
            glGetIntegerv(GL_ACTIVE_TEXTURE, &active_unit);
            for (int unit = 0; unit < 8; unit++) {
                GLint texture = 0;
                GLint w = 0;
                GLint h = 0;
                GLint sampler = 0;
                glActiveTexture(GL_TEXTURE0 + unit);
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
                glGetIntegerv(GL_SAMPLER_BINDING, &sampler);
                glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
                glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &h);
                GLint base_level = 0;
                GLint max_level = 0;
                glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, &base_level);
                glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, &max_level);
                GLint swizzle[4] = { 0 };
                glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_RGBA, swizzle);
                fprintf(stderr, "[ubo] unit %d: tex %d (%dx%d) sampler %d levels %d..%d swizzle %x %x %x %x\n", unit,
                        texture, w, h, sampler, base_level, max_level, swizzle[0], swizzle[1], swizzle[2], swizzle[3]);
                if (texture && w > 0 && h > 0 && (size_t)w * h <= 4096 * 4096) {   // pixel stats of level 0
                    GLint format = 0;
                    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
                    GLint pack_buffer = 0;
                    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack_buffer);
                    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
                    float *pixels = malloc((size_t)w * h * 16);
                    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_FLOAT, pixels);
                    GLenum error = glGetError();
                    double lowest[4] = { 1e30, 1e30, 1e30, 1e30 };
                    double highest[4] = { -1e30, -1e30, -1e30, -1e30 };
                    double sum[4] = { 0 };
                    for (size_t k = 0; k < (size_t)w * h; k++)
                        for (int ch = 0; ch < 4; ch++) {
                            double value = pixels[4 * k + ch];
                            if (value < lowest[ch])
                                lowest[ch] = value;
                            if (value > highest[ch])
                                highest[ch] = value;
                            sum[ch] += value;
                        }
                    fprintf(stderr,
                            "[ubo]   fmt 0x%x err 0x%x  R %g..%g avg %g | G %g..%g avg %g | B %g..%g avg %g | A %g..%g "
                            "avg %g\n",
                            format, error, lowest[0], highest[0], sum[0] / (w * h), lowest[1], highest[1],
                            sum[1] / (w * h), lowest[2], highest[2], sum[2] / (w * h), lowest[3], highest[3],
                            sum[3] / (w * h));
                    free(pixels);
                    glBindBuffer(GL_PIXEL_PACK_BUFFER, pack_buffer);
                }
            }
            glActiveTexture((GLenum)active_unit);
            for (int unit = 0; unit < 8; unit++) {
                char uniform_name[32];
                snprintf(uniform_name, sizeof uniform_name, "samplerPS%d", unit);
                GLint location = glGetUniformLocation((GLuint)samp_prog, uniform_name);
                if (location < 0)
                    continue;
                GLint unit_index = -1;
                glGetUniformiv((GLuint)samp_prog, location, &unit_index);
                fprintf(stderr, "[ubo] %s -> unit %d\n", uniform_name, unit_index);
            }
            glGetError();
            glBeginQuery(GL_SAMPLES_PASSED, samp_query);
        }
    }
}

// Profiler support (RT32_PROF): time spent inside host GL calls made by the generated wrappers, and which guest
// CPU is currently inside one (read by the sampler in sys.c)
volatile CPU *gl_in_cpu;
volatile uint64_t gl_ticks_total;
static uint64_t gl_call_start;
static int gl_call_timing = 1;   // 0 with RT32_NO_CALL_TIMING=1 (set in gl_enter)
// once the game renders on its own thread, AppKit still updates the context's drawable from the main thread (window
// activation, resize, screen change). Seen as a crash in gldUpdateDrawFramebuffer during glBlitFramebuffer at startup
// (2 of ~6 runs). Each GL call now holds the context's CGL lock, and the main-thread update takes the same lock
// (host.m), so the two never overlap. The lock is never held across guest code, so it cannot deadlock.
#include <OpenGL/OpenGL.h>
extern void *host_cgl_context(void);
extern int host_gl_is_offthread(void);
static _Thread_local int gl_lock_depth;
void gl_ctx_lock(void) {
    static CGLContextObj context;
    if (!context) {
        if (!host_gl_is_offthread())
            return;
        context = (CGLContextObj)host_cgl_context();
        if (!context)
            return;
    }
    CGLLockContext(context);
    gl_lock_depth++;
}
void gl_ctx_unlock(void) {
    if (gl_lock_depth > 0) {
        gl_lock_depth--;
        CGLUnlockContext((CGLContextObj)host_cgl_context());
    }
}
static uint64_t gl_slow_limit;   // set on first use, see gl_slow_report below
void gl_enter(CPU *c) {
    if (__builtin_expect(gl_slow_limit == ~0ull, 0)) {
        HostTickLength tick_length = host_tick_length();
        const char *env = getenv("RT32_SLOWCALL_MS");   // default 8 ms; 0 turns the log off
        double ms = env ? atof(env) : 8.0;
        // RT32_NO_CALL_TIMING=1 skips the two clock reads around every GL call (about 0.2 ms per frame at ~23,000
        // calls). The frame probe then reports 0 ms inside GL calls, and [slowcall] / [hitch+] cannot name the call.
        gl_call_timing = !getenv("RT32_NO_CALL_TIMING");
        if (!gl_call_timing)
            ms = 0;
        gl_slow_limit = ms > 0 ? (uint64_t)(ms * 1e6 * tick_length.denom / tick_length.numer) : ~0ull - 1;
    }
    gl_ctx_lock();
    gl_in_cpu = c;
    if (gl_call_timing)
        gl_call_start = host_uptime_ticks();
}
// the slowest single GL call since the host last asked (frame probe in host.m). A hitch caused by
// the driver compiling a shader or pipeline shows up as one very long draw, link or compile call.
static _Thread_local const char *gl_cur_name = "";
// Any single call over 8 ms is logged with the shader program in use and how long ago that program was linked.
// "[slowcall] ... glDrawElements 41 ms, program 912 linked 0 frames ago" is the signature of a pipeline being built
// at first use: the kind of stall that warming shaders up ahead of time removes.
static uint64_t gl_slow_limit = ~0ull;
static int gl_prog_linked_at[65536];
static void gl_slow_report(uint64_t duration) {
    static int shown;
    extern volatile int host_present_count;
    static HostTickLength tick_length;
    if (!tick_length.denom)
        tick_length = host_tick_length();
    if (shown++ >= 600)
        return;
    GLint prog = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
    int linked_at = gl_prog_linked_at[prog & 0xFFFF];
    char age[48] = "link time unknown";
    if (linked_at)
        snprintf(age, sizeof age, "linked %d frames ago", host_present_count + 1 - linked_at);
    fprintf(stderr, "[slowcall] present #%d: %s %.1f ms, program %d %s\n", host_present_count, gl_cur_name,
            (double)duration * tick_length.numer / tick_length.denom / 1e6, prog, age);
}
volatile uint64_t gl_slow_ticks;
const char *volatile gl_slow_name = "";
void gl_leave(void) {
    if (gl_call_timing) {
        uint64_t duration = host_uptime_ticks() - gl_call_start;
        gl_ticks_total += duration;
        if (duration > gl_slow_ticks) {
            gl_slow_ticks = duration;
            gl_slow_name = gl_cur_name;
        }
        if (__builtin_expect(duration > gl_slow_limit, 0))
            gl_slow_report(duration);
        if (gl_hist_cur >= 0)
            gl_hist_ticks[gl_hist_cur] += duration;
    }
    gl_in_cpu = NULL;
    gl_ctx_unlock();
}
// RT32_GL_LEAN=1 (performance A/B): skip all per-call debug work (samples, checks, histogram, trace); keep only the
// per-frame call/draw counters used by the [perf] line
static int gl_lean = -1;
static int clamp_r11 = -1;
static int clamp_fb = -1;
static int clamp_flag;   // the bound draw framebuffer's colour target 0 is R11F_G11F_B10F
static unsigned clamp_gen;   // bumped on every framebuffer change
static unsigned clamp_gen_seen = ~0u;
// per program: uniform location (+1), last value set
static GLint clamp_loc[65536];
static signed char clamp_set[65536];
static void gl_clamp_r11_step(const char *name) {
    // glFramebufferTexture*/Renderbuffer
    if (name[2] == 'F' && name[3] == 'r' && name[4] == 'a' && name[5] == 'm' && name[11] != 'B') {
        clamp_gen++;
        return;
    }
    if (name[2] == 'B' && name[6] == 'F' && name[7] == 'r') {   // glBindFramebuffer
        clamp_gen++;
        return;
    }
    if (!(name[2] == 'D' && name[3] == 'r' && (name[6] == 'E' || name[6] == 'A')))
        return;   // only draws
    if (clamp_gen != clamp_gen_seen) {
        clamp_gen_seen = clamp_gen;
        GLint framebuffer = 0;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
        clamp_fb = framebuffer;
        clamp_flag = 0;
        if (framebuffer) {
            GLint attachment_type = 0;
            glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                                  GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &attachment_type);
            if (attachment_type) {
                GLint red_bits = 0;
                GLint blue_bits = 0;
                glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                                      GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE, &red_bits);
                glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                                      GL_FRAMEBUFFER_ATTACHMENT_BLUE_SIZE, &blue_bits);
                clamp_flag = (red_bits == 11 && blue_bits == 10);
            }
        }
        glGetError();
    }
    GLint prog = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
    if (prog <= 0 || prog >= 65536)
        return;
    if (!clamp_loc[prog])
        clamp_loc[prog] = glGetUniformLocation((GLuint)prog, "rt_clampneg") + 1;
    if (clamp_loc[prog] <= 0) {
        clamp_loc[prog] = -1;
        return;
    }
    int want = clamp_flag ? 1 : 0;
    if (clamp_set[prog] != want + 1) {
        glUniform1f(clamp_loc[prog] - 1, (float)want);
        clamp_set[prog] = (signed char)(want + 1);
    }
}
volatile uint32_t gl_tex_comp;
volatile uint32_t gl_tex_plain;
volatile uint32_t gl_tex_gen;
volatile uint32_t gl_tex_del;
void gl_trace(const char *name) {
    gl_cur_name = name;
    if (__builtin_expect(clamp_r11, 1)) {
        if (clamp_r11 < 0)
            clamp_r11 = getenv("RT32_CLAMP_R11") != NULL;
        if (clamp_r11 > 0)
            gl_clamp_r11_step(name);
    }
    if (__builtin_expect(gl_lean, 0)) {
        if (gl_lean < 0)
            gl_lean = getenv("RT32_GL_LEAN") != NULL;
        if (gl_lean > 0) {
            gl_calls_frame++;
            if (name[2] == 'D' && name[3] == 'r' && (name[6] == 'E' || name[6] == 'A'))
                gl_draws_frame++;
            return;
        }
    }
    gl_samples_step(name);
    gl_check_step(name);
    gl_calls_frame++;
    // texture traffic counters for the [perf] line (is the game streaming, thrashing, or idle?)
    // Read them like this while the camera is still: all near zero = settled. "created" about equal to "deleted" with
    // steady disk reads = thrashing (the texture pool is too small, so textures are thrown out and reloaded).
    // The call is recognised by letters at fixed positions in its name because this runs on every GL call and a
    // strcmp would cost more.
    {
        if (name[2] == 'C' && name[3] == 'o' && name[4] == 'm' && name[12] == 'T')
            gl_tex_comp++;   // glCompressedTex(Sub)Image*
        else if (name[2] == 'T' && name[3] == 'e' && name[4] == 'x' && (name[5] == 'I' || name[5] == 'S') &&
                 name[6] != 'o')
            gl_tex_plain++;   // glTex(Sub)Image*
        else if (name[2] == 'G' && name[3] == 'e' && name[4] == 'n' && name[5] == 'T')
            gl_tex_gen++;   // glGenTextures
        else if (name[2] == 'D' && name[3] == 'e' && name[8] == 'T' && name[9] == 'e')
            gl_tex_del++;   // glDeleteTextures
    }
    {
        unsigned i = (unsigned)(((uintptr_t)name >> 3) * 2654435761u) & 511;
        while (gl_hist_name[i] && gl_hist_name[i] != name)
            i = (i + 1) & 511;
        gl_hist_name[i] = name;
        gl_hist_calls[i]++;
        gl_hist_cur = (int)i;
    }
    if (name[2] == 'D' && name[3] == 'r' && (name[6] == 'E' || name[6] == 'A'))
        gl_draws_frame++;   // glDraw*
    // RT32_TRACE_GL=1: log every GL call, and whether the call before it raised an error
    if (gl_tracing < 0)
        gl_tracing = getenv("RT32_TRACE_GL") != NULL;
    if (gl_tracing) {
        GLenum error = glGetError();
        fprintf(stderr, "[gl] %s%s\n", name, error ? " (previous call raised an error)" : "");
    }
}

// RT32_TRACE_GLARGS=glTexImage2D,glTexParameteri,...: log selected calls with raw argument words
void gl_trace_args(const char *name, CPU *c, int nslots) {
    if (gl_lean > 0)
        return;
    static const char *selected = (const char *)-1;
    if (selected == (const char *)-1)
        selected = getenv("RT32_TRACE_GLARGS");
    if (!selected || !strstr(selected, name))
        return;
    static int budget = 4000;
    if (budget-- <= 0)
        return;
    if (!strcmp(name, "glGetUniformLocation") && ARG(1)) {   // show the queried name and the location the host returns
        const char *uniform_name = (const char *)G2H(ARG(1));
        fprintf(stderr, "[glargs] glGetUniformLocation(prog %u, \"%.60s\") -> %d\n", ARG(0), uniform_name,
                glGetUniformLocation(ARG(0), uniform_name));
        return;
    }
    fprintf(stderr, "[glargs] %s(", name);
    for (int i = 0; i < nslots; i++)
        fprintf(stderr, "%s%#x", i ? ", " : "", ARG(i));
    fprintf(stderr, ")\n");
}

// gl*Pointer: with a buffer object bound the "pointer" is a byte offset into it
void *gl_ptr_array(uint32_t g) {
    GLint bound_buffer = 0;
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &bound_buffer);
    return bound_buffer ? (void *)(uintptr_t)g : (g ? G2H(g) : NULL);
}
void *gl_ptr_element(uint32_t g) {
    GLint bound_buffer = 0;
    glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &bound_buffer);
    return bound_buffer ? (void *)(uintptr_t)g : (g ? G2H(g) : NULL);
}

// glGetString: host strings live outside guest memory; copy each into a guest buffer once
void I__glGetString(CPU *c) {
    static uint32_t cache[16];
    static GLenum keys[16];
    GLenum which = ARG(0);
    for (int i = 0; i < 16; i++)
        if (keys[i] == which && cache[i]) {
            RET(cache[i]);
            return;
        }
    const char *text = (const char *)glGetString(which);
    static char *joined;
    if (!text && which == GL_EXTENSIONS) {
        if (!joined) {
            GLint count = 0;
            glGetIntegerv(GL_NUM_EXTENSIONS, &count);
            size_t len = 1;
            joined = calloc(1, 1);
            for (GLint k = 0; k < count; k++) {
                const char *extension = (const char *)glGetStringi(GL_EXTENSIONS, (GLuint)k);
                size_t length = strlen(extension);
                joined = realloc(joined, len + length + 1);
                memcpy(joined + len - 1, extension, length);
                joined[len - 1 + length] = ' ';
                joined[len + length] = 0;
                len += length + 1;
            }
            // features that are core in the host's context but no longer listed as extensions, which
            // the game tests for by name
            static const char *core_ext[] = { "GL_ARB_texture_swizzle", "GL_EXT_texture_swizzle", 0 };
            for (int k = 0; core_ext[k]; k++)
                if (!strstr(joined, core_ext[k])) {
                    size_t length = strlen(core_ext[k]);
                    joined = realloc(joined, len + length + 1);
                    memcpy(joined + len - 1, core_ext[k], length);
                    joined[len - 1 + length] = ' ';
                    joined[len + length] = 0;
                    len += length + 1;
                    fprintf(stderr, "[gl] extension string: added %s (core in this context)\n", core_ext[k]);
                }
        }
        text = joined;
    }
    if (!text) {
        RET(0);
        return;
    }
    for (int i = 0; i < 16; i++)
        if (!keys[i]) {
            keys[i] = which;
            cache[i] = gstrdup(text);
            RET(cache[i]);
            return;
        }
    RET(gstrdup(text));
}

// glShaderSource(shader, count, const char **strings, const GLint *lengths): array of guest pointers
void I__glShaderSource(CPU *c) {
    GLsizei count = (GLsizei)ARG(1);
    const char **strings = calloc(count ? count : 1, sizeof *strings);
    for (GLsizei i = 0; i < count; i++)
        strings[i] = (const char *)G2H(rd32(ARG(2) + 4 * i));
    // RT32_DIAG_NOFADE=1 (diagnostic only): drop the colour-scale/overlay step of the colour-grading
    // LUT shader, to see what the game draws underneath a full camera fade
    char *patched = NULL;
    int diag_hit = 0;
    if (getenv("RT32_DIAG_NOFADE")) {
        const GLint *lengths = ARG(3) ? (const GLint *)G2H(ARG(3)) : NULL;
        size_t total = 0;
        for (GLsizei i = 0; i < count; i++)
            total += (lengths && lengths[i] >= 0) ? (size_t)lengths[i] : strlen(strings[i]);
        char *all = malloc(total + 1);
        size_t used = 0;
        for (GLsizei i = 0; i < count; i++) {
            size_t length = (lengths && lengths[i] >= 0) ? (size_t)lengths[i] : strlen(strings[i]);
            memcpy(all + used, strings[i], length);
            used += length;
        }
        all[used] = 0;
        const char *pattern = "clamp(r0.xyz * cb0[4].xyz + cb0[5].xyz, 0.0, 1.0)";
        char *hit = strstr(all, pattern);
        if (hit && strstr(all, "FLUTBlenderPixelShader")) {
            const char *replacement = "clamp(r0.xyz, 0.0, 1.0)";
            memcpy(hit, replacement, strlen(replacement));
            memset(hit + strlen(replacement), ' ', strlen(pattern) - strlen(replacement));
            patched = all;
            diag_hit = 1;
            fprintf(stderr, "[gl] DIAG: shader %u colour-scale step removed\n", ARG(0));
        } else
            free(all);
    }
    // RT32_DIAG_CLAMPREAD="name" (diagnostic only): in shaders whose source contains `name`, every 2D sampler fetch
    // is clamped to >= 0, to test whether negative values in an unsigned-float render target cause colour artefacts
    if (!diag_hit && getenv("RT32_DIAG_CLAMPREAD")) {
        const GLint *lengths = ARG(3) ? (const GLint *)G2H(ARG(3)) : NULL;
        size_t total = 0;
        for (GLsizei i = 0; i < count; i++)
            total += (lengths && lengths[i] >= 0) ? (size_t)lengths[i] : strlen(strings[i]);
        char *all = malloc(total + 1);
        size_t used = 0;
        for (GLsizei i = 0; i < count; i++) {
            size_t length = (lengths && lengths[i] >= 0) ? (size_t)lengths[i] : strlen(strings[i]);
            memcpy(all + used, strings[i], length);
            used += length;
        }
        all[used] = 0;
        char *main_start = strstr(all, "void main()");
        if (strstr(all, getenv("RT32_DIAG_CLAMPREAD")) && main_start) {
            const char *helper = "vec4 rt_clampread(sampler2D s, vec2 uv) { return max(texture(s, uv), vec4(0.0)); }\n";
            size_t fetches = 0;
            for (char *src = all; (src = strstr(src, "texture(samplerPS")); src += 17)
                fetches++;
            char *out = malloc(used + strlen(helper) + fetches * 8 + 1);
            char *dst = out;
            memcpy(dst, all, (size_t)(main_start - all));
            dst += main_start - all;
            strcpy(dst, helper);
            dst += strlen(helper);
            for (char *src = main_start; *src;) {
                if (!strncmp(src, "texture(samplerPS", 17)) {
                    memcpy(dst, "rt_clampread(samplerPS", 22);
                    dst += 22;
                    src += 17;
                } else
                    *dst++ = *src++;
            }
            *dst = 0;
            free(all);
            patched = out;
            diag_hit = 1;
            fprintf(stderr, "[gl] DIAG: shader %u: %zu texture fetches clamped to >= 0\n", ARG(0), fetches);
        } else
            free(all);
    }
    // RT32_DIAG_SUBST=file (diagnostic only): each line "marker<TAB>find<TAB>replace"; in shaders whose source
    // contains marker, the first occurrence of find is replaced with replace (several lines may share a marker)
    if (getenv("RT32_DIAG_SUBST")) {
        FILE *subst_file = fopen(getenv("RT32_DIAG_SUBST"), "r");
        if (subst_file) {
            char *all = patched;
            if (!all) {
                const GLint *lengths = ARG(3) ? (const GLint *)G2H(ARG(3)) : NULL;
                size_t total = 0;
                for (GLsizei i = 0; i < count; i++)
                    total += (lengths && lengths[i] >= 0) ? (size_t)lengths[i] : strlen(strings[i]);
                all = malloc(total + 1);
                size_t used = 0;
                for (GLsizei i = 0; i < count; i++) {
                    size_t length = (lengths && lengths[i] >= 0) ? (size_t)lengths[i] : strlen(strings[i]);
                    memcpy(all + used, strings[i], length);
                    used += length;
                }
                all[used] = 0;
            }
            char line[4096];
            int hits = 0;
            while (fgets(line, sizeof line, subst_file)) {
                line[strcspn(line, "\r\n")] = 0;
                char *find = strchr(line, '\t');
                if (!find)
                    continue;
                *find++ = 0;
                char *replace = strchr(find, '\t');
                if (!replace)
                    continue;
                *replace++ = 0;
                if (!strstr(all, line))
                    continue;
                char *found = strstr(all, find);
                if (!found)
                    continue;
                size_t find_length = strlen(find);
                size_t replace_length = strlen(replace);
                size_t all_length = strlen(all);
                char *replaced = malloc(all_length - find_length + replace_length + 1);
                memcpy(replaced, all, (size_t)(found - all));
                memcpy(replaced + (found - all), replace, replace_length);
                strcpy(replaced + (found - all) + replace_length, found + find_length);
                free(all);
                all = replaced;
                hits++;
            }
            fclose(subst_file);
            if (hits) {
                patched = all;
                diag_hit = 1;
                fprintf(stderr, "[gl] DIAG: shader %u: %d substitutions\n", ARG(0), hits);
            } else if (all != patched)
                free(all);
        }
    }
    // Vertex shaders get `invariant gl_Position;`: the engine draws a mesh in several passes with different vertex
    // shaders and depth-tests later passes against earlier depth (EQUAL/LEQUAL). D3D gives bit-identical positions for
    // identical maths; Apple's GL optimises each shader separately, so some pixels differ in the last bit and fail the
    // test (hatched holes on skinned meshes). RT32_NO_INVARIANT=1 turns this off for A/B tests.
    if (rt32_game.gl_invariant_position && !getenv("RT32_NO_INVARIANT")) {
        GLint shader_type = 0;
        glGetShaderiv(ARG(0), GL_SHADER_TYPE, &shader_type);
        if (shader_type == GL_VERTEX_SHADER) {
            char *all = patched;
            if (!all) {
                const GLint *lengths = ARG(3) ? (const GLint *)G2H(ARG(3)) : NULL;
                size_t total = 0;
                for (GLsizei i = 0; i < count; i++)
                    total += (lengths && lengths[i] >= 0) ? (size_t)lengths[i] : strlen(strings[i]);
                all = malloc(total + 1);
                size_t used = 0;
                for (GLsizei i = 0; i < count; i++) {
                    size_t length = (lengths && lengths[i] >= 0) ? (size_t)lengths[i] : strlen(strings[i]);
                    memcpy(all + used, strings[i], length);
                    used += length;
                }
                all[used] = 0;
            }
            if (!strstr(all, "invariant gl_Position")) {
                // insert after the last preprocessor directive line that must stay first (#version / #extension)
                char *insert_at = all;
                char *version = strstr(all, "#version");
                if (version) {
                    char *line_end = strchr(version, '\n');
                    if (line_end)
                        insert_at = line_end + 1;
                }
                for (char *extension = all; (extension = strstr(extension, "#extension"));) {
                    char *line_end = strchr(extension, '\n');
                    if (!line_end)
                        break;
                    if (line_end + 1 > insert_at)
                        insert_at = line_end + 1;
                    extension = line_end;
                }
                const char *line = "invariant gl_Position;\n";
                size_t all_length = strlen(all);
                size_t prefix_length = (size_t)(insert_at - all);
                char *out = malloc(all_length + strlen(line) + 1);
                memcpy(out, all, prefix_length);
                strcpy(out + prefix_length, line);
                strcat(out, all + prefix_length);
                free(all);
                patched = out;
                diag_hit = 1;
            } else if (all != patched)
                free(all);
        }
    }
    // RT32_DIAG_TINT="marker:r,g,b;marker:r,g,b" (diagnostic only): pixel shaders whose source contains a marker
    // output that solid colour (main renamed to rt_main and called first, so discards and depth still behave)
    if (getenv("RT32_DIAG_TINT")) {
        GLint shader_type = 0;
        glGetShaderiv(ARG(0), GL_SHADER_TYPE, &shader_type);
        if (shader_type == GL_FRAGMENT_SHADER) {
            char *all = patched;
            if (!all) {
                const GLint *lengths = ARG(3) ? (const GLint *)G2H(ARG(3)) : NULL;
                size_t total = 0;
                for (GLsizei i = 0; i < count; i++)
                    total += (lengths && lengths[i] >= 0) ? (size_t)lengths[i] : strlen(strings[i]);
                all = malloc(total + 1);
                size_t used = 0;
                for (GLsizei i = 0; i < count; i++) {
                    size_t length = (lengths && lengths[i] >= 0) ? (size_t)lengths[i] : strlen(strings[i]);
                    memcpy(all + used, strings[i], length);
                    used += length;
                }
                all[used] = 0;
            }
            char spec[1024];
            snprintf(spec, sizeof spec, "%s", getenv("RT32_DIAG_TINT"));
            // match on the first line (shader name)
            const char *newline = strchr(all, '\n');
            size_t head_length = newline ? (size_t)(newline - all) : strlen(all);
            char head[512];
            snprintf(head, sizeof head, "%.*s", (int)(head_length < 511 ? head_length : 511), all);
            float rgb[3];
            int hit = 0;
            for (char *tok = strtok(spec, ";"); tok && !hit; tok = strtok(NULL, ";")) {
                char *colon = strchr(tok, ':');
                if (!colon)
                    continue;
                *colon = 0;
                if (strstr(head, tok) && sscanf(colon + 1, "%f,%f,%f", &rgb[0], &rgb[1], &rgb[2]) == 3)
                    hit = 1;
            }
            char *main_start = strstr(all, "void main()");
            if (hit && main_start && strstr(all, "o0")) {
                char tail[256];
                snprintf(tail, sizeof tail, "\nvoid main() { rt_main(); o0 = vec4(%f, %f, %f, 1.0); }\n", rgb[0],
                         rgb[1], rgb[2]);
                size_t all_length = strlen(all);
                char *out = malloc(all_length + 16 + strlen(tail));
                size_t prefix_length = (size_t)(main_start - all);
                memcpy(out, all, prefix_length);
                strcpy(out + prefix_length, "void rt_main()");
                strcat(out, main_start + strlen("void main()"));
                strcat(out, tail);
                free(all);
                patched = out;
                diag_hit = 1;
                fprintf(stderr, "[gl] DIAG tint: shader %u (%.80s) -> %g,%g,%g\n", ARG(0), head, rgb[0], rgb[1],
                        rgb[2]);
            } else if (all != patched)
                free(all);
        }
    }
    // RT32_CLAMP_R11=1: on Apple GPUs an R11F_G11F_B10F colour target keeps negative values that PC hardware clamps
    // to 0 on write (and they later spread through bloom as dark blotches). Every pixel shader writing o0 gets an
    // optional clamp of o0, switched on per draw by gl_clamp_r11_step() only when colour target 0 is 11/11/10 bits.
    if (getenv("RT32_CLAMP_R11")) {
        GLint shader_type = 0;
        glGetShaderiv(ARG(0), GL_SHADER_TYPE, &shader_type);
        if (shader_type == GL_FRAGMENT_SHADER) {
            char *all = patched;
            if (!all) {
                const GLint *lengths = ARG(3) ? (const GLint *)G2H(ARG(3)) : NULL;
                size_t total = 0;
                for (GLsizei i = 0; i < count; i++)
                    total += (lengths && lengths[i] >= 0) ? (size_t)lengths[i] : strlen(strings[i]);
                all = malloc(total + 1);
                size_t used = 0;
                for (GLsizei i = 0; i < count; i++) {
                    size_t length = (lengths && lengths[i] >= 0) ? (size_t)lengths[i] : strlen(strings[i]);
                    memcpy(all + used, strings[i], length);
                    used += length;
                }
                all[used] = 0;
            }
            char *main_start = strstr(all, "void main()");
            if (main_start && strstr(all, "o0")) {
                const char *tail = "\nuniform float rt_clampneg;\nvoid main() { rt_main(); if (rt_clampneg > 0.5) o0 = "
                                   "max(o0, vec4(0.0)); }\n";
                size_t all_length = strlen(all);
                char *out = malloc(all_length + 16 + strlen(tail));
                size_t prefix_length = (size_t)(main_start - all);
                memcpy(out, all, prefix_length);
                strcpy(out + prefix_length, "void rt_main()");
                strcat(out, main_start + strlen("void main()"));
                strcat(out, tail);
                if (all != patched)
                    free(all);
                else
                    free(patched);
                patched = out;
                diag_hit = 1;
            } else if (all != patched)
                free(all);
        }
    }
    if (diag_hit)
        glShaderSource(ARG(0), 1, (const char **)&patched, NULL);
    else
        glShaderSource(ARG(0), count, strings, ARG(3) ? (const GLint *)G2H(ARG(3)) : NULL);
    {
        const char *dir = getenv("RT32_DUMP_SHADERS");   // debug: save each shader's source
        if (dir) {
            char path[512];
            snprintf(path, sizeof path, "%s/shader_%u.glsl", dir, ARG(0));
            FILE *f = fopen(path, "w");
            if (f) {
                for (GLsizei i = 0; i < count; i++) {
                    const GLint *lengths = ARG(3) ? (const GLint *)G2H(ARG(3)) : NULL;
                    if (lengths && lengths[i] >= 0)
                        fwrite(strings[i], 1, lengths[i], f);
                    else
                        fputs(strings[i], f);
                }
                fclose(f);
            }
        }
    }
    free(strings);
    free(patched);
}

// glBufferData / glBufferSubData (hand-written): record each buffer's size/usage. RT32_UBO_ORPHAN=1: a SubData that
// rewrites a whole buffer from offset 0 becomes glBufferData (fresh storage, "orphaning"), so the driver neither waits
// for the GPU nor copies the old contents. The engine updates a 2.5 KB uniform buffer ~2000x per frame this way.
static GLenum binding_query(GLenum target);
typedef struct {
    GLuint buf;
    GLint size;
    GLenum usage;
} BufInfo;
static BufInfo bufinfo[8192];
static BufInfo *bufinfo_get(GLuint buf, int create) {
    unsigned start = (buf * 2654435761u) & 8191;
    unsigned i = start;
    for (;;) {
        BufInfo *info = &bufinfo[i];
        if (info->buf == buf)
            return info;
        if (!info->buf) {
            if (!create)
                return NULL;
            info->buf = buf;
            return info;
        }
        i = (i + 1) & 8191;
        if (i == start)
            return NULL;
    }
}
static void alias_forget(GLuint buf);
void I__glBufferData(CPU *c) {
    gl_trace("glBufferData");
    gl_trace_args("glBufferData", c, 4);
    gl_enter(c);
    GLenum target = ARG(0);
    GLint buf = 0;
    glGetIntegerv(binding_query(target), &buf);
    if (buf) {
        BufInfo *info = bufinfo_get((GLuint)buf, 1);
        if (info) {
            info->size = (GLint)ARG(1);
            info->usage = ARG(3);
        }
        alias_forget((GLuint)buf);
    }
    glBufferData(target, (GLsizeiptr)ARG(1), ARG(2) ? G2H(ARG(2)) : NULL, ARG(3));
    gl_leave();
}
void I__glBufferDataARB(CPU *c) {
    I__glBufferData(c);
}
void I__glBufferSubData(CPU *c) {
    gl_trace("glBufferSubData");
    gl_trace_args("glBufferSubData", c, 4);
    gl_enter(c);
    static int orphan = -1;
    // RT32_NO_UBO_ORPHAN=1: with gl_fast_buffers, glBufferSubData of a whole buffer stays an update instead of becoming
    // glBufferData (orphaning)
    if (orphan < 0)
        orphan = rt32_game.gl_fast_buffers && getenv("RT32_NO_UBO_ORPHAN") == NULL;
    GLenum target = ARG(0);
    GLintptr offset = (GLintptr)ARG(1);
    GLsizeiptr len = (GLsizeiptr)ARG(2);
    const void *data = ARG(3) ? G2H(ARG(3)) : NULL;
    if (orphan > 0 && offset == 0 && data) {
        GLint buf = 0;
        glGetIntegerv(binding_query(target), &buf);
        BufInfo *info = buf ? bufinfo_get((GLuint)buf, 0) : NULL;
        if (info && info->size == (GLint)len) {
            alias_forget((GLuint)buf);
            glBufferData(target, len, data, info->usage ? info->usage : GL_STREAM_DRAW);
            gl_leave();
            return;
        }
    }
    glBufferSubData(target, offset, len, data);
    gl_leave();
}
void I__glBufferSubDataARB(CPU *c) {
    I__glBufferSubData(c);
}

// glMapBuffer: hand the guest a shadow copy in guest memory; write it back on unmap
typedef struct {
    GLenum target;
    GLuint buf;
    uint32_t shadow;
    GLint size;
    GLenum access;
    GLint offset;
    int ranged;   // glMapBufferRange: shadow and size cover [offset, offset + size)
    int flushed;   // 1: the guest flushed ranges itself (explicit or APPLE flush); 2: dirty-page tracked
    GLint dirty_size;   // ranged and dirty-tracked: the whole buffer's size
    int alias;
} Mapping;
static Mapping maps[64];
// printed with [perf]
volatile uint64_t gl_map_count;
volatile uint64_t gl_readback_bytes;
volatile uint64_t gl_unmap_bytes;
volatile uint64_t gl_flush_bytes;
static int gl_mapfix = -1;   // RT32_GL_MAPFIX=1: skip the whole-buffer upload at unmap after explicit (APPLE) flushes
static GLenum binding_query(GLenum target) {
    switch (target) {
    case GL_ARRAY_BUFFER:
        return GL_ARRAY_BUFFER_BINDING;
    case GL_ELEMENT_ARRAY_BUFFER:
        return GL_ELEMENT_ARRAY_BUFFER_BINDING;
    case GL_PIXEL_PACK_BUFFER:
        return GL_PIXEL_PACK_BUFFER_BINDING;
    case GL_PIXEL_UNPACK_BUFFER:
        return GL_PIXEL_UNPACK_BUFFER_BINDING;
    case GL_UNIFORM_BUFFER:
        return GL_UNIFORM_BUFFER_BINDING;
    case GL_COPY_READ_BUFFER:
        return GL_COPY_READ_BUFFER;
    case GL_COPY_WRITE_BUFFER:
        return GL_COPY_WRITE_BUFFER;
    case GL_TEXTURE_BUFFER:
        return GL_TEXTURE_BUFFER;
    default:
        return 0;
    }
}
// One persistent guest-memory shadow per buffer object. A mapping that doesn't invalidate must
// see the buffer's previous contents (engines map a whole ring buffer and write only at their
// cursor), so the shadow lives across maps instead of being a fresh allocation each time.
typedef struct {
    GLuint buf;
    uint32_t shadow;
    GLint size;
    uint32_t raw;
} Shadow;
#define DIRTY_MIN (256 * 1024)   // buffers at least this big get page-aligned shadows and dirty-page tracking
static Shadow shadows[4096];
static uint32_t buffer_shadow(GLenum target, GLuint buf, GLint size, int need_contents) {
    unsigned start = (buf * 2654435761u) & 4095;
    unsigned i = start;
    for (;;) {
        Shadow *entry = &shadows[i];
        if (entry->buf == buf && entry->shadow) {
            if (entry->size == size)
                return entry->shadow;
            // buffer was re-specified with a new size
            gfree(entry->raw ? entry->raw : entry->shadow);
            entry->shadow = 0;
            entry->raw = 0;
            break;
        }
        if (!entry->buf)
            break;
        i = (i + 1) & 4095;
        if (i == start) {
            fprintf(stderr, "[gl] shadow table full\n");
            abort();
        }
    }
    Shadow *entry = &shadows[i];
    entry->buf = buf;
    entry->size = size;
    entry->raw = 0;
    if (size >= DIRTY_MIN) {   // own whole pages, so write-protecting them never touches other data
        uint32_t page = (uint32_t)getpagesize();
        entry->raw = gmalloc((uint32_t)size + 2 * page);
        entry->shadow = (entry->raw + page - 1) & ~(page - 1);
    } else
        entry->shadow = gmalloc((uint32_t)size);
    memset(M + entry->shadow, 0, (size_t)size);
    if (need_contents)
        glGetBufferSubData(target, 0, size, M + entry->shadow);
    return entry->shadow;
}
// Dirty-page tracking for whole-buffer maps (RT32_GL_MAPFIX=1): the engine maps a multi-MB ring buffer hundreds of
// times a frame and writes a few KB each time; uploading the whole shadow at every unmap cost ~2 GB/frame.
// At map the shadow is made read-only; the first write to each page faults, gl_dirty_fault() records the page and
// re-enables writing; unmap uploads only the recorded pages. Called from the runtime's SIGSEGV/SIGBUS handler.
#include <sys/mman.h>
#include <unistd.h>
typedef struct {
    uint8_t *lo;   // the protected shadow pages
    uint8_t *hi;
    uint8_t *bits;   // per page: written since dirty_begin
    uint32_t npages;
    uint32_t cap;   // size of bits
    volatile int active;
} Dirty;
static Dirty dirty[64];
static size_t dirty_page_size;
int gl_dirty_fault(uintptr_t fault_address) {
    uint8_t *address = (uint8_t *)fault_address;
    for (int i = 0; i < 64; i++) {
        Dirty *d = &dirty[i];
        if (!__atomic_load_n(&d->active, __ATOMIC_ACQUIRE) || address < d->lo || address >= d->hi)
            continue;
        size_t page = (size_t)(address - d->lo) / dirty_page_size;
        d->bits[page] = 1;
        {
            extern volatile uint32_t rt_hitch_faults;
            rt_hitch_faults++;
        }
        mprotect(d->lo + page * dirty_page_size, dirty_page_size, PROT_READ | PROT_WRITE);
        return 1;
    }
    return 0;
}
// Host (kernel) writes into a protected page fail with EFAULT instead of faulting, so file-read shims call this
// first: an atomic no-op write to each page of [g, g+n) that lies in a tracked buffer, which takes the normal
// fault path (page recorded dirty and unlocked) before the kernel writes there.
static volatile int dirty_active_n;
void rt_touch_write(uint32_t g, uint32_t n) {
    if (!__atomic_load_n(&dirty_active_n, __ATOMIC_ACQUIRE) || !n)
        return;
    uint8_t *lo = M + g;
    uint8_t *hi = lo + n;
    for (int i = 0; i < 64; i++) {
        Dirty *d = &dirty[i];
        if (!__atomic_load_n(&d->active, __ATOMIC_ACQUIRE) || hi <= d->lo || lo >= d->hi)
            continue;
        uint8_t *from = lo > d->lo ? lo : d->lo;
        uint8_t *to = hi < d->hi ? hi : d->hi;
        for (uint8_t *page = d->lo + ((size_t)(from - d->lo) / dirty_page_size) * dirty_page_size; page < to;
             page += dirty_page_size) {
            uint8_t *touch = page < from ? from : page;
            __atomic_fetch_add(touch, 0, __ATOMIC_RELAXED);
        }
    }
}
static void dirty_begin(int i, uint32_t shadow, GLint size) {
    Dirty *d = &dirty[i];
    if (!dirty_page_size)
        dirty_page_size = (size_t)getpagesize();
    d->npages = (uint32_t)(((size_t)size + dirty_page_size - 1) / dirty_page_size);
    if (d->cap < d->npages) {
        free(d->bits);
        d->bits = malloc(d->npages);
        d->cap = d->npages;
    }
    memset(d->bits, 0, d->npages);
    d->lo = M + shadow;
    d->hi = d->lo + (size_t)d->npages * dirty_page_size;
    __atomic_store_n(&d->active, 1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&dirty_active_n, 1, __ATOMIC_ACQ_REL);
    mprotect(d->lo, (size_t)d->npages * dirty_page_size, PROT_READ);
}
// upload written pages within [range_lo, range_hi), coalesced
static void dirty_end(int i, GLenum target, GLint size, GLint range_lo, GLint range_hi) {
    Dirty *d = &dirty[i];
    mprotect(d->lo, (size_t)d->npages * dirty_page_size, PROT_READ | PROT_WRITE);
    __atomic_store_n(&d->active, 0, __ATOMIC_RELEASE);
    __atomic_sub_fetch(&dirty_active_n, 1, __ATOMIC_ACQ_REL);
    for (uint32_t k = 0; k < d->npages;) {
        if (!d->bits[k]) {
            k++;
            continue;
        }
        uint32_t run_end = k;
        while (run_end < d->npages && d->bits[run_end])
            run_end++;
        size_t offset = (size_t)k * dirty_page_size;
        size_t length = (size_t)(run_end - k) * dirty_page_size;
        if (offset + length > (size_t)size)
            length = (size_t)size - offset;
        if (offset < (size_t)range_lo) {
            size_t cut = (size_t)range_lo - offset;
            if (cut >= length) {
                k = run_end;
                continue;
            }
            offset += cut;
            length -= cut;
        }
        if (offset + length > (size_t)range_hi) {
            if (offset >= (size_t)range_hi) {
                k = run_end;
                continue;
            }
            length = (size_t)range_hi - offset;
        }
        glBufferSubData(target, (GLintptr)offset, (GLsizeiptr)length, d->lo + offset);
        gl_unmap_bytes += length;
        k = run_end;
    }
}
void I__glMapBuffer(CPU *c) {
    gl_trace("glMapBuffer");
    GLenum target = ARG(0);
    GLenum access = ARG(1);
    GLint buf = 0;
    GLint size = 0;
    glGetIntegerv(binding_query(target), &buf);
    glGetBufferParameteriv(target, GL_BUFFER_SIZE, &size);
    if (!buf || size <= 0) {
        RET(0);
        return;
    }
    for (int i = 0; i < 64; i++)
        if (!maps[i].shadow) {
            Mapping *m = &maps[i];
            m->target = target;
            m->buf = (GLuint)buf;
            m->size = size;
            m->access = access;
            m->offset = 0;
            m->ranged = 0;
            m->flushed = 0;
            m->alias = 0;
            m->shadow = buffer_shadow(target, (GLuint)buf, size, 1);
            gl_map_count++;
            {
                static int logged;
                if (logged < 12 && size >= DIRTY_MIN) {
                    logged++;
                    fprintf(stderr, "[gl] big glMapBuffer: buf %d size %d access %#x\n", buf, size, access);
                }
            }
            if (access != GL_WRITE_ONLY) {
                glGetBufferSubData(target, 0, size, M + m->shadow);
                gl_readback_bytes += (uint64_t)size;
            }
            // RT32_NO_MAPFIX=1: with gl_fast_buffers, map buffers without tracking the written pages (the whole mapping
            // is copied back)
            if (gl_mapfix < 0)
                gl_mapfix = rt32_game.gl_fast_buffers && getenv("RT32_NO_MAPFIX") == NULL;
            if (gl_mapfix && access != GL_READ_ONLY && size >= DIRTY_MIN &&
                (m->shadow & ((uint32_t)getpagesize() - 1)) == 0) {   // flushed == 2: dirty-tracked mapping
                m->flushed = 2;
                dirty_begin(i, m->shadow, size);
            }
            RET(m->shadow);
            return;
        }
    fprintf(stderr, "[gl] too many mapped buffers\n");
    abort();
}
extern volatile uint64_t rt_hitch_unmap_ticks;
static void alias_unmap(Mapping *m);
static void glUnmapBuffer_impl(CPU *c);
void I__glUnmapBuffer(CPU *c) {
    uint64_t start = host_uptime_ticks();
    glUnmapBuffer_impl(c);
    rt_hitch_unmap_ticks += host_uptime_ticks() - start;
}
static void glUnmapBuffer_impl(CPU *c) {
    gl_trace("glUnmapBuffer");
    GLenum target = ARG(0);
    GLint buf = 0;
    glGetIntegerv(binding_query(target), &buf);
    for (int i = 0; i < 64; i++)
        if (maps[i].shadow && maps[i].buf == (GLuint)buf && maps[i].target == target) {
            Mapping *m = &maps[i];
            if (m->alias) {
                alias_unmap(m);
                m->shadow = 0;
                m->alias = 0;
                RET(GL_TRUE);
                return;
            }
            if (gl_mapfix < 0)
                gl_mapfix = rt32_game.gl_fast_buffers && getenv("RT32_NO_MAPFIX") == NULL;
            if (m->ranged && m->flushed == 2)
                dirty_end(i, target, m->dirty_size, m->offset, m->offset + m->size);
            else if (m->ranged) {
                if ((m->access & GL_MAP_WRITE_BIT) && !m->flushed) {
                    glBufferSubData(target, m->offset, m->size, M + m->shadow + m->offset);
                    gl_unmap_bytes += (uint64_t)m->size;
                }
            } else if (m->flushed == 2)
                dirty_end(i, target, m->size, 0, m->size);
            else if (m->access != GL_READ_ONLY) {
                glBufferSubData(target, 0, m->size, M + m->shadow);
                gl_unmap_bytes += (uint64_t)m->size;
            }
            m->shadow = 0;   // the shadow itself persists with the buffer
            RET(GL_TRUE);
            return;
        }
    RET(GL_FALSE);
}

// CGL: the guest only ever sees "the current context" as handle 1
void I__CGLGetCurrentContext(CPU *c) {
    RET(CGLGetCurrentContext() ? 1 : 0);
}
void I__CGLGetParameter(CPU *c) {
    GLint values[4] = { 0 };
    CGLError error = CGLGetParameter(CGLGetCurrentContext(), (CGLContextParameter)ARG(1), values);
    if (ARG(2))
        wr32(ARG(2), (uint32_t)values[0]);
    RET(error);
}
void I__CGLSetParameter(CPU *c) {
    GLint value = ARG(2) ? (GLint)rd32(ARG(2)) : 0;
    RET(CGLSetParameter(CGLGetCurrentContext(), (CGLContextParameter)ARG(1), &value));
}

// Total video memory, for an engine's VRAM query (capped for 32-bit engines: they overflow above ~2 GiB)
uint32_t gl_total_vram(void) {
    GLint mem = 0;
    CGLRendererInfoObj info;
    GLint count = 0;
    if (CGLQueryRendererInfo(0xFFFFFFFF, &info, &count) == kCGLNoError) {
        for (GLint i = 0; i < count; i++) {
            GLint megabytes = 0;
            if (CGLDescribeRenderer(info, i, kCGLRPVideoMemoryMegabytes, &megabytes) == kCGLNoError && megabytes > mem)
                mem = megabytes;
        }
        CGLDestroyRendererInfo(info);
    }
    if (mem <= 0 || mem > 2047)
        mem = 2047;
    return (uint32_t)mem * 1024u * 1024u;
}

// Window-surface mapping: the engine renders at its own resolution; on the default framebuffer
// its viewports/scissors are mapped onto the real drawable with a uniform scale and centering
// offset (letterbox/pillarbox), recomputed by the host every frame.
float gl_win_scale = 1;
float gl_win_off_x = 0;
float gl_win_off_y = 0;
// learn the engine's real output size from what it draws on the window framebuffer (largest
// viewport / blit destination anchored at 0,0 in a frame), published at each present, so resolutions other than the
// one game32_window_size() reports are scaled right.
volatile int gl_engine_w;
volatile int gl_engine_h;
static int gl_frame_w;
static int gl_frame_h;
// Remember the largest rectangle anchored at (0,0) drawn to the window this frame. Small or offset rectangles are
// ignored (they are partial updates, not the full picture).
static void gl_note_window_rect(GLint x0, GLint y0, GLint w, GLint h) {
    if (x0 != 0 || y0 != 0 || w < 320 || h < 200)
        return;
    if ((long)w * h > (long)gl_frame_w * gl_frame_h) {
        gl_frame_w = w;
        gl_frame_h = h;
    }
}
void gl_frame_publish(void) {   // called by host_present on the render thread
    if (gl_frame_w >= 320 && (gl_frame_w != gl_engine_w || gl_frame_h != gl_engine_h)) {
        fprintf(stderr, "[gl] engine output size seen on the window framebuffer: %dx%d (was %dx%d)\n", gl_frame_w,
                gl_frame_h, gl_engine_w, gl_engine_h);
        gl_engine_w = gl_frame_w;
        gl_engine_h = gl_frame_h;
    }
    gl_frame_w = 0;
    gl_frame_h = 0;
}
static int on_window_fb(void) {
    GLint fb = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING_EXT, &fb);
    return fb == 0;
}
#define MAPX(v) ((GLint)(gl_win_off_x + (v) * gl_win_scale))
#define MAPY(v) ((GLint)(gl_win_off_y + (v) * gl_win_scale))
#define MAPS(v) ((GLsizei)((v) * gl_win_scale + 0.5f))
void I__glViewport(CPU *c) {
    gl_trace("glViewport");
    GLint x = (GLint)ARG(0);
    GLint y = (GLint)ARG(1);
    GLsizei w = (GLsizei)ARG(2);
    GLsizei h = (GLsizei)ARG(3);
    if (on_window_fb()) {
        gl_note_window_rect(x, y, w, h);
        glViewport(MAPX(x), MAPY(y), MAPS(w), MAPS(h));
    } else
        glViewport(x, y, w, h);
}
// blits to (or from) the window framebuffer use engine coordinates too: unmapped, in fullscreen on a display larger
// than the engine resolution the picture would sit in a corner at 1:1.
void I__glBlitFramebuffer(CPU *c) {
    gl_trace("glBlitFramebuffer");
    gl_trace_args("glBlitFramebuffer", c, 10);
    gl_enter(c);
    GLint sx0 = (GLint)ARG(0);
    GLint sy0 = (GLint)ARG(1);
    GLint sx1 = (GLint)ARG(2);
    GLint sy1 = (GLint)ARG(3);
    GLint dx0 = (GLint)ARG(4);
    GLint dy0 = (GLint)ARG(5);
    GLint dx1 = (GLint)ARG(6);
    GLint dy1 = (GLint)ARG(7);
    GLbitfield mask = ARG(8);
    GLenum filter = ARG(9);
    GLint draw_framebuffer = 0;
    GLint read_framebuffer = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_framebuffer);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_framebuffer);
    if (draw_framebuffer == 0) {
        gl_note_window_rect(dx0 < dx1 ? dx0 : dx1, dy0 < dy1 ? dy0 : dy1, dx1 > dx0 ? dx1 - dx0 : dx0 - dx1,
                            dy1 > dy0 ? dy1 - dy0 : dy0 - dy1);
        dx0 = MAPX(dx0);
        dy0 = MAPY(dy0);
        dx1 = MAPX(dx1);
        dy1 = MAPY(dy1);
        // smooth when scaling the final image
        if (gl_win_scale != 1.0f && mask == GL_COLOR_BUFFER_BIT)
            filter = GL_LINEAR;
    }
    if (read_framebuffer == 0) {
        sx0 = MAPX(sx0);
        sy0 = MAPY(sy0);
        sx1 = MAPX(sx1);
        sy1 = MAPY(sy1);
    }
    // the final image going to a larger window is upscaled with MetalFX (host.m) when possible. All four conditions
    // together mean "this is the game presenting its finished frame, and it needs enlarging":
    //   draw_framebuffer == 0   the destination is the window
    //   read_framebuffer != 0   the source is one of the game's own off-screen buffers
    //   mask == COLOR           a colour copy (not depth/stencil)
    //   gl_win_scale > 1.01     the window is larger than the game's resolution
    // host_mfx_blit returns 1 if it showed the frame through Metal; then the plain GL copy below is skipped. It returns
    // 0 (unavailable, switched off with F9, or failed) and the plain linear stretch runs.
    {
        extern int host_mfx_blit(int, int, int, int, int, int, int, int);
        if (draw_framebuffer == 0 && read_framebuffer != 0 && mask == GL_COLOR_BUFFER_BIT && gl_win_scale > 1.01f &&
            host_mfx_blit(sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1)) {
            gl_leave();
            return;
        }
    }
    glBlitFramebuffer(sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask, filter);
    gl_leave();
}
void I__glBlitFramebufferEXT(CPU *c) {
    I__glBlitFramebuffer(c);
}
void I__glScissor(CPU *c) {
    gl_trace("glScissor");
    GLint x = (GLint)ARG(0);
    GLint y = (GLint)ARG(1);
    GLsizei w = (GLsizei)ARG(2);
    GLsizei h = (GLsizei)ARG(3);
    if (on_window_fb())
        glScissor(MAPX(x), MAPY(y), MAPS(w), MAPS(h));
    else
        glScissor(x, y, w, h);
}

// glGetProgramivARB(target, pname, int *out)
// Apple's Metal-backed GL reports some NATIVE_* program counters as 0 even for programs it runs fine.
// The engine treats "instructions > 0 but native instructions == 0" as "not supported in hardware",
// deletes the program and drops to a lower-quality effect (e.g. blocky shadows). Report native
// counters as the plain counters when the driver says the program is under native limits.
void I__glGetProgramivARB(CPU *c) {
    GLenum target = ARG(0);
    GLenum pname = ARG(1);
    GLint value = 0;
    glGetProgramivARB(target, pname, &value);
    static const GLenum native_to_plain[][2] = {
        { GL_PROGRAM_NATIVE_INSTRUCTIONS_ARB, GL_PROGRAM_INSTRUCTIONS_ARB },
        { GL_PROGRAM_NATIVE_TEMPORARIES_ARB, GL_PROGRAM_TEMPORARIES_ARB },
        { GL_PROGRAM_NATIVE_PARAMETERS_ARB, GL_PROGRAM_PARAMETERS_ARB },
        { GL_PROGRAM_NATIVE_ATTRIBS_ARB, GL_PROGRAM_ATTRIBS_ARB },
        { GL_PROGRAM_NATIVE_ALU_INSTRUCTIONS_ARB, GL_PROGRAM_ALU_INSTRUCTIONS_ARB },
        { GL_PROGRAM_NATIVE_TEX_INSTRUCTIONS_ARB, GL_PROGRAM_TEX_INSTRUCTIONS_ARB },
        { GL_PROGRAM_NATIVE_TEX_INDIRECTIONS_ARB, GL_PROGRAM_TEX_INDIRECTIONS_ARB },
    };
    int fixed = 0;
    for (size_t i = 0; i < sizeof native_to_plain / sizeof native_to_plain[0]; i++)
        if (pname == native_to_plain[i][0] && value == 0) {
            GLint under = 0;
            GLint plain = 0;
            glGetProgramivARB(target, GL_PROGRAM_UNDER_NATIVE_LIMITS_ARB, &under);
            glGetProgramivARB(target, native_to_plain[i][1], &plain);
            if (under && plain > 0) {
                value = plain;
                fixed = 1;
            }
        }
    // RT32_TRACE_PROGIV=1: log glGetProgramivARB queries and the values substituted
    if (getenv("RT32_TRACE_PROGIV"))
        fprintf(stderr, "[gl] glGetProgramivARB(%#x, %#x) = %d%s\n", target, pname, value,
                fixed ? " (native count substituted)" : "");
    if (ARG(2))
        wr32(ARG(2), (uint32_t)value);
}

// ARB-suffixed aliases of the hand-written map/unmap shims
void I__glMapBufferARB(CPU *c) {
    I__glMapBuffer(c);
}
void I__glUnmapBufferARB(CPU *c) {
    I__glUnmapBuffer(c);
}

// ---------- RT32_ALIAS: alias the driver's own mapping into guest memory (no shadow, no faults, no upload) ----------
// 1 = remap when the host pointer changes or the map invalidates; 2 = remap every map (safety A/B); 3
// = only on pointer change.
#include <mach/mach.h>
#include <mach/mach_vm.h>
typedef struct {
    GLuint buf;
    GLint size;
    uint32_t raw;   // gmalloc'd block holding the page-aligned region
    uint32_t region;   // guest address the driver's pages are remapped to
    uint32_t region_size;
    uintptr_t host;
    size_t maplen;
    int bad;
} Alias;
static Alias aliases[16];
static int gl_alias = -1;
static uint64_t alias_maps;
static uint64_t alias_remaps;
static uint64_t alias_checks;
static void alias_release(Alias *alias) {   // give the guest region back its own anonymous pages before freeing it
    if (!alias->region)
        return;
    mmap(M + alias->region, alias->region_size, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
    gfree(alias->raw);
    alias->region_size = 0;
    alias->region = 0;
    alias->raw = 0;
    alias->host = 0;
    alias->maplen = 0;
}
static Alias *alias_for(GLuint buf, GLint size) {
    Alias *free_slot = NULL;
    for (int i = 0; i < 16; i++) {
        if (aliases[i].buf == buf) {
            if (aliases[i].size != size) {
                alias_release(&aliases[i]);
                aliases[i].size = size;
                aliases[i].bad = 0;
            }
            return &aliases[i];
        }
        if (!aliases[i].buf && !free_slot)
            free_slot = &aliases[i];
    }
    if (free_slot) {
        memset(free_slot, 0, sizeof *free_slot);
        free_slot->buf = buf;
        free_slot->size = size;
    }
    return free_slot;
}
static uint64_t alias_forgets;
// storage re-specified: the cached host pointer may name old storage, so force a remap
static void alias_forget(GLuint buf) {
    for (int i = 0; i < 16; i++)
        if (aliases[i].buf == buf && aliases[i].host) {
            aliases[i].host = 0;
            aliases[i].maplen = 0;
            alias_forgets++;
        }
}
static uint32_t alias_map(GLenum target, GLuint buf, GLint size, GLint offset, GLint length, GLbitfield access) {
    Alias *alias = alias_for(buf, size);
    if (!alias || alias->bad)
        return 0;
    void *host_ptr = glMapBufferRange(target, offset, length, access);
    if (!host_ptr) {
        alias->bad = 1;
        fprintf(stderr, "[alias] buf %u: host glMapBufferRange returned NULL (err %#x); using shadow path\n", buf,
                glGetError());
        return 0;
    }
    size_t page = (size_t)getpagesize();
    uintptr_t host_addr = (uintptr_t)host_ptr;
    uintptr_t host_page = host_addr & ~(uintptr_t)(page - 1);
    size_t in_page = host_addr - host_page;
    size_t maplen = (in_page + (size_t)length + page - 1) & ~(page - 1);
    if (!alias->region) {
        alias->raw = gmalloc((uint32_t)size + 3u * (uint32_t)page);
        alias->region = (alias->raw + (uint32_t)page - 1) & ~((uint32_t)page - 1);
        alias->region_size = ((uint32_t)size + 2u * (uint32_t)page) & ~((uint32_t)page - 1);
    }
    if (maplen > alias->region_size) {
        glUnmapBuffer(target);
        alias->bad = 1;
        fprintf(stderr, "[alias] buf %u: mapping %zu bytes exceeds region; using shadow path\n", buf, maplen);
        return 0;
    }
    int remap = gl_alias == 2 || alias->host != host_page || alias->maplen != maplen ||
                (gl_alias == 1 && (access & (GL_MAP_INVALIDATE_BUFFER_BIT | GL_MAP_INVALIDATE_RANGE_BIT)));
    if (remap) {
        mach_vm_address_t dst = (mach_vm_address_t)(uintptr_t)(M + alias->region);
        vm_prot_t cur_prot = 0;
        vm_prot_t max_prot = 0;
        kern_return_t kr =
            mach_vm_remap(mach_task_self(), &dst, maplen, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                          (mach_vm_address_t)host_page, FALSE, &cur_prot, &max_prot, VM_INHERIT_NONE);
        if (kr != KERN_SUCCESS || !(cur_prot & VM_PROT_WRITE)) {
            glUnmapBuffer(target);
            alias->bad = 1;
            mmap(M + alias->region, alias->region_size, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANON,
                 -1, 0);
            fprintf(stderr, "[alias] buf %u: mach_vm_remap failed (kr %d, prot %d); using shadow path\n", buf, kr,
                    cur_prot);
            return 0;
        }
        alias->host = host_page;
        alias->maplen = maplen;
        alias_remaps++;
    }
    alias_maps++;
    if (alias_maps <= 6 || (alias_maps % 50000) == 0)
        fprintf(stderr,
                "[alias] map #%llu buf %u host %p (in-page %zu) off %d len %d acc %#x | remaps %llu, forgets %llu\n",
                (unsigned long long)alias_maps, buf, host_ptr, in_page, offset, length, access,
                (unsigned long long)alias_remaps, (unsigned long long)alias_forgets);
    return alias->region + (uint32_t)in_page;
}
static void alias_unmap(Mapping *m) {
    // correctness check: every 20000th alias map (first 5), compare the guest view with what the driver holds
    if (alias_checks < 5 && (alias_maps % 20000) == 0) {
        alias_checks++;
        uint8_t *tmp = malloc((size_t)m->size);
        uint8_t *guest = M + m->shadow;
        glUnmapBuffer(m->target);
        glGetBufferSubData(m->target, m->offset, m->size, tmp);
        size_t differing = 0;
        size_t first = (size_t)-1;
        for (GLint k = 0; k < m->size; k++)
            if (tmp[k] != guest[k]) {
                differing++;
                if (first == (size_t)-1)
                    first = (size_t)k;
            }
        fprintf(stderr, "[alias] check %llu (map #%llu): %zu of %d bytes differ%s\n", (unsigned long long)alias_checks,
                (unsigned long long)alias_maps, differing, m->size,
                differing ? " <-- ALIAS IS NOT THE BUFFER" : " (alias matches driver)");
        if (differing)
            fprintf(stderr, "[alias]   first difference at byte %zu\n", first);
        free(tmp);
        return;
    }
    glUnmapBuffer(m->target);
}
// an ebp frame: the caller's ebp, then the return address
#define FRAME_SAVED_EBP 0
#define FRAME_RETURN 4
// passive log of the guest call chain for big ring-buffer maps (first 30 distinct chains)
static void map_chain_log(CPU *c, GLint length, GLbitfield access) {
    static int seen;
    static int calls;
    static uint32_t hashes[32];
    if (seen >= 30 || length < 4 * 1024 * 1024 || ++calls > 20000)
        return;
    uint32_t chain[9];
    int depth = 0;
    chain[depth++] = rd32(c->esp);
    for (uint32_t frame = c->ebp; depth < 9 && frame > 0x1000 && frame < 0xF0000000u;) {
        chain[depth++] = rd32(frame + FRAME_RETURN);
        uint32_t next_frame = rd32(frame + FRAME_SAVED_EBP);
        if (next_frame <= frame)
            break;
        frame = next_frame;
    }
    uint32_t hash = 2166136261u;
    for (int k = 0; k < depth; k++)
        hash = (hash ^ chain[k]) * 16777619u;
    hash ^= access;
    for (int k = 0; k < seen; k++)
        if (hashes[k] == hash)
            return;
    hashes[seen++] = hash;
    fprintf(stderr, "[mapchain] #%d (call %d) acc %#x len %d esp %08x ebp %08x:", seen, calls, access, length, c->esp,
            c->ebp);
    for (int k = 0; k < depth; k++)
        fprintf(stderr, " %08x", chain[k]);
    fprintf(stderr, "\n");
}

// ---------- core-profile (GL 3.2) calls that pass pointers or objects (BioShock Infinite) ----------
// glMapBufferRange(target, offset, length, access): guest shadow of the range, written back on unmap or explicit flush
void I__glMapBufferRange(CPU *c) {
    gl_trace("glMapBufferRange");
    gl_trace_args("glMapBufferRange", c, 4);
    GLenum target = ARG(0);
    GLint offset = (GLint)ARG(1);
    GLint length = (GLint)ARG(2);
    GLbitfield access = ARG(3);
    GLint buf = 0;
    GLint size = 0;
    glGetIntegerv(binding_query(target), &buf);
    glGetBufferParameteriv(target, GL_BUFFER_SIZE, &size);
    if (!buf || length <= 0 || size <= 0 || offset + length > size) {
        RET(0);
        return;
    }
    map_chain_log(c, length, access);
    // "Alias" = the game's mapped vertex/index buffers point straight at the GL driver's memory (mach_vm_remap)
    // instead of being copied on every map/unmap. On with rt32_game.gl_fast_buffers; RT32_NO_ALIAS=1 turns it off,
    // RT32_ALIAS=n forces a mode.
    if (gl_alias < 0) {
        const char *env = getenv("RT32_ALIAS");
        gl_alias = env ? atoi(env) : (rt32_game.gl_fast_buffers && !getenv("RT32_NO_ALIAS"));
        if (gl_alias)
            fprintf(stderr, "[alias] mode %d%s\n", gl_alias,
                    env ? "" : " (rt32_game.gl_fast_buffers; RT32_NO_ALIAS=1 turns it off)");
    }
    if (gl_alias && (access & GL_MAP_WRITE_BIT) && !(access & (GL_MAP_READ_BIT | GL_MAP_FLUSH_EXPLICIT_BIT)) &&
        size >= DIRTY_MIN) {
        uint32_t guest = alias_map(target, (GLuint)buf, size, offset, length, access);
        if (guest)
            for (int i = 0; i < 64; i++)
                if (!maps[i].shadow) {
                    Mapping *m = &maps[i];
                    m->target = target;
                    m->buf = (GLuint)buf;
                    m->size = length;
                    m->access = access;
                    m->offset = offset;
                    m->ranged = 1;
                    m->flushed = 0;
                    m->alias = 1;
                    m->shadow = guest;
                    gl_map_count++;
                    RET(guest);
                    return;
                }
        if (guest) {
            fprintf(stderr, "[gl] too many mapped buffers\n");
            abort();
        }
    }
    for (int i = 0; i < 64; i++)
        if (!maps[i].shadow) {
            Mapping *m = &maps[i];
            m->target = target;
            m->buf = (GLuint)buf;
            m->size = length;
            m->access = access;
            m->offset = offset;
            m->ranged = 1;
            m->alias = 0;
            m->flushed = (access & GL_MAP_FLUSH_EXPLICIT_BIT) != 0;
            int keep = !(access & (GL_MAP_INVALIDATE_BUFFER_BIT | GL_MAP_INVALIDATE_RANGE_BIT));
            m->shadow = buffer_shadow(target, (GLuint)buf, size, keep);
            gl_map_count++;
            if (access & GL_MAP_READ_BIT) {
                glGetBufferSubData(target, offset, length, M + m->shadow + offset);
                gl_readback_bytes += (uint64_t)length;
            }
            {
                static int logged;
                if (logged < 12 && length >= DIRTY_MIN) {
                    logged++;
                    fprintf(stderr, "[gl] big glMapBufferRange: buf %d size %d off %d len %d access %#x\n", buf, size,
                            offset, length, access);
                }
            }
            if (gl_mapfix < 0)
                gl_mapfix = rt32_game.gl_fast_buffers && getenv("RT32_NO_MAPFIX") == NULL;
            if (gl_mapfix && (access & GL_MAP_WRITE_BIT) && !m->flushed && size >= DIRTY_MIN &&
                (m->shadow & ((uint32_t)getpagesize() - 1)) == 0) {
                // whole buffer protected; upload clipped to the range
                m->flushed = 2;
                m->dirty_size = size;
                dirty_begin(i, m->shadow, size);
            }
            RET(m->shadow + (uint32_t)offset);
            return;
        }
    fprintf(stderr, "[gl] too many mapped buffers\n");
    abort();
}
// (target, offset within the mapping, length)
void I__glFlushMappedBufferRange(CPU *c) {
    gl_trace("glFlushMappedBufferRange");
    GLenum target = ARG(0);
    GLint buf = 0;
    glGetIntegerv(binding_query(target), &buf);
    for (int i = 0; i < 64; i++)
        if (maps[i].shadow && maps[i].buf == (GLuint)buf && maps[i].target == target) {
            Mapping *m = &maps[i];
            // ranged: offset is relative to the mapped range; APPLE style on a whole-buffer map:
            // relative to the buffer (offset = 0)
            glBufferSubData(target, m->offset + (GLint)ARG(1), (GLsizeiptr)ARG(2), M + m->shadow + m->offset + ARG(1));
            gl_flush_bytes += ARG(2);
            if (!m->ranged && m->flushed != 2)
                m->flushed = 1;
            return;
        }
}
void I__glFlushMappedBufferRangeAPPLE(CPU *c) {
    I__glFlushMappedBufferRange(c);
}
// sync objects: host GLsync pointers behind small guest handles
static GLsync syncs[4096];
static uint32_t sync_next = 1;
static uint32_t sync_new_handle(GLsync sync) {
    for (uint32_t i = 1; i < 4096; i++) {
        uint32_t slot = (sync_next + i) % 4096;
        if (slot && !syncs[slot]) {
            syncs[slot] = sync;
            sync_next = slot;
            return slot;
        }
    }
    fprintf(stderr, "[gl] sync table full\n");
    abort();
}
static GLsync sync_of(uint32_t handle) {
    return handle && handle < 4096 ? syncs[handle] : NULL;
}
void I__glFenceSync(CPU *c) {
    GLsync sync = glFenceSync((GLenum)ARG(0), (GLbitfield)ARG(1));
    RET(sync ? sync_new_handle(sync) : 0);
}
void I__glDeleteSync(CPU *c) {
    GLsync sync = sync_of(ARG(0));
    if (sync) {
        glDeleteSync(sync);
        syncs[ARG(0)] = NULL;
    }
}
void I__glClientWaitSync(CPU *c) {   // (sync, flags, GLuint64 timeout = 2 slots)
    GLsync sync = sync_of(ARG(0));
    uint64_t timeout = (uint64_t)ARG(2) | ((uint64_t)ARG(3) << 32);
    RET(sync ? glClientWaitSync(sync, (GLbitfield)ARG(1), timeout) : GL_ALREADY_SIGNALED);
}
void I__glWaitSync(CPU *c) {
    GLsync sync = sync_of(ARG(0));
    if (sync)
        glWaitSync(sync, (GLbitfield)ARG(1), GL_TIMEOUT_IGNORED);
}
// glGetStringi: guest copies, cached per index
// Features that are core in the host context (so no longer listed as extensions) but that the game looks up
// by name; they are appended after the host's own extensions, for glGetStringi and GL_NUM_EXTENSIONS alike.
static const char *core_ext_names[] = { "GL_ARB_texture_swizzle", "GL_EXT_texture_swizzle" };
#define NCORE_EXT 2
static GLint host_num_ext(void) {
    static GLint count = -1;
    if (count < 0)
        glGetIntegerv(GL_NUM_EXTENSIONS, &count);
    return count;
}
// straight into guest memory (some pnames return arrays), then adjust GL_NUM_EXTENSIONS
void I__glGetIntegerv(CPU *c) {
    GLenum pname = ARG(0);
    gl_trace("glGetIntegerv");
    gl_trace_args("glGetIntegerv", c, 2);
    if (!ARG(1))
        return;
    glGetIntegerv(pname, (GLint *)G2H(ARG(1)));
    if (pname == GL_NUM_EXTENSIONS) {
        wr32(ARG(1), (uint32_t)(host_num_ext() + NCORE_EXT));
        static int once;
        if (!once++)
            fprintf(stderr, "[gl] GL_NUM_EXTENSIONS: %d host + %d core\n", host_num_ext(), NCORE_EXT);
    }
}
void I__glGetStringi(CPU *c) {
    static uint32_t copies[1024];
    GLenum name = ARG(0);
    uint32_t i = ARG(1);
    if (name == GL_EXTENSIONS && i >= (uint32_t)host_num_ext() && i < (uint32_t)host_num_ext() + NCORE_EXT) {
        static uint32_t extra[NCORE_EXT];
        uint32_t core_index = i - (uint32_t)host_num_ext();
        if (!extra[core_index]) {
            extra[core_index] = gstrdup(core_ext_names[core_index]);
            fprintf(stderr, "[gl] glGetStringi: reporting %s (core in this context)\n", core_ext_names[core_index]);
        }
        RET(extra[core_index]);
        return;
    }
    if (name == GL_EXTENSIONS && i < 1024) {
        if (!copies[i]) {
            const char *text = (const char *)glGetStringi(name, i);
            copies[i] = text ? gstrdup(text) : 0;
        }
        RET(copies[i]);
        return;
    }
    const char *text = (const char *)glGetStringi(name, i);
    RET(text ? gstrdup(text) : 0);
}

// Shader compile/link with diagnostics: failures print the driver's log (the first 30), successes are counted.
static int shaders_compiled;
static int shaders_failed;
static int programs_linked;
static int programs_failed;
// shader census, to judge whether warming shaders up ahead of time could help. Each source text is
// hashed; compile time is added up separately for texts seen for the first time and for repeats. If repeats turn out
// much cheaper, the driver keeps compiled shaders around and compiling early would pay off later.
#define SH_SEEN 16384
static uint64_t sh_seen[SH_SEEN];
volatile uint32_t gl_sh_new;
volatile uint32_t gl_sh_repeat;
volatile uint64_t gl_sh_new_ticks;
volatile uint64_t gl_sh_repeat_ticks;
static int sh_note_source(GLuint shader) {   // returns 1 if this exact source was compiled before in this run
    static char *buf;
    static GLint cap;
    GLint len = 0;
    glGetShaderiv(shader, GL_SHADER_SOURCE_LENGTH, &len);
    if (len <= 0)
        return 0;
    if (len > cap) {
        free(buf);
        cap = len + 4096;
        buf = malloc((size_t)cap);
    }
    GLsizei got = 0;
    glGetShaderSource(shader, cap, &got, buf);
    uint64_t hash = 1469598103934665603ull;   // FNV-1a
    for (GLsizei i = 0; i < got; i++)
        hash = (hash ^ (uint8_t)buf[i]) * 1099511628211ull;
    if (!hash)
        hash = 1;
    for (uint32_t i = (uint32_t)(hash % SH_SEEN), k = 0; k < SH_SEEN; k++, i = (i + 1) % SH_SEEN) {
        if (sh_seen[i] == hash)
            return 1;
        if (!sh_seen[i]) {
            sh_seen[i] = hash;
            return 0;
        }
    }
    return 0;
}
static void glCompileShader_impl(CPU *c) {
    GLuint shader = ARG(0);
    int repeat = sh_note_source(shader);
    uint64_t start = host_uptime_ticks();
    glCompileShader(shader);
    if (repeat) {
        gl_sh_repeat++;
        gl_sh_repeat_ticks += host_uptime_ticks() - start;
    } else {
        gl_sh_new++;
        gl_sh_new_ticks += host_uptime_ticks() - start;
    }
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok) {
        if (++shaders_compiled % 200 == 0)
            fprintf(stderr, "[gl] %d shaders compiled (%d failed)\n", shaders_compiled, shaders_failed);
        return;
    }
    if (++shaders_failed <= 30) {
        char log[2048] = "";
        glGetShaderInfoLog(shader, sizeof log, NULL, log);
        GLint type = 0;
        glGetShaderiv(shader, GL_SHADER_TYPE, &type);
        fprintf(stderr, "[gl] shader %u (%s) failed to compile:\n%s\n", shader,
                type == GL_VERTEX_SHADER     ? "vertex"
                : type == GL_FRAGMENT_SHADER ? "fragment"
                                             : "other",
                log);
        if (shaders_failed <= 2) {   // show the start of the generated GLSL once or twice
            char src[1500] = "";
            glGetShaderSource(shader, sizeof src, NULL, src);
            fprintf(stderr, "[gl] --- source (first 1500 chars) ---\n%s\n[gl] ---\n", src);
        }
    }
}
// the frame in which each program was linked, so a slow draw can be recognised as "first use of a
// brand-new shader program" (the driver builds its real pipeline at that first draw, not at link time).
static void glLinkProgram_impl(CPU *c) {
    GLuint program = ARG(0);
    {
        extern volatile int host_present_count;
        gl_prog_linked_at[program & 0xFFFF] = host_present_count + 1;
    }
    glLinkProgram(program);
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (getenv("RT32_DUMP_SHADERS")) {   // debug: which shader sources make up each program
        GLuint shaders[4] = { 0 };
        GLsizei count = 0;
        glGetAttachedShaders(program, 4, &count, shaders);
        fprintf(stderr, "[gl] link prog %u:", program);
        for (GLsizei i = 0; i < count; i++)
            fprintf(stderr, " shader %u", shaders[i]);
        fprintf(stderr, "\n");
    }
    if (ok) {
        programs_linked++;
        return;
    }
    if (++programs_failed <= 20) {
        char log[2048] = "";
        glGetProgramInfoLog(program, sizeof log, NULL, log);
        fprintf(stderr, "[gl] program %u failed to link:\n%s\n", program, log);
    }
}

// RT32_WARM=1 (off by default): shader warm-up. The first draw with each new shader program stalls for 10-90 ms while
// the driver builds its real pipeline. The game validates every program right after creating it (during loading), so
// this draws one invisible triangle with the program at that moment, into a tiny private framebuffer, to get the
// driver to do that work during loading. The game's real draws use other vertex layouts and render targets, so the
// driver may still build another pipeline at the first real draw.
static int gl_warm = -1;
static void gl_warm_program(GLuint program) {
    static GLuint fbo;
    static GLuint tex;
    static GLuint depth_renderbuffer;
    static GLuint vao;
    static uint64_t ticks;
    static uint64_t worst;
    static uint32_t warmed;
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok)
        return;
    GLint old_program = 0;
    GLint old_draw_framebuffer = 0;
    GLint old_vertex_array = 0;
    GLint old_viewport[4];
    glGetIntegerv(GL_CURRENT_PROGRAM, &old_program);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &old_draw_framebuffer);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &old_vertex_array);
    glGetIntegerv(GL_VIEWPORT, old_viewport);
    if (!fbo) {
        GLint old_texture = 0;
        GLint old_renderbuffer = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &old_texture);
        glGetIntegerv(GL_RENDERBUFFER_BINDING, &old_renderbuffer);
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glGenRenderbuffers(1, &depth_renderbuffer);
        glBindRenderbuffer(GL_RENDERBUFFER, depth_renderbuffer);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, 8, 8);
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER,
                                  depth_renderbuffer);
        glGenVertexArrays(1, &vao);
        glBindTexture(GL_TEXTURE_2D, (GLuint)old_texture);
        glBindRenderbuffer(GL_RENDERBUFFER, (GLuint)old_renderbuffer);
    }
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
    glViewport(0, 0, 8, 8);
    glBindVertexArray(vao);
    glUseProgram(program);
    uint64_t start = host_uptime_ticks();
    glDrawArrays(GL_TRIANGLES, 0, 3);   // three identical vertices: nothing is rasterised, but the pipeline must exist
    uint64_t duration = host_uptime_ticks() - start;
    glUseProgram((GLuint)old_program);
    glBindVertexArray((GLuint)old_vertex_array);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)old_draw_framebuffer);
    glViewport(old_viewport[0], old_viewport[1], old_viewport[2], old_viewport[3]);
    while (glGetError()) {   // a program whose samplers are not set up yet cannot be drawn; that is fine
    }
    ticks += duration;
    if (duration > worst)
        worst = duration;
    if (++warmed % 250 == 0) {
        HostTickLength tick_length = host_tick_length();
        fprintf(stderr, "[warm] %u programs warmed up, %.0f ms in total, slowest %.1f ms\n", warmed,
                (double)ticks * tick_length.numer / tick_length.denom / 1e6,
                (double)worst * tick_length.numer / tick_length.denom / 1e6);
    }
}
void I__glValidateProgram(CPU *c) {
    gl_trace("glValidateProgram");
    gl_enter(c);
    GLuint program = ARG(0);
    glValidateProgram(program);
    if (gl_warm < 0) {
        const char *env = getenv("RT32_WARM");
        gl_warm = env && atoi(env);
        if (gl_warm)
            fprintf(stderr, "[warm] shader warm-up experiment is ON\n");
    }
    if (gl_warm)
        gl_warm_program(program);
    gl_leave();
}

// Hitch logging: host time spent compiling/linking shaders, read and reset by the host every present
volatile uint64_t rt_hitch_shader_ticks;
volatile uint32_t rt_hitch_shader_n;
void I__glCompileShader(CPU *c) {
    uint64_t start = host_uptime_ticks();
    glCompileShader_impl(c);
    rt_hitch_shader_ticks += host_uptime_ticks() - start;
    rt_hitch_shader_n++;
}
void I__glLinkProgram(CPU *c) {
    uint64_t start = host_uptime_ticks();
    glLinkProgram_impl(c);
    rt_hitch_shader_ticks += host_uptime_ticks() - start;
}

volatile uint64_t rt_hitch_io_ticks;
volatile uint64_t rt_hitch_io_bytes;
volatile uint64_t rt_hitch_unmap_ticks;
volatile uint32_t rt_hitch_faults;
