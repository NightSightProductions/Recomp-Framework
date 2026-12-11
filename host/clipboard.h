// The host's clipboard, plain text only. Each OS's version is host/<os>/clipboard.m.
#pragma once

// The text on the clipboard as UTF-8 (malloc'd), or NULL when it holds no text.
char *host_clipboard_text(void);

// Puts text on the clipboard in place of what was there. Text that isn't valid UTF-8 is read as Windows-1252 (the
// ANSI text Windows programs pass).
void host_clipboard_set_text(const char *text);

void host_clipboard_clear(void);
