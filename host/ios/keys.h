// The keys host/window.h reports, from UIKit's. Included by host/ios/window.m only.
//
// HostKey.keycode names a key by its place on the keyboard with the Mac's virtual key code (kVK_* in Carbon's
// Events.h), which is what the runtimes' key tables are indexed by. UIKit names a hardware keyboard's key by its
// USB HID usage, which is also the place, so the two map one to one. (The same pairs as host/sdl3/keys.h: an SDL
// scancode is the HID usage too.)
#pragma once
#import <UIKit/UIKit.h>
#include <stdint.h>

#define HOST_NO_KEY 0xFFFF

typedef struct {
    UIKeyboardHIDUsage usage;
    uint16_t mac_key;
} HostKeyPair;

static const HostKeyPair HOST_KEY_PAIRS[] = {
    { UIKeyboardHIDUsageKeyboardA, 0x00 },
    { UIKeyboardHIDUsageKeyboardS, 0x01 },
    { UIKeyboardHIDUsageKeyboardD, 0x02 },
    { UIKeyboardHIDUsageKeyboardF, 0x03 },
    { UIKeyboardHIDUsageKeyboardH, 0x04 },
    { UIKeyboardHIDUsageKeyboardG, 0x05 },
    { UIKeyboardHIDUsageKeyboardZ, 0x06 },
    { UIKeyboardHIDUsageKeyboardX, 0x07 },
    { UIKeyboardHIDUsageKeyboardC, 0x08 },
    { UIKeyboardHIDUsageKeyboardV, 0x09 },
    { UIKeyboardHIDUsageKeyboardB, 0x0B },
    { UIKeyboardHIDUsageKeyboardQ, 0x0C },
    { UIKeyboardHIDUsageKeyboardW, 0x0D },
    { UIKeyboardHIDUsageKeyboardE, 0x0E },
    { UIKeyboardHIDUsageKeyboardR, 0x0F },
    { UIKeyboardHIDUsageKeyboardY, 0x10 },
    { UIKeyboardHIDUsageKeyboardT, 0x11 },
    { UIKeyboardHIDUsageKeyboardO, 0x1F },
    { UIKeyboardHIDUsageKeyboardU, 0x20 },
    { UIKeyboardHIDUsageKeyboardI, 0x22 },
    { UIKeyboardHIDUsageKeyboardP, 0x23 },
    { UIKeyboardHIDUsageKeyboardL, 0x25 },
    { UIKeyboardHIDUsageKeyboardJ, 0x26 },
    { UIKeyboardHIDUsageKeyboardK, 0x28 },
    { UIKeyboardHIDUsageKeyboardN, 0x2D },
    { UIKeyboardHIDUsageKeyboardM, 0x2E },
    { UIKeyboardHIDUsageKeyboard1, 0x12 },
    { UIKeyboardHIDUsageKeyboard2, 0x13 },
    { UIKeyboardHIDUsageKeyboard3, 0x14 },
    { UIKeyboardHIDUsageKeyboard4, 0x15 },
    { UIKeyboardHIDUsageKeyboard6, 0x16 },
    { UIKeyboardHIDUsageKeyboard5, 0x17 },
    { UIKeyboardHIDUsageKeyboard9, 0x19 },
    { UIKeyboardHIDUsageKeyboard7, 0x1A },
    { UIKeyboardHIDUsageKeyboard8, 0x1C },
    { UIKeyboardHIDUsageKeyboard0, 0x1D },
    { UIKeyboardHIDUsageKeyboardNonUSBackslash, 0x0A },
    { UIKeyboardHIDUsageKeyboardEqualSign, 0x18 },
    { UIKeyboardHIDUsageKeyboardHyphen, 0x1B },
    { UIKeyboardHIDUsageKeyboardCloseBracket, 0x1E },
    { UIKeyboardHIDUsageKeyboardOpenBracket, 0x21 },
    { UIKeyboardHIDUsageKeyboardQuote, 0x27 },
    { UIKeyboardHIDUsageKeyboardSemicolon, 0x29 },
    { UIKeyboardHIDUsageKeyboardBackslash, 0x2A },
    { UIKeyboardHIDUsageKeyboardComma, 0x2B },
    { UIKeyboardHIDUsageKeyboardSlash, 0x2C },
    { UIKeyboardHIDUsageKeyboardPeriod, 0x2F },
    { UIKeyboardHIDUsageKeyboardGraveAccentAndTilde, 0x32 },
    { UIKeyboardHIDUsageKeyboardReturnOrEnter, 0x24 },
    { UIKeyboardHIDUsageKeyboardTab, 0x30 },
    { UIKeyboardHIDUsageKeyboardSpacebar, 0x31 },
    { UIKeyboardHIDUsageKeyboardDeleteOrBackspace, 0x33 },
    { UIKeyboardHIDUsageKeyboardEscape, 0x35 },
    { UIKeyboardHIDUsageKeyboardInsert, 0x72 },
    { UIKeyboardHIDUsageKeyboardHome, 0x73 },
    { UIKeyboardHIDUsageKeyboardPageUp, 0x74 },
    { UIKeyboardHIDUsageKeyboardDeleteForward, 0x75 },
    { UIKeyboardHIDUsageKeyboardEnd, 0x77 },
    { UIKeyboardHIDUsageKeyboardPageDown, 0x79 },
    { UIKeyboardHIDUsageKeyboardLeftArrow, 0x7B },
    { UIKeyboardHIDUsageKeyboardRightArrow, 0x7C },
    { UIKeyboardHIDUsageKeyboardDownArrow, 0x7D },
    { UIKeyboardHIDUsageKeyboardUpArrow, 0x7E },
    { UIKeyboardHIDUsageKeyboardRightGUI, 0x36 },
    { UIKeyboardHIDUsageKeyboardLeftGUI, 0x37 },
    { UIKeyboardHIDUsageKeyboardLeftShift, 0x38 },
    { UIKeyboardHIDUsageKeyboardCapsLock, 0x39 },
    { UIKeyboardHIDUsageKeyboardLeftAlt, 0x3A },
    { UIKeyboardHIDUsageKeyboardLeftControl, 0x3B },
    { UIKeyboardHIDUsageKeyboardRightShift, 0x3C },
    { UIKeyboardHIDUsageKeyboardRightAlt, 0x3D },
    { UIKeyboardHIDUsageKeyboardRightControl, 0x3E },
    { UIKeyboardHIDUsageKeypadPeriod, 0x41 },
    { UIKeyboardHIDUsageKeypadAsterisk, 0x43 },
    { UIKeyboardHIDUsageKeypadPlus, 0x45 },
    { UIKeyboardHIDUsageKeypadNumLock, 0x47 },
    { UIKeyboardHIDUsageKeypadSlash, 0x4B },
    { UIKeyboardHIDUsageKeypadEnter, 0x4C },
    { UIKeyboardHIDUsageKeypadHyphen, 0x4E },
    { UIKeyboardHIDUsageKeypadEqualSign, 0x51 },
    { UIKeyboardHIDUsageKeypad0, 0x52 },
    { UIKeyboardHIDUsageKeypad1, 0x53 },
    { UIKeyboardHIDUsageKeypad2, 0x54 },
    { UIKeyboardHIDUsageKeypad3, 0x55 },
    { UIKeyboardHIDUsageKeypad4, 0x56 },
    { UIKeyboardHIDUsageKeypad5, 0x57 },
    { UIKeyboardHIDUsageKeypad6, 0x58 },
    { UIKeyboardHIDUsageKeypad7, 0x59 },
    { UIKeyboardHIDUsageKeypad8, 0x5B },
    { UIKeyboardHIDUsageKeypad9, 0x5C },
    { UIKeyboardHIDUsageKeyboardF1, 0x7A },
    { UIKeyboardHIDUsageKeyboardF2, 0x78 },
    { UIKeyboardHIDUsageKeyboardF3, 0x63 },
    { UIKeyboardHIDUsageKeyboardF4, 0x76 },
    { UIKeyboardHIDUsageKeyboardF5, 0x60 },
    { UIKeyboardHIDUsageKeyboardF6, 0x61 },
    { UIKeyboardHIDUsageKeyboardF7, 0x62 },
    { UIKeyboardHIDUsageKeyboardF8, 0x64 },
    { UIKeyboardHIDUsageKeyboardF9, 0x65 },
    { UIKeyboardHIDUsageKeyboardF10, 0x6D },
    { UIKeyboardHIDUsageKeyboardF11, 0x67 },
    { UIKeyboardHIDUsageKeyboardF12, 0x6F },
    { UIKeyboardHIDUsageKeyboardF13, 0x69 },
    { UIKeyboardHIDUsageKeyboardF14, 0x6B },
    { UIKeyboardHIDUsageKeyboardF15, 0x71 },
    { UIKeyboardHIDUsageKeyboardF16, 0x6A },
    { UIKeyboardHIDUsageKeyboardF17, 0x40 },
    { UIKeyboardHIDUsageKeyboardF18, 0x4F },
    { UIKeyboardHIDUsageKeyboardF19, 0x50 },
    { UIKeyboardHIDUsageKeyboardF20, 0x5A },
    { UIKeyboardHIDUsageKeyboardVolumeUp, 0x48 },
    { UIKeyboardHIDUsageKeyboardVolumeDown, 0x49 },
    { UIKeyboardHIDUsageKeyboardMute, 0x4A },
};
#define HOST_KEY_PAIR_COUNT ((int)(sizeof HOST_KEY_PAIRS / sizeof HOST_KEY_PAIRS[0]))

// The Mac virtual key code of the key with this HID usage, or HOST_NO_KEY for a key the Mac has no code for.
static inline uint16_t host_mac_key_of(UIKeyboardHIDUsage usage) {
    for (int k = 0; k < HOST_KEY_PAIR_COUNT; k++) {
        if (HOST_KEY_PAIRS[k].usage == usage)
            return HOST_KEY_PAIRS[k].mac_key;
    }
    return HOST_NO_KEY;
}
