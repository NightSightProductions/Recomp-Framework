// SHA-256, for checking a game's files against the hashes the translator recorded. Each OS's version is
// host/<os>/hash.c.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t state[16];   // the host's hashing state; large enough for any host's
} HostSha256;

void host_sha256_start(HostSha256 *hash);
void host_sha256_add(HostSha256 *hash, const void *data, size_t size);
// The digest as 64 lower-case hex digits and a terminating zero.
void host_sha256_finish(HostSha256 *hash, char hex[65]);
