// host/clipboard.h on iOS: plain text on the general pasteboard.
#import <UIKit/UIKit.h>
#include <string.h>
#include "host/clipboard.h"
#include "host/macos/ui_thread.h"

char *host_clipboard_text(void) {
    __block char *result = NULL;
    host_on_main(^{
        NSString *text = UIPasteboard.generalPasteboard.string;
        if (text)
            result = strdup(text.UTF8String ? text.UTF8String : "");
    });
    return result;
}

void host_clipboard_set_text(const char *text) {
    NSString *string = [NSString stringWithUTF8String:text ? text : ""];
    if (!string)
        string = [[NSString alloc] initWithBytes:text length:strlen(text) encoding:NSWindowsCP1252StringEncoding];
    host_on_main(^{
        UIPasteboard.generalPasteboard.string = string ? string : @"";
    });
}

void host_clipboard_clear(void) {
    host_on_main(^{
        UIPasteboard.generalPasteboard.items = @[];
    });
}
