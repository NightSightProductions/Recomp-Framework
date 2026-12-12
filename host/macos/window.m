// host/window.h on macOS: an NSWindow whose content is a black view holding a CAMetalLayer-backed view, AppKit's
// events handed to the window's HostWindowEvents, and NSCursor.
#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>
#include <math.h>
#include <stdio.h>
#include "host/display.h"
#include "host/embed.h"
#include "host/mouse.h"
#include "host/window.h"
#include "host/macos/ui_thread.h"
#include "host/macos/window_internal.h"

static int windows_exist;
static BOOL covering_used;   // a window has covered the screen (host_window_place_covering)
static NSCursor *current_cursor;   // host_cursor_set's cursor; nil: the system arrow
static BOOL keep_cursor;   // host_cursor_keep

// ---------------- pixels ----------------

static double main_height(void) {   // any thread
    double width;
    double height;
    host_main_display_points(&width, &height);
    return height > 0 ? height : 1080;
}

static double pixels_per_point(void) {
    double points_per_pixel;
    double offset_x;
    double offset_y;
    host_app_pixel_space(&points_per_pixel, &offset_x, &offset_y);
    return 1.0 / points_per_pixel;
}

// a pixel rect as an AppKit screen rect (bottom-left origin)
static NSRect pixels_to_screen(int x, int y, int width, int height) {
    double points_per_pixel;
    double offset_x;
    double offset_y;
    host_app_pixel_space(&points_per_pixel, &offset_x, &offset_y);
    return NSMakeRect(offset_x + x * points_per_pixel, main_height() - (offset_y + (y + height) * points_per_pixel),
                      width * points_per_pixel, height * points_per_pixel);
}

static void screen_to_pixels(NSRect rect, int *x, int *y, int *width, int *height) {
    double points_per_pixel;
    double offset_x;
    double offset_y;
    host_app_pixel_space(&points_per_pixel, &offset_x, &offset_y);
    *x = (int)lround((rect.origin.x - offset_x) / points_per_pixel);
    *y = (int)lround((main_height() - rect.origin.y - rect.size.height - offset_y) / points_per_pixel);
    *width = (int)lround(rect.size.width / points_per_pixel);
    *height = (int)lround(rect.size.height / points_per_pixel);
}

static NSWindowStyleMask style_mask(HostWindowStyle style) {
    if (!style.titled)
        return NSWindowStyleMaskBorderless;
    return NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | (style.resizable ? NSWindowStyleMaskResizable : 0) |
           (style.minimizable ? NSWindowStyleMaskMiniaturizable : 0);
}

// UTF-8, or else Windows-1252 (stringWithUTF8String: gives nil)
static NSString *title_string(const char *text) {
    if (!text)
        return @"";
    NSString *title = [NSString stringWithUTF8String:text];
    if (!title)
        title = [[NSString alloc] initWithBytes:text length:strlen(text) encoding:NSWindowsCP1252StringEncoding];
    return title ? title : @"";
}

// ---------------- the app ----------------

@class HostNSWindow;
static void update_presentation(void);
// RT_EMBED (host/embed.h): the window shown in the studio, its view, and the layer the runtime presents to there
static HostNSWindow *embedded_window;
static NSView *embedded_view;
static CAMetalLayer *embedded_layer;
static CALayer *embedded_root;   // for a scaled-drawable window: the studio's black layer, embedded_layer in it
static void close_every_window(void);
static const HostApp *app_setup;

@interface HostAppDelegate : NSObject <NSApplicationDelegate>
@end
@implementation HostAppDelegate
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)app {
    if (app_setup->second_quit_ends) {
        static int quits;
        int asked_before = quits != 0;
        quits++;
        if (asked_before || !windows_exist)   // a second Quit, or one before any window exists, ends the app
            return NSTerminateNow;
        close_every_window();
        return NSTerminateCancel;
    }
    for (NSWindow *window in app.windows)
        [window performClose:nil];   // Cmd-Q: every window's close event; the app decides
    return NSTerminateCancel;
}
- (void)applicationDidBecomeActive:(NSNotification *)notification {
    for (NSWindow *window in NSApp.windows)   // only when one of the windows is shown
        if (window.visible && [window respondsToSelector:@selector(view)]) {   // a HostNSWindow
            update_presentation();
            break;
        }
    if (app_setup->activated)
        app_setup->activated(1);
}
- (void)applicationDidResignActive:(NSNotification *)notification {
    if (app_setup->activated)
        app_setup->activated(0);
}
@end

void host_app_start(const HostApp *setup) {
    static HostAppDelegate *delegate;
    host_on_main(^{
        if (delegate)
            return;
        app_setup = setup;
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        delegate = [HostAppDelegate new];
        NSApp.delegate = delegate;
        NSMenu *bar = [NSMenu new];
        NSMenu *app = [NSMenu new];
        NSMenuItem *item = [NSMenuItem new];
        if (setup->fullscreen_menu_item) {
            NSMenuItem *fullscreen = [app addItemWithTitle:@"Toggle Full Screen"
                                                    action:@selector(toggleFullScreen:)
                                             keyEquivalent:@"f"];
            fullscreen.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagControl;
        }
        [app addItemWithTitle:@"Quit" action:@selector(terminate:) keyEquivalent:@"q"];
        item.submenu = app;
        [bar addItem:item];
        NSApp.mainMenu = bar;
        [NSApp finishLaunching];
    });
}

void host_app_run(void) {
    @autoreleasepool {
        [NSApp run];
    }
}

static int embedded_focus;   // RT_EMBED: the studio's view of the game has the keyboard

int host_app_is_active(void) {
    __block int active = 0;
    host_on_main(^{
        active = host_embed_active() ? embedded_focus : NSApp.isActive;
    });
    return active;
}

int host_is_ui_thread(void) {
    return [NSThread isMainThread];
}

void host_run_on_ui_thread(void (*work)(void *context), void *context) {
    host_on_main(^{
        work(context);
    });
}

int host_windows_exist(void) {
    return windows_exist;
}

