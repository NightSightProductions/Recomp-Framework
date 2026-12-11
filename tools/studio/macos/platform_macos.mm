// macOS: the window's frame, and the game inside the viewport (platform.h).
//
// The game sends the id of the Core Animation context its Metal layer is in (host/macos/window.m); a CALayerHost
// shows that context in GamePicture, a view below SDL's Metal view, so the frames never leave the GPU and the
// studio's drawing (transparent where the picture is) stays on top. GameInput, an invisible view above SDL's, takes
// the mouse and keyboard for the game: a click gives the game the keyboard, Shift-F1 takes it back, and Command-.
// stops it (even fullscreen, where the studio's toolbar isn't shown).
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <SDL3/SDL.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include "host/embed.h"
#include "../platform.h"

// QuartzCore's host for a layer tree of another process: not public API, but what browsers show their pages with.
@interface CALayerHost : CALayer
@property uint32_t contextId;
@end

static const unsigned short KEY_F1 = 0x7A;
static const unsigned short KEY_PERIOD = 0x2F;
static const double TRAFFIC_LIGHTS_WIDTH = 78;

// ---------------- the window ----------------

static NSWindow *window_of(SDL_Window *window) {
    return (__bridge NSWindow *)SDL_GetPointerProperty(SDL_GetWindowProperties(window),
                                                       SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, NULL);
}

float platform_prepare_window(SDL_Window *window) {
    NSWindow *ns_window = window_of(window);
    ns_window.styleMask |= NSWindowStyleMaskFullSizeContentView;
    ns_window.titlebarAppearsTransparent = YES;
    ns_window.titleVisibility = NSWindowTitleHidden;
    ns_window.backgroundColor = NSColor.blackColor;   // what shows around a game that doesn't fill its picture
    ns_window.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    return (float)TRAFFIC_LIGHTS_WIDTH;
}

// What System Settings says a double-click on a title bar does (Desktop & Dock): zoom unless it says otherwise.
static void act_on_title_bar_double_click(NSWindow *window) {
    NSString *action = [NSUserDefaults.standardUserDefaults stringForKey:@"AppleActionOnDoubleClick"];
    if ([action isEqualToString:@"None"])
        return;
    if ([action isEqualToString:@"Minimize"])
        [window performMiniaturize:nil];
    else
        [window performZoom:nil];
}

void platform_watch_title_bar_double_clicks(SDL_Window *window,
                                            std::function<bool(float x, float y)> is_empty_title_bar) {
    NSWindow *ns_window = window_of(window);
    // SDL turns a click on the draggable title bar into a window drag and doesn't report it, so the double-click is
    // caught before SDL sees it
    NSEvent * (^handler)(NSEvent *) = ^NSEvent *(NSEvent *event) {
        if (event.window != ns_window || event.clickCount != 2)
            return event;
        NSPoint in_window = event.locationInWindow;   // from the bottom-left
        float from_top = (float)(ns_window.contentView.bounds.size.height - in_window.y);
        if (!is_empty_title_bar((float)in_window.x, from_top))
            return event;
        act_on_title_bar_double_click(ns_window);
        return nil;
    };
    [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskLeftMouseDown handler:handler];
}

static NSView *metal_view_of(SDL_Window *window) {
    NSView *content = window_of(window).contentView;
    for (NSView *view in content.subviews)
        if ([view.layer isKindOfClass:CAMetalLayer.class])
            return view;
    return nil;
}

void platform_make_window_transparent(SDL_Window *window) {
    NSView *metal = metal_view_of(window);
    metal.layer.opaque = NO;
}

void platform_reveal(const std::string &path) {
    NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
    [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[ url ]];
}

// ---------------- the game's state ----------------

@class GamePicture, GameInput;

static struct {
    GameViewEvents events;
    std::function<bool(float x, float y)> studio_claims;
    NSWindow *window;
    GamePicture *picture;
    GameInput *input;
    std::string socket_path;
    int listener = -1;
    int connection = -1;   // the game's socket, -1 without a game
    int pid = 0;
    NSSize content_size;   // the game's content, in its points
    bool capture_wanted = false;   // the game asked for the mouse
    bool game_hid_cursor = false;
    bool hiding_cursor = false;   // the studio has hidden the cursor
} game;

