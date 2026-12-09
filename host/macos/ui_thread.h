// For host/macos's AppKit files: running work on the main thread, and C strings as NSStrings.
#pragma once
#import <Foundation/Foundation.h>

// Runs the block on the main thread and waits for it (at once when already there).
static inline void host_on_main(dispatch_block_t block) {
    if ([NSThread isMainThread])
        block();
    else
        dispatch_sync(dispatch_get_main_queue(), block);
}

// A UTF-8 C string as an NSString: "" for NULL or text that isn't valid UTF-8.
static inline NSString *host_string(const char *utf8) {
    NSString *string = utf8 ? [NSString stringWithUTF8String:utf8] : nil;
    return string ? string : @"";
}