void host_pump(int wait_ms) {
    if (![NSThread isMainThread])
        return;
    if (!windows_exist) {   // no app yet: still run the main queue (a window made on another thread waits on it)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, wait_ms > 0 ? wait_ms / 1000.0 : 0, true);
        return;
    }
    @autoreleasepool {
        NSDate *until = wait_ms > 0 ? [NSDate dateWithTimeIntervalSinceNow:wait_ms / 1000.0] : [NSDate distantPast];
        NSEvent *event;
        while ((event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                           untilDate:until
                                              inMode:NSDefaultRunLoopMode
                                             dequeue:YES])) {
            [NSApp sendEvent:event];
            until = [NSDate distantPast];
        }
        [NSApp updateWindows];
    }
}

double host_refresh_hz(void) {
    __block double hz = 60;
    host_on_main(^{
        NSScreen *screen = NSApp.keyWindow.screen ?: NSScreen.mainScreen;
        if (screen.maximumFramesPerSecond > 0)
            hz = (double)screen.maximumFramesPerSecond;
    });
    return hz;
}

void host_active_screen_points(int *width, int *height) {
    __block NSSize size;
    host_on_main(^{
        size = NSScreen.mainScreen.frame.size;   // AppKit's main screen: the key window's
    });
    *width = (int)size.width;
    *height = (int)size.height;
}

void host_largest_screen_pixels(int *width, int *height) {
    __block int most_width = 0;
    __block int most_height = 0;
    host_on_main(^{
        for (NSScreen *screen in NSScreen.screens) {
            int w = (int)(screen.frame.size.width * screen.backingScaleFactor);
            int h = (int)(screen.frame.size.height * screen.backingScaleFactor);
            if ((long)w * h > (long)most_width * most_height) {
                most_width = w;
                most_height = h;
            }
        }
    });
    *width = most_width;
    *height = most_height;
}

// ---------------- the content view: the Metal layer, and input ----------------

@interface HostView : NSView
@property BOOL scaledDrawable;   // HostWindowStyle.scaled_drawable
@property BOOL firstClickOnlyActivates;   // HostWindowStyle.first_click_only_activates
@property double pixelsPerPoint;   // for a covering window's letterboxed view; 0: the pixel space's
@property const HostWindowEvents *events;
@property void *context;
@property BOOL fittedDrawable;   // HostWindowStyle.fitted_drawable
@property(strong) CAMetalLayer *gameLayer;   // fitted_drawable: the layer the runtime draws to, in the view's layer
@end
// A point in a fitted-drawable view (x and y from 0 to 1 across the view, from its top left) in the drawable's
// pixels. The game layer fits the drawable in the view at its aspect, so a point over the black bars comes out below 0
// or past the drawable's size, as a point outside a Windows client area does.
static void fitted_drawable_point(double x, double y, NSSize view, CGSize drawable, int *out_x, int *out_y) {
    double scale = fmin(view.width / drawable.width, view.height / drawable.height);
    double left = (view.width - drawable.width * scale) / 2;
    double top = (view.height - drawable.height * scale) / 2;
    *out_x = (int)floor((x * view.width - left) / scale);
    *out_y = (int)floor((y * view.height - top) / scale);
}

// A scaled drawable keeps the runtime's size: its layer is exactly the drawable's size in points at a contentsScale of
// 1, and a transform scales it to fit its black superlayer, centred. A Vulkan driver sizes a swapchain from the layer
// (bounds times contentsScale), so the swapchain's images stay the runtime's size, whatever the window's.
static void fit_game_layer(CAMetalLayer *layer) {
    CGSize area = layer.superlayer.bounds.size;
    CGSize drawable = layer.drawableSize;
    if (drawable.width < 1 || drawable.height < 1 || area.width < 1 || area.height < 1)
        return;
    double scale = fmin(area.width / drawable.width, area.height / drawable.height);
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    layer.contentsScale = 1;
    layer.bounds = CGRectMake(0, 0, drawable.width, drawable.height);
    layer.position = CGPointMake(area.width / 2, area.height / 2);
    layer.transform = CATransform3DMakeScale(scale, scale, 1);
    [CATransaction commit];
}
// Fits a game layer again whenever its drawable changes size: the runtime may set it at any time, from any thread
@interface GameLayerFitter : NSObject
@end
@implementation GameLayerFitter
- (void)observeValueForKeyPath:(NSString *)keyPath
                      ofObject:(id)object
                        change:(NSDictionary *)change
                       context:(void *)context {
    CAMetalLayer *layer = object;
    if (NSThread.isMainThread)
        fit_game_layer(layer);
    else
        dispatch_async(dispatch_get_main_queue(), ^{
            fit_game_layer(layer);
        });
}
@end
static GameLayerFitter *game_layer_fitter;
static CAMetalLayer *new_game_layer(CALayer *superlayer) {
    if (!game_layer_fitter)
        game_layer_fitter = [GameLayerFitter new];
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.contentsScale = 1;
    layer.needsDisplayOnBoundsChange = NO;
    superlayer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
    [superlayer addSublayer:layer];
    [layer addObserver:game_layer_fitter forKeyPath:@"drawableSize" options:0 context:NULL];
    return layer;
}

