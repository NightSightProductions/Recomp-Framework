// A cache of the game folder's directory listings, for a game folder that is slow to ask: on iOS it is usually on
// another computer, reached over the network, where each question about a path is a round trip.
//
// A game asks for many files that don't exist (an Unreal game for thousands while it starts: every variant of every
// configuration file). Without the cache each such path costs a question for the path, one for each of its folders,
// and a listing of the folder where the name is missing. With it a folder is listed once, and paths in it are
// answered from memory.
//
// The game folder is the game's own files, which the game reads and does not change, but nothing here relies on
// that: a name the cache doesn't have is still asked for once (rt_listing_resolve), and when the disk has it after
// all the folder's listing is thrown away.
#include <dirent.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "listing_cache.h"

typedef struct Listing {
    struct Listing *next_in_bucket;
    char *folder;   // host path, without a slash at the end
    char **names;
    size_t name_count;
    int readable;   // 0: not a folder, or one that couldn't be opened; it has no names
} Listing;

enum { BUCKET_COUNT = 1024 };
static Listing *buckets[BUCKET_COUNT];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static size_t bucket_of(const char *folder) {
    size_t hash = 5381;
    for (const unsigned char *p = (const unsigned char *)folder; *p; p++)
        hash = hash * 33 + *p;
    return hash % BUCKET_COUNT;
}

static Listing *read_listing(const char *folder) {
    Listing *listing = calloc(1, sizeof *listing);
    listing->folder = strdup(folder);
    DIR *dir = opendir(*folder ? folder : "/");
    if (!dir)
        return listing;
    listing->readable = 1;
    size_t room = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (listing->name_count == room) {
            room = room ? room * 2 : 32;
            listing->names = realloc(listing->names, room * sizeof *listing->names);
        }
        listing->names[listing->name_count++] = strdup(entry->d_name);
    }
    closedir(dir);
    return listing;
}

static void free_listing(Listing *listing) {
    for (size_t i = 0; i < listing->name_count; i++)
        free(listing->names[i]);
    free(listing->names);
    free(listing->folder);
    free(listing);
}

// Called with the lock held. The folder's listing, read from the disk the first time it is asked for.
static Listing *listing_of(const char *folder) {
    Listing **bucket = &buckets[bucket_of(folder)];
    for (Listing *listing = *bucket; listing; listing = listing->next_in_bucket)
        if (!strcmp(listing->folder, folder))
            return listing;
    Listing *listing = read_listing(folder);
    listing->next_in_bucket = *bucket;
    *bucket = listing;
    return listing;
}

// Called with the lock held.
static void forget(const char *folder) {
    for (Listing **link = &buckets[bucket_of(folder)]; *link; link = &(*link)->next_in_bucket)
        if (!strcmp((*link)->folder, folder)) {
            Listing *listing = *link;
            *link = listing->next_in_bucket;
            free_listing(listing);
            return;
        }
}

// The name in the listing that is `name` (`length` characters) whatever its case, or NULL. An exact match wins.
static const char *find_name(const Listing *listing, const char *name, size_t length) {
    const char *other_case = NULL;
    for (size_t i = 0; i < listing->name_count; i++) {
        const char *candidate = listing->names[i];
        if (strlen(candidate) != length)
            continue;
        if (!memcmp(candidate, name, length))
            return candidate;
        if (!other_case && !strncasecmp(candidate, name, length))
            other_case = candidate;
    }
    return other_case;
}

void rt_listing_resolve(char *path, size_t root_length) {
    pthread_mutex_lock(&lock);
    size_t slash = root_length;
    while (path[slash]) {   // path[slash] == '/': the component after it is looked up in the folder before it
        size_t start = slash + 1;
        size_t end = start;
        while (path[end] && path[end] != '/')
            end++;
        path[slash] = 0;
        Listing *listing = listing_of(path);
        const char *on_disk = find_name(listing, path + start, end - start);
        if (!on_disk) {
            // Not in the listing. The disk has the last word: something may have made it since the listing was read.
            char folder[strlen(path) + 1];
            strcpy(folder, path);
            path[slash] = '/';
            struct stat info;
            if (!lstat(path, &info))
                forget(folder);
            break;
        }
        path[slash] = '/';
        memcpy(path + start, on_disk, end - start);
        slash = end;
    }
    pthread_mutex_unlock(&lock);
}
