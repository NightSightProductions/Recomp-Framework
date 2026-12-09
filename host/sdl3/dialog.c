// host/dialog.h on SDL3: SDL's message box and file dialogs.
//
// What SDL has no call for, and so differs from the macOS version:
// - bring_to_front and above_fullscreen: SDL shows a message box the way the OS does.
// - host_choose_items: a message box has no checkboxes. An alert without items is shown; one with items isn't, and
//   reports that nothing was picked.
#include <SDL3/SDL.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host/dialog.h"
#include "host/sdl3/start.h"

#define MOST_BUTTONS 8

// ---------------- alerts ----------------

typedef struct {
    const HostAlert *alert;
    int button;   // the answer
} AlertRequest;

static void alert_on_main(void *context) {
    AlertRequest *request = context;
    const HostAlert *alert = request->alert;
    request->button = 0;
    if (!host_sdl_start(SDL_INIT_VIDEO))
        return;
    SDL_MessageBoxButtonData buttons[MOST_BUTTONS];
    int button_count = alert->button_count < MOST_BUTTONS ? alert->button_count : MOST_BUTTONS;
    for (int k = 0; k < button_count; k++) {
        buttons[k].buttonID = k;
        buttons[k].text = alert->buttons[k];
        buttons[k].flags = 0;
    }
    if (button_count == 0) {
        buttons[0].buttonID = 0;
        buttons[0].text = "OK";
        buttons[0].flags = 0;
        button_count = 1;
    }
    // Return presses the default button, Escape the last one when there is a choice
    buttons[0].flags |= SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT;
    if (button_count > 1)
        buttons[button_count - 1].flags |= SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT;
    SDL_MessageBoxData box = {
        .flags = alert->style == HOST_ALERT_CRITICAL ? SDL_MESSAGEBOX_ERROR : SDL_MESSAGEBOX_WARNING,
        .title = alert->title ? alert->title : "",
        .message = alert->text ? alert->text : "",
        .numbuttons = button_count,
        .buttons = buttons,
    };
    int pressed = 0;
    if (!SDL_ShowMessageBox(&box, &pressed)) {
        fprintf(stderr, "[host] SDL can't show a message box: %s\n", SDL_GetError());
        return;
    }
    if (pressed >= 0)   // -1: the box was closed without a button
        request->button = pressed;
}

int host_alert(const HostAlert *alert) {
    AlertRequest request = { .alert = alert };
    SDL_RunOnMainThread(alert_on_main, &request, true);
    return request.button;
}

// ---------------- choosers ----------------

typedef struct {
    SDL_FileDialogType type;
    const char *title;   // NULL: SDL's
    const char *accept;   // the label of the button that chooses; NULL: SDL's
    const char *extension;   // files only
    SDL_DialogFileFilter filter;
    char *path;   // the answer, malloc'd; NULL when cancelled
    _Atomic int answered;
} Chooser;

// SDL calls this from the main thread or from one of its own, when the dialog is closed.
static void SDLCALL chooser_answered(void *userdata, const char *const *files, int filter_index) {
    (void)filter_index;
    Chooser *chooser = userdata;
    if (!files)
        fprintf(stderr, "[host] SDL can't show a file dialog: %s\n", SDL_GetError());
    else if (files[0])
        chooser->path = strdup(files[0]);
    atomic_store(&chooser->answered, 1);
}

static void chooser_on_main(void *context) {
    Chooser *chooser = context;
    if (!host_sdl_start(SDL_INIT_VIDEO)) {
        atomic_store(&chooser->answered, 1);
        return;
    }
    SDL_PropertiesID properties = SDL_CreateProperties();
    if (chooser->title)
        SDL_SetStringProperty(properties, SDL_PROP_FILE_DIALOG_TITLE_STRING, chooser->title);
    if (chooser->accept)
        SDL_SetStringProperty(properties, SDL_PROP_FILE_DIALOG_ACCEPT_STRING, chooser->accept);
    if (chooser->extension) {
        chooser->filter.name = chooser->extension;
        chooser->filter.pattern = chooser->extension;
        SDL_SetPointerProperty(properties, SDL_PROP_FILE_DIALOG_FILTERS_POINTER, &chooser->filter);
        SDL_SetNumberProperty(properties, SDL_PROP_FILE_DIALOG_NFILTERS_NUMBER, 1);
    }
    SDL_ShowFileDialogWithProperties(chooser->type, chooser_answered, chooser, properties);
    SDL_DestroyProperties(properties);
}

// Shows the dialog and waits for its answer. SDL's dialogs don't wait themselves: the UI thread keeps handling
// events until the answer is there, which is this thread's job when it is the UI thread.
static char *choose(Chooser *chooser) {
    SDL_RunOnMainThread(chooser_on_main, chooser, true);
    while (!atomic_load(&chooser->answered)) {
        if (SDL_IsMainThread())
            SDL_PumpEvents();
        SDL_Delay(10);
    }
    return chooser->path;
}

char *host_choose_folder(const char *message, const char *prompt, int bring_to_front) {
    (void)bring_to_front;
    Chooser chooser = { .type = SDL_FILEDIALOG_OPENFOLDER, .title = message, .accept = prompt };
    return choose(&chooser);
}

char *host_choose_file(const char *extension, int bring_to_front) {
    (void)bring_to_front;
    Chooser chooser = { .type = SDL_FILEDIALOG_OPENFILE, .extension = extension };
    return choose(&chooser);
}

// ---------------- an alert with items ----------------

typedef struct {
    HostAlert alert;   // title and text are copies; no buttons of its own
    int show;
    void (*done)(const int *picked, int picked_count, void *context);
    void *context;
} ItemsRequest;

static void items_on_main(void *context) {
    ItemsRequest *request = context;
    if (request->show) {
        AlertRequest alert_request = { .alert = &request->alert };
        alert_on_main(&alert_request);
    }
    request->done(NULL, 0, request->context);
    free((char *)request->alert.title);
    free((char *)request->alert.text);
    free(request);
}

void host_choose_items(const HostAlert *alert, int count, const char *const *labels,
                       void (*done)(const int *picked, int picked_count, void *context), void *context) {
    (void)labels;
    ItemsRequest *request = calloc(1, sizeof *request);
    request->alert.style = alert->style;
    request->alert.title = alert->title ? strdup(alert->title) : NULL;
    request->alert.text = alert->text ? strdup(alert->text) : NULL;
    request->show = count == 0;
    request->done = done;
    request->context = context;
    if (count > 0)
        fprintf(stderr, "[host] no dialog with checkboxes on SDL: \"%s\" is not shown\n", alert->title);
    SDL_RunOnMainThread(items_on_main, request, false);
}
