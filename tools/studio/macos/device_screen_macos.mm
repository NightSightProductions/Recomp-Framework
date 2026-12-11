// The screen of an iPhone or iPad on a cable, for the viewport (platform.h): the Mac's screen capture of iOS devices.
//
// macOS lists a device's screen as a capture device only once a program allows "screen capture devices" through
// CoreMediaIO (QuickTime Player's movie recording does the same). The device then appears after a moment, as a muxed
// (video and audio) AVCaptureDevice whose uniqueID is its UDID. An AVCaptureSession delivers its frames as BGRA
// pixel buffers on a queue of its own; each is copied, and the studio takes the newest one when it draws.
// The capture counts as using a camera, so macOS asks once whether Recomp Studio may (NSCameraUsageDescription).
#include "../platform.h"
#import <AVFoundation/AVFoundation.h>
#import <CoreMediaIO/CMIOHardware.h>
#include <atomic>
#include <mutex>

static const double LOOK_EVERY_SECONDS = 0.5;   // how often to look for the device while it hasn't appeared
static const int LOOK_AT_MOST = 30;   // then give up: 15 seconds

@interface DeviceScreenReceiver : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@end

static std::mutex frame_lock;   // guards the frame and the status, written on the capture queue
static std::vector<unsigned char> frame_pixels;
static int frame_width = 0;
static int frame_height = 0;
static bool frame_is_new = false;
static std::string status;

static AVCaptureSession *session;
static DeviceScreenReceiver *receiver;
static dispatch_queue_t capture_queue;
static std::atomic<int> search_number{ 0 };   // a newer start or a stop ends an older search
static bool showing = false;   // between a start and a stop (the main thread's)

static void set_status(const std::string &text) {
    std::lock_guard<std::mutex> hold(frame_lock);
    status = text;
}

@implementation DeviceScreenReceiver
- (void)captureOutput:(AVCaptureOutput *)output
    didOutputSampleBuffer:(CMSampleBufferRef)sample
           fromConnection:(AVCaptureConnection *)connection {
    CVPixelBufferRef image = CMSampleBufferGetImageBuffer(sample);
    if (!image)
        return;
    CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    int width = (int)CVPixelBufferGetWidth(image);
    int height = (int)CVPixelBufferGetHeight(image);
    size_t row_bytes = CVPixelBufferGetBytesPerRow(image);
    const unsigned char *rows = (const unsigned char *)CVPixelBufferGetBaseAddress(image);
    {
        std::lock_guard<std::mutex> hold(frame_lock);
        size_t packed_row = (size_t)width * 4;
        frame_pixels.resize(packed_row * height);
        for (int y = 0; y < height; y++)
            memcpy(frame_pixels.data() + packed_row * y, rows + row_bytes * y, packed_row);
        frame_width = width;
        frame_height = height;
        frame_is_new = true;
        status.clear();
    }
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
}
@end

// Without this, macOS doesn't list iOS devices' screens as capture devices.
static void allow_screen_capture_devices() {
    CMIOObjectPropertyAddress property = { kCMIOHardwarePropertyAllowScreenCaptureDevices,
                                           kCMIOObjectPropertyScopeGlobal, kCMIOObjectPropertyElementMain };
    UInt32 allow = 1;
    CMIOObjectSetPropertyData(kCMIOObjectSystemObject, &property, 0, nullptr, sizeof allow, &allow);
}

// "00008110-000A1B2C3D4E5F60" and "00008110000a1b2c3d4e5f60" are the same device.
static std::string plain_id(const std::string &id) {
    std::string plain;
    for (char character : id)
        if (character != '-')
            plain += (char)tolower((unsigned char)character);
    return plain;
}

