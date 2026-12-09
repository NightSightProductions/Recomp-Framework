// What the runtime's macOS-only files answer on a platform without them (iOS, which has no OpenGL and no IOKit
// HID). Compiled in their place: see FW_RT_M in win64.mk.
#include "cocoa.h"

// hidmouse.m (rt_game.raw_mouse_hid): the mouse's own counts, read from IOKit. Without it Raw Input gets the
// window system's mouse motion, as it does for a game that doesn't set raw_mouse_hid.
void rt_hid_mouse_app_active(int active) {
    (void)active;
}

void rt_hid_mouse_start(void) {
}

// opengl.m (opengl32.dll on a macOS OpenGL context) has no stand-in: a game's OpenGL imports stay unimplemented.