@implementation HostView
- (BOOL)wantsUpdateLayer {
    return YES;
}
- (CALayer *)makeBackingLayer {
    if (self.scaledDrawable && self.fittedDrawable) {   // a black layer, the game's layer fitted in it
        CALayer *layer = [CALayer layer];
        layer.needsDisplayOnBoundsChange = NO;
        self.gameLayer = new_game_layer(layer);
        return layer;
    }
    CAMetalLayer *layer = [CAMetalLayer layer];
    if (self.scaledDrawable) {   // the drawable keeps the runtime's size, scaled to fit, the bars around it black
        layer.contentsGravity = kCAGravityResizeAspect;
        layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
        layer.needsDisplayOnBoundsChange = NO;
    } else
        layer.contentsScale = pixels_per_point();   // drawable = pixels
    return layer;
}
- (void)setFrameSize:(NSSize)size {
    [super setFrameSize:size];
    if (self.gameLayer)
        fit_game_layer(self.gameLayer);
}
- (void)viewDidChangeBackingProperties {
    if (self.scaledDrawable)
        [super viewDidChangeBackingProperties];
    else {
        self.layer.contentsScale = pixels_per_point();
        if (embedded_view == self)
            embedded_layer.contentsScale = pixels_per_point();
    }
}
- (BOOL)isFlipped {
    return !self.scaledDrawable;
}
// host_cursor_keep: the current cursor as this view's cursor rect. AppKit re-applies a view's cursor whenever the
// mouse enters or moves in it, and would otherwise put the arrow back over [NSCursor set].
- (void)resetCursorRects {
    if (keep_cursor)
        [self addCursorRect:self.bounds cursor:(current_cursor ?: [NSCursor arrowCursor])];
}
- (void)cursorUpdate:(NSEvent *)event {
    if (keep_cursor)
        [(current_cursor ?: [NSCursor arrowCursor]) set];
    else
        [super cursorUpdate:event];
}
- (BOOL)acceptsFirstResponder {
    return YES;
}
- (BOOL)acceptsFirstMouse:(NSEvent *)event {
    return !self.firstClickOnlyActivates;
}

- (HostMouseState)mouseState:(NSEvent *)event {
    HostMouseState state;
    NSPoint point = [self convertPoint:event.locationInWindow fromView:nil];
    if (self.scaledDrawable) {   // the drawable's pixels, the view not flipped (y up)
        NSSize size = self.bounds.size;
        if (self.gameLayer) {
            fitted_drawable_point(point.x / size.width, (size.height - point.y) / size.height, size,
                                  self.gameLayer.drawableSize, &state.x, &state.y);
        } else {   // the drawable stretched over the whole view
            CGSize drawable = ((CAMetalLayer *)self.layer).drawableSize;
            state.x = (int)(point.x / size.width * drawable.width);
            state.y = (int)((size.height - point.y) / size.height * drawable.height);
        }
    } else {
        double scale = self.pixelsPerPoint > 0 ? self.pixelsPerPoint : pixels_per_point();
        state.x = (int)lround(point.x * scale);
        state.y = (int)lround(point.y * scale);
    }
    state.drag = -1;
    state.time_ns = (uint64_t)(event.timestamp * 1e9);   // an event's timestamp is seconds of uptime
    state.buttons = (uint32_t)[NSEvent pressedMouseButtons];
    state.shift = (event.modifierFlags & NSEventModifierFlagShift) != 0;
    state.control = (event.modifierFlags & NSEventModifierFlagControl) != 0;
    return state;
}
- (void)button:(NSEvent *)event number:(int)button down:(int)down {
    HostMouseState state = [self mouseState:event];
    if (self.events->mouse_button)
        self.events->mouse_button(self.context, button, down, &state);
}
- (void)mouseDown:(NSEvent *)event {
    [self button:event number:0 down:1];
}
- (void)mouseUp:(NSEvent *)event {
    [self button:event number:0 down:0];
}
- (void)rightMouseDown:(NSEvent *)event {
    [self button:event number:1 down:1];
}
- (void)rightMouseUp:(NSEvent *)event {
    [self button:event number:1 down:0];
}
- (void)otherMouseDown:(NSEvent *)event {
    [self button:event number:(int)event.buttonNumber down:1];
}
- (void)otherMouseUp:(NSEvent *)event {
    [self button:event number:(int)event.buttonNumber down:0];
}
- (void)moved:(NSEvent *)event drag:(int)drag {
    if (current_cursor)
        [current_cursor set];   // AppKit may have put the arrow back (window edges, other apps)
    HostMouseState state = [self mouseState:event];
    state.drag = drag;
    if (self.events->mouse_moved)
        self.events->mouse_moved(self.context, event.deltaX, event.deltaY, &state);
}
- (void)mouseMoved:(NSEvent *)event {
    [self moved:event drag:-1];
}
- (void)mouseDragged:(NSEvent *)event {
    [self moved:event drag:0];
}
- (void)rightMouseDragged:(NSEvent *)event {
    [self moved:event drag:1];
}
- (void)otherMouseDragged:(NSEvent *)event {
    [self moved:event drag:2];
}
- (void)scrollWheel:(NSEvent *)event {
    HostMouseState state = [self mouseState:event];
    if (self.events->scroll)
        self.events->scroll(self.context, event.scrollingDeltaY, event.hasPreciseScrollingDeltas, &state);
}

static int utf16_of(NSString *string, uint16_t *buffer) {   // at most 16 units
    int count = (int)MIN(string.length, (NSUInteger)16);
    [string getCharacters:buffer range:NSMakeRange(0, count)];
    return count;
}
static void read_modifiers(NSEvent *event, HostKey *key) {
    key->shift = (event.modifierFlags & NSEventModifierFlagShift) != 0;
    key->control = (event.modifierFlags & NSEventModifierFlagControl) != 0;
    key->option = (event.modifierFlags & NSEventModifierFlagOption) != 0;
}
- (void)key:(NSEvent *)event down:(int)down {
    uint16_t text[16];
    uint16_t unmodified[16];
    HostKey key = { 0 };
    key.keycode = event.keyCode;
    key.down = down;
    key.repeat = down && event.isARepeat;
    read_modifiers(event, &key);
    key.text = text;
    key.text_length = utf16_of(event.characters, text);
    key.text_unmodified = unmodified;
    key.text_unmodified_length = utf16_of(event.charactersIgnoringModifiers, unmodified);
    if (self.events->key)
        self.events->key(self.context, &key);
}
- (void)keyDown:(NSEvent *)event {
    [self key:event down:1];
}
- (void)keyUp:(NSEvent *)event {
    [self key:event down:0];
}
- (void)modifier:(NSEvent *)event down:(int)down {
    HostKey key = { 0 };
    key.keycode = event.keyCode;
    key.down = down;
    key.modifier = 1;
    read_modifiers(event, &key);
    if (self.events->key)
        self.events->key(self.context, &key);
}
- (void)flagsChanged:(NSEvent *)event {
    NSUInteger flags = event.modifierFlags;
    NSUInteger mask;
    switch (event.keyCode) {   // the device-dependent bits tell left from right
    case 0x38:   // left shift
        mask = 0x2;
        break;
    case 0x3C:   // right shift
        mask = 0x4;
        break;
    case 0x3B:   // left control
        mask = 0x1;
        break;
    case 0x3E:   // right control
        mask = 0x2000;
        break;
    case 0x3A:   // left option
        mask = 0x20;
        break;
    case 0x3D:   // right option
        mask = 0x40;
        break;
    case 0x37:   // left command
        mask = 0x8;
        break;
    case 0x36:   // right command
        mask = 0x10;
        break;
    case 0x39:   // Caps Lock: only its toggles are reported
        [self modifier:event down:1];
        [self modifier:event down:0];
        return;
    default:
        return;
    }
    [self modifier:event down:(flags & mask) != 0];
}
@end

