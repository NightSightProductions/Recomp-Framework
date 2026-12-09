// host/dialog.h on iOS: UIAlertController and the Files picker (UIDocumentPickerViewController), presented over the
// game's windows. UIKit has no modal call that waits, so a call from the game's thread sleeps until the user has
// answered, and one from the main thread runs the main run loop meanwhile.
//
// Not as on macOS: an alert has no checkboxes, so host_choose_items reports that nothing was picked; and the Files
// picker shows neither the message nor the button label.
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <stdlib.h>
#include <string.h>
#include "host/dialog.h"
#include "host/ios/app.h"
#include "host/macos/ui_thread.h"

// ---------------- waiting for an answer ----------------

// Shows something on the main thread with `show`, which is handed a block to call when the user has answered.
// Returns after that block was called.
static void show_and_wait(void (^show)(dispatch_block_t answered)) {
    if ([NSThread isMainThread]) {
        __block BOOL done = NO;
        show(^{
            done = YES;
        });
        while (!done)
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, true);
        return;
    }
    dispatch_semaphore_t answer = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_main_queue(), ^{
        show(^{
            dispatch_semaphore_signal(answer);
        });
    });
    dispatch_semaphore_wait(answer, DISPATCH_TIME_FOREVER);
}

// Main thread: the view controller on top, which is the one that can present another.
static UIViewController *top_controller(void) {
    UIViewController *top = host_ios_root_controller();
    while (top.presentedViewController)
        top = top.presentedViewController;
    return top;
}

// ---------------- alerts ----------------

// Main thread: presents the alert; `chosen` gets the index of the button that was tapped.
static void present_alert(NSString *title, NSString *text, NSArray<NSString *> *buttons, void (^chosen)(int index)) {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:title
                                                                   message:text
                                                            preferredStyle:UIAlertControllerStyleAlert];
    if (!buttons.count)
        buttons = @[ @"OK" ];
    for (NSUInteger k = 0; k < buttons.count; k++) {
        UIAlertAction *action = [UIAlertAction actionWithTitle:buttons[k]
                                                         style:UIAlertActionStyleDefault
                                                       handler:^(UIAlertAction *tapped) {
                                                           (void)tapped;
                                                           chosen((int)k);
                                                       }];
        [alert addAction:action];
        if (k == 0)
            alert.preferredAction = action;
    }
    [top_controller() presentViewController:alert animated:YES completion:nil];
}

static NSArray<NSString *> *button_strings(const HostAlert *alert) {
    NSMutableArray<NSString *> *buttons = [NSMutableArray array];
    for (int k = 0; k < alert->button_count; k++)
        [buttons addObject:host_string(alert->buttons[k])];
    return buttons;
}

int host_alert(const HostAlert *alert) {
    NSString *title = host_string(alert->title);
    NSString *text = alert->text ? host_string(alert->text) : nil;
    NSArray<NSString *> *buttons = button_strings(alert);
    __block int result = 0;
    show_and_wait(^(dispatch_block_t answered) {
        present_alert(title, text, buttons, ^(int index) {
            result = index;
            answered();
        });
    });
    return result;
}

void host_choose_items(const HostAlert *alert, int count, const char *const *labels,
                       void (*done)(const int *picked, int picked_count, void *context), void *context) {
    (void)labels;
    NSString *title = host_string(alert->title);
    NSString *text = alert->text ? host_string(alert->text) : nil;
    NSArray<NSString *> *buttons = button_strings(alert);
    dispatch_async(dispatch_get_main_queue(), ^{
        present_alert(title, text, buttons, ^(int index) {
            (void)index;
            int nothing_picked = 0;
            done(count ? &nothing_picked : NULL, 0, context);
        });
    });
}

// ---------------- the Files picker ----------------

@interface HostPickerDelegate : NSObject <UIDocumentPickerDelegate>
@property(copy) void (^picked)(NSURL *url);   // nil when cancelled
@end
@implementation HostPickerDelegate
- (void)documentPicker:(UIDocumentPickerViewController *)picker didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    self.picked(urls.firstObject);
}
- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)picker {
    self.picked(nil);
}
@end

// ---- keeping access to what was picked ----
// iOS lets the app use a picked folder only through the URL the picker returned, and only in this run. A bookmark of
// that URL, saved in the app's settings, gives the access back in a later run, so a path the runtime remembered (the
// game folder) still opens then.
static NSString *const PICKED_BOOKMARKS = @"HostPickedBookmarks";

static void save_bookmark(NSURL *url) {
    NSData *bookmark = [url bookmarkDataWithOptions:0 includingResourceValuesForKeys:nil relativeToURL:nil error:nil];
    if (!bookmark)
        return;
    NSUserDefaults *settings = NSUserDefaults.standardUserDefaults;
    NSMutableArray<NSData *> *bookmarks =
        [NSMutableArray arrayWithArray:[settings arrayForKey:PICKED_BOOKMARKS] ?: @[]];
    [bookmarks addObject:bookmark];
    [settings setObject:bookmarks forKey:PICKED_BOOKMARKS];
}

void host_ios_restore_picked(void) {
    NSUserDefaults *settings = NSUserDefaults.standardUserDefaults;
    NSMutableArray<NSData *> *still_good = [NSMutableArray array];
    for (NSData *bookmark in [settings arrayForKey:PICKED_BOOKMARKS] ?: @[]) {
        BOOL stale = NO;
        NSURL *url = [NSURL URLByResolvingBookmarkData:bookmark
                                               options:0
                                         relativeToURL:nil
                                   bookmarkDataIsStale:&stale
                                                 error:nil];
        if (url && [url startAccessingSecurityScopedResource])
            [still_good addObject:bookmark];
    }
    [settings setObject:still_good forKey:PICKED_BOOKMARKS];
}

// Asks for one item of this type. Returns its path (malloc'd), or NULL when cancelled. The app keeps its access to
// what was picked until it exits, and gets it back in later runs (above): the path is used with plain file calls.
static char *pick(UTType *type) {
    __block char *result = NULL;
    HostPickerDelegate *delegate = [HostPickerDelegate new];   // the picker doesn't keep its delegate alive
    show_and_wait(^(dispatch_block_t answered) {
        delegate.picked = ^(NSURL *url) {
            if (url && [url startAccessingSecurityScopedResource] && url.path) {
                result = strdup(url.path.fileSystemRepresentation);
                save_bookmark(url);
            }
            answered();
        };
        UIDocumentPickerViewController *picker =
            [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:@[ type ]];
        picker.delegate = delegate;
        picker.allowsMultipleSelection = NO;
        [top_controller() presentViewController:picker animated:YES completion:nil];
    });
    return result;
}

char *host_choose_folder(const char *message, const char *prompt, int bring_to_front) {
    (void)message;
    (void)prompt;
    (void)bring_to_front;
    return pick(UTTypeFolder);
}

char *host_choose_file(const char *extension, int bring_to_front) {
    (void)bring_to_front;
    UTType *type = [UTType typeWithFilenameExtension:host_string(extension)];
    return pick(type ? type : UTTypeItem);
}
