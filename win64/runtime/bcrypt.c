// bcrypt.dll (CNG) on CommonCrypto: hashes and HMAC (MD5, SHA1, SHA256, SHA384, SHA512), AES-CBC/ECB,
// and the system RNG. RSA public keys and signature checks (as a licence check needs) are on the Security framework.
// Handles are host pointers to the objects below; the hash/key object buffers the caller passes (sized from
// "ObjectLength") are not used.
#pragma clang diagnostic ignored "-Wdeprecated-declarations"   // CC_MD5 / CC_SHA1
#include <Security/Security.h>   // before rt.h, whose register macros (A0, A1, ...) system headers mustn't see
#include "rt.h"
#include <CommonCrypto/CommonCrypto.h>
#include <stdlib.h>
#include <strings.h>

#define STATUS_SUCCESS 0
#define STATUS_INVALID_HANDLE 0xC0000008u
#define STATUS_INVALID_PARAMETER 0xC000000Du
#define STATUS_BUFFER_TOO_SMALL 0xC0000023u
#define STATUS_NOT_SUPPORTED 0xC00000BBu
#define STATUS_NOT_FOUND 0xC0000225u
#define STATUS_INVALID_SIGNATURE 0xC000A000u
#define BCRYPT_ALG_HANDLE_HMAC_FLAG 0x8
#define BCRYPT_BLOCK_PADDING 0x1

enum { A_MD5 = 1, A_SHA1, A_SHA256, A_SHA384, A_SHA512, A_AES, A_RNG, A_RSA };
enum { M_CBC, M_ECB, M_GCM, M_OTHER };
#define MAGIC_ALG 0x41474C41u
#define MAGIC_HASH 0x48415348u
#define MAGIC_KEY 0x4B455921u
#define MAGIC_RSA_KEY 0x52534131u

typedef struct {
    uint32_t magic;
    uint32_t alg;
    int hmac;
    int mode;
} Alg;
typedef struct {
    uint32_t magic;
    uint32_t alg;
    int hmac;
    union {
        CC_MD5_CTX md5;
        CC_SHA1_CTX sha1;
        CC_SHA256_CTX sha256;
        CC_SHA512_CTX sha512;
        CCHmacContext hmac_context;
    } context;
} Hash;
typedef struct {
    uint32_t magic;
    int mode;
    size_t key_size;
    uint8_t key[32];
} Key;

static const struct {
    const char *name;
    uint32_t alg;
    uint32_t digest;
    uint32_t block;
} algs[] = {
    { "MD5", A_MD5, 16, 64 },        { "SHA1", A_SHA1, 20, 64 },      { "SHA256", A_SHA256, 32, 64 },
    { "SHA384", A_SHA384, 48, 128 }, { "SHA512", A_SHA512, 64, 128 }, { "AES", A_AES, 0, 16 },
    { "RNG", A_RNG, 0, 0 },          { "RSA", A_RSA, 0, 0 },
};
static uint32_t digest_len(uint32_t alg) {
    for (size_t i = 0; i < sizeof algs / sizeof *algs; i++)
        if (algs[i].alg == alg)
            return algs[i].digest;
    return 0;
}
static uint32_t block_len(uint32_t alg) {
    for (size_t i = 0; i < sizeof algs / sizeof *algs; i++)
        if (algs[i].alg == alg)
            return algs[i].block;
    return 0;
}
static Alg *alg_of(uint64_t handle) {
    Alg *algorithm = PTR(handle);
    return algorithm && algorithm->magic == MAGIC_ALG ? algorithm : NULL;
}
static Hash *hash_of(uint64_t handle) {
    Hash *hash = PTR(handle);
    return hash && hash->magic == MAGIC_HASH ? hash : NULL;
}
static Key *key_of(uint64_t handle) {
    Key *key = PTR(handle);
    return key && key->magic == MAGIC_KEY ? key : NULL;
}
static char *wstr(uint64_t address) {
    return address ? w16_to_utf8(PTR(address)) : strdup("");
}