// ---------------- windows ----------------

@interface HostNSWindow : NSWindow <NSWindowDelegate>
@property(strong) HostView *view;   // the content (inside a black container view)
@property BOOL covering;   // host_window_place_covering
@property BOOL embedded;   // shown in the studio (embed_window): the window itself is never seen
@property const HostWindowEvents *events;
@property void *context;
@property HostWindow *host;   // the HostWindow it is (host_window_of)
@end
@implementation HostNSWindow
// An embedded window stays invisible whatever else sets its alpha (a game's own code can, for every window it has):
// the studio shows its content, and the window would show over the desktop behind the studio.
- (void)setAlphaValue:(CGFloat)alpha {
    [super setAlphaValue:self.embedded ? 0 : alpha];
}
- (BOOL)canBecomeKeyWindow {
    return YES;
}
- (BOOL)canBecomeMainWindow {
    return YES;
}
- (BOOL)windowShouldClose:(NSWindow *)sender {
    if (self.events->close)
        self.events->close(self.context);
    return NO;
}
- (void)windowDidResize:(NSNotification *)notification {
    if (self.events->resized)
        self.events->resized(self.context, self.zoomed);
}
- (void)windowDidMove:(NSNotification *)notification {
    if (self.events->moved)
        self.events->moved(self.context);
}
- (void)windowDidMiniaturize:(NSNotification *)notification {
    if (self.events->minimized)
        self.events->minimized(self.context, 1);
}
- (void)windowDidDeminiaturize:(NSNotification *)notification {
    if (self.events->minimized)
        self.events->minimized(self.context, 0);
}
- (void)windowDidBecomeKey:(NSNotification *)notification {
    update_presentation();
    if (self.events->focus)
        self.events->focus(self.context, 1);
}
- (void)windowDidResignKey:(NSNotification *)notification {
    if (self.events->focus)
        self.events->focus(self.context, 0);
}
@end

struct HostWindow {
    void *window;   // HostNSWindow, retained
};

static HostNSWindow *ns_window(HostWindow *window) {
    return (__bridge HostNSWindow *)window->window;
}

NSWindow *host_ns_window(HostWindow *window) {
    return window ? ns_window(window) : nil;
}

HostWindow *host_window_of(NSWindow *candidate) {
    if (![candidate isKindOfClass:[HostNSWindow class]])
        return NULL;
    return ((HostNSWindow *)candidate).host;
}

// The menu bar and the Dock are hidden while a covering window is shown. macOS applies presentation options to the
// active app only, so this runs again on activation and whenever a window becomes key. Global, not per window: a
// hidden or ordinary second window (a game's console) must not undo it. Left alone until a window has covered the
// screen: macOS sets the options itself for a fullscreen space.
static void update_presentation(void) {
    if (!NSApp.active || !covering_used)
        return;
    BOOL covered = NO;
    for (NSWindow *window in NSApp.windows)
        if ([window isKindOfClass:[HostNSWindow class]] && ((HostNSWindow *)window).covering && window.visible)
            covered = YES;
    NSApplicationPresentationOptions want =
        covered ? (NSApplicationPresentationHideDock | NSApplicationPresentationHideMenuBar)
                : NSApplicationPresentationDefault;
    if (NSApp.presentationOptions != want)
        NSApp.presentationOptions = want;
}

// Quit with second_quit_ends: each window's close event, whether or not it has a close button
static void close_every_window(void) {
    for (NSWindow *window in NSApp.windows)
        if ([window isKindOfClass:[HostNSWindow class]] && ((HostNSWindow *)window).events->close)
            ((HostNSWindow *)window).events->close(((HostNSWindow *)window).context);
}

// ---------------- RT_EMBED: the window shown in the studio (host/embed.h) ----------------
//
// The embedded window is made and placed as any other, but never seen: it is transparent and lets clicks through.
// The runtime presents to a layer of its own instead of the view's, in a CAContext the studio shows. The studio's
// input arrives as messages, and becomes the window's events here.

// QuartzCore's layers shared between processes: not public API, but what browsers show their pages with.
@interface CAContext : NSObject
+ (instancetype)contextWithCGSConnection:(uint32_t)connection options:(NSDictionary *)options;
@property(readonly) uint32_t contextId;
@property(strong) CALayer *layer;
@end
extern uint32_t CGSMainConnectionID(void);

static CAContext *embedded_context;
static int embedded_fullscreen;   // the game asked for fullscreen (the studio's window goes fullscreen)
static CGSize embedded_sent_size;
static CGSize embedded_sent_drawable;

static BOOL is_embedded(HostNSWindow *cocoa_window) {
    return cocoa_window != nil && cocoa_window == embedded_window;
}

// The layer the window's content shows: the view's, or the studio's for the embedded window.
static CALayer *content_layer(HostNSWindow *cocoa_window) {
    if (is_embedded(cocoa_window))
        return embedded_root ? embedded_root : embedded_layer;
    return cocoa_window.view.layer;
}
// The layer the runtime draws to: the content layer, or for a scaled drawable the game layer in it
static CAMetalLayer *drawn_layer(HostNSWindow *cocoa_window) {
    if (is_embedded(cocoa_window))
        return embedded_layer;
    HostView *view = cocoa_window.view;
    return view.gameLayer ? view.gameLayer : (CAMetalLayer *)view.layer;
}

