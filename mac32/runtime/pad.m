// game controllers, through Apple's GameController framework.
//
// The host side of controller support. It knows nothing about any particular game: it keeps up to four connected
// controllers in numbered slots and hands out their state in the layout Windows games expect (XInput: 16 button
// bits, two 0-255 triggers, four -32768..32767 stick axes). A game project connects this to its engine, usually by
// replacing the game's own "read controller" function (see H_XInputGetState in BioShock Infinite's game32.c).
//
// GameController covers Xbox, PlayStation, Switch Pro and MFi controllers, wired or Bluetooth, with one code path.
// macOS delivers their input on the main thread while the app is in front; each change is copied into a small
// snapshot under a lock, and the game's thread reads the snapshot. Nothing here blocks or polls hardware.
//
// Not done yet: rumble (host_pad_rumble accepts the request and ignores it).
// For unattended test runs, host_pad_script() presses buttons in slot 0 (RT32_INPUT "frame:pad:0x1000").
#import <Foundation/Foundation.h>
#import <GameController/GameController.h>
#include <os/lock.h>
#include <stdio.h>
#include <stdlib.h>
#include "game32.h"

#define PAD_SLOTS 4
// XInput button bits
enum {
    PAD_UP = 0x0001,
    PAD_DOWN = 0x0002,
    PAD_LEFT = 0x0004,
    PAD_RIGHT = 0x0008,
    PAD_START = 0x0010,
    PAD_BACK = 0x0020,
    PAD_LSTICK = 0x0040,
    PAD_RSTICK = 0x0080,
    PAD_LB = 0x0100,
    PAD_RB = 0x0200,
    PAD_A = 0x1000,
    PAD_B = 0x2000,
    PAD_X = 0x4000,
    PAD_Y = 0x8000
};

static os_unfair_lock pad_lock = OS_UNFAIR_LOCK_INIT;
static Rt32Pad pad_state[PAD_SLOTS];   // latest state per slot (guarded by pad_lock)
static int pad_present[PAD_SLOTS];   // slot has a controller (guarded by pad_lock)
static GCController *pad_controller[PAD_SLOTS];   // main thread only
static int pad_started;

