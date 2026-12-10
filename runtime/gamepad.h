// Shared Windows-facing identity for GameController-backed pads. These are virtual Xbox-compatible
// devices, not the physical controller's USB identity: XInput exposes the same layout for every brand.
#pragma once
#include <stdint.h>
#include <stddef.h>

#define GAMEPAD_SLOTS 4
typedef struct {
    int slot;
    uint8_t instance[16], product[16];
    char name[128], device_id[128];
} GamepadInfo;

// Pure identity builder, also used by the controller compatibility tests.
void gamepad_identity(int slot, const char *name, GamepadInfo *out);
// One locked snapshot of connected devices; returned entries are ordered by XInput slot.
int gamepad_snapshot(GamepadInfo out[GAMEPAD_SLOTS]);
int gamepad_connected(int user);
int gamepad_state(int user, uint8_t out[16], int guide);
int gamepad_di_state(int slot, int32_t axes[6], int32_t *pov, uint32_t *buttons);
int gamepad_rumble(int user, uint16_t left, uint16_t right);
void gamepad_battery(int user, uint8_t *type, uint8_t *level);
