// The iOS app around a game. UIKit owns the main thread from UIApplicationMain on, so the program's own main()
// (named host_game_main by host/ios/start.h) runs on a thread of its own, started once the app's window exists.
// The app has one window, landscape only, whose root view holds the game's windows (window.m) on black.
#import <AVFAudio/AVFAudio.h>
#import <UIKit/UIKit.h>
#include <pthread.h>
#include <stdlib.h>
#include "host/ios/app.h"

int host_game_main(int argc, char **argv);

// The host stack of the game's main thread: what the main thread of a macOS process gets, which is where a game's
// main() runs there.
#define GAME_STACK_SIZE (8u << 20)

static int game_argc;
static char **game_argv;
static UIWindow *app_window;
static double screen_point_width;
static double screen_point_height;
static double screen_pixels_per_point;
static double screen_refresh_hz;

void host_ios_screen(double *point_width, double *point_height, double *pixels_per_point, double *refresh_hz) {
    *point_width = screen_point_width;
    *point_height = screen_point_height;
    *pixels_per_point = screen_pixels_per_point;
    *refresh_hz = screen_refresh_hz;
}

UIViewController *host_ios_root_controller(void) {
    return app_window.rootViewController;
}

// ---------------- the root view controller ----------------

@interface HostRootController : UIViewController
@end
@implementation HostRootController
- (void)loadView {
    self.view = [[UIView alloc] initWithFrame:CGRectZero];
    self.view.backgroundColor = UIColor.blackColor;
}
- (BOOL)prefersStatusBarHidden {
    return YES;
}
- (BOOL)prefersHomeIndicatorAutoHidden {
    return YES;
}
- (UIInterfaceOrientationMask)supportedInterfaceOrientations {
    return UIInterfaceOrientationMaskLandscape;
}
// a swipe from an edge goes to the game first; the system's gesture takes a second swipe
- (UIRectEdge)preferredScreenEdgesDeferringSystemGestures {
    return UIRectEdgeAll;
}
- (void)viewDidLayoutSubviews {
    [super viewDidLayoutSubviews];
    host_ios_layout_windows();
}
@end

// ---------------- the game's thread ----------------

static void *run_game(void *unused) {
    (void)unused;
    int status = host_game_main(game_argc, game_argv);
    exit(status);
}

static void start_game_thread(void) {
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, GAME_STACK_SIZE);
    pthread_t thread;
    pthread_create(&thread, &attributes, run_game, NULL);
    pthread_attr_destroy(&attributes);
    pthread_detach(thread);
}

// ---------------- the scene: the app's window ----------------

static void read_screen(UIScreen *screen) {
    CGSize size = screen.bounds.size;   // in the orientation the scene starts in: the long side goes across
    screen_point_width = MAX(size.width, size.height);
    screen_point_height = MIN(size.width, size.height);
    screen_pixels_per_point = screen.nativeScale;
    screen_refresh_hz = screen.maximumFramesPerSecond > 0 ? (double)screen.maximumFramesPerSecond : 60;
}

@interface HostSceneDelegate : UIResponder <UIWindowSceneDelegate>
@end
@implementation HostSceneDelegate
- (void)scene:(UIScene *)scene
    willConnectToSession:(UISceneSession *)session
                 options:(UISceneConnectionOptions *)options {
    if (app_window || ![scene isKindOfClass:[UIWindowScene class]])
        return;   // the game runs in the first scene only
    UIWindowScene *window_scene = (UIWindowScene *)scene;
    read_screen(window_scene.screen);
    app_window = [[UIWindow alloc] initWithWindowScene:window_scene];
    app_window.rootViewController = [HostRootController new];
    [app_window makeKeyAndVisible];
    host_ios_touch_controls_start();
    start_game_thread();
}
@end

@interface HostAppDelegate : UIResponder <UIApplicationDelegate>
@end
@implementation HostAppDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    // the game's sound plays with the ring switch off too, and stops other apps' music, as a game's does
    [AVAudioSession.sharedInstance setCategory:AVAudioSessionCategoryPlayback error:nil];
    [AVAudioSession.sharedInstance setActive:YES error:nil];
    host_ios_restore_picked();
    return YES;
}
- (UISceneConfiguration *)application:(UIApplication *)application
    configurationForConnectingSceneSession:(UISceneSession *)session
                                   options:(UISceneConnectionOptions *)options {
    UISceneConfiguration *configuration = [[UISceneConfiguration alloc] initWithName:@"Game" sessionRole:session.role];
    configuration.delegateClass = [HostSceneDelegate class];
    return configuration;
}
@end

#undef main
int main(int argc, char **argv) {
    game_argc = argc;
    game_argv = argv;
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([HostAppDelegate class]));
    }
}
