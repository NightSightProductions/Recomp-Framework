// A cache of the game folder's directory listings (listing_cache.c), used where the game folder is slow to ask.
#pragma once
#include <stddef.h>

// Gives each component of the host path `path` below its first `root_length` characters (the game folder, which
// exists) the case it has on the disk, as far as the path exists. Asks the disk once for each folder on the way, the
// first time, and once more for a path that turns out not to exist.
void rt_listing_resolve(char *path, size_t root_length);