static void send_to_game(const EmbedMessage &message) {
    if (game.connection < 0)
        return;
    ssize_t written = write(game.connection, &message, sizeof message);
    (void)written;   // a game that went away is noticed by its reading thread
}

// ---------------- the picture ----------------

@interface GamePicture : NSView
@property(strong) CALayerHost *gameLayer;
@end

@implementation GamePicture

- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    self.wantsLayer = YES;
    self.layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
    self.layer.masksToBounds = YES;
    self.hidden = YES;
    return self;
}

- (BOOL)isFlipped {
    return YES;   // y down, as the game's positions are
}

- (NSView *)hitTest:(NSPoint)point {
    return nil;   // the clicks are GameInput's
}

// Where the game's content is shown: as large as fits, at its aspect, centred.
- (NSRect)contentRect {
    NSSize size = game.content_size;
    if (size.width <= 0 || size.height <= 0)
        return self.bounds;
    double scale = MIN(self.bounds.size.width / size.width, self.bounds.size.height / size.height);
    double width = size.width * scale;
    double height = size.height * scale;
    return NSMakeRect((self.bounds.size.width - width) / 2, (self.bounds.size.height - height) / 2, width, height);
}

- (void)layoutGame {
    if (!self.gameLayer || game.content_size.width <= 0)
        return;
    NSRect shown = [self contentRect];
    double scale = shown.size.width / game.content_size.width;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    self.gameLayer.bounds = CGRectMake(0, 0, game.content_size.width, game.content_size.height);
    self.gameLayer.position = shown.origin;
    self.gameLayer.transform = CATransform3DMakeScale(scale, scale, 1);
    [CATransaction commit];
}

- (void)setFrameSize:(NSSize)size {
    [super setFrameSize:size];
    [self layoutGame];
}

- (void)showContext:(uint32_t)contextId {
    [self.gameLayer removeFromSuperlayer];
    self.gameLayer = [CALayerHost layer];
    self.gameLayer.contextId = contextId;
    self.gameLayer.anchorPoint = CGPointZero;
    [self.layer addSublayer:self.gameLayer];
    [self layoutGame];
}

- (void)forgetGame {
    [self.gameLayer removeFromSuperlayer];
    self.gameLayer = nil;
}

@end

// ---------------- the mouse and keyboard ----------------

@interface GameInput : NSView
@property(strong) NSTrackingArea *tracking;
@end

static bool has_focus(void) {
    return game.window.firstResponder == game.input && game.window.isKeyWindow && NSApp.isActive;
}

// The cursor is hidden while the game has the keyboard and has hidden it or captured the mouse; a captured mouse is
// also held still in the middle of the picture (the game moves by its deltas).
void game_view_update_cursor() {
    bool hide = game.connection >= 0 && has_focus() && (game.capture_wanted || game.game_hid_cursor);
    bool capture = hide && game.capture_wanted;
    if (hide && !game.hiding_cursor) {
        [NSCursor hide];
        game.hiding_cursor = true;
    } else if (!hide && game.hiding_cursor) {
        [NSCursor unhide];
        game.hiding_cursor = false;
    }
    if (capture) {
        NSView *input = game.input;
        NSRect middle = [input convertRect:NSMakeRect(NSMidX(input.bounds), NSMidY(input.bounds), 0, 0) toView:nil];
        NSPoint screen = [game.window convertRectToScreen:middle].origin;
        double main_height = NSScreen.screens.firstObject.frame.size.height;
        CGWarpMouseCursorPosition(CGPointMake(screen.x, main_height - screen.y));
    }
    CGAssociateMouseAndMouseCursorPosition(!capture);
}

static uint32_t modifier_flags(NSEvent *event) {
    uint32_t flags = 0;
    if (event.modifierFlags & NSEventModifierFlagShift)
        flags |= EMBED_SHIFT;
    if (event.modifierFlags & NSEventModifierFlagControl)
        flags |= EMBED_CONTROL;
    if (event.modifierFlags & NSEventModifierFlagOption)
        flags |= EMBED_OPTION;
    return flags;
}

