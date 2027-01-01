// Game controllers for XInput, on Apple's GameController framework (Xbox, PlayStation, Switch Pro and MFi
// controllers, wired or Bluetooth). Up to four controllers take the XInput slots 0-3 in connection order.
// Buttons and axes are mapped to the Xbox layout XInput reports; rumble goes through CoreHaptics.
#import <GameController/GameController.h>
#import <CoreHaptics/CoreHaptics.h>
#include "rt.h"
#include <pthread.h>
#include <stdatomic.h>

enum {   // XINPUT_GAMEPAD buttons
    XB_UP = 0x0001,
    XB_DOWN = 0x0002,
    XB_LEFT = 0x0004,
    XB_RIGHT = 0x0008,
    XB_START = 0x0010,
    XB_BACK = 0x0020,
    XB_LTHUMB = 0x0040,
    XB_RTHUMB = 0x0080,
    XB_LSHOULDER = 0x0100,
    XB_RSHOULDER = 0x0200,
    XB_GUIDE = 0x0400,
    XB_A = 0x1000,
    XB_B = 0x2000,
    XB_X = 0x4000,
    XB_Y = 0x8000,
};

typedef struct {
    GCController *controller;
    CHHapticEngine *engine;
    id<CHHapticAdvancedPatternPlayer> player;
    float rumble;   // the intensity playing now, 0-1
    uint32_t packet_number;   // XINPUT_STATE.dwPacketNumber: changes whenever the state does
    uint8_t last_state[12];   // XINPUT_GAMEPAD as last reported
} Pad;
#define MAX_PADS 4   // XInput's user slots
static Pad pads[MAX_PADS];
static pthread_mutex_t pads_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t start_once = PTHREAD_ONCE_INIT;

// Windows tells programs about new devices with WM_DEVICECHANGE (DBT_DEVNODES_CHANGED), and games rescan
// XInput when they get it: send it to the game's window on every connect and disconnect.
#define WM_DEVICECHANGE 0x0219
#define DBT_DEVNODES_CHANGED 0x0007
#ifdef RT_DXMT_GAMEPAD_RESCAN
void win_gamepad_change(void);
static void device_change(void) {
    win_gamepad_change();
}
#else
extern uint64_t rt_last_surface_hwnd;
void win_from_cocoa(uint64_t h, uint32_t msg, uint64_t wp, uint64_t lp);
static atomic_int change_pending;   // a change seen before the game window existed
static void device_change(void) {
    if (rt_last_surface_hwnd) {
        change_pending = 0;
        win_from_cocoa(rt_last_surface_hwnd, WM_DEVICECHANGE, DBT_DEVNODES_CHANGED, 0);
    } else
        change_pending = 1;
}
#endif

static void controller_connected(GCController *controller) {
    pthread_mutex_lock(&pads_mutex);
    int slot = -1;
    for (int i = 0; i < MAX_PADS; i++)
        if (pads[i].controller == controller)
            slot = i;
    for (int i = 0; slot < 0 && i < MAX_PADS; i++)
        if (!pads[i].controller)
            slot = i;
    if (slot >= 0 && !pads[slot].controller && controller.extendedGamepad) {
        pads[slot] = (Pad){ .controller = controller };
        controller.playerIndex = (GCControllerPlayerIndex)slot;
        rt_log("[gamepad] %s connected as player %d\n", controller.vendorName.UTF8String ?: "controller", slot + 1);
    }
    pthread_mutex_unlock(&pads_mutex);
    device_change();
}
static void controller_disconnected(GCController *controller) {
    pthread_mutex_lock(&pads_mutex);
    for (int i = 0; i < MAX_PADS; i++)
        if (pads[i].controller == controller) {
            [pads[i].engine stopWithCompletionHandler:nil];
            pads[i] = (Pad){ 0 };
            rt_log("[gamepad] player %d disconnected\n", i + 1);
        }
    pthread_mutex_unlock(&pads_mutex);
    device_change();
}
static void start_watching(void) {
    dispatch_block_t setup = ^{
        // keep reading controllers while another app is in front (the game polls; macOS would drop input)
        GCController.shouldMonitorBackgroundEvents = YES;
        NSNotificationCenter *notifications = NSNotificationCenter.defaultCenter;
        [notifications addObserverForName:GCControllerDidConnectNotification
                                   object:nil
                                    queue:nil
                               usingBlock:^(NSNotification *notification) {
                                   controller_connected(notification.object);
                               }];
        [notifications addObserverForName:GCControllerDidDisconnectNotification
                                   object:nil
                                    queue:nil
                               usingBlock:^(NSNotification *notification) {
                                   controller_disconnected(notification.object);
                               }];
        for (GCController *controller in GCController.controllers)
            controller_connected(controller);
    };
    if ([NSThread isMainThread])
        setup();
    else
        dispatch_async(dispatch_get_main_queue(), setup);
}