static void send_to_studio(uint32_t type, int value) {
    EmbedMessage message = { .type = type };
    message.values[0] = value;
    host_embed_send(&message);
}

static void send_title(NSString *title) {
    EmbedMessage message = { .type = EMBED_TITLE };
    message.text_length = (uint16_t)MIN(title.length, (NSUInteger)EMBED_TEXT_UNITS);
    [title getCharacters:message.text range:NSMakeRange(0, message.text_length)];
    host_embed_send(&message);
}

// The studio's layer follows the view's size; the studio hears of each new size.
static void sync_embedded_layer(void) {
    if (!embedded_window)
        return;
    NSRect bounds = embedded_window.view.bounds;
    CALayer *root = embedded_root ? embedded_root : embedded_layer;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    root.bounds = bounds;
    root.position = CGPointZero;
    [CATransaction commit];
    if (embedded_root)
        fit_game_layer(embedded_layer);
    CGSize drawable = embedded_layer.drawableSize;
    if (CGSizeEqualToSize(bounds.size, embedded_sent_size) && CGSizeEqualToSize(drawable, embedded_sent_drawable))
        return;
    embedded_sent_size = bounds.size;
    embedded_sent_drawable = drawable;
    EmbedMessage message = { .type = EMBED_SIZE };
    message.numbers[0] = bounds.size.width;
    message.numbers[1] = bounds.size.height;
    message.numbers[2] = drawable.width;
    message.numbers[3] = drawable.height;
    host_embed_send(&message);
}

static void set_embedded_fullscreen(int fullscreen) {
    if (embedded_fullscreen == fullscreen)
        return;
    embedded_fullscreen = fullscreen;
    send_to_studio(EMBED_FULLSCREEN, fullscreen);
}

// A position from the studio (0..1 across the content) as the view's own mouse state would give it.
static HostMouseState embedded_mouse_state(const EmbedMessage *message) {
    HostView *view = embedded_window.view;
    HostMouseState state;
    double x = message->numbers[0];
    double y = message->numbers[1];
    if (view.scaledDrawable) {
        CGSize drawable = embedded_layer.drawableSize;
        if (view.fittedDrawable) {
            fitted_drawable_point(x, y, view.bounds.size, drawable, &state.x, &state.y);
        } else {   // the drawable stretched over the whole view
            state.x = (int)(x * drawable.width);
            state.y = (int)(y * drawable.height);
        }
    } else {
        double scale = view.pixelsPerPoint > 0 ? view.pixelsPerPoint : pixels_per_point();
        state.x = (int)lround(x * view.bounds.size.width * scale);
        state.y = (int)lround(y * view.bounds.size.height * scale);
    }
    state.drag = -1;
    state.time_ns = (uint64_t)(NSProcessInfo.processInfo.systemUptime * 1e9);   // as an event's timestamp
    state.buttons = message->buttons;
    state.shift = (message->flags & EMBED_SHIFT) != 0;
    state.control = (message->flags & EMBED_CONTROL) != 0;
    return state;
}

static void embedded_key(const EmbedMessage *message) {
    HostKey key = { 0 };
    key.keycode = (uint16_t)message->values[0];
    key.down = message->values[1];
    key.repeat = message->values[2];
    key.modifier = message->values[3];
    key.shift = (message->flags & EMBED_SHIFT) != 0;
    key.control = (message->flags & EMBED_CONTROL) != 0;
    key.option = (message->flags & EMBED_OPTION) != 0;
    if (!key.modifier) {
        key.text = message->text;
        key.text_length = MIN(message->text_length, 16);
        key.text_unmodified = message->unmodified;
        key.text_unmodified_length = MIN(message->unmodified_length, 16);
    }
    if (embedded_window.events->key)
        embedded_window.events->key(embedded_window.context, &key);
}

// The studio's input, on the UI thread: the embedded window's events, as its own view would report them.
static void receive_from_studio(const EmbedMessage *message) {
    HostNSWindow *cocoa_window = embedded_window;
    if (!cocoa_window)
        return;
    const HostWindowEvents *events = cocoa_window.events;
    HostMouseState state = embedded_mouse_state(message);
    switch (message->type) {
    case EMBED_KEY:
        embedded_key(message);
        break;
    case EMBED_BUTTON:
        if (events->mouse_button)
            events->mouse_button(cocoa_window.context, message->values[0], message->values[1], &state);
        break;
    case EMBED_MOVE:
        state.drag = message->values[0];
        if (events->mouse_moved)
            events->mouse_moved(cocoa_window.context, message->numbers[2], message->numbers[3], &state);
        break;
    case EMBED_SCROLL:
        if (events->scroll)
            events->scroll(cocoa_window.context, message->numbers[3], message->values[0], &state);
        break;
    case EMBED_FOCUS:
        embedded_focus = message->values[0];
        if (app_setup && app_setup->activated)
            app_setup->activated(embedded_focus);
        if (events->focus)
            events->focus(cocoa_window.context, embedded_focus);
        break;
    case EMBED_CLOSE:
        if (events->close)
            events->close(cocoa_window.context);
        break;
    }
}

