// host/mouse.h on macOS: CoreGraphics' cursor calls. A game shown in the studio (RT_EMBED, host/embed.h) leaves the
// cursor to the studio, which captures it for the game when asked.
#include <CoreGraphics/CoreGraphics.h>
#include "host/embed.h"
#include "host/mouse.h"

int host_mouse_follow(int follows) {
    if (host_embed_active()) {
        EmbedMessage message = { .type = EMBED_CAPTURE };
        message.values[0] = !follows;
        host_embed_send(&message);
        return 0;
    }
    return CGAssociateMouseAndMouseCursorPosition(follows ? true : false);
}

int host_mouse_warp(double x, double y) {
    if (host_embed_active())   // the cursor is the studio's: a captured mouse stays where the studio holds it
        return 0;
    return CGWarpMouseCursorPosition(CGPointMake(x, y));
}