// BCryptOpenAlgorithmProvider(*phAlg, algId, implementation, flags)
void I_bcrypt_dll_BCryptOpenAlgorithmProvider(CPU *c) {
    char *name = wstr(A1);
    uint32_t flags = (uint32_t)A3;
    for (size_t i = 0; i < sizeof algs / sizeof *algs; i++)
        if (!strcasecmp(name, algs[i].name)) {
            Alg *algorithm = calloc(1, sizeof *algorithm);
            *algorithm = (Alg){ MAGIC_ALG, algs[i].alg, (flags & BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0, M_CBC };
            wr64(A0, G(algorithm));
            free(name);
            RET(STATUS_SUCCESS);
            return;
        }
    rt_log("[bcrypt] algorithm %s not supported\n", name);
    free(name);
    RET(STATUS_NOT_FOUND);
}
void I_bcrypt_dll_BCryptCloseAlgorithmProvider(CPU *c) {
    Alg *algorithm = alg_of(A0);
    if (!algorithm) {
        RET(STATUS_INVALID_HANDLE);
        return;
    }
    algorithm->magic = 0;
    free(algorithm);
    RET(STATUS_SUCCESS);
}

static uint32_t put_prop(uint64_t out, uint32_t out_size, uint64_t result_size_address, const void *value,
                         uint32_t size) {
    if (result_size_address)
        wr32(result_size_address, size);
    if (!out)
        return STATUS_SUCCESS;
    if (out_size < size)
        return STATUS_BUFFER_TOO_SMALL;
    memcpy(PTR(out), value, size);
    return STATUS_SUCCESS;
}
// BCryptGetProperty(handle, property, out, cbOut, *cbResult, flags): works on algorithm, hash and key handles
void I_bcrypt_dll_BCryptGetProperty(CPU *c) {
    char *property = wstr(A1);
    uint64_t out = A2;
    uint64_t result_size_address = AN(4);
    uint32_t out_size = (uint32_t)A3;
    uint32_t alg = 0;
    uint32_t mode = M_CBC;
    if (alg_of(A0)) {
        alg = alg_of(A0)->alg;
        mode = (uint32_t)alg_of(A0)->mode;
    } else if (hash_of(A0)) {
        alg = hash_of(A0)->alg;
    } else if (key_of(A0)) {
        alg = A_AES;
        mode = (uint32_t)key_of(A0)->mode;
    } else {
        free(property);
        RET(STATUS_INVALID_HANDLE);
        return;
    }
    uint32_t status = STATUS_NOT_SUPPORTED;
    uint32_t value;
    if (!strcmp(property, "ObjectLength")) {
        value = alg == A_AES ? (uint32_t)sizeof(Key) : (uint32_t)sizeof(Hash);
        status = put_prop(out, out_size, result_size_address, &value, 4);
    } else if (!strcmp(property, "HashDigestLength") && digest_len(alg)) {
        value = digest_len(alg);
        status = put_prop(out, out_size, result_size_address, &value, 4);
    } else if (!strcmp(property, "BlockLength") && block_len(alg)) {
        value = block_len(alg);
        status = put_prop(out, out_size, result_size_address, &value, 4);
    } else if (!strcmp(property, "KeyLengths") && alg == A_AES) {
        uint32_t key_bits[3] = { 128, 256, 64 };   // min, max, increment
        status = put_prop(out, out_size, result_size_address, key_bits, 12);
    } else if (!strcmp(property, "AuthTagLength") && alg == A_AES) {
        uint32_t tag_bytes[3] = { 12, 16, 1 };   // min, max, increment
        status = put_prop(out, out_size, result_size_address, tag_bytes, 12);
    } else if (!strcmp(property, "KeyLength") && key_of(A0)) {
        value = (uint32_t)key_of(A0)->key_size * 8;
        status = put_prop(out, out_size, result_size_address, &value, 4);
    } else if (!strcmp(property, "ChainingMode") && alg == A_AES) {
        const char *name = mode == M_ECB ? "ChainingModeECB" : mode == M_GCM ? "ChainingModeGCM" : "ChainingModeCBC";
        uint16_t *utf16 = utf8_to_w16(name);
        status = put_prop(out, out_size, result_size_address, utf16, (uint32_t)(w16len(utf16) + 1) * 2);
        free(utf16);
    } else {
        rt_log("[bcrypt] BCryptGetProperty(%s) not supported\n", property);
    }
    free(property);
    RET(status);
}
// BCryptSetProperty(handle, property, in, cb, flags): only the AES chaining mode matters
void I_bcrypt_dll_BCryptSetProperty(CPU *c) {
    char *property = wstr(A1);
    uint32_t status = STATUS_SUCCESS;
    if (!strcmp(property, "ChainingMode")) {
        char *name = wstr(A2);
        int mode = !strcmp(name, "ChainingModeCBC")   ? M_CBC
                   : !strcmp(name, "ChainingModeECB") ? M_ECB
                   : !strcmp(name, "ChainingModeGCM") ? M_GCM
                                                      : M_OTHER;
        if (mode == M_OTHER) {
            rt_log("[bcrypt] chaining mode %s not supported\n", name);
            status = STATUS_NOT_SUPPORTED;
        }
        if (alg_of(A0))
            alg_of(A0)->mode = mode;
        else if (key_of(A0))
            key_of(A0)->mode = mode;
        free(name);
    }
    free(property);
    RET(status);
}

// ---------------- hashing ----------------
static void hash_init(Hash *hash, const void *secret, size_t secret_size) {
    if (hash->hmac) {
        CCHmacAlgorithm hmac_algorithm = hash->alg == A_MD5      ? kCCHmacAlgMD5
                            : hash->alg == A_SHA1   ? kCCHmacAlgSHA1
                            : hash->alg == A_SHA256 ? kCCHmacAlgSHA256
                            : hash->alg == A_SHA384 ? kCCHmacAlgSHA384
                                                 : kCCHmacAlgSHA512;
        CCHmacInit(&hash->context.hmac_context, hmac_algorithm, secret, secret_size);
        return;
    }
    switch (hash->alg) {
    case A_MD5:
        CC_MD5_Init(&hash->context.md5);
        break;
    case A_SHA1:
        CC_SHA1_Init(&hash->context.sha1);
        break;
    case A_SHA256:
        CC_SHA256_Init(&hash->context.sha256);
        break;
    case A_SHA384:
        CC_SHA384_Init(&hash->context.sha512);
        break;
    case A_SHA512:
        CC_SHA512_Init(&hash->context.sha512);
        break;
    }
}
// BCryptCreateHash(alg, *phHash, obj, cbObj, secret, cbSecret, flags)
void I_bcrypt_dll_BCryptCreateHash(CPU *c) {
    Alg *algorithm = alg_of(A0);
    if (!algorithm || !digest_len(algorithm->alg)) {
        RET(STATUS_INVALID_HANDLE);
        return;
    }
    Hash *hash = calloc(1, sizeof *hash);
    hash->magic = MAGIC_HASH;
    hash->alg = algorithm->alg;
    hash->hmac = algorithm->hmac;
    hash_init(hash, PTR(AN(4)), (size_t)(uint32_t)AN(5));
    wr64(A1, G(hash));
    RET(STATUS_SUCCESS);
}
// BCryptHashData(hash, data, cb, flags)
void I_bcrypt_dll_BCryptHashData(CPU *c) {
    Hash *hash = hash_of(A0);
    const void *data = PTR(A1);
    CC_LONG size = (CC_LONG)(uint32_t)A2;
    if (!hash) {
        RET(STATUS_INVALID_HANDLE);
        return;
    }
    if (hash->hmac)
        CCHmacUpdate(&hash->context.hmac_context, data, size);
    else
        switch (hash->alg) {
        case A_MD5:
            CC_MD5_Update(&hash->context.md5, data, size);
            break;
        case A_SHA1:
            CC_SHA1_Update(&hash->context.sha1, data, size);
            break;
        case A_SHA256:
            CC_SHA256_Update(&hash->context.sha256, data, size);
            break;
        case A_SHA384:
            CC_SHA384_Update(&hash->context.sha512, data, size);
            break;
        case A_SHA512:
            CC_SHA512_Update(&hash->context.sha512, data, size);
            break;
        }
    RET(STATUS_SUCCESS);
}
// BCryptFinishHash(hash, out, cbOut, flags)
void I_bcrypt_dll_BCryptFinishHash(CPU *c) {
    Hash *hash = hash_of(A0);
    if (!hash) {
        RET(STATUS_INVALID_HANDLE);
        return;
    }
    if ((uint32_t)A2 != digest_len(hash->alg)) {
        RET(STATUS_INVALID_PARAMETER);
        return;
    }
    uint8_t *digest = PTR(A1);
    if (hash->hmac)
        CCHmacFinal(&hash->context.hmac_context, digest);
    else
        switch (hash->alg) {
        case A_MD5:
            CC_MD5_Final(digest, &hash->context.md5);
            break;
        case A_SHA1:
            CC_SHA1_Final(digest, &hash->context.sha1);
            break;
        case A_SHA256:
            CC_SHA256_Final(digest, &hash->context.sha256);
            break;
        case A_SHA384:
            CC_SHA384_Final(digest, &hash->context.sha512);
            break;
        case A_SHA512:
            CC_SHA512_Final(digest, &hash->context.sha512);
            break;
        }
    RET(STATUS_SUCCESS);
}
// BCryptDuplicateHash(hash, *phNew, obj, cbObj, flags)
void I_bcrypt_dll_BCryptDuplicateHash(CPU *c) {
    Hash *hash = hash_of(A0);
    if (!hash) {
        RET(STATUS_INVALID_HANDLE);
        return;
    }
    Hash *copy = malloc(sizeof *copy);
    *copy = *hash;
    wr64(A1, G(copy));
    RET(STATUS_SUCCESS);
}
void I_bcrypt_dll_BCryptDestroyHash(CPU *c) {
    Hash *hash = hash_of(A0);
    if (!hash) {
        RET(STATUS_INVALID_HANDLE);
        return;
    }
    hash->magic = 0;
    free(hash);
    RET(STATUS_SUCCESS);
}

// BCryptGenRandom(alg or NULL, buf, cb, flags)
void I_bcrypt_dll_BCryptGenRandom(CPU *c) {
    if (A1 && A2)
        arc4random_buf(PTR(A1), (size_t)(uint32_t)A2);
    RET(STATUS_SUCCESS);
}

// ---------------- AES ----------------
// BCryptGenerateSymmetricKey(alg, *phKey, obj, cbObj, secret, cbSecret, flags)
void I_bcrypt_dll_BCryptGenerateSymmetricKey(CPU *c) {
    Alg *algorithm = alg_of(A0);
    size_t key_size = (size_t)(uint32_t)AN(5);
    if (!algorithm || algorithm->alg != A_AES) {
        RET(STATUS_INVALID_HANDLE);
        return;
    }
    if (key_size != 16 && key_size != 24 && key_size != 32) {
        RET(STATUS_INVALID_PARAMETER);
        return;
    }
    Key *key = calloc(1, sizeof *key);
    key->magic = MAGIC_KEY;
    key->mode = algorithm->mode;
    key->key_size = key_size;
    memcpy(key->key, PTR(AN(4)), key_size);
    wr64(A1, G(key));
    RET(STATUS_SUCCESS);
}
void I_bcrypt_dll_BCryptDuplicateKey(CPU *c) {
    Key *key = key_of(A0);
    if (!key) {
        RET(STATUS_INVALID_HANDLE);
        return;
    }
    Key *copy = malloc(sizeof *copy);
    *copy = *key;
    wr64(A1, G(copy));
    RET(STATUS_SUCCESS);
}
static int destroy_rsa_key(uint64_t handle);
void I_bcrypt_dll_BCryptDestroyKey(CPU *c) {
    if (destroy_rsa_key(A0)) {
        RET(STATUS_SUCCESS);
        return;
    }
    Key *key = key_of(A0);
    if (!key) {
        RET(STATUS_INVALID_HANDLE);
        return;
    }
    key->magic = 0;
    free(key);
    RET(STATUS_SUCCESS);
}
// ---------------- AES-GCM (NIST SP 800-38D): CTR over CommonCrypto AES-ECB, GHASH in software ----------------
#define STATUS_AUTH_TAG_MISMATCH 0xC000A002u
static void gf_mul(uint8_t x[16], const uint8_t y[16]) {   // x = x * y in GF(2^128), GCM bit order
    uint8_t product[16] = { 0 };
    uint8_t y_shifted[16];
    memcpy(y_shifted, y, 16);
    for (int i = 0; i < 128; i++) {
        if ((x[i >> 3] >> (7 - (i & 7))) & 1)
            for (int j = 0; j < 16; j++)
                product[j] ^= y_shifted[j];
        int lsb = y_shifted[15] & 1;
        for (int j = 15; j > 0; j--)
            y_shifted[j] = (uint8_t)(y_shifted[j] >> 1 | y_shifted[j - 1] << 7);
        y_shifted[0] >>= 1;
        if (lsb)
            y_shifted[0] ^= 0xE1;
    }
    memcpy(x, product, 16);
}
// y = GHASH_h(y, data), the last block zero-padded
static void ghash(uint8_t y[16], const uint8_t hash_key[16], const uint8_t *data, size_t size) {
    for (size_t i = 0; i < size; i += 16) {
        size_t block_size = size - i < 16 ? size - i : 16;
        for (size_t j = 0; j < block_size; j++)
            y[j] ^= data[i + j];
        gf_mul(y, hash_key);
    }
}
static int aes_ecb(const Key *key, const uint8_t *in, uint8_t *out, size_t size) {
    size_t moved;
    return CCCrypt(kCCEncrypt, kCCAlgorithmAES, kCCOptionECBMode, key->key, key->key_size, NULL, in, size, out, size,
                   &moved) == kCCSuccess;
}
// BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO: cbSize, dwInfoVersion, pbNonce, cbNonce, pbAuthData, cbAuthData, pbTag,
// cbTag, pbMacContext, cbMacContext, cbAAD, cbData, dwFlags
#define AUTH_INFO_NONCE 8
#define AUTH_INFO_NONCE_SIZE 16
#define AUTH_INFO_AUTH_DATA 24
#define AUTH_INFO_AUTH_DATA_SIZE 32
#define AUTH_INFO_TAG 40
#define AUTH_INFO_TAG_SIZE 48
#define AUTH_INFO_FLAGS 80
#define BCRYPT_AUTH_MODE_CHAIN_CALLS_FLAG 1
static uint32_t gcm(const Key *key, CCOperation op, uint64_t info, const uint8_t *in, size_t size, uint8_t *out) {
    const uint8_t *nonce = PTR(rd64(info + AUTH_INFO_NONCE));
    const uint8_t *aad = PTR(rd64(info + AUTH_INFO_AUTH_DATA));
    size_t nonce_size = rd32(info + AUTH_INFO_NONCE_SIZE);
    size_t aad_size = rd32(info + AUTH_INFO_AUTH_DATA_SIZE);
    size_t tag_size = rd32(info + AUTH_INFO_TAG_SIZE);
    uint8_t *tag = PTR(rd64(info + AUTH_INFO_TAG));
    if (rd32(info + AUTH_INFO_FLAGS) & BCRYPT_AUTH_MODE_CHAIN_CALLS_FLAG) {
        rt_log("[bcrypt] chained AES-GCM calls not supported\n");
        return STATUS_NOT_SUPPORTED;
    }
    if (!nonce || !nonce_size || !tag || tag_size < 12 || tag_size > 16)
        return STATUS_INVALID_PARAMETER;
    // j0: the first counter block (J0 in the standard); keystream: one encrypted counter block;
    // lengths: a block of two big-endian bit lengths
    uint8_t zero[16] = { 0 };
    uint8_t hash_key[16];
    uint8_t j0[16] = { 0 };
    uint8_t running_tag[16] = { 0 };
    uint8_t keystream[16];
    uint8_t lengths[16];
    if (!aes_ecb(key, zero, hash_key, 16))
        return STATUS_INVALID_PARAMETER;
    if (nonce_size == 12) {
        memcpy(j0, nonce, 12);
        j0[15] = 1;
    } else {
        ghash(j0, hash_key, nonce, nonce_size);
        memset(lengths, 0, 8);
        for (int i = 0; i < 8; i++)
            lengths[8 + i] = (uint8_t)((uint64_t)nonce_size * 8 >> (56 - 8 * i));
        ghash(j0, hash_key, lengths, 16);
    }
    // the tag covers the AAD and the ciphertext: the input when
    // decrypting, so hash it before the output may overwrite it
    ghash(running_tag, hash_key, aad, aad_size);
    if (op == kCCDecrypt)
        ghash(running_tag, hash_key, in, size);
    uint8_t counter[16];
    memcpy(counter, j0, 16);
    for (size_t i = 0; i < size; i += 16) {
        // the counter is the block's last 32 bits, big-endian
        uint32_t count =
            (uint32_t)counter[12] << 24 | (uint32_t)counter[13] << 16 | (uint32_t)counter[14] << 8 | counter[15];
        count++;
        counter[12] = (uint8_t)(count >> 24);
        counter[13] = (uint8_t)(count >> 16);
        counter[14] = (uint8_t)(count >> 8);
        counter[15] = (uint8_t)count;
        aes_ecb(key, counter, keystream, 16);
        size_t block_size = size - i < 16 ? size - i : 16;
        for (size_t j = 0; j < block_size; j++)
            out[i + j] = in[i + j] ^ keystream[j];
    }
    if (op == kCCEncrypt)
        ghash(running_tag, hash_key, out, size);
    for (int i = 0; i < 8; i++) {
        lengths[i] = (uint8_t)((uint64_t)aad_size * 8 >> (56 - 8 * i));
        lengths[8 + i] = (uint8_t)((uint64_t)size * 8 >> (56 - 8 * i));
    }
    ghash(running_tag, hash_key, lengths, 16);
    aes_ecb(key, j0, keystream, 16);
    for (int i = 0; i < 16; i++)
        running_tag[i] ^= keystream[i];
    if (op == kCCEncrypt) {
        memcpy(tag, running_tag, tag_size);
        return STATUS_SUCCESS;
    }
    uint8_t diff = 0;   // compared in constant time
    for (size_t i = 0; i < tag_size; i++)
        diff |= (uint8_t)(running_tag[i] ^ tag[i]);
    if (diff) {
        memset(out, 0, size);
        return STATUS_AUTH_TAG_MISMATCH;
    }
    return STATUS_SUCCESS;
}

// BCryptEncrypt/Decrypt(key, in, cbIn, padInfo, iv, cbIV, out, cbOut, *cbResult, flags).
// CBC updates the IV buffer with the last ciphertext block, as CNG does, so calls can be chained.
static void aes_crypt(CPU *c, CCOperation op) {
    Key *key = key_of(A0);
    if (!key) {
        RET(STATUS_INVALID_HANDLE);
        return;
    }
    const uint8_t *in = PTR(A1);
    size_t size = (size_t)(uint32_t)A2;
    uint64_t iv = AN(4);
    uint64_t out = AN(6);
    uint64_t result_size_address = AN(8);
    uint32_t iv_size = (uint32_t)AN(5);
    uint32_t out_size = (uint32_t)AN(7);
    uint32_t flags = (uint32_t)AN(9);
    if (key->mode == M_GCM) {
        if (!A3) {
            RET(STATUS_INVALID_PARAMETER);
            return;
        }
        if (result_size_address)
            wr32(result_size_address, (uint32_t)size);
        if (!out) {
            RET(STATUS_SUCCESS);
            return;
        }
        if (out_size < size) {
            RET(STATUS_BUFFER_TOO_SMALL);
            return;
        }
        uint32_t status = gcm(key, op, A3, in, size, PTR(out));
        if (status == STATUS_AUTH_TAG_MISMATCH)
            rt_log("[bcrypt] AES-GCM tag mismatch (%zu bytes)\n", size);
        RET(status);
        return;
    }
    if (A3) {
        rt_log("[bcrypt] padding info for a non-GCM key not supported\n");
        RET(STATUS_NOT_SUPPORTED);
        return;
    }
    int padded = (flags & BCRYPT_BLOCK_PADDING) != 0;
    if (!padded && size % 16) {
        RET(STATUS_INVALID_PARAMETER);
        return;
    }
    size_t needed_size = op == kCCEncrypt && padded ? (size / 16 + 1) * 16 : size;
    if (!out) {
        if (result_size_address)
            wr32(result_size_address, (uint32_t)needed_size);
        RET(STATUS_SUCCESS);
        return;
    }
    if (out_size < (op == kCCEncrypt ? needed_size : size - (padded ? 16 : 0))) {
        if (result_size_address)
            wr32(result_size_address, (uint32_t)needed_size);
        RET(STATUS_BUFFER_TOO_SMALL);
        return;
    }
    if (key->mode == M_CBC && (!iv || iv_size != 16)) {
        RET(STATUS_INVALID_PARAMETER);
        return;
    }
    uint8_t next_iv[16];
    if (key->mode == M_CBC && op == kCCDecrypt && size >= 16)
        memcpy(next_iv, in + size - 16, 16);   // saved first: output may overwrite input
    size_t moved = 0;
    CCCryptorStatus status =
        CCCrypt(op, kCCAlgorithmAES, (key->mode == M_ECB ? kCCOptionECBMode : 0) | (padded ? kCCOptionPKCS7Padding : 0),
                key->key, key->key_size, key->mode == M_CBC ? PTR(iv) : NULL, in, size, PTR(out), out_size, &moved);
    if (status != kCCSuccess) {
        rt_log("[bcrypt] CCCrypt failed (%d)\n", (int)status);
        RET(status == kCCBufferTooSmall ? STATUS_BUFFER_TOO_SMALL : STATUS_INVALID_PARAMETER);
        return;
    }
    if (key->mode == M_CBC && moved >= 16)
        memcpy(PTR(iv), op == kCCEncrypt ? (uint8_t *)PTR(out) + moved - 16 : next_iv, 16);
    if (result_size_address)
        wr32(result_size_address, (uint32_t)moved);
    RET(STATUS_SUCCESS);
}
void I_bcrypt_dll_BCryptEncrypt(CPU *c) {
    aes_crypt(c, kCCEncrypt);
}
void I_bcrypt_dll_BCryptDecrypt(CPU *c) {
    aes_crypt(c, kCCDecrypt);
}

// ---------------- RSA signatures ----------------
// Only public keys: enough to check a signature. Windows hands them over as a BCRYPT_RSAKEY_BLOB; the Security
// framework takes the same numbers as a PKCS #1 RSAPublicKey in DER.
#define BCRYPT_RSAPUBLIC_MAGIC 0x31415352u   // "RSA1"
#define BCRYPT_PAD_PKCS1 0x2
#define BCRYPT_PAD_PSS 0x8

typedef struct {
    uint32_t magic;
    SecKeyRef key;
} RsaKey;

static RsaKey *rsa_key_of(uint64_t handle) {
    RsaKey *key = PTR(handle);
    return key && key->magic == MAGIC_RSA_KEY ? key : NULL;
}
static int destroy_rsa_key(uint64_t handle) {
    RsaKey *key = rsa_key_of(handle);
    if (!key)
        return 0;
    CFRelease(key->key);
    key->magic = 0;
    free(key);
    return 1;
}

// A DER length: short form below 128, otherwise 0x80 + the number of bytes that follow, big-endian.
static void der_append_length(CFMutableDataRef der, size_t length) {
    uint8_t bytes[5];
    int count = 0;
    if (length < 0x80) {
        bytes[count++] = (uint8_t)length;
    } else {
        uint8_t big_endian[4];
        int length_bytes = 0;
        for (size_t rest = length; rest; rest >>= 8)
            big_endian[length_bytes++] = (uint8_t)rest;
        bytes[count++] = (uint8_t)(0x80 | length_bytes);
        while (length_bytes)
            bytes[count++] = big_endian[--length_bytes];
    }
    CFDataAppendBytes(der, bytes, count);
}
// A DER INTEGER from big-endian unsigned bytes: leading zeros dropped, and one 0 put back if the top bit is set,
// so it doesn't read as negative.
static void der_append_unsigned(CFMutableDataRef der, const uint8_t *bytes, size_t count) {
    while (count > 1 && bytes[0] == 0) {
        bytes++;
        count--;
    }
    int needs_zero = count && (bytes[0] & 0x80);
    const uint8_t integer_tag = 0x02;
    const uint8_t zero = 0;
    CFDataAppendBytes(der, &integer_tag, 1);
    der_append_length(der, count + needs_zero);
    if (needs_zero)
        CFDataAppendBytes(der, &zero, 1);
    CFDataAppendBytes(der, bytes, (CFIndex)count);
}
// RSAPublicKey ::= SEQUENCE { modulus INTEGER, publicExponent INTEGER }
static CFDataRef rsa_public_key_der(const uint8_t *modulus, size_t modulus_size, const uint8_t *exponent,
                                    size_t exponent_size) {
    CFMutableDataRef integers = CFDataCreateMutable(NULL, 0);
    der_append_unsigned(integers, modulus, modulus_size);
    der_append_unsigned(integers, exponent, exponent_size);
    CFMutableDataRef sequence = CFDataCreateMutable(NULL, 0);
    const uint8_t sequence_tag = 0x30;
    CFDataAppendBytes(sequence, &sequence_tag, 1);
    der_append_length(sequence, (size_t)CFDataGetLength(integers));
    CFDataAppendBytes(sequence, CFDataGetBytePtr(integers), CFDataGetLength(integers));
    CFRelease(integers);
    return sequence;
}
static SecKeyRef rsa_public_key(const uint8_t *modulus, size_t modulus_size, const uint8_t *exponent,
                                size_t exponent_size) {
    CFDataRef der = rsa_public_key_der(modulus, modulus_size, exponent, exponent_size);
    const void *names[2] = { kSecAttrKeyType, kSecAttrKeyClass };
    const void *values[2] = { kSecAttrKeyTypeRSA, kSecAttrKeyClassPublic };
    CFDictionaryRef attributes =
        CFDictionaryCreate(NULL, names, values, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFErrorRef error = NULL;
    SecKeyRef key = SecKeyCreateWithData(der, attributes, &error);
    if (error)
        CFRelease(error);
    CFRelease(attributes);
    CFRelease(der);
    return key;
}

// BCryptImportKeyPair(alg, importKey, blobType, *phKey, input, cbInput, flags): an RSA public key
// (BCRYPT_RSAKEY_BLOB: magic, bit length, exponent size, modulus size, two prime sizes, then the exponent and the
// modulus, both big-endian)
void I_bcrypt_dll_BCryptImportKeyPair(CPU *c) {
    Alg *algorithm = alg_of(A0);
    char *blob_type = wstr(A2);
    uint64_t key_out = A3;
    uint64_t input = AN(4);
    uint32_t input_size = (uint32_t)AN(5);
    if (!algorithm || algorithm->alg != A_RSA || strcmp(blob_type, "RSAPUBLICBLOB")) {
        rt_log("[bcrypt] importing a %s key pair not supported\n", blob_type);
        free(blob_type);
        RET(algorithm ? STATUS_NOT_SUPPORTED : STATUS_INVALID_HANDLE);
        return;
    }
    free(blob_type);
    const uint32_t header_size = 24;
    if (input_size < header_size || rd32(input) != BCRYPT_RSAPUBLIC_MAGIC) {
        RET(STATUS_INVALID_PARAMETER);
        return;
    }
    uint32_t exponent_size = rd32(input + 8);
    uint32_t modulus_size = rd32(input + 12);
    if ((uint64_t)header_size + exponent_size + modulus_size > input_size) {
        RET(STATUS_INVALID_PARAMETER);
        return;
    }
    const uint8_t *exponent = PTR(input + header_size);
    const uint8_t *modulus = exponent + exponent_size;
    SecKeyRef public_key = rsa_public_key(modulus, modulus_size, exponent, exponent_size);
    if (!public_key) {
        rt_log("[bcrypt] the Security framework refused a %u-bit RSA key\n", rd32(input + 4));
        RET(STATUS_INVALID_PARAMETER);
        return;
    }
    RsaKey *key = calloc(1, sizeof *key);
    key->magic = MAGIC_RSA_KEY;
    key->key = public_key;
    wr64(key_out, G(key));
    RET(STATUS_SUCCESS);
}

// The Security framework's algorithm for a padding and the hash named in its padding info; NULL if there's none.
// Its PSS checks take a salt as long as the hash, as nearly every signer uses.
static SecKeyAlgorithm rsa_algorithm(uint32_t padding, const char *hash_name, uint32_t salt_size) {
    if (padding == BCRYPT_PAD_PKCS1) {
        if (!*hash_name)
            return kSecKeyAlgorithmRSASignatureDigestPKCS1v15Raw;
        if (!strcasecmp(hash_name, "SHA1"))
            return kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA1;
        if (!strcasecmp(hash_name, "SHA256"))
            return kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA256;
        if (!strcasecmp(hash_name, "SHA384"))
            return kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA384;
        if (!strcasecmp(hash_name, "SHA512"))
            return kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA512;
    }
    if (padding == BCRYPT_PAD_PSS) {
        if (!strcasecmp(hash_name, "SHA1") && salt_size == 20)
            return kSecKeyAlgorithmRSASignatureDigestPSSSHA1;
        if (!strcasecmp(hash_name, "SHA256") && salt_size == 32)
            return kSecKeyAlgorithmRSASignatureDigestPSSSHA256;
        if (!strcasecmp(hash_name, "SHA384") && salt_size == 48)
            return kSecKeyAlgorithmRSASignatureDigestPSSSHA384;
        if (!strcasecmp(hash_name, "SHA512") && salt_size == 64)
            return kSecKeyAlgorithmRSASignatureDigestPSSSHA512;
    }
    return NULL;
}

// BCryptVerifySignature(key, paddingInfo, hash, cbHash, signature, cbSignature, flags): paddingInfo is
// BCRYPT_PKCS1_PADDING_INFO { hash name } or BCRYPT_PSS_PADDING_INFO { hash name, salt size }
void I_bcrypt_dll_BCryptVerifySignature(CPU *c) {
    RsaKey *key = rsa_key_of(A0);
    uint64_t padding_info = A1;
    uint64_t hash = A2;
    uint32_t hash_size = (uint32_t)A3;
    uint64_t signature = AN(4);
    uint32_t signature_size = (uint32_t)AN(5);
    uint32_t padding = (uint32_t)AN(6) & (BCRYPT_PAD_PKCS1 | BCRYPT_PAD_PSS);
    if (!key) {
        RET(STATUS_INVALID_HANDLE);
        return;
    }
    char *hash_name = padding_info ? wstr(rd64(padding_info)) : strdup("");
    uint32_t salt_size = padding == BCRYPT_PAD_PSS && padding_info ? rd32(padding_info + 8) : 0;
    SecKeyAlgorithm algorithm = rsa_algorithm(padding, hash_name, salt_size);
    if (!algorithm) {
        rt_log("[bcrypt] RSA signature with padding 0x%x, hash %s, salt %u not supported\n", padding, hash_name,
               salt_size);
        free(hash_name);
        RET(STATUS_NOT_SUPPORTED);
        return;
    }
    free(hash_name);
    CFDataRef signed_hash = CFDataCreate(NULL, PTR(hash), hash_size);
    CFDataRef signature_data = CFDataCreate(NULL, PTR(signature), signature_size);
    Boolean valid = SecKeyVerifySignature(key->key, algorithm, signed_hash, signature_data, NULL);
    CFRelease(signed_hash);
    CFRelease(signature_data);
    RET(valid ? STATUS_SUCCESS : STATUS_INVALID_SIGNATURE);
}
