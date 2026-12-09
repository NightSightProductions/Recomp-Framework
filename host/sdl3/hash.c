// host/hash.h without an OS library: SHA-256 as FIPS 180-4 describes it, in plain C. The SDL3 build uses it on every
// OS (SDL itself has no SHA-256).
#include <stdio.h>
#include <string.h>
#include "host/hash.h"

#define BLOCK_SIZE 64

typedef struct {
    uint32_t state[8];
    uint64_t total_size;   // bytes added so far
    uint8_t block[BLOCK_SIZE];   // the bytes that don't fill a block yet
    uint32_t block_fill;
} Sha256;

_Static_assert(sizeof(Sha256) <= sizeof(HostSha256), "HostSha256 is too small for this SHA-256's state");

// the fractional parts of the cube roots of the first 64 primes
static const uint32_t ROUND_CONSTANTS[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static uint32_t rotate_right(uint32_t value, int bits) {
    return (value >> bits) | (value << (32 - bits));
}

// Mixes one 64-byte block into the state.
static void add_block(Sha256 *sha, const uint8_t *block) {
    uint32_t words[64];
    for (int k = 0; k < 16; k++) {
        const uint8_t *bytes = block + 4 * k;   // big-endian words
        words[k] = (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 | (uint32_t)bytes[2] << 8 | bytes[3];
    }
    for (int k = 16; k < 64; k++) {
        uint32_t s0 = rotate_right(words[k - 15], 7) ^ rotate_right(words[k - 15], 18) ^ (words[k - 15] >> 3);
        uint32_t s1 = rotate_right(words[k - 2], 17) ^ rotate_right(words[k - 2], 19) ^ (words[k - 2] >> 10);
        words[k] = words[k - 16] + s0 + words[k - 7] + s1;
    }
    // the working variables, named as in the standard
    uint32_t a = sha->state[0];
    uint32_t b = sha->state[1];
    uint32_t c = sha->state[2];
    uint32_t d = sha->state[3];
    uint32_t e = sha->state[4];
    uint32_t f = sha->state[5];
    uint32_t g = sha->state[6];
    uint32_t h = sha->state[7];
    for (int k = 0; k < 64; k++) {
        uint32_t sum1 = rotate_right(e, 6) ^ rotate_right(e, 11) ^ rotate_right(e, 25);
        uint32_t choice = (e & f) ^ (~e & g);
        uint32_t first = h + sum1 + choice + ROUND_CONSTANTS[k] + words[k];
        uint32_t sum0 = rotate_right(a, 2) ^ rotate_right(a, 13) ^ rotate_right(a, 22);
        uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        uint32_t second = sum0 + majority;
        h = g;
        g = f;
        f = e;
        e = d + first;
        d = c;
        c = b;
        b = a;
        a = first + second;
    }
    sha->state[0] += a;
    sha->state[1] += b;
    sha->state[2] += c;
    sha->state[3] += d;
    sha->state[4] += e;
    sha->state[5] += f;
    sha->state[6] += g;
    sha->state[7] += h;
}

void host_sha256_start(HostSha256 *hash) {
    // the fractional parts of the square roots of the first 8 primes
    static const uint32_t START[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
    };
    Sha256 *sha = (Sha256 *)hash;
    memcpy(sha->state, START, sizeof START);
    sha->total_size = 0;
    sha->block_fill = 0;
}

void host_sha256_add(HostSha256 *hash, const void *data, size_t size) {
    Sha256 *sha = (Sha256 *)hash;
    const uint8_t *bytes = data;
    sha->total_size += size;
    // finish the block left over from the last call
    if (sha->block_fill) {
        size_t room = BLOCK_SIZE - sha->block_fill;
        size_t taken = size < room ? size : room;
        memcpy(sha->block + sha->block_fill, bytes, taken);
        sha->block_fill += (uint32_t)taken;
        bytes += taken;
        size -= taken;
        if (sha->block_fill < BLOCK_SIZE)
            return;
        add_block(sha, sha->block);
        sha->block_fill = 0;
    }
    while (size >= BLOCK_SIZE) {
        add_block(sha, bytes);
        bytes += BLOCK_SIZE;
        size -= BLOCK_SIZE;
    }
    memcpy(sha->block, bytes, size);
    sha->block_fill = (uint32_t)size;
}

void host_sha256_finish(HostSha256 *hash, char hex[65]) {
    Sha256 *sha = (Sha256 *)hash;
    uint64_t total_bits = sha->total_size * 8;
    // the padding: a 1 bit, zeros up to 8 bytes before the end of a block, then the length in bits, big-endian
    uint8_t padding[BLOCK_SIZE + 8] = { 0x80 };
    uint32_t zeros_end = sha->block_fill < 56 ? 56 : 56 + BLOCK_SIZE;
    uint32_t padding_size = zeros_end - sha->block_fill;
    for (int k = 0; k < 8; k++)
        padding[padding_size + k] = (uint8_t)(total_bits >> (56 - 8 * k));
    host_sha256_add(hash, padding, padding_size + 8);
    for (int k = 0; k < 8; k++)
        snprintf(hex + 8 * k, 9, "%08x", sha->state[k]);
}