static int16_t thumbstick_axis(float value) {
    value = value < -1 ? -1 : value > 1 ? 1 : value;
    return (int16_t)(value < 0 ? value * 32768.0f : value * 32767.0f);
}

// XINPUT_STATE: dwPacketNumber +0, wButtons +4, bLeftTrigger +6, bRightTrigger +7, sThumbLX/LY/RX/RY +8..+14
void gamepad_start(void) {   // cocoa.c, at app start (main thread)
    pthread_once(&start_once, start_watching);
}

int gamepad_state(int user, uint8_t out[16], int guide) {
    pthread_once(&start_once, start_watching);
#ifndef RT_DXMT_GAMEPAD_RESCAN
    if (change_pending && rt_last_surface_hwnd)
        device_change();
#endif
    if (user < 0 || user >= MAX_PADS)
        return 0;
    pthread_mutex_lock(&pads_mutex);
    Pad *pad = &pads[user];
    GCExtendedGamepad *gamepad = pad->controller.extendedGamepad;
    if (!gamepad) {
        pthread_mutex_unlock(&pads_mutex);
        return 0;
    }
    uint16_t buttons = 0;
    if (gamepad.dpad.up.pressed)
        buttons |= XB_UP;
    if (gamepad.dpad.down.pressed)
        buttons |= XB_DOWN;
    if (gamepad.dpad.left.pressed)
        buttons |= XB_LEFT;
    if (gamepad.dpad.right.pressed)
        buttons |= XB_RIGHT;
    if (gamepad.buttonMenu.pressed)
        buttons |= XB_START;   // Xbox Menu, PlayStation Options, Switch +
    if (gamepad.buttonOptions.pressed)
        buttons |= XB_BACK;   // Xbox View, PlayStation Share/Create, Switch -
    if (gamepad.leftThumbstickButton.pressed)
        buttons |= XB_LTHUMB;
    if (gamepad.rightThumbstickButton.pressed)
        buttons |= XB_RTHUMB;
    if (gamepad.leftShoulder.pressed)
        buttons |= XB_LSHOULDER;
    if (gamepad.rightShoulder.pressed)
        buttons |= XB_RSHOULDER;
    if (guide && gamepad.buttonHome.pressed)
        buttons |= XB_GUIDE;
    if (gamepad.buttonA.pressed)
        buttons |= XB_A;   // bottom face button (Cross on PlayStation)
    if (gamepad.buttonB.pressed)
        buttons |= XB_B;
    if (gamepad.buttonX.pressed)
        buttons |= XB_X;
    if (gamepad.buttonY.pressed)
        buttons |= XB_Y;
    uint8_t state[12];
    memcpy(state, &buttons, 2);
    state[2] = (uint8_t)(gamepad.leftTrigger.value * 255.0f + 0.5f);
    state[3] = (uint8_t)(gamepad.rightTrigger.value * 255.0f + 0.5f);
    int16_t thumbsticks[4] = { thumbstick_axis(gamepad.leftThumbstick.xAxis.value),
                               thumbstick_axis(gamepad.leftThumbstick.yAxis.value),
                               thumbstick_axis(gamepad.rightThumbstick.xAxis.value),
                               thumbstick_axis(gamepad.rightThumbstick.yAxis.value) };
    memcpy(state + 4, thumbsticks, 8);
    if (memcmp(state, pad->last_state, sizeof state)) {   // the packet number changes with the state
        memcpy(pad->last_state, state, sizeof state);
        pad->packet_number++;
    }
    memcpy(out, &pad->packet_number, 4);
    memcpy(out + 4, state, 12);
    pthread_mutex_unlock(&pads_mutex);
    return 1;
}

int gamepad_connected(int user) {
    pthread_once(&start_once, start_watching);
#ifndef RT_DXMT_GAMEPAD_RESCAN
    if (change_pending && rt_last_surface_hwnd)
        device_change();
#endif
    if (user < 0 || user >= MAX_PADS)
        return 0;
    pthread_mutex_lock(&pads_mutex);
    int connected = pads[user].controller.extendedGamepad != nil;
    pthread_mutex_unlock(&pads_mutex);
    return connected;
}

