// AppKit half of the DXVK smoke test (kept apart from windows.h: ObjC and Win32 both define BOOL)
#import <Cocoa/Cocoa.h>
#import <QuartzCore/CAMetalLayer.h>
static NSWindow *smoke_ns_window;
static CAMetalLayer *smoke_metal_layer;
extern "C" void *smoke_window(int w, int h) {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    smoke_ns_window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, w, h)
                                                  styleMask:NSWindowStyleMaskTitled
                                                    backing:NSBackingStoreBuffered
                                                      defer:NO];
    smoke_metal_layer = [CAMetalLayer layer];
    smoke_ns_window.contentView.wantsLayer = YES;
    smoke_ns_window.contentView.layer = smoke_metal_layer;
    smoke_metal_layer.drawableSize = CGSizeMake(w, h);
    [smoke_ns_window makeKeyAndOrderFront:nil];
    return (__bridge void *)smoke_ns_window;
}
extern "C" void *smoke_layer(void) {
    return (__bridge void *)smoke_metal_layer;
}
extern "C" void smoke_pump(void) {
    NSEvent *event;
    while ((event = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:nil inMode:NSDefaultRunLoopMode dequeue:YES]))
        [NSApp sendEvent:event];
}
