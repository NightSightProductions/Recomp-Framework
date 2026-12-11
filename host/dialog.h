// Message boxes and choosers. They run on the host's UI thread (the main thread on macOS): a call from another
// thread waits for it, and the UI thread must be handling events meanwhile. Each OS's version is host/<os>/dialog.m.
#pragma once

typedef enum {
    HOST_ALERT_WARNING,    // the host's usual alert
    HOST_ALERT_CRITICAL,   // for something that stops the game
} HostAlertStyle;

typedef struct {
    HostAlertStyle style;
    const char *title;            // the message
    const char *text;             // more detail below it; NULL for none
    const char *const *buttons;   // the first is the default one; none (button_count 0): the host's OK button
    int button_count;
    int bring_to_front;           // make the app the active one first
    int above_fullscreen;         // show it above a fullscreen game window
} HostAlert;

// Shows the alert and waits for a button. Returns the button's index (0 for the default one).
int host_alert(const HostAlert *alert);

// Asks for a folder. Returns its path (malloc'd), or NULL when cancelled. `prompt` labels the button that chooses
// (NULL: the host's label).
char *host_choose_folder(const char *message, const char *prompt, int bring_to_front);

// Asks for a file whose name ends in ".<extension>" (a package such as an .app counts as a file). Returns its path
// (malloc'd), or NULL when cancelled.
char *host_choose_file(const char *extension, int bring_to_front);

// The alert with a checkbox for each label (and none when count is 0), shown without waiting. Later, on the UI
// thread, done() gets the indices that were checked when the default button was pressed (none otherwise; picked is
// NULL when count is 0). The alert and the labels are copied.
void host_choose_items(const HostAlert *alert, int count, const char *const *labels,
                       void (*done)(const int *picked, int picked_count, void *context), void *context);
