// host/dialog.h on macOS: NSAlert and NSOpenPanel, run modally on the main thread.
#import <AppKit/AppKit.h>
#include <stdlib.h>
#include <string.h>
#include "host/dialog.h"
#include "host/macos/ui_thread.h"

// The parts of a HostAlert an NSAlert needs, as Objective-C objects: they outlive the caller's strings.
@interface HostAlertCopy : NSObject
@property HostAlertStyle style;
@property(copy) NSString *title;
@property(copy) NSString *text;   // nil for none
@property(copy) NSArray<NSString *> *buttons;
@property BOOL bringToFront;
@property BOOL aboveFullscreen;
@end
@implementation HostAlertCopy
@end

static HostAlertCopy *copy_alert(const HostAlert *alert) {
    HostAlertCopy *copy = [HostAlertCopy new];
    copy.style = alert->style;
    copy.title = host_string(alert->title);
    copy.text = alert->text ? host_string(alert->text) : nil;
    NSMutableArray<NSString *> *buttons = [NSMutableArray array];
    for (int k = 0; k < alert->button_count; k++)
        [buttons addObject:host_string(alert->buttons[k])];
    copy.buttons = buttons;
    copy.bringToFront = alert->bring_to_front != 0;
    copy.aboveFullscreen = alert->above_fullscreen != 0;
    return copy;
}

// Main thread. `accessory` goes below the text (NULL for none).
static NSModalResponse run_alert(HostAlertCopy *copy, NSView *accessory) {
    [NSApplication sharedApplication];
    NSAlert *alert = [NSAlert new];
    if (copy.style == HOST_ALERT_CRITICAL)
        alert.alertStyle = NSAlertStyleCritical;
    alert.messageText = copy.title;
    if (copy.text)
        alert.informativeText = copy.text;
    for (NSString *button in copy.buttons)
        [alert addButtonWithTitle:button];
    if (accessory)
        alert.accessoryView = accessory;
    if (copy.aboveFullscreen) {
        [alert layout];
        alert.window.level = NSPopUpMenuWindowLevel;
    }
    if (copy.bringToFront)
        [NSApp activateIgnoringOtherApps:YES];
    return [alert runModal];
}

int host_alert(const HostAlert *alert) {
    HostAlertCopy *copy = copy_alert(alert);
    __block NSModalResponse response = NSAlertFirstButtonReturn;
    host_on_main(^{
        response = run_alert(copy, nil);
    });
    return (int)(response - NSAlertFirstButtonReturn);
}

static char *run_open_panel(NSOpenPanel *panel) {
    if ([panel runModal] != NSModalResponseOK || !panel.URL.path)
        return NULL;
    return strdup(panel.URL.path.fileSystemRepresentation);
}

char *host_choose_folder(const char *message, const char *prompt, int bring_to_front) {
    NSString *message_string = host_string(message);
    NSString *prompt_string = prompt ? host_string(prompt) : nil;
    __block char *result = NULL;
    host_on_main(^{
        [NSApplication sharedApplication];
        if (bring_to_front)
            [NSApp activateIgnoringOtherApps:YES];
        NSOpenPanel *panel = [NSOpenPanel openPanel];
        panel.canChooseDirectories = YES;
        panel.canChooseFiles = NO;
        panel.allowsMultipleSelection = NO;
        panel.message = message_string;
        if (prompt_string)
            panel.prompt = prompt_string;
        result = run_open_panel(panel);
    });
    return result;
}

char *host_choose_file(const char *extension, int bring_to_front) {
    NSString *extension_string = host_string(extension);
    __block char *result = NULL;
    host_on_main(^{
        [NSApplication sharedApplication];
        if (bring_to_front)
            [NSApp activateIgnoringOtherApps:YES];
        NSOpenPanel *panel = [NSOpenPanel openPanel];
        panel.canChooseDirectories = NO;
        panel.canChooseFiles = YES;
        panel.treatsFilePackagesAsDirectories = NO;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"   // allowedContentTypes needs a UTType for the extension
        panel.allowedFileTypes = @[ extension_string ];
#pragma clang diagnostic pop
        result = run_open_panel(panel);
    });
    return result;
}

// A scrolling column of checkboxes, the first at the top.
static NSView *checklist(NSArray<NSString *> *labels, NSMutableArray<NSButton *> *boxes) {
    NSStackView *stack = [NSStackView new];
    stack.orientation = NSUserInterfaceLayoutOrientationVertical;
    stack.alignment = NSLayoutAttributeLeading;
    stack.spacing = 6;
    stack.edgeInsets = NSEdgeInsetsMake(4, 4, 4, 4);
    for (NSString *label in labels) {
        NSButton *box = [NSButton checkboxWithTitle:label target:nil action:nil];
        [boxes addObject:box];
        [stack addArrangedSubview:box];
    }
    NSUInteger count = labels.count;
    CGFloat height = MIN(320, count * 24 + 8);
    NSScrollView *scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(0, 0, 340, height)];
    scroll.hasVerticalScroller = YES;
    scroll.drawsBackground = NO;
    scroll.borderType = NSNoBorder;
    NSView *document = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 320, count * 24 + 8)];
    stack.frame = document.bounds;
    stack.autoresizingMask = NSViewWidthSizable;
    [document addSubview:stack];
    scroll.documentView = document;
    [document scrollPoint:NSMakePoint(0, NSMaxY(document.bounds))];
    return scroll;
}

void host_choose_items(const HostAlert *alert, int count, const char *const *labels,
                       void (*done)(const int *picked, int picked_count, void *context), void *context) {
    HostAlertCopy *copy = copy_alert(alert);
    NSMutableArray<NSString *> *label_strings = [NSMutableArray array];
    for (int k = 0; k < count; k++)
        [label_strings addObject:host_string(labels[k])];
    dispatch_async(dispatch_get_main_queue(), ^{
        if (!count) {
            run_alert(copy, nil);
            done(NULL, 0, context);
            return;
        }
        NSMutableArray<NSButton *> *boxes = [NSMutableArray array];
        NSModalResponse response = run_alert(copy, checklist(label_strings, boxes));
        int *picked = calloc((size_t)count, sizeof *picked);
        int picked_count = 0;
        if (response == NSAlertFirstButtonReturn)
            for (int k = 0; k < count; k++)
                if (boxes[k].state == NSControlStateValueOn)
                    picked[picked_count++] = k;
        done(picked, picked_count, context);
        free(picked);
    });
}
