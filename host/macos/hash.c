// host/hash.h on macOS: CommonCrypto's SHA-256.
#include <CommonCrypto/CommonDigest.h>
#include <stdio.h>
#include "host/hash.h"

_Static_assert(sizeof(CC_SHA256_CTX) <= sizeof(HostSha256), "HostSha256 is too small for CC_SHA256_CTX");

void host_sha256_start(HostSha256 *hash) {
    CC_SHA256_Init((CC_SHA256_CTX *)hash);
}

void host_sha256_add(HostSha256 *hash, const void *data, size_t size) {
    const uint8_t *bytes = data;
    while (size > 0) {   // CC_LONG is 32 bits
        CC_LONG chunk = size > 0x40000000 ? 0x40000000 : (CC_LONG)size;
        CC_SHA256_Update((CC_SHA256_CTX *)hash, bytes, chunk);
        bytes += chunk;
        size -= chunk;
    }
}

void host_sha256_finish(HostSha256 *hash, char hex[65]) {
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, (CC_SHA256_CTX *)hash);
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++)
        snprintf(hex + 2 * i, 3, "%02x", digest[i]);
}
