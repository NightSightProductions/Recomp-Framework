// For host/macos's other AppKit files: the NSWindow behind a HostWindow (host/macos/window.m), and back.
#pragma once
#import <AppKit/AppKit.h>
#include "host/window.h"

// nil for NULL
NSWindow *host_ns_window(HostWindow *window);
// NULL for a window host_window_new didn't make
HostWindow *host_window_of(NSWindow *ns_window);