static AVCaptureDevice *find_device(const std::string &device_id, const std::string &device_name) {
    NSArray<AVCaptureDeviceType> *types;
    if (@available(macOS 14.0, *))
        types = @[ AVCaptureDeviceTypeExternal ];
    else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"   // the name before macOS 14
        types = @[ AVCaptureDeviceTypeExternalUnknown ];
#pragma clang diagnostic pop
    }
    AVCaptureDeviceDiscoverySession *discovery =
        [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:types
                                                               mediaType:AVMediaTypeMuxed
                                                                position:AVCaptureDevicePositionUnspecified];
    for (AVCaptureDevice *device in discovery.devices) {
        if (plain_id(device.uniqueID.UTF8String) == plain_id(device_id))
            return device;
    }
    for (AVCaptureDevice *device in discovery.devices) {
        if (!device_name.empty() && device_name == device.localizedName.UTF8String)
            return device;
    }
    return nil;
}

static void begin_capture(AVCaptureDevice *device) {
    NSError *problem = nil;
    AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:device error:&problem];
    if (!input) {
        set_status(std::string("The device's screen can't be opened: ") + problem.localizedDescription.UTF8String);
        return;
    }
    AVCaptureVideoDataOutput *output = [[AVCaptureVideoDataOutput alloc] init];
    output.videoSettings = @{ (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA) };
    output.alwaysDiscardsLateVideoFrames = YES;
    receiver = [[DeviceScreenReceiver alloc] init];
    [output setSampleBufferDelegate:receiver queue:capture_queue];
    session = [[AVCaptureSession alloc] init];
    if (![session canAddInput:input] || ![session canAddOutput:output]) {
        session = nil;
        set_status("The device's screen is in use by another program (QuickTime Player?)");
        return;
    }
    [session addInput:input];
    [session addOutput:output];
    [session startRunning];
    set_status("Waiting for the device's first picture (unlock it)");
}

// Looks for the device every half second until it appears (macOS lists it a moment after the capture is allowed).
static void look_for_device(int search, std::string device_id, std::string device_name, int tries_left) {
    if (search != search_number)
        return;
    AVCaptureDevice *device = find_device(device_id, device_name);
    if (device) {
        begin_capture(device);
        return;
    }
    if (tries_left == 0) {
        set_status("The device's screen didn't appear: connect it with a cable, unlock it and trust this Mac");
        return;
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(LOOK_EVERY_SECONDS * NSEC_PER_SEC)), capture_queue, ^{
      look_for_device(search, device_id, device_name, tries_left - 1);
    });
}

bool device_screen_start(const std::string &device_id, const std::string &device_name) {
    device_screen_stop();
    if (!capture_queue)
        capture_queue = dispatch_queue_create("recomp-studio.device-screen", DISPATCH_QUEUE_SERIAL);
    int search = ++search_number;
    showing = true;
    set_status("Looking for the device's screen");
    allow_screen_capture_devices();
    [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo
                             completionHandler:^(BOOL granted) {
                               if (search != search_number)
                                   return;
                               if (!granted) {
                                   set_status("Recomp Studio isn't allowed to use cameras, which a device's screen "
                                              "counts as: System Settings > Privacy & Security > Camera");
                                   return;
                               }
                               dispatch_async(capture_queue, ^{
                                 look_for_device(search, device_id, device_name, LOOK_AT_MOST);
                               });
                             }];
    return true;
}

void device_screen_stop() {
    search_number++;
    showing = false;
    if (capture_queue) {
        dispatch_sync(capture_queue, ^{
          [session stopRunning];
          session = nil;
          receiver = nil;
        });
    }
    std::lock_guard<std::mutex> hold(frame_lock);
    frame_pixels.clear();
    frame_width = 0;
    frame_height = 0;
    frame_is_new = false;
    status.clear();
}

bool device_screen_running() {
    return showing;
}

std::string device_screen_status() {
    std::lock_guard<std::mutex> hold(frame_lock);
    return status;
}

bool device_screen_take_frame(std::vector<unsigned char> &pixels, int &width, int &height) {
    std::lock_guard<std::mutex> hold(frame_lock);
    if (!frame_is_new)
        return false;
    pixels = frame_pixels;
    width = frame_width;
    height = frame_height;
    frame_is_new = false;
    return true;
}