static uint16_t copy_text(NSString *text, uint16_t *units) {
    uint16_t length = (uint16_t)MIN(text.length, (NSUInteger)EMBED_TEXT_UNITS);
    [text getCharacters:units range:NSMakeRange(0, length)];
    return length;
}

@implementation GameInput

- (BOOL)isFlipped {
    return YES;
}

// Clicks on what the studio draws over the game (the viewport's buttons, an open menu) go to the studio.
- (NSView *)hitTest:(NSPoint)point {
    if (game.connection < 0 || self.hidden)
        return nil;
    NSPoint in_window = [self.superview convertPoint:point toView:nil];
    NSRect content = game.window.contentView.bounds;
    float x = (float)in_window.x;
    float y = (float)(content.size.height - in_window.y);
    if (game.studio_claims && game.studio_claims(x, y))
        return nil;
    return [super hitTest:point];
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (self.tracking)
        [self removeTrackingArea:self.tracking];
    self.tracking = [[NSTrackingArea alloc]
        initWithRect:self.bounds
             options:NSTrackingMouseMoved | NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect
               owner:self
            userInfo:nil];
    [self addTrackingArea:self.tracking];
}

- (BOOL)acceptsFirstResponder {
    return game.connection >= 0;
}

- (BOOL)acceptsFirstMouse:(NSEvent *)event {
    return YES;
}

- (void)tellGameFocus:(bool)focused {
    EmbedMessage message = {};
    message.type = EMBED_FOCUS;
    message.values[0] = focused;
    send_to_game(message);
    if (game.events.focused)
        game.events.focused(focused);
    dispatch_async(dispatch_get_main_queue(), ^{
        game_view_update_cursor();
    });
}

- (BOOL)becomeFirstResponder {
    [self tellGameFocus:true];
    return YES;
}

- (BOOL)resignFirstResponder {
    [self tellGameFocus:false];
    return YES;
}

// A mouse message with the position as a fraction of the game's content.
- (EmbedMessage)mouseMessage:(uint32_t)type event:(NSEvent *)event {
    EmbedMessage message = {};
    message.type = type;
    NSPoint point = [self convertPoint:event.locationInWindow fromView:nil];
    NSRect shown = [game.picture contentRect];
    message.numbers[0] = (point.x - shown.origin.x) / shown.size.width;
    message.numbers[1] = (point.y - shown.origin.y) / shown.size.height;
    message.buttons = (uint32_t)NSEvent.pressedMouseButtons;
    message.flags = modifier_flags(event);
    return message;
}

- (void)button:(NSEvent *)event number:(int)button down:(bool)down {
    if (down && game.window.firstResponder != self) {   // the first click only gives the game the keyboard
        [game.window makeFirstResponder:self];
        return;
    }
    EmbedMessage message = [self mouseMessage:EMBED_BUTTON event:event];
    message.values[0] = button;
    message.values[1] = down;
    send_to_game(message);
}

- (void)mouseDown:(NSEvent *)event {
    [self button:event number:0 down:true];
}
- (void)mouseUp:(NSEvent *)event {
    [self button:event number:0 down:false];
}
- (void)rightMouseDown:(NSEvent *)event {
    [self button:event number:1 down:true];
}
- (void)rightMouseUp:(NSEvent *)event {
    [self button:event number:1 down:false];
}
- (void)otherMouseDown:(NSEvent *)event {
    [self button:event number:(int)event.buttonNumber down:true];
}
- (void)otherMouseUp:(NSEvent *)event {
    [self button:event number:(int)event.buttonNumber down:false];
}

- (void)moved:(NSEvent *)event drag:(int)drag {
    if (!has_focus())
        return;
    EmbedMessage message = [self mouseMessage:EMBED_MOVE event:event];
    message.values[0] = drag;
    message.numbers[2] = event.deltaX;
    message.numbers[3] = event.deltaY;
    send_to_game(message);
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
    if (!has_focus())
        return;
    EmbedMessage message = [self mouseMessage:EMBED_SCROLL event:event];
    message.values[0] = event.hasPreciseScrollingDeltas;
    message.numbers[3] = event.scrollingDeltaY;
    send_to_game(message);
}