// The window becomes the studio's: invisible on the desktop, its runtime's frames going to the studio's view. The
// app leaves the Dock and the app switcher, and never takes the keyboard from the studio.
static void embed_window(HostNSWindow *cocoa_window) {
    embedded_window = cocoa_window;
    embedded_view = cocoa_window.view;
    CALayer *view_layer = cocoa_window.view.layer;
    if (cocoa_window.view.gameLayer) {
        embedded_root = [CALayer layer];
        embedded_root.anchorPoint = CGPointZero;
        embedded_root.needsDisplayOnBoundsChange = NO;
        embedded_layer = new_game_layer(embedded_root);
        embedded_layer.drawableSize = cocoa_window.view.gameLayer.drawableSize;
    } else {
        embedded_layer = [CAMetalLayer layer];
        embedded_layer.anchorPoint = CGPointZero;
        embedded_layer.contentsScale = view_layer.contentsScale;
        embedded_layer.contentsGravity = view_layer.contentsGravity;
        embedded_layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
        embedded_layer.needsDisplayOnBoundsChange = view_layer.needsDisplayOnBoundsChange;
    }
    embedded_context = [CAContext contextWithCGSConnection:CGSMainConnectionID() options:@{}];
    embedded_context.layer = embedded_root ? embedded_root : embedded_layer;
    cocoa_window.embedded = YES;
    cocoa_window.alphaValue = 0;
    cocoa_window.hasShadow = NO;
    cocoa_window.ignoresMouseEvents = YES;
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    host_embed_set_receiver(receive_from_studio);
    EmbedMessage hello = { .type = EMBED_HELLO };
    hello.values[0] = getpid();
    hello.values[1] = (int32_t)embedded_context.contextId;
    host_embed_send(&hello);
    send_title(cocoa_window.title);
    sync_embedded_layer();
    // the drawable's size is the runtime's to change, at any time: the studio hears of it within a quarter second
    NSTimer *timer = [NSTimer timerWithTimeInterval:0.25
                                            repeats:YES
                                              block:^(NSTimer *unused) {
                                                  (void)unused;
                                                  sync_embedded_layer();
                                              }];
    [NSRunLoop.mainRunLoop addTimer:timer forMode:NSRunLoopCommonModes];
}

HostWindow *host_window_new(int x, int y, int width, int height, HostWindowStyle style, const char *title,
                            const HostWindowEvents *events, void *context) {
    NSString *title_ns = title_string(title);
    HostWindow *window = calloc(1, sizeof *window);
    host_on_main(^{
        NSRect content = pixels_to_screen(x, y, width, height);
        HostNSWindow *cocoa_window = [[HostNSWindow alloc] initWithContentRect:content
                                                                     styleMask:style_mask(style)
                                                                       backing:NSBackingStoreBuffered
                                                                         defer:NO];
        cocoa_window.events = events;
        cocoa_window.context = context;
        cocoa_window.host = window;
        cocoa_window.delegate = cocoa_window;
        cocoa_window.releasedWhenClosed = NO;
        cocoa_window.acceptsMouseMovedEvents = YES;
        cocoa_window.title = title_ns;
        cocoa_window.collectionBehavior = style.fullscreen_space ? NSWindowCollectionBehaviorFullScreenPrimary
                                                                 : NSWindowCollectionBehaviorFullScreenNone;
        NSRect bounds = NSMakeRect(0, 0, content.size.width, content.size.height);
        HostView *view = [[HostView alloc] initWithFrame:bounds];
        view.events = events;
        view.context = context;
        view.scaledDrawable = style.scaled_drawable != 0;
        view.fittedDrawable = style.fitted_drawable != 0;
        view.firstClickOnlyActivates = style.first_click_only_activates != 0;
        view.wantsLayer = YES;
        if (style.scaled_drawable) {
            // AppKit sets a layer-backed view's contentsGravity from layerContentsPlacement (by default stretching
            // both ways): keep the drawable's aspect
            view.layerContentsPlacement = NSViewLayerContentsPlacementScaleProportionallyToFit;
            cocoa_window.contentView = view;
            cocoa_window.backgroundColor = NSColor.blackColor;   // around the drawable's aspect in fullscreen
        } else {
            NSView *box = [[NSView alloc] initWithFrame:bounds];
            box.wantsLayer = YES;
            box.layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
            view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
            view.layerContentsRedrawPolicy = NSViewLayerContentsRedrawDuringViewResize;
            [box addSubview:view];
            cocoa_window.contentView = box;
        }
        cocoa_window.view = view;
        [cocoa_window makeFirstResponder:view];
        window->window = (__bridge_retained void *)cocoa_window;
        windows_exist = 1;
        if (!embedded_window && host_embed_connect())
            embed_window(cocoa_window);
    });
    return window;
}

void host_window_free(HostWindow *window) {
    host_on_main(^{
        HostNSWindow *cocoa_window = (__bridge_transfer HostNSWindow *)window->window;
        cocoa_window.host = NULL;   // freed below, while AppKit may still hold the window
        cocoa_window.delegate = nil;
        [cocoa_window orderOut:nil];
        [cocoa_window close];
        update_presentation();
    });
    free(window);
}

void host_window_show(HostWindow *window, int show, int activate) {
    host_on_main(^{
        HostNSWindow *cocoa_window = ns_window(window);
        if (!show)
            [cocoa_window orderOut:nil];
        else if (is_embedded(cocoa_window))   // the studio has the keyboard: the window is shown without taking it
            [cocoa_window orderFront:nil];
        else if (activate) {
            [NSApp activateIgnoringOtherApps:YES];
            [cocoa_window makeKeyAndOrderFront:nil];
        } else
            [cocoa_window orderFront:nil];
        update_presentation();
    });
}

void host_window_activate(HostWindow *window) {
    host_on_main(^{
        if (is_embedded(ns_window(window)))
            return;
        [NSApp activateIgnoringOtherApps:YES];
        [ns_window(window) makeKeyAndOrderFront:nil];
    });
}

int host_post_key(unsigned short key_code, int down) {
    CGEventRef event = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)key_code, down ? true : false);
    if (!event)
        return 0;
    CGEventPostToPid(getpid(), event);
    CFRelease(event);
    return 1;
}

void host_window_center(HostWindow *window) {
    host_on_main(^{
        [ns_window(window) center];
    });
}

void host_window_resize(HostWindow *window, int width, int height) {
    host_on_main(^{
        double points_per_pixel = 1.0 / pixels_per_point();
        [ns_window(window) setContentSize:NSMakeSize(width * points_per_pixel, height * points_per_pixel)];
        if (is_embedded(ns_window(window)))
            sync_embedded_layer();
    });
}

