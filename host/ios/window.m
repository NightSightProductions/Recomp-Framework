// host/window.h on iOS: a game window is a view backed by a CAMetalLayer, inside the app's one window (app.m).
//
// An iPhone has no desktop, so a window isn't where the runtime puts it: it fills the screen as far as its aspect
// allows, on black, whatever its position and size, and its layer's drawable has the pixels the runtime asked for.
// The runtime is told the position and size it set. The last window shown is in front and gets the keys.
//
// Input: a finger is the mouse with its left button held (it moves the cursor to where it lands, presses, drags,
// releases), and a second finger is the right button. A mouse or trackpad connected to an iPad moves the cursor
// and clicks with its own buttons, and scrolls. A hardware keyboard's keys are reported by their place, as on a Mac.
//
// Not yet: an on-screen keyboard, key repeats (UIKit reports a held key once), mouse motion while the pointer is
// locked, cursor images (the system draws an iPad's pointer), window titles, and fullscreen and minimizing, which
// mean nothing here.
#import <QuartzCore/CAMetalLayer.h>
#import <UIKit/UIKit.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include "host/window.h"
#include "host/ios/app.h"
#include "host/ios/keys.h"
#include "host/macos/ui_thread.h"

static int windows_exist;
static const HostApp *app_setup;
// where the cursor was last, in desktop pixels: the last touch or pointer position, or where the runtime moved it
static _Atomic int cursor_x;
static _Atomic int cursor_y;

// ---------------- the view: the Metal layer, and input ----------------

@interface HostView : UIView
@property const HostWindowEvents *events;
@property void *context;
// the content rect the runtime gave the window, in its pixels
@property int pixelX;
@property int pixelY;
@property int pixelWidth;
@property int pixelHeight;
@property BOOL scaledDrawable;   // HostWindowStyle.scaled_drawable
@property BOOL fullscreen;   // what host_window_set_fullscreen was told; it changes nothing on the screen
@property(strong) UITouch *finger;   // the finger that is the left mouse button; nil: none is down
@property uint32_t buttons;   // the mouse buttons held, as HostMouseState.buttons
@property CGPoint lastPoint;   // where the mouse was last, in the view's points
@end

// Main thread: the game windows that are shown, the front one last.
static NSArray<HostView *> *shown_views(void) {
    NSMutableArray<HostView *> *views = [NSMutableArray array];
    for (UIView *view in host_ios_root_controller().view.subviews)
        if ([view isKindOfClass:[HostView class]])
            [views addObject:(HostView *)view];
    return views;
}

@implementation HostView
+ (Class)layerClass {
    return [CAMetalLayer class];
}
- (BOOL)canBecomeFirstResponder {
    return YES;
}

// Fits the view into the root view at the window's aspect, centred, with the drawable the window's pixels.
- (void)fitIntoRoot {
    CGSize room = host_ios_root_controller().view.bounds.size;
    if (room.width <= 0 || room.height <= 0 || self.pixelWidth <= 0 || self.pixelHeight <= 0)
        return;
    CAMetalLayer *layer = (CAMetalLayer *)self.layer;
    if (self.scaledDrawable) {   // the runtime sizes the drawable; the layer scales it to fit, on black
        self.frame = CGRectMake(0, 0, room.width, room.height);
        layer.contentsGravity = kCAGravityResizeAspect;
        return;
    }
    double points_per_pixel = fmin(room.width / self.pixelWidth, room.height / self.pixelHeight);
    double width = self.pixelWidth * points_per_pixel;
    double height = self.pixelHeight * points_per_pixel;
    self.frame = CGRectMake((room.width - width) / 2, (room.height - height) / 2, width, height);
    layer.contentsScale = 1.0 / points_per_pixel;
    layer.drawableSize = CGSizeMake(self.pixelWidth, self.pixelHeight);
}

// ---- the mouse ----

