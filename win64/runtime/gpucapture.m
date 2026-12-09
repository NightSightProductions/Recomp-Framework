// RT_GPU_CAPTURE=seconds[:path]: write a Metal GPU trace (.gputrace, opens in Xcode) of one frame presented that
// many seconds after launch. Default path: ~/Library/Application Support/<data_name>/debug/frame.gputrace.
// Metal only allows captures when MTL_CAPTURE_ENABLED=1 is in the environment before it starts; this sets it,
// and MESA_KK_GPU_CAPTURE=1, which makes KosmicKrisp stub out timestamp queries (GPU timings read as zero).
#import <Metal/Metal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "game.h"
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

enum { CAPTURE_WAITING, CAPTURE_RUNNING, CAPTURE_DONE };
static double capture_at_seconds = -1;   // -1: no capture asked for
static char capture_path[1024];
static int capture_state = CAPTURE_WAITING;
static uint64_t start_nanoseconds;

__attribute__((constructor)) static void gpu_capture_init(void) {
    const char *setting = getenv("RT_GPU_CAPTURE");
    if (!setting || !*setting)
        return;
    capture_at_seconds = atof(setting);
    const char *colon = strchr(setting, ':');
    if (colon && colon[1])
        snprintf(capture_path, sizeof capture_path, "%s", colon + 1);
    else
        snprintf(capture_path, sizeof capture_path, "%s/Library/Application Support/%s/debug/frame.gputrace",
                 getenv("HOME"), rt_game.data_name);
    setenv("MTL_CAPTURE_ENABLED", "1", 1);
    setenv("MESA_KK_GPU_CAPTURE", "1", 1);   // KosmicKrisp: no Metal 4 counter heaps (captures refuse them)
    setenv("MESA_KK_GPU_CAPTURE_IMMEDIATELY", "0", 1);
    start_nanoseconds = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

// called after every present
void rt_gpu_capture_frame(void) {
    if (capture_at_seconds < 0 || capture_state == CAPTURE_DONE)
        return;
    @autoreleasepool {
        MTLCaptureManager *manager = [MTLCaptureManager sharedCaptureManager];
        if (capture_state == CAPTURE_RUNNING) {
            [manager stopCapture];
            capture_state = CAPTURE_DONE;
            rt_log("[gpu] capture written: %s\n", capture_path);
            return;
        }
        if ((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start_nanoseconds) / 1e9 < capture_at_seconds)
            return;
        if (![manager supportsDestination:MTLCaptureDestinationGPUTraceDocument]) {
            rt_log("[gpu] capture to a file is not supported\n");
            capture_state = CAPTURE_DONE;
            return;
        }
        MTLCaptureDescriptor *descriptor = [MTLCaptureDescriptor new];
        descriptor.captureObject = MTLCreateSystemDefaultDevice();
        descriptor.destination = MTLCaptureDestinationGPUTraceDocument;
        [[NSFileManager defaultManager] removeItemAtPath:[NSString stringWithUTF8String:capture_path] error:nil];
        descriptor.outputURL = [NSURL fileURLWithPath:[NSString stringWithUTF8String:capture_path]];
        NSError *error = nil;
        if (![manager startCaptureWithDescriptor:descriptor error:&error]) {
            rt_log("[gpu] capture failed: %s\n", error.localizedDescription.UTF8String);
            capture_state = CAPTURE_DONE;
            return;
        }
        capture_state = CAPTURE_RUNNING;
        rt_log("[gpu] capturing one frame\n");
    }
}
