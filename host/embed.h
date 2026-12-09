// Embedding: the game's window shown inside another app (the SDK's studio), opt-in through RT_EMBED.
//
// When RT_EMBED names a Unix socket, the first window a game makes isn't shown on the desktop. The host connects to
// the socket, and the app listening there shows the window's content in a view of its own and sends it the
// keyboard and mouse. Without RT_EMBED (or when the connection fails) nothing changes.
//
// On macOS the content travels as a Core Animation layer: the game's Metal layer goes into a CAContext, whose id the
// game sends, and the studio shows it with a CALayerHost. The frames never leave the GPU, and the game presents them
// as it always does.
//
// The messages, both ways, are EmbedMessage structs of a fixed size, in the order they happen.
#pragma once
#include <stdint.h>

enum {
    // game to studio
    EMBED_HELLO = 1,   // values: process id, the layer's context id
    EMBED_SIZE = 2,   // numbers: the content's size in points, then the drawable's in pixels
    EMBED_FULLSCREEN = 3,   // values[0]: the game went fullscreen (1) or back to a window (0)
    EMBED_CAPTURE = 4,   // values[0]: the game wants the mouse captured (1: hidden, moves only as deltas)
    EMBED_CURSOR = 5,   // values[0]: the game shows (1) or hides (0) the cursor over its content
    EMBED_TITLE = 6,   // text: the window's title (UTF-16, cut at 32 units)

    // studio to game
    EMBED_KEY = 16,   // values: key code, down, repeat, modifier key; flags: EMBED_SHIFT...; text, unmodified
    EMBED_BUTTON = 17,   // values: button (0 left, 1 right, 2 middle...), down; numbers: x, y (0..1 of the content)
    EMBED_MOVE = 18,   // values[0]: the button dragged, -1 for none; numbers: x, y (0..1), dx, dy (points)
    EMBED_SCROLL = 19,   // values[0]: precise (a trackpad); numbers: x, y (0..1), 0, dy
    EMBED_FOCUS = 20,   // values[0]: the game's view has the keyboard (1) or lost it (0)
    EMBED_CLOSE = 21,   // the studio's stop button: the window's close button
};

enum {
    EMBED_SHIFT = 1,
    EMBED_CONTROL = 2,
    EMBED_OPTION = 4,
};

#define EMBED_TEXT_UNITS 32

typedef struct {
    uint32_t type;
    uint32_t flags;
    int32_t values[4];
    double numbers[4];
    uint32_t buttons;   // the mouse buttons held: bit k for button k
    uint16_t text_length;
    uint16_t unmodified_length;
    uint16_t text[EMBED_TEXT_UNITS];
    uint16_t unmodified[EMBED_TEXT_UNITS];
} EmbedMessage;

// ---------------- the game's side ----------------

// Connects to RT_EMBED's socket the first time it is asked; 1 while connected. 0 without RT_EMBED, or when the
// connection failed or ended.
int host_embed_connect(void);
int host_embed_active(void);
// Sends one message to the studio (any thread). Does nothing when not connected.
void host_embed_send(const EmbedMessage *message);
// The studio's messages are handed to this, on the UI thread (set by the window code).
void host_embed_set_receiver(void (*receive)(const EmbedMessage *message));