void host_window_set_fullscreen(HostWindow *window, int fullscreen) {
    host_on_main(^{
        if (is_embedded(ns_window(window))) {   // the studio's window goes fullscreen instead
            set_embedded_fullscreen(fullscreen != 0);
            return;
        }
        if (host_window_is_fullscreen(window) != (fullscreen != 0))
            [ns_window(window) toggleFullScreen:nil];
    });
}

int host_window_is_fullscreen(HostWindow *window) {
    __block int fullscreen = 0;
    host_on_main(^{
        if (is_embedded(ns_window(window)))
            fullscreen = embedded_fullscreen;
        else
            fullscreen = (ns_window(window).styleMask & NSWindowStyleMaskFullScreen) != 0;
    });
    return fullscreen;
}

void host_window_minimize(HostWindow *window, int minimize) {
    host_on_main(^{
        if (minimize)
            [ns_window(window) miniaturize:nil];
        else
            [ns_window(window) deminiaturize:nil];
    });
}

void host_window_zoom(HostWindow *window, int zoom) {
    host_on_main(^{
        HostNSWindow *cocoa_window = ns_window(window);
        if (!!cocoa_window.zoomed != !!zoom)
            [cocoa_window zoom:nil];
    });
}

void host_window_state(HostWindow *window, int *minimized, int *zoomed, int *visible) {
    __block int is_minimized = 0;
    __block int is_zoomed = 0;
    __block int is_visible = 0;
    host_on_main(^{
        HostNSWindow *cocoa_window = ns_window(window);
        is_minimized = cocoa_window.miniaturized;
        is_zoomed = cocoa_window.zoomed;
        is_visible = cocoa_window.visible;
    });
    *minimized = is_minimized;
    *zoomed = is_zoomed;
    *visible = is_visible;
}

void host_window_set_style(HostWindow *window, HostWindowStyle style) {
    host_on_main(^{
        HostNSWindow *cocoa_window = ns_window(window);
        NSRect content = [cocoa_window contentRectForFrameRect:cocoa_window.frame];
        cocoa_window.styleMask = style_mask(style);
        [cocoa_window setFrame:[cocoa_window frameRectForContentRect:content] display:YES];
        [cocoa_window makeFirstResponder:cocoa_window.view];
        update_presentation();
        if (is_embedded(cocoa_window))
            sync_embedded_layer();
    });
}

void host_window_set_title(HostWindow *window, const char *title) {
    NSString *title_ns = title_string(title);
    host_on_main(^{
        ns_window(window).title = title_ns;
        if (is_embedded(ns_window(window)))
            send_title(title_ns);
    });
}

void *host_window_layer(HostWindow *window) {
    __block void *layer = NULL;
    host_on_main(^{
        layer = (__bridge void *)drawn_layer(ns_window(window));
    });
    return layer;
}

void host_window_place(HostWindow *window, int x, int y, int width, int height) {
    host_on_main(^{
        HostNSWindow *cocoa_window = ns_window(window);
        cocoa_window.covering = NO;
        [cocoa_window setFrame:[cocoa_window frameRectForContentRect:pixels_to_screen(x, y, width, height)]
                       display:YES];
        cocoa_window.view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        cocoa_window.view.frame = cocoa_window.contentView.bounds;
        cocoa_window.view.pixelsPerPoint = 0;
        content_layer(cocoa_window).contentsScale = pixels_per_point();
        update_presentation();
        if (is_embedded(cocoa_window)) {   // a window again: so is the studio's
            sync_embedded_layer();
            set_embedded_fullscreen(0);
        }
    });
}

int host_window_place_covering(HostWindow *window, int width, int height) {
    __block int placed = 0;
    host_on_main(^{
        NSArray *screens = [NSScreen screens];
        if (!screens.count)
            return;
        HostNSWindow *cocoa_window = ns_window(window);
        cocoa_window.covering = YES;
        covering_used = YES;
        NSRect screen = ((NSScreen *)screens[0]).frame;
        double points_per_pixel = fmin(screen.size.width / width, screen.size.height / height);
        NSRect view = NSMakeRect((screen.size.width - width * points_per_pixel) / 2,
                                 (screen.size.height - height * points_per_pixel) / 2, width * points_per_pixel,
                                 height * points_per_pixel);
        [cocoa_window setFrame:screen display:YES];
        cocoa_window.view.autoresizingMask = NSViewNotSizable;
        cocoa_window.view.frame = view;
        cocoa_window.view.pixelsPerPoint = 1.0 / points_per_pixel;
        content_layer(cocoa_window).contentsScale = 1.0 / points_per_pixel;   // drawable = width x height
        update_presentation();
        if (is_embedded(cocoa_window)) {   // covering the screen: the studio's window goes fullscreen
            sync_embedded_layer();
            set_embedded_fullscreen(1);
        }
        placed = 1;
    });
    return placed;
}

void host_window_content(HostWindow *window, int *x, int *y, int *width, int *height) {
    __block int content_x;
    __block int content_y;
    __block int content_width;
    __block int content_height;
    host_on_main(^{
        HostNSWindow *cocoa_window = ns_window(window);
        NSRect content = [cocoa_window convertRectToScreen:[cocoa_window.view convertRect:cocoa_window.view.bounds
                                                                                   toView:nil]];
        screen_to_pixels(content, &content_x, &content_y, &content_width, &content_height);
    });
    *x = content_x;
    *y = content_y;
    *width = content_width;
    *height = content_height;
}

void host_windows_reset_layer_density(void) {
    host_on_main(^{
        for (NSWindow *app_window in NSApp.windows)
            if ([app_window isKindOfClass:[HostNSWindow class]])
                content_layer((HostNSWindow *)app_window).contentsScale = pixels_per_point();
    });
}

void host_window_describe(HostWindow *window, char *text, int size) {
    host_on_main(^{
        HostNSWindow *cocoa_window = ns_window(window);
        NSRect frame = cocoa_window.frame;
        NSRect view_frame = cocoa_window.view.frame;
        snprintf(text, (size_t)size,
                 "window %.0f,%.0f %.0fx%.0f pt, view %.0f,%.0f %.0fx%.0f, scale %.3f, presentation %lx, active %d",
                 frame.origin.x, frame.origin.y, frame.size.width, frame.size.height, view_frame.origin.x,
                 view_frame.origin.y, view_frame.size.width, view_frame.size.height,
                 content_layer(cocoa_window).contentsScale, (unsigned long)NSApp.presentationOptions, NSApp.active);
    });
}

