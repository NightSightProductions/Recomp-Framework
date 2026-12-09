// On-screen game controls, for playing on an iPhone or iPad without a controller. Off unless the app asks for them
// (docs/ios.md: IOS_TOUCH_CONTROLS, or RT_TOUCH_CONTROLS when it starts).
//
// Apple's frameworks draw them and report them as one more GCController, which the runtime's gamepad code reads as
// it reads any other: TouchController's controls from iOS 26 on, GCVirtualController's before that. They show while
// no other controller is connected, and step aside (disconnect) when one is, so that one becomes the first player.
#import <GameController/GameController.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <TouchController/TouchController.h>
#import <UIKit/UIKit.h>
#include <stdlib.h>
#include "host/ios/app.h"

static const NSUInteger MAX_TOUCHES = 16;

// The app's Info.plist (make_ios_app.py --touch-controls), unless RT_TOUCH_CONTROLS=0 or 1 says otherwise.
static BOOL touch_controls_wanted(void) {
    const char *setting = getenv("RT_TOUCH_CONTROLS");
    if (setting && *setting)
        return atoi(setting) != 0;
    return [[NSBundle.mainBundle objectForInfoDictionaryKey:@"RecompTouchControls"] boolValue];
}

// ---------------- TouchController (iOS 26 and later) ----------------

// A see-through layer over the game's windows that TouchController draws its controls into. A touch on a control is
// the controls'; any other touch passes through to the game's window below.
API_AVAILABLE(ios(26.0))
@interface HostTouchControlsView : UIView
@property(nonatomic, strong) TCTouchController *controller;
@property(nonatomic, strong) id<MTLCommandQueue> queue;
@property(nonatomic, strong) CADisplayLink *display_link;
@property(nonatomic, strong) NSMutableArray *touch_slots;   // TouchController knows a touch by its index here
@end

@implementation HostTouchControlsView

+ (Class)layerClass {
    return [CAMetalLayer class];
}

- (instancetype)initWithFrame:(CGRect)frame {
    self = [super initWithFrame:frame];
    if (!self)
        return nil;
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    CAMetalLayer *layer = (CAMetalLayer *)self.layer;
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.opaque = NO;
    self.backgroundColor = UIColor.clearColor;
    self.multipleTouchEnabled = YES;
    self.queue = [device newCommandQueue];
    self.touch_slots = [NSMutableArray array];
    for (NSUInteger slot = 0; slot < MAX_TOUCHES; slot++)
        [self.touch_slots addObject:NSNull.null];

    TCTouchControllerDescriptor *descriptor = [TCTouchControllerDescriptor new];
    descriptor.device = device;
    descriptor.colorPixelFormat = MTLPixelFormatBGRA8Unorm;
    descriptor.depthAttachmentPixelFormat = MTLPixelFormatInvalid;
    descriptor.stencilAttachmentPixelFormat = MTLPixelFormatInvalid;
    descriptor.sampleCount = 1;
    self.controller = [[TCTouchController alloc] initWithDescriptor:descriptor];

    self.display_link = [CADisplayLink displayLinkWithTarget:self selector:@selector(draw)];
    [self.display_link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    return self;
}

// An Xbox-style layout: two sticks, a direction pad, four face buttons, shoulders, triggers, Menu and View.
- (void)layOutControls {
    NSArray<TCControlLabel *> *labels = @[
        TCControlLabel.leftThumbstick,     TCControlLabel.rightThumbstick,    TCControlLabel.directionPad,
        TCControlLabel.buttonA,            TCControlLabel.buttonB,            TCControlLabel.buttonX,
        TCControlLabel.buttonY,            TCControlLabel.buttonLeftShoulder, TCControlLabel.buttonRightShoulder,
        TCControlLabel.buttonLeftTrigger,  TCControlLabel.buttonRightTrigger, TCControlLabel.buttonMenu,
        TCControlLabel.buttonOptions,
    ];
    [self.controller automaticallyLayoutControlsForLabels:labels];
}

- (void)layoutSubviews {
    [super layoutSubviews];
    CGSize points = self.bounds.size;
    CGFloat scale = self.window.screen.nativeScale ?: UIScreen.mainScreen.nativeScale;
    CGSize pixels = CGSizeMake(points.width * scale, points.height * scale);
    if (CGSizeEqualToSize(points, self.controller.size))
        return;
    self.contentScaleFactor = scale;
    ((CAMetalLayer *)self.layer).drawableSize = pixels;
    self.controller.size = points;
    self.controller.drawableSize = pixels;
    [self layOutControls];
}

- (UIView *)hitTest:(CGPoint)point withEvent:(UIEvent *)event {
    if (self.hidden || ![self.controller controlAtPoint:point])
        return nil;
    return self;
}

- (NSInteger)slotForTouch:(UITouch *)touch claim:(BOOL)claim {
    NSUInteger slot = [self.touch_slots indexOfObjectIdenticalTo:touch];
    if (slot != NSNotFound)
        return (NSInteger)slot;
    if (!claim)
        return -1;
    slot = [self.touch_slots indexOfObjectIdenticalTo:NSNull.null];
    if (slot == NSNotFound)
        return -1;
    self.touch_slots[slot] = touch;
    return (NSInteger)slot;
}

- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    for (UITouch *touch in touches) {
        NSInteger slot = [self slotForTouch:touch claim:YES];
        if (slot >= 0)
            [self.controller handleTouchBeganAtPoint:[touch locationInView:self] index:slot];
    }
}

- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    for (UITouch *touch in touches) {
        NSInteger slot = [self slotForTouch:touch claim:NO];
        if (slot >= 0)
            [self.controller handleTouchMovedAtPoint:[touch locationInView:self] index:slot];
    }
}

- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    for (UITouch *touch in touches) {
        NSInteger slot = [self slotForTouch:touch claim:NO];
        if (slot < 0)
            continue;
        [self.controller handleTouchEndedAtPoint:[touch locationInView:self] index:slot];
        self.touch_slots[(NSUInteger)slot] = NSNull.null;
    }
}

- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    [self touchesEnded:touches withEvent:event];
}

// Each display refresh: the controls, pressed or not, on a clear picture.
- (void)draw {
    if (self.hidden || self.controller.size.width <= 0)
        return;
    id<CAMetalDrawable> drawable = [(CAMetalLayer *)self.layer nextDrawable];
    if (!drawable)
        return;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    id<MTLCommandBuffer> commands = [self.queue commandBuffer];
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    [self.controller renderUsingRenderCommandEncoder:encoder];
    [encoder endEncoding];
    [commands presentDrawable:drawable];
    [commands commit];
}

@end

// ---------------- showing them ----------------

static UIView *controls_view;                    // TouchController's layer, from iOS 26 on
static GCVirtualController *virtual_controller;   // before iOS 26
static BOOL controls_shown;

// The controller the on-screen controls appear as.
static GCController *on_screen_controller(void) {
    if (@available(iOS 26.0, *)) {
        if (controls_view)
            return ((HostTouchControlsView *)controls_view).controller.controller;
    }
    return virtual_controller.controller;
}

static BOOL another_controller_connected(void) {
    GCController *ours = on_screen_controller();
    for (GCController *controller in GCController.controllers)
        if (controller != ours)
            return YES;
    return NO;
}

static void show_controls(BOOL show) {
    if (show == controls_shown)
        return;
    controls_shown = show;
    if (@available(iOS 26.0, *)) {
        if (controls_view) {
            HostTouchControlsView *view = (HostTouchControlsView *)controls_view;
            view.hidden = !show;
            if (show)
                [view.controller connect];
            else
                [view.controller disconnect];
            return;
        }
    }
    if (show)
        [virtual_controller connectWithReplyHandler:nil];
    else
        [virtual_controller disconnect];
}

static void update_controls(void) {
    show_controls(!another_controller_connected());
}

static GCVirtualController *make_virtual_controller(void) {
    GCVirtualControllerConfiguration *configuration = [GCVirtualControllerConfiguration new];
    configuration.elements = [NSSet setWithArray:@[
        GCInputLeftThumbstick, GCInputRightThumbstick, GCInputButtonA, GCInputButtonB, GCInputButtonX,
        GCInputButtonY, GCInputLeftShoulder, GCInputRightShoulder
    ]];
    return [[GCVirtualController alloc] initWithConfiguration:configuration];
}

void host_ios_touch_controls_start(void) {
    if (!touch_controls_wanted())
        return;
    if (@available(iOS 26.0, *)) {
        if (TCTouchController.isSupported) {
            UIView *root = host_ios_root_controller().view;
            controls_view = [[HostTouchControlsView alloc] initWithFrame:root.bounds];
            controls_view.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
            controls_view.hidden = YES;
            [root addSubview:controls_view];
        }
    }
    if (!controls_view)
        virtual_controller = make_virtual_controller();
    NSNotificationCenter *notifications = NSNotificationCenter.defaultCenter;
    for (NSNotificationName name in @[ GCControllerDidConnectNotification, GCControllerDidDisconnectNotification ])
        [notifications addObserverForName:name
                                   object:nil
                                    queue:NSOperationQueue.mainQueue
                               usingBlock:^(NSNotification *note) {
                                   (void)note;
                                   update_controls();
                               }];
    update_controls();
}

void host_ios_touch_controls_to_front(void) {
    if (controls_view)
        [controls_view.superview bringSubviewToFront:controls_view];
}
