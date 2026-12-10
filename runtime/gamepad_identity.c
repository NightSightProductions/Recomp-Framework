#include "gamepad.h"
#include <stdio.h>
#include <string.h>

void gamepad_identity(int slot, const char *name, GamepadInfo *out) {
    static const uint8_t instance[16] = {0x70,0x2B,0x1D,0x6F,0xA0,0xD5,0xCF,0x11,0xBF,0xC7,0x44,0x45,0x53,0x54,0,0};
    // MAKELONG(VID, PID), followed by DirectInput's PIDVID signature.
    static const uint8_t product[16] = {0x5E,0x04,0x8E,0x02,0,0,0,0,0,0,0x50,0x49,0x44,0x56,0x49,0x44};
    memset(out, 0, sizeof *out);
    out->slot = slot;
    memcpy(out->instance, instance, 16); out->instance[15] = (uint8_t)slot;
    memcpy(out->product, product, 16);
    snprintf(out->name, sizeof out->name, "%s", name ? name : "Xbox-compatible gamepad");
    snprintf(out->device_id, sizeof out->device_id, "HID\\VID_045E&PID_028E&IG_%02X\\RECOMP_%u", slot, (unsigned)slot);
}
