// The host's mouse cursor, for mouse look: holding the cursor still while the mouse moves, and moving the cursor.
// Each OS's version is host/<os>/mouse.c.
//
// Positions are desktop points with the origin at the top-left of the main display, y down (as HostDisplay's x and
// y). Both calls return 0 when they worked, or else the host's error code.
#pragma once

// follows = 1: the cursor moves with the mouse (the normal state). follows = 0: the cursor stays where it is while the
// mouse still reports its motion, for a game that turns the camera with it.
int host_mouse_follow(int follows);

// Moves the cursor to (x, y) without the move counting as mouse motion.
int host_mouse_warp(double x, double y);