- (void)key:(NSEvent *)event down:(bool)down {
    if (down && event.keyCode == KEY_F1 && (event.modifierFlags & NSEventModifierFlagShift)) {
        game_view_release();
        return;
    }
    EmbedMessage message = {};
    message.type = EMBED_KEY;
    message.values[0] = event.keyCode;
    message.values[1] = down;
    message.values[2] = down && event.isARepeat;
    message.flags = modifier_flags(event);
    message.text_length = copy_text(event.characters, message.text);
    message.unmodified_length = copy_text(event.charactersIgnoringModifiers, message.unmodified);
    send_to_game(message);
}

- (void)keyDown:(NSEvent *)event {
    [self key:event down:true];
}
- (void)keyUp:(NSEvent *)event {
    [self key:event down:false];
}

// Command-key shortcuts stay the studio's (Command-Q quits it); the game gets the rest of the keyboard. Command-.
// is the studio's Stop, caught here because the game's view has the keyboard.
- (BOOL)performKeyEquivalent:(NSEvent *)event {
    bool command = (event.modifierFlags & NSEventModifierFlagCommand) != 0;
    if (command && event.keyCode == KEY_PERIOD && has_focus()) {
        game_view_release();
        if (game.events.stop_pressed)
            game.events.stop_pressed();
        return YES;
    }
    return NO;
}

- (void)flagsChanged:(NSEvent *)event {
    NSUInteger mask;
    switch (event.keyCode) {   // the device-dependent bits tell left from right, as host/macos/window.m reads them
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
    case 0x39:   // Caps Lock: only its toggles are reported, as down then up
        mask = 0;
        break;
    default:
        return;
    }
    EmbedMessage message = {};
    message.type = EMBED_KEY;
    message.values[0] = event.keyCode;
    message.values[3] = 1;
    message.flags = modifier_flags(event);
    if (mask == 0) {
        message.values[1] = 1;
        send_to_game(message);
        message.values[1] = 0;
    } else
        message.values[1] = (event.modifierFlags & mask) != 0;
    send_to_game(message);
}

@end

// ---------------- the socket ----------------

static void game_said(const EmbedMessage &message) {
    switch (message.type) {
    case EMBED_HELLO:
        game.pid = message.values[0];
        [game.picture showContext:(uint32_t)message.values[1]];
        if (game.events.connected)
            game.events.connected(game.pid);
        break;
    case EMBED_SIZE: {
        game.content_size = NSMakeSize(message.numbers[0], message.numbers[1]);
        [game.picture layoutGame];
        int width = (int)(message.numbers[2] > 0 ? message.numbers[2] : message.numbers[0]);
        int height = (int)(message.numbers[3] > 0 ? message.numbers[3] : message.numbers[1]);
        if (game.events.resized)
            game.events.resized(width, height);
        break;
    }
    case EMBED_FULLSCREEN:
        if (game.events.wants_fullscreen)
            game.events.wants_fullscreen(message.values[0] != 0);
        break;
    case EMBED_CAPTURE:
        game.capture_wanted = message.values[0] != 0;
        game_view_update_cursor();
        if (game.events.captured)
            game.events.captured(game.capture_wanted);
        break;
    case EMBED_CURSOR:
        game.game_hid_cursor = message.values[0] == 0;
        game_view_update_cursor();
        break;
    case EMBED_TITLE: {
        NSString *title = [NSString stringWithCharacters:message.text
                                                  length:MIN(message.text_length, (uint16_t)EMBED_TEXT_UNITS)];
        if (game.events.titled)
            game.events.titled(title.UTF8String);
        break;
    }
    }
}

static void game_left(void) {
    if (game.window.firstResponder == game.input)
        [game.window makeFirstResponder:nil];
    game.connection = -1;
    game.pid = 0;
    game.content_size = NSZeroSize;
    game.capture_wanted = false;
    game.game_hid_cursor = false;
    [game.picture forgetGame];
    game_view_update_cursor();
    if (game.events.left)
        game.events.left();
}