// A point of the view as a position in the window's pixels (for scaled_drawable, the drawable's).
- (void)pixelsOf:(CGPoint)point x:(int *)x y:(int *)y {
    CGSize size = self.bounds.size;
    CGSize pixels = CGSizeMake(self.pixelWidth, self.pixelHeight);
    if (self.scaledDrawable)
        pixels = ((CAMetalLayer *)self.layer).drawableSize;
    if (size.width <= 0 || size.height <= 0) {
        *x = 0;
        *y = 0;
        return;
    }
    *x = (int)lround(point.x / size.width * pixels.width);
    *y = (int)lround(point.y / size.height * pixels.height);
}
- (HostMouseState)mouseStateAt:(CGPoint)point time:(NSTimeInterval)seconds flags:(UIKeyModifierFlags)flags {
    HostMouseState state = { 0 };
    [self pixelsOf:point x:&state.x y:&state.y];
    state.buttons = self.buttons;
    state.shift = (flags & UIKeyModifierShift) != 0;
    state.control = (flags & UIKeyModifierControl) != 0;
    state.drag = -1;
    state.time_ns = (uint64_t)(seconds * 1e9);   // an event's timestamp is seconds of uptime
    atomic_store(&cursor_x, self.pixelX + state.x);
    atomic_store(&cursor_y, self.pixelY + state.y);
    return state;
}
// The mouse is at `point` now: reports the motion from where it was.
- (void)moveTo:(CGPoint)point event:(UIEvent *)event {
    HostMouseState state = [self mouseStateAt:point time:event.timestamp flags:event.modifierFlags];
    if (self.buttons & 1)
        state.drag = 0;
    else if (self.buttons & 2)
        state.drag = 1;
    double dx = point.x - self.lastPoint.x;
    double dy = point.y - self.lastPoint.y;
    self.lastPoint = point;
    if (self.events->mouse_moved)
        self.events->mouse_moved(self.context, dx, dy, &state);
}
- (void)button:(int)button down:(BOOL)down at:(CGPoint)point event:(UIEvent *)event {
    if (down)
        self.buttons |= 1u << button;
    else
        self.buttons &= ~(1u << button);
    HostMouseState state = [self mouseStateAt:point time:event.timestamp flags:event.modifierFlags];
    if (self.events->mouse_button)
        self.events->mouse_button(self.context, button, down, &state);
}

