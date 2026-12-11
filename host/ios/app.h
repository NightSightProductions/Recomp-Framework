// What host/ios's files share: the app's one window, and the screen it is on. Plain C, so display.c can include it.
#pragma once

// The screen, read once when the app launches (any thread): its size in points with the long side across (the app
// is landscape only), its pixels per point, and its highest refresh rate.
void host_ios_screen(double *point_width, double *point_height, double *pixels_per_point, double *refresh_hz);

// Defined by dialog.m, called by app.m when the app launches: gives the app back its access to the folders and
// files the user picked in earlier runs.
void host_ios_restore_picked(void);

#ifdef __OBJC__
#import <UIKit/UIKit.h>

// Main thread: the view controller every game window's view and every dialog goes into.
UIViewController *host_ios_root_controller(void);

// Defined by window.m, called by app.m when the root view's size changes (rotation, an iPad's split view): fits
// every game window into it again.
void host_ios_layout_windows(void);

// Defined by touch_controls.m. Called by app.m once the app's window is up: the on-screen controls, if the app has
// them on. Called by window.m after it brings a game window to the front: the controls stay in front of it.
void host_ios_touch_controls_start(void);
void host_ios_touch_controls_to_front(void);
#endif
