// host/embed.h on macOS: the connection to the studio, over RT_EMBED's Unix socket. The window code
// (host/macos/window.m) decides what is sent; this only carries the messages.
#import <Foundation/Foundation.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include "host/embed.h"

static int studio_socket = -1;
static int connection_tried;
static pthread_mutex_t send_lock = PTHREAD_MUTEX_INITIALIZER;
static void (*receiver)(const EmbedMessage *message);

static int read_fully(int fd, void *buffer, size_t size) {
    size_t done = 0;
    while (done < size) {
        ssize_t got = read(fd, (char *)buffer + done, size - done);
        if (got <= 0)
            return 0;
        done += (size_t)got;
    }
    return 1;
}

// The studio's messages, read on a thread of their own and handed to the receiver on the main thread.
static void *read_messages(void *unused) {
    (void)unused;
    EmbedMessage message;
    while (read_fully(studio_socket, &message, sizeof message)) {
        EmbedMessage copy = message;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (receiver)
                receiver(&copy);
        });
    }
    fprintf(stderr, "[embed] the studio closed the connection\n");
    // The studio went away: its stop button would have closed the window, so this does the same.
    EmbedMessage close_message = { .type = EMBED_CLOSE };
    dispatch_async(dispatch_get_main_queue(), ^{
        if (receiver)
            receiver(&close_message);
    });
    return NULL;
}

int host_embed_connect(void) {
    if (connection_tried)
        return studio_socket >= 0;
    connection_tried = 1;
    // RT_EMBED=<socket>: the game's window is shown inside the SDK's studio listening at this Unix socket (set by
    // the studio when it starts the game; host/embed.h)
    const char *path = getenv("RT_EMBED");
    if (!path || !*path)
        return 0;
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    if (strlen(path) >= sizeof address.sun_path) {
        fprintf(stderr, "[embed] RT_EMBED is too long for a socket path: %s\n", path);
        return 0;
    }
    strcpy(address.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&address, sizeof address) != 0) {
        fprintf(stderr, "[embed] couldn't reach the studio at %s: the window opens on the desktop\n", path);
        if (fd >= 0)
            close(fd);
        return 0;
    }
    studio_socket = fd;
    pthread_t thread;
    pthread_create(&thread, NULL, read_messages, NULL);
    pthread_detach(thread);
    fprintf(stderr, "[embed] showing the window in the studio (%s)\n", path);
    return 1;
}

int host_embed_active(void) {
    return studio_socket >= 0;
}

void host_embed_send(const EmbedMessage *message) {
    if (studio_socket < 0)
        return;
    pthread_mutex_lock(&send_lock);
    ssize_t written = write(studio_socket, message, sizeof *message);
    pthread_mutex_unlock(&send_lock);
    (void)written;   // a studio that went away is noticed by the reading thread
}

void host_embed_set_receiver(void (*receive)(const EmbedMessage *message)) {
    receiver = receive;
}