// The button a touch presses: a connected mouse's own (its secondary button is the right one); the first finger
// the left, any other finger the right.
- (int)buttonOf:(UITouch *)touch event:(UIEvent *)event {
    if (touch.type == UITouchTypeIndirectPointer)
        return (event.buttonMask & UIEventButtonMaskSecondary) ? 1 : 0;
    return touch == self.finger ? 0 : 1;
}
- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    for (UITouch *touch in touches) {
        BOOL pointer = touch.type == UITouchTypeIndirectPointer;
        if (!pointer && !self.finger)
            self.finger = touch;
        // a second finger clicks where the first one is
        CGPoint point = (pointer || touch == self.finger) ? [touch locationInView:self] : self.lastPoint;
        [self moveTo:point event:event];
        [self button:[self buttonOf:touch event:event] down:YES at:point event:event];
    }
}
- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    for (UITouch *touch in touches)
        if (touch == self.finger || touch.type == UITouchTypeIndirectPointer)
            [self moveTo:[touch locationInView:self] event:event];
}
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    for (UITouch *touch in touches) {
        BOOL pointer = touch.type == UITouchTypeIndirectPointer;
        int button = 1;
        if (touch == self.finger)
            button = 0;
        else if (pointer)   // the button mask no longer has the released button: release the ones it lacks
            button = (self.buttons & 2) && !(event.buttonMask & UIEventButtonMaskSecondary) ? 1 : 0;
        CGPoint point = (pointer || touch == self.finger) ? [touch locationInView:self] : self.lastPoint;
        if (self.buttons & (1u << button))
            [self button:button down:NO at:point event:event];
        if (touch == self.finger)
            self.finger = nil;
    }
}
- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    [self touchesEnded:touches withEvent:event];
}
// a connected mouse or trackpad moving with no button held
- (void)hovered:(UIHoverGestureRecognizer *)hover {
    if (hover.state != UIGestureRecognizerStateChanged && hover.state != UIGestureRecognizerStateBegan)
        return;
    CGPoint point = [hover locationInView:self];
    HostMouseState state = [self mouseStateAt:point time:NSProcessInfo.processInfo.systemUptime flags:0];
    double dx = point.x - self.lastPoint.x;
    double dy = point.y - self.lastPoint.y;
    self.lastPoint = point;
    if (self.events->mouse_moved)
        self.events->mouse_moved(self.context, dx, dy, &state);
}
// a connected mouse's wheel, or two fingers on a trackpad
- (void)scrolled:(UIPanGestureRecognizer *)pan {
    if (pan.state != UIGestureRecognizerStateChanged)
        return;
    double dy = [pan translationInView:self].y;
    [pan setTranslation:CGPointZero inView:self];
    HostMouseState state = [self mouseStateAt:self.lastPoint time:NSProcessInfo.processInfo.systemUptime flags:0];
    if (self.events->scroll)
        self.events->scroll(self.context, dy, 1, &state);
}
- (void)watchPointer {
    UIHoverGestureRecognizer *hover = [[UIHoverGestureRecognizer alloc] initWithTarget:self action:@selector(hovered:)];
    [self addGestureRecognizer:hover];
    UIPanGestureRecognizer *scroll = [[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(scrolled:)];
    scroll.allowedScrollTypesMask = UIScrollTypeMaskAll;
    scroll.allowedTouchTypes = @[];   // scrolling only: fingers stay the mouse
    [self addGestureRecognizer:scroll];
}

// ---- the keyboard ----

static int utf16_of(NSString *string, uint16_t *buffer) {   // at most 16 units
    // UIKit names keys that type nothing, such as the arrows, with words ("UIKeyInputUpArrow")
    if ([string hasPrefix:@"UIKeyInput"])
        return 0;
    int count = (int)MIN(string.length, (NSUInteger)16);
    [string getCharacters:buffer range:NSMakeRange(0, count)];
    return count;
}
static BOOL is_modifier(UIKeyboardHIDUsage usage) {
    return usage >= UIKeyboardHIDUsageKeyboardLeftControl && usage <= UIKeyboardHIDUsageKeyboardRightGUI;
}
- (void)report:(HostKey)key {
    if (self.events->key)
        self.events->key(self.context, &key);
}
// Reports the key of a press. NO for a press that isn't a keyboard key the Mac has a code for.
- (BOOL)key:(UIPress *)press down:(BOOL)down {
    UIKey *pressed = press.key;
    if (!pressed)
        return NO;
    uint16_t text[16];
    uint16_t unmodified[16];
    HostKey key = { 0 };
    key.keycode = host_mac_key_of(pressed.keyCode);
    if (key.keycode == HOST_NO_KEY)
        return NO;
    key.down = down;
    key.shift = (pressed.modifierFlags & UIKeyModifierShift) != 0;
    key.control = (pressed.modifierFlags & UIKeyModifierControl) != 0;
    key.option = (pressed.modifierFlags & UIKeyModifierAlternate) != 0;
    if (pressed.keyCode == UIKeyboardHIDUsageKeyboardCapsLock) {   // as on a Mac: each press is a toggle, down then up
        if (!down)
            return YES;
        key.modifier = 1;
        key.down = 1;
        [self report:key];
        key.down = 0;
        [self report:key];
        return YES;
    }
    if (is_modifier(pressed.keyCode))
        key.modifier = 1;
    else {
        key.text = text;
        key.text_length = utf16_of(pressed.characters, text);
        key.text_unmodified = unmodified;
        key.text_unmodified_length = utf16_of(pressed.charactersIgnoringModifiers, unmodified);
    }
    [self report:key];
    return YES;
}
// Reports the presses that are keys, and hands the others (a remote's or a controller's buttons) on.
- (NSSet<UIPress *> *)reportKeys:(NSSet<UIPress *> *)presses down:(BOOL)down {
    NSMutableSet<UIPress *> *others = [NSMutableSet set];
    for (UIPress *press in presses)
        if (![self key:press down:down])
            [others addObject:press];
    return others;
}
- (void)pressesBegan:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event {
    NSSet<UIPress *> *others = [self reportKeys:presses down:YES];
    if (others.count)
        [super pressesBegan:others withEvent:event];
}
- (void)pressesEnded:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event {
    NSSet<UIPress *> *others = [self reportKeys:presses down:NO];
    if (others.count)
        [super pressesEnded:others withEvent:event];
}
- (void)pressesCancelled:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event {
    NSSet<UIPress *> *others = [self reportKeys:presses down:NO];
    if (others.count)
        [super pressesCancelled:others withEvent:event];
}
@end

void host_ios_layout_windows(void) {
    for (HostView *view in shown_views())
        [view fitIntoRoot];
}

// ---------------- the app ----------------

static void report_active(int active) {
    if (app_setup && app_setup->activated)
        app_setup->activated(active);
}

void host_app_start(const HostApp *setup) {
    host_on_main(^{
        if (app_setup)
            return;
        app_setup = setup;
        NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
        [center addObserverForName:UIApplicationDidBecomeActiveNotification
                            object:nil
                             queue:NSOperationQueue.mainQueue
                        usingBlock:^(NSNotification *note) {
                            (void)note;
                            report_active(1);
                        }];
        [center addObserverForName:UIApplicationWillResignActiveNotification
                            object:nil
                             queue:NSOperationQueue.mainQueue
                        usingBlock:^(NSNotification *note) {
                            (void)note;
                            report_active(0);
                        }];
    });
}

// UIKit already runs the main thread (app.m): the calling thread, which is the game's, has nothing left to do.
void host_app_run(void) {
    if ([NSThread isMainThread])
        CFRunLoopRun();
    for (;;)
        pause();
}

int host_app_is_active(void) {
    __block int active = 0;
    host_on_main(^{
        active = UIApplication.sharedApplication.applicationState == UIApplicationStateActive;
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

// The game's thread is never the UI thread here, so this is only reached from code that runs on the main thread
// itself and waits there: it lets the main run loop go on meanwhile.
void host_pump(int wait_ms) {
    if (![NSThread isMainThread])
        return;
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, wait_ms > 0 ? wait_ms / 1000.0 : 0, true);
}

double host_refresh_hz(void) {
    double width;
    double height;
    double pixels_per_point;
    double refresh_hz;
    host_ios_screen(&width, &height, &pixels_per_point, &refresh_hz);
    return refresh_hz;
}

void host_active_screen_points(int *width, int *height) {
    double point_width;
    double point_height;
    double pixels_per_point;
    double refresh_hz;
    host_ios_screen(&point_width, &point_height, &pixels_per_point, &refresh_hz);
    *width = (int)point_width;
    *height = (int)point_height;
}

void host_largest_screen_pixels(int *width, int *height) {
    double point_width;
    double point_height;
    double pixels_per_point;
    double refresh_hz;
    host_ios_screen(&point_width, &point_height, &pixels_per_point, &refresh_hz);
    *width = (int)(point_width * pixels_per_point);
    *height = (int)(point_height * pixels_per_point);
}

// ---------------- windows ----------------

struct HostWindow {
    void *view;   // HostView, retained
};

static HostView *view_of(HostWindow *window) {
    return (__bridge HostView *)window->view;
}

HostWindow *host_window_new(int x, int y, int width, int height, HostWindowStyle style, const char *title,
                            const HostWindowEvents *events, void *context) {
    (void)title;
    HostWindow *window = calloc(1, sizeof *window);
    host_on_main(^{
        HostView *view = [[HostView alloc] initWithFrame:CGRectZero];
        view.events = events;
        view.context = context;
        view.pixelX = x;
        view.pixelY = y;
        view.pixelWidth = width;
        view.pixelHeight = height;
        view.scaledDrawable = style.scaled_drawable != 0;
        view.multipleTouchEnabled = YES;
        view.backgroundColor = UIColor.blackColor;
        [view watchPointer];
        window->view = (__bridge_retained void *)view;
        windows_exist = 1;
    });
    return window;
}

// Main thread: the keys go to the front window; tells the window that had them and the one that gets them.
static void give_keys_to_front(HostView *had_keys) {
    HostView *front = shown_views().lastObject;
    if (front == had_keys)
        return;
    if (had_keys && had_keys.events->focus)
        had_keys.events->focus(had_keys.context, 0);
    if (!front)
        return;
    [front becomeFirstResponder];
    if (front.events->focus)
        front.events->focus(front.context, 1);
}

void host_window_free(HostWindow *window) {
    host_on_main(^{
        HostView *view = (__bridge_transfer HostView *)window->view;
        HostView *had_keys = shown_views().lastObject;
        [view removeFromSuperview];
        give_keys_to_front(had_keys == view ? nil : had_keys);
    });
    free(window);
}

void host_window_show(HostWindow *window, int show, int activate) {
    host_on_main(^{
        HostView *view = view_of(window);
        HostView *had_keys = shown_views().lastObject;
        UIView *root = host_ios_root_controller().view;
        if (!show)
            [view removeFromSuperview];
        else if (activate || !view.superview)
            [root addSubview:view];   // in front of the others (again)
        host_ios_touch_controls_to_front();
        if (show)
            [view fitIntoRoot];
        give_keys_to_front(had_keys);
    });
}

void host_window_activate(HostWindow *window) {
    host_window_show(window, 1, 1);
}

int host_post_key(unsigned short key_code, int down) {
    // an iOS app can't put a key press into its own event queue
    (void)key_code;
    (void)down;
    return 0;
}

void host_window_center(HostWindow *window) {
    (void)window;   // every window is centred already
}

void host_window_minimize(HostWindow *window, int minimize) {
    (void)window;
    (void)minimize;
}

void host_window_zoom(HostWindow *window, int zoom) {
    (void)window;
    (void)zoom;
}

void host_window_state(HostWindow *window, int *minimized, int *zoomed, int *visible) {
    __block int shown = 0;
    host_on_main(^{
        shown = view_of(window).superview != nil;
    });
    *minimized = 0;
    *zoomed = 0;
    *visible = shown;
}

void host_window_set_style(HostWindow *window, HostWindowStyle style) {
    (void)window;
    (void)style;   // no title bars here
}

void host_window_set_title(HostWindow *window, const char *title) {
    (void)window;
    (void)title;
}

void *host_window_layer(HostWindow *window) {
    __block void *layer = NULL;
    host_on_main(^{
        layer = (__bridge void *)view_of(window).layer;
    });
    return layer;
}

// Main thread: gives the window this content rect, and reports what changed, as a desktop's window does when it is
// moved or resized.
static void set_content(HostView *view, int x, int y, int width, int height) {
    BOOL moved = x != view.pixelX || y != view.pixelY;
    BOOL resized = width != view.pixelWidth || height != view.pixelHeight;
    view.pixelX = x;
    view.pixelY = y;
    view.pixelWidth = width;
    view.pixelHeight = height;
    if (view.superview)
        [view fitIntoRoot];
    if (moved && view.events->moved)
        view.events->moved(view.context);
    if (resized && view.events->resized)
        view.events->resized(view.context, 0);
}

void host_window_place(HostWindow *window, int x, int y, int width, int height) {
    host_on_main(^{
        set_content(view_of(window), x, y, width, height);
    });
}

void host_window_resize(HostWindow *window, int width, int height) {
    host_on_main(^{
        HostView *view = view_of(window);
        set_content(view, view.pixelX, view.pixelY, width, height);
    });
}

void host_window_set_fullscreen(HostWindow *window, int fullscreen) {
    host_on_main(^{
        view_of(window).fullscreen = fullscreen != 0;
    });
}

int host_window_is_fullscreen(HostWindow *window) {
    __block int fullscreen = 0;
    host_on_main(^{
        fullscreen = view_of(window).fullscreen;
    });
    return fullscreen;
}

int host_window_place_covering(HostWindow *window, int width, int height) {
    host_on_main(^{
        set_content(view_of(window), 0, 0, width, height);
    });
    return 1;
}

void host_window_content(HostWindow *window, int *x, int *y, int *width, int *height) {
    __block int content_x;
    __block int content_y;
    __block int content_width;
    __block int content_height;
    host_on_main(^{
        HostView *view = view_of(window);
        content_x = view.pixelX;
        content_y = view.pixelY;
        content_width = view.pixelWidth;
        content_height = view.pixelHeight;
    });
    *x = content_x;
    *y = content_y;
    *width = content_width;
    *height = content_height;
}

void host_windows_reset_layer_density(void) {
    host_on_main(^{
        host_ios_layout_windows();
    });
}

void host_window_describe(HostWindow *window, char *text, int size) {
    host_on_main(^{
        HostView *view = view_of(window);
        CGRect frame = view.frame;
        snprintf(text, (size_t)size, "window %d,%d %dx%d px, view %.0f,%.0f %.0fx%.0f pt, scale %.3f, shown %d",
                 view.pixelX, view.pixelY, view.pixelWidth, view.pixelHeight, frame.origin.x, frame.origin.y,
                 frame.size.width, frame.size.height, view.layer.contentsScale, view.superview != nil);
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
    (void)style;   // no title bars or borders here
    *left = 0;
    *top = 0;
    *right = 0;
    *bottom = 0;
}

// ---------------- the cursor ----------------
// There is no cursor to draw or to move: its position is where the last touch or pointer event was, and a cursor
// image is only remembered as a handle.

struct HostCursor {
    int unused;
};

void host_cursor_position(int *x, int *y) {
    *x = atomic_load(&cursor_x);
    *y = atomic_load(&cursor_y);
}

void host_cursor_move(int x, int y) {
    atomic_store(&cursor_x, x);
    atomic_store(&cursor_y, y);
}

void host_cursor_show(int visible) {
    (void)visible;
}

HostCursor *host_cursor_new(const uint8_t *bgra, int width, int height, int hot_x, int hot_y) {
    (void)bgra;
    (void)width;
    (void)height;
    (void)hot_x;
    (void)hot_y;
    return calloc(1, sizeof(HostCursor));
}

void host_cursor_free(HostCursor *cursor) {
    free(cursor);
}

void host_cursor_set(HostCursor *cursor, int blank) {
    (void)cursor;
    (void)blank;
}

void host_cursor_keep(int keep) {
    (void)keep;
}
