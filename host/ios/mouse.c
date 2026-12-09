// host/mouse.h on iOS: a touch screen has no cursor to hold still or to move, so there is nothing to do, and both
// calls report that they worked. (Not yet: locking the pointer of a mouse or trackpad connected to an iPad.)
#include "host/mouse.h"

int host_mouse_follow(int follows) {
    (void)follows;
    return 0;
}

int host_mouse_warp(double x, double y) {
    (void)x;
    (void)y;
    return 0;
}