// XInputSetState: the two motors (0-65535) become one haptic intensity, played as a continuous event whose
// intensity follows the game's requests.
//
// RT_HAPTICS turns the CoreHaptics side off, which some Macs need: with a controller connected, a live haptic
// client can send gamecontrollerd into a busy loop at ~190% CPU on two threads, and the game loses more frames the
// longer it runs (measured: 70 -> under 20 fps while the daemon climbed 100 -> 190%; frame time 5.3 -> 9.9 ms).
// The engine alone measured harmless (~6%); it is the continuous pattern player below that the daemon churns on.
// RT_HAPTICS=off never touches CoreHaptics: pad input works, rumble does not.
static int haptics_off(void) {
    const char *mode = getenv("RT_HAPTICS");
    return mode && !strcmp(mode, "off");
}
static void rumble_locked(Pad *pad, float level) {
    if (!pad->controller.haptics)
        return;
    if (!pad->engine) {
        pad->engine = [pad->controller.haptics createEngineWithLocality:GCHapticsLocalityDefault];
        if (!pad->engine)
            return;
        pad->engine.playsHapticsOnly = YES;
        pad->engine.autoShutdownEnabled = NO;
        NSError *error = nil;
        if (![pad->engine startAndReturnError:&error]) {
            pad->engine = nil;
            return;
        }
        CHHapticEvent *event =
            [[CHHapticEvent alloc] initWithEventType:CHHapticEventTypeHapticContinuous
                                          parameters:@[ [[CHHapticEventParameter alloc]
                                                         initWithParameterID:CHHapticEventParameterIDHapticIntensity
                                                                       value:1.0f] ]
                                        relativeTime:0
                                            duration:3600];
        CHHapticPattern *pattern = [[CHHapticPattern alloc] initWithEvents:@[ event ] parameters:@[] error:&error];
        pad->player = pattern ? [pad->engine createAdvancedPlayerWithPattern:pattern error:&error] : nil;
        if (!pad->player) {
            [pad->engine stopWithCompletionHandler:nil];
            pad->engine = nil;
            return;
        }
    }
    if (level == pad->rumble)
        return;
    NSError *error = nil;
    if (level <= 0) {
        [pad->player pauseAtTime:CHHapticTimeImmediate error:&error];
    } else {
        CHHapticDynamicParameter *intensity =
            [[CHHapticDynamicParameter alloc] initWithParameterID:CHHapticDynamicParameterIDHapticIntensityControl
                                                            value:level
                                                     relativeTime:0];
        [pad->player sendParameters:@[ intensity ] atTime:CHHapticTimeImmediate error:&error];
        if (pad->rumble <= 0) {
            if (pad->player.isMuted)
                pad->player.isMuted = NO;
            if (![pad->player resumeAtTime:CHHapticTimeImmediate error:&error])
                [pad->player startAtTime:CHHapticTimeImmediate error:&error];
        }
    }
    pad->rumble = level;
}
int gamepad_rumble(int user, uint16_t left, uint16_t right) {
    pthread_once(&start_once, start_watching);
    if (user < 0 || user >= MAX_PADS)
        return 0;
    pthread_mutex_lock(&pads_mutex);
    Pad *pad = &pads[user];
    int ok = pad->controller.extendedGamepad != nil;
    if (ok && !haptics_off()) {   // off: the pad is still reported as connected, only the haptics are skipped
        float level = (float)(left > right ? left : right) / 65535.0f;
        @try {
            rumble_locked(pad, level);
        } @catch (NSException *exception) {
        }
    }
    pthread_mutex_unlock(&pads_mutex);
    return ok;
}

// XINPUT_BATTERY_INFORMATION { BatteryType, BatteryLevel }
enum { BATTERY_TYPE_WIRED = 1, BATTERY_TYPE_ALKALINE = 2 };
enum { BATTERY_LEVEL_EMPTY, BATTERY_LEVEL_LOW, BATTERY_LEVEL_MEDIUM, BATTERY_LEVEL_FULL };
static uint8_t battery_level(float charge) {
    if (charge < 0.05f)
        return BATTERY_LEVEL_EMPTY;
    if (charge < 0.35f)
        return BATTERY_LEVEL_LOW;
    if (charge < 0.7f)
        return BATTERY_LEVEL_MEDIUM;
    return BATTERY_LEVEL_FULL;
}
void gamepad_battery(int user, uint8_t *type, uint8_t *level) {
    *type = BATTERY_TYPE_WIRED;
    *level = BATTERY_LEVEL_FULL;
    pthread_mutex_lock(&pads_mutex);
    GCDeviceBattery *battery = (user >= 0 && user < MAX_PADS) ? pads[user].controller.battery : nil;
    if (battery && battery.batteryState != GCDeviceBatteryStateUnknown &&
        battery.batteryState != GCDeviceBatteryStateFull) {
        *type = BATTERY_TYPE_ALKALINE;   // any battery
        *level = battery_level(battery.batteryLevel);
    }
    pthread_mutex_unlock(&pads_mutex);
}
