// host/clipboard.h on SDL3: SDL's clipboard text. SDL's clipboard belongs to its video subsystem.
#include <SDL3/SDL.h>
#include <stdlib.h>
#include <string.h>
#include "host/clipboard.h"
#include "host/sdl3/start.h"
#include "host/sdl3/text.h"

char *host_clipboard_text(void) {
    if (!host_sdl_start(SDL_INIT_VIDEO) || !SDL_HasClipboardText())
        return NULL;
    char *sdl_text = SDL_GetClipboardText();
    if (!sdl_text)
        return NULL;
    char *text = strdup(sdl_text);   // the caller frees it with free(), SDL's copy needs SDL_free()
    SDL_free(sdl_text);
    return text;
}

void host_clipboard_set_text(const char *text) {
    if (!host_sdl_start(SDL_INIT_VIDEO))
        return;
    if (!text)
        text = "";
    if (host_is_utf8(text)) {
        SDL_SetClipboardText(text);
        return;
    }
    char *utf8 = host_windows_1252_to_utf8(text);
    if (utf8) {
        SDL_SetClipboardText(utf8);
        free(utf8);
    }
}

void host_clipboard_clear(void) {
    if (host_sdl_start(SDL_INIT_VIDEO))
        SDL_ClearClipboardData();
}