static void read_messages_from(int fd) {
    EmbedMessage message;
    for (;;) {
        size_t done = 0;
        while (done < sizeof message) {
            ssize_t got = read(fd, (char *)&message + done, sizeof message - done);
            if (got <= 0)
                break;
            done += (size_t)got;
        }
        if (done < sizeof message)
            break;
        EmbedMessage copy = message;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (game.connection == fd)
                game_said(copy);
        });
    }
    close(fd);
    dispatch_async(dispatch_get_main_queue(), ^{
        if (game.connection == fd)
            game_left();
    });
}

static void accept_games(int listener) {
    for (;;) {
        int fd = accept(listener, NULL, NULL);
        if (fd < 0)
            return;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (game.connection >= 0)   // one game at a time: the newest one is shown
                shutdown(game.connection, SHUT_RDWR);
            game.connection = fd;
            [NSThread detachNewThreadWithBlock:^{
                read_messages_from(fd);
            }];
        });
    }
}

static int listen_at(const std::string &path) {
    unlink(path.c_str());
    struct sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    strlcpy(address.sun_path, path.c_str(), sizeof address.sun_path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || bind(fd, (struct sockaddr *)&address, sizeof address) != 0 || listen(fd, 2) != 0) {
        if (fd >= 0)
            close(fd);
        return -1;
    }
    return fd;
}

bool game_view_start(SDL_Window *window, const GameViewEvents &events) {
    game.events = events;
    game.window = window_of(window);
    NSView *metal = metal_view_of(window);
    if (!metal)
        return false;
    game.picture = [[GamePicture alloc] initWithFrame:NSZeroRect];
    game.input = [[GameInput alloc] initWithFrame:NSZeroRect];
    [metal.superview addSubview:game.picture positioned:NSWindowBelow relativeTo:metal];
    [metal.superview addSubview:game.input positioned:NSWindowAbove relativeTo:metal];

    NSString *path = [NSTemporaryDirectory()
        stringByAppendingPathComponent:[NSString stringWithFormat:@"recomp-studio-%d.sock", getpid()]];
    game.listener = listen_at(path.fileSystemRepresentation);
    if (game.listener < 0) {
        NSLog(@"the studio couldn't listen at %@: games open in windows of their own", path);
        return false;
    }
    game.socket_path = path.fileSystemRepresentation;
    int listener = game.listener;
    [NSThread detachNewThreadWithBlock:^{
        accept_games(listener);
    }];
    return true;
}

void game_view_stop() {
    if (game.connection >= 0)
        shutdown(game.connection, SHUT_RDWR);
    if (!game.socket_path.empty())
        unlink(game.socket_path.c_str());
    if (game.hiding_cursor)
        [NSCursor unhide];
    CGAssociateMouseAndMouseCursorPosition(true);
}

std::string game_view_socket_path() {
    return game.socket_path;
}

// The views follow the viewport's picture; NSView frames count up from the bottom of the window.
void game_view_place(const ViewRect &area, bool visible) {
    if (!game.picture)
        return;
    bool shown = visible && game.connection >= 0 && area.width > 0 && area.height > 0;
    NSRect content = game.window.contentView.bounds;
    NSRect frame = NSMakeRect(area.x, content.size.height - area.y - area.height, area.width, area.height);
    for (NSView *view in @[ game.picture, game.input ]) {
        if (!NSEqualRects(view.frame, frame))
            view.frame = frame;
        if (view.hidden == shown)
            view.hidden = !shown;
    }
    if (!shown && game.window.firstResponder == game.input)
        game_view_release();
}

void game_view_set_studio_claims(std::function<bool(float x, float y)> studio_claims) {
    game.studio_claims = std::move(studio_claims);
}

bool game_view_has_game() {
    return game.connection >= 0;
}

bool game_view_has_focus() {
    return game.connection >= 0 && has_focus();
}

int game_view_pid() {
    return game.pid;
}

void game_view_focus() {
    if (game.connection >= 0 && !game.input.hidden)
        [game.window makeFirstResponder:game.input];
}

// The keyboard and the mouse back to the studio: its own view takes them.
void game_view_release() {
    if (game.window.firstResponder == game.input)
        [game.window makeFirstResponder:game.window.contentView];
}

void game_view_ask_to_close() {
    EmbedMessage message = {};
    message.type = EMBED_CLOSE;
    send_to_game(message);
}

void game_view_end() {
    if (game.pid > 0)
        kill(game.pid, SIGKILL);
}