static int16_t stick_axis(float v) {
    if (v > 1)
        v = 1;
    if (v < -1)
        v = -1;
    return (int16_t)(v * 32767.0f);
}
static uint8_t trigger_value(float v) {
    if (v > 1)
        v = 1;
    if (v < 0)
        v = 0;
    return (uint8_t)(v * 255.0f + 0.5f);
}
// Main thread: copy the controller's current values into its slot's snapshot.
static void pad_capture(int slot, GCExtendedGamepad *gamepad) {
    Rt32Pad state = { 0 };
    uint16_t buttons = 0;
    if (gamepad.dpad.up.isPressed)
        buttons |= PAD_UP;
    if (gamepad.dpad.down.isPressed)
        buttons |= PAD_DOWN;
    if (gamepad.dpad.left.isPressed)
        buttons |= PAD_LEFT;
    if (gamepad.dpad.right.isPressed)
        buttons |= PAD_RIGHT;
    if (gamepad.buttonMenu.isPressed)
        buttons |= PAD_START;
    if (gamepad.buttonOptions && gamepad.buttonOptions.isPressed)
        buttons |= PAD_BACK;
    if (gamepad.leftThumbstickButton && gamepad.leftThumbstickButton.isPressed)
        buttons |= PAD_LSTICK;
    if (gamepad.rightThumbstickButton && gamepad.rightThumbstickButton.isPressed)
        buttons |= PAD_RSTICK;
    if (gamepad.leftShoulder.isPressed)
        buttons |= PAD_LB;
    if (gamepad.rightShoulder.isPressed)
        buttons |= PAD_RB;
    if (gamepad.buttonA.isPressed)
        buttons |= PAD_A;
    if (gamepad.buttonB.isPressed)
        buttons |= PAD_B;
    if (gamepad.buttonX.isPressed)
        buttons |= PAD_X;
    if (gamepad.buttonY.isPressed)
        buttons |= PAD_Y;
    state.buttons = buttons;
    state.lt = trigger_value(gamepad.leftTrigger.value);
    state.rt = trigger_value(gamepad.rightTrigger.value);
    state.lx = stick_axis(gamepad.leftThumbstick.xAxis.value);
    state.ly = stick_axis(gamepad.leftThumbstick.yAxis.value);
    state.rx = stick_axis(gamepad.rightThumbstick.xAxis.value);
    state.ry = stick_axis(gamepad.rightThumbstick.yAxis.value);
    os_unfair_lock_lock(&pad_lock);
    state.packet = pad_state[slot].packet + 1;   // XInput's "something changed" counter
    pad_state[slot] = state;
    os_unfair_lock_unlock(&pad_lock);
    // RT32_PAD_LOG=1: log every change of a controller's state
    if (getenv("RT32_PAD_LOG"))
        fprintf(stderr, "[pad] slot %d: buttons %04x  LT %3u RT %3u  L %6d,%6d  R %6d,%6d\n", slot, state.buttons,
                state.lt, state.rt, state.lx, state.ly, state.rx, state.ry);
}
// Main thread: a controller appeared. Give it the first free slot and follow its changes.
static void pad_attach(GCController *controller) {
    GCExtendedGamepad *gamepad = controller.extendedGamepad;
    if (!gamepad) {
        fprintf(stderr, "[pad] ignored \"%s\": not a full gamepad (no extended profile)\n",
                controller.vendorName.UTF8String ?: "?");
        return;
    }
    int slot = -1;
    for (int i = 0; i < PAD_SLOTS; i++) {
        if (pad_controller[i] == controller)
            return;   // already attached
        if (slot < 0 && !pad_controller[i])
            slot = i;
    }
    if (slot < 0) {
        fprintf(stderr, "[pad] no free slot for \"%s\"\n", controller.vendorName.UTF8String ?: "?");
        return;
    }
    pad_controller[slot] = controller;
    controller.playerIndex = (GCControllerPlayerIndex)slot;   // lights the matching player LED where the pad has one
    os_unfair_lock_lock(&pad_lock);
    pad_present[slot] = 1;
    os_unfair_lock_unlock(&pad_lock);
    gamepad.valueChangedHandler = ^(GCExtendedGamepad *changed, GCControllerElement *element) {
        pad_capture(slot, changed);
    };
    pad_capture(slot, gamepad);
    fprintf(stderr, "[pad] controller connected in slot %d: %s (%s)\n", slot, controller.vendorName.UTF8String ?: "?",
            controller.productCategory.UTF8String ?: "?");
}
static void pad_detach(GCController *controller) {
    for (int i = 0; i < PAD_SLOTS; i++)
        if (pad_controller[i] == controller) {
            pad_controller[i] = nil;
            os_unfair_lock_lock(&pad_lock);
            pad_present[i] = 0;
            uint32_t packet = pad_state[i].packet + 1;
            pad_state[i] = (Rt32Pad){ .packet = packet };
            os_unfair_lock_unlock(&pad_lock);
            fprintf(stderr, "[pad] controller in slot %d disconnected\n", i);
        }
}
// Any thread: start watching for controllers (once). The work itself happens on the main thread.
static void pad_start(void) {
    if (__atomic_exchange_n(&pad_started, 1, __ATOMIC_SEQ_CST))
        return;
    // RT32_NO_PAD=1: no controller support
    if (getenv("RT32_NO_PAD")) {
        fprintf(stderr, "[pad] controller support switched off (RT32_NO_PAD)\n");
        return;
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        NSNotificationCenter *notifications = [NSNotificationCenter defaultCenter];
        [notifications addObserverForName:GCControllerDidConnectNotification
                                   object:nil
                                    queue:[NSOperationQueue mainQueue]
                               usingBlock:^(NSNotification *n) {
                                   pad_attach(n.object);
                               }];
        [notifications addObserverForName:GCControllerDidDisconnectNotification
                                   object:nil
                                    queue:[NSOperationQueue mainQueue]
                               usingBlock:^(NSNotification *n) {
                                   pad_detach(n.object);
                               }];
        NSArray<GCController *> *connected = [GCController controllers];
        fprintf(stderr, "[pad] watching for controllers (%d connected now)\n", (int)connected.count);
        for (GCController *controller in connected)
            pad_attach(controller);
    });
}

// Scripted button presses for unattended test runs (RT32_INPUT "frame:pad:0x1000" = press A): the buttons are held
// in slot 0 for the next `reads` polls by the game, on top of whatever a real controller there is doing. Slot 0
// reports "connected" while a scripted press is in progress even with no controller attached.
static uint16_t pad_script_buttons;
static int pad_script_reads;
static uint32_t pad_script_packet;
void host_pad_script(uint16_t buttons, int reads) {
    os_unfair_lock_lock(&pad_lock);
    pad_script_buttons = buttons;
    pad_script_reads = reads;
    pad_script_packet++;
    os_unfair_lock_unlock(&pad_lock);
}

int host_pad_read(int index, Rt32Pad *out) {
    pad_start();
    if (index < 0 || index >= PAD_SLOTS)
        return 0;
    os_unfair_lock_lock(&pad_lock);
    int here = pad_present[index];
    Rt32Pad state = here ? pad_state[index] : (Rt32Pad){ 0 };
    if (index == 0 && (pad_script_reads > 0 || pad_script_buttons)) {
        if (pad_script_reads > 0) {
            state.buttons |= pad_script_buttons;
            here = 1;
            if (out && --pad_script_reads == 0) {   // released: one more state change
                pad_script_buttons = 0;
                pad_script_packet++;
            }
        }
    }
    state.packet += pad_script_packet;
    if (here && out)
        *out = state;
    os_unfair_lock_unlock(&pad_lock);
    return here;
}
// The motors aren't driven (GCController.haptics isn't used): this only reports whether a controller is in the slot.
int host_pad_rumble(int index, float low, float high) {
    pad_start();
    (void)low;
    (void)high;
    return host_pad_read(index, NULL);
}