void host_layer_describe(void *layer, char *text, int size) {
    host_on_main(^{
        CAMetalLayer *metal_layer = (__bridge CAMetalLayer *)layer;
        snprintf(text, (size_t)size,
                 "bounds %.0fx%.0f pt, contentsScale %.3f, drawableSize %.0fx%.0f, gravity %s, frame %.0f,%.0f, "
                 "superlayer %p",
                 metal_layer.bounds.size.width, metal_layer.bounds.size.height, metal_layer.contentsScale,
                 metal_layer.drawableSize.width, metal_layer.drawableSize.height,
                 metal_layer.contentsGravity.UTF8String, metal_layer.frame.origin.x, metal_layer.frame.origin.y,
                 (__bridge void *)metal_layer.superlayer);
    });
}

void host_frame_insets(HostWindowStyle style, int *left, int *top, int *right, int *bottom) {
    NSRect content = NSMakeRect(0, 0, 1000, 1000);
    // a class method: no app needed
    NSRect frame = [NSWindow frameRectForContentRect:content styleMask:style_mask(style)];
    double scale = pixels_per_point();
    *left = (int)lround((content.origin.x - frame.origin.x) * scale);
    *bottom = (int)lround((content.origin.y - frame.origin.y) * scale);
    *right = (int)lround((NSMaxX(frame) - NSMaxX(content)) * scale);
    *top = (int)lround((NSMaxY(frame) - NSMaxY(content)) * scale);
}

// ---------------- the cursor ----------------

void host_cursor_position(int *x, int *y) {
    NSPoint location = [NSEvent mouseLocation];
    double points_per_pixel;
    double offset_x;
    double offset_y;
    host_app_pixel_space(&points_per_pixel, &offset_x, &offset_y);
    *x = (int)lround((location.x - offset_x) / points_per_pixel);
    *y = (int)lround((main_height() - location.y - offset_y) / points_per_pixel);
}

void host_cursor_move(int x, int y) {
    double points_per_pixel;
    double offset_x;
    double offset_y;
    host_app_pixel_space(&points_per_pixel, &offset_x, &offset_y);
    host_mouse_warp(offset_x + x * points_per_pixel, offset_y + y * points_per_pixel);
    host_mouse_follow(1);   // no input freeze after the warp
}

void host_cursor_show(int visible) {
    host_on_main(^{
        if (host_embed_active()) {   // the cursor over the studio's view is the studio's
            send_to_studio(EMBED_CURSOR, visible != 0);
            return;
        }
        if (visible)
            [NSCursor unhide];
        else
            [NSCursor hide];
    });
}

static NSCursor *blank_cursor(void) {
    static NSCursor *blank;
    if (!blank) {
        NSImage *image = [[NSImage alloc] initWithSize:NSMakeSize(1, 1)];
        blank = [[NSCursor alloc] initWithImage:image hotSpot:NSZeroPoint];
    }
    return blank;
}

struct HostCursor {
    void *cursor;   // NSCursor, retained
};

HostCursor *host_cursor_new(const uint8_t *bgra, int width, int height, int hot_x, int hot_y) {
    __block void *result = NULL;
    host_on_main(^{
        NSBitmapImageRep *bitmap =
            [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL
                                                    pixelsWide:width
                                                    pixelsHigh:height
                                                 bitsPerSample:8
                                               samplesPerPixel:4
                                                      hasAlpha:YES
                                                      isPlanar:NO
                                                colorSpaceName:NSDeviceRGBColorSpace
                                                  bitmapFormat:NSBitmapFormatAlphaNonpremultiplied
                                                   bytesPerRow:width * 4
                                                  bitsPerPixel:32];
        if (!bitmap)
            return;
        uint8_t *rgba = bitmap.bitmapData;
        for (int i = 0; i < width * height; i++) {
            rgba[4 * i] = bgra[4 * i + 2];
            rgba[4 * i + 1] = bgra[4 * i + 1];
            rgba[4 * i + 2] = bgra[4 * i];
            rgba[4 * i + 3] = bgra[4 * i + 3];
        }
        double scale = pixels_per_point();
        NSImage *image = [[NSImage alloc] initWithSize:NSMakeSize(width / scale, height / scale)];
        [image addRepresentation:bitmap];
        NSCursor *cursor = [[NSCursor alloc] initWithImage:image hotSpot:NSMakePoint(hot_x / scale, hot_y / scale)];
        result = (__bridge_retained void *)cursor;
    });
    if (!result)
        return NULL;
    HostCursor *cursor = calloc(1, sizeof *cursor);
    cursor->cursor = result;
    return cursor;
}

void host_cursor_free(HostCursor *cursor) {
    if (!cursor)
        return;
    host_on_main(^{
        NSCursor *cocoa_cursor = (__bridge_transfer NSCursor *)cursor->cursor;
        if (current_cursor == cocoa_cursor) {
            current_cursor = nil;
            [[NSCursor arrowCursor] set];
        }
    });
    free(cursor);
}

void host_cursor_set(HostCursor *cursor, int blank) {
    host_on_main(^{
        current_cursor = blank ? blank_cursor() : cursor ? (__bridge NSCursor *)cursor->cursor : nil;
        if (host_embed_active())
            send_to_studio(EMBED_CURSOR, !blank);
        for (NSWindow *window in NSApp.windows)   // re-register every content view's cursor rect with the new cursor
            if ([window isKindOfClass:[HostNSWindow class]])
                [window invalidateCursorRectsForView:((HostNSWindow *)window).view];
        [(current_cursor ?: [NSCursor arrowCursor]) set];
    });
}

void host_cursor_keep(int keep) {
    host_on_main(^{
        keep_cursor = keep != 0;
    });
}
