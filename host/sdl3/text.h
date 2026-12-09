// Text conversions the SDL3 host layer needs. Included by host/sdl3/*.c only.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// 1 when `text` is well-formed UTF-8 (overlong forms are let through: this only tells UTF-8 from Windows text).
static inline int host_is_utf8(const char *text) {
    const uint8_t *byte = (const uint8_t *)text;
    while (*byte) {
        int following;
        if (*byte < 0x80)
            following = 0;
        else if ((*byte & 0xE0) == 0xC0)
            following = 1;
        else if ((*byte & 0xF0) == 0xE0)
            following = 2;
        else if ((*byte & 0xF8) == 0xF0)
            following = 3;
        else
            return 0;
        byte++;
        for (int k = 0; k < following; k++) {
            if ((*byte & 0xC0) != 0x80)
                return 0;
            byte++;
        }
    }
    return 1;
}

// Windows-1252 text (the "ANSI" text Windows programs pass) as UTF-8, malloc'd. Bytes 0x80-0x9F are the characters
// Windows-1252 adds to Latin-1 (the euro sign, curly quotes...); the five it leaves undefined become U+FFFD.
static inline char *host_windows_1252_to_utf8(const char *text) {
    static const uint16_t EXTRA[32] = {
        0x20AC, 0xFFFD, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160,
        0x2039, 0x0152, 0xFFFD, 0x017D, 0xFFFD, 0xFFFD, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
        0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0xFFFD, 0x017E, 0x0178,
    };
    char *utf8 = malloc(strlen(text) * 3 + 1);   // a character takes at most 3 bytes
    if (!utf8)
        return NULL;
    char *out = utf8;
    for (const uint8_t *byte = (const uint8_t *)text; *byte; byte++) {
        uint32_t character = *byte;
        if (character >= 0x80 && character < 0xA0)
            character = EXTRA[character - 0x80];
        if (character < 0x80) {
            *out++ = (char)character;
        } else if (character < 0x800) {
            *out++ = (char)(0xC0 | (character >> 6));
            *out++ = (char)(0x80 | (character & 0x3F));
        } else {
            *out++ = (char)(0xE0 | (character >> 12));
            *out++ = (char)(0x80 | ((character >> 6) & 0x3F));
            *out++ = (char)(0x80 | (character & 0x3F));
        }
    }
    *out = 0;
    return utf8;
}
