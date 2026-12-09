// Differential test of the SSE4.2 string-compare helper (runtime/cpu.h: rt_pcmpstr) against the real instructions.
// The same source is built twice: for x86_64 (the real pcmpistri/pcmpestri/pcmpistrm/pcmpestrm through intrinsics,
// run under Rosetta) and for arm64 (the helper). Both print every result for all 128 control bytes on random inputs
// with short strings (embedded zeros) and random explicit lengths; the outputs must be identical.
//   clang -O1 -arch x86_64 -msse4.2 -Iwin64/runtime tests/pcmpstr_test.c -o /tmp/pcs_x86 && /tmp/pcs_x86 > x86.txt
//   clang -O1 -arch arm64 -Iwin64/runtime tests/pcmpstr_test.c -o /tmp/pcs_arm && /tmp/pcs_arm > arm.txt
//   cmp x86.txt arm.txt
#include <stdio.h>
#include <stdint.h>
#include <string.h>

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint64_t next(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

// inputs that exercise every case: small alphabets (so matches happen), zeros at random places (implicit lengths)
static void fill(uint8_t *bytes) {
    int kind = (int)(next() % 4);
    for (int i = 0; i < 16; i++) {
        uint8_t value;
        if (kind == 0)
            value = (uint8_t)next();
        else if (kind == 1)
            value = (uint8_t)('a' + next() % 4);
        else
            value = (uint8_t)(0x7e + next() % 4);
        if (kind == 3)
            value = (uint8_t)(next() % 3);   // many zeros and tiny values
        bytes[i] = value;
    }
    if (next() % 3 == 0)
        bytes[next() % 16] = 0;
}

// results[]: index and flags (CF, ZF << 1, SF << 2, OF << 3) with implicit lengths, then with explicit lengths, then
// the implicit-length mask (4 words) and the explicit-length mask (4 words)
#if defined(__x86_64__)
#include <nmmintrin.h>
#define ONE(imm)                                                                                                       \
    case imm: {                                                                                                        \
        __m128i A = _mm_loadu_si128((const __m128i *)a);                                                               \
        __m128i B = _mm_loadu_si128((const __m128i *)b);                                                               \
        index_implicit = (uint32_t)_mm_cmpistri(A, B, imm);                                                            \
        flags_implicit = (uint32_t)(_mm_cmpistrc(A, B, imm) | _mm_cmpistrz(A, B, imm) << 1                             \
                                    | _mm_cmpistrs(A, B, imm) << 2 | _mm_cmpistro(A, B, imm) << 3);                    \
        _mm_storeu_si128((__m128i *)mask_implicit, _mm_cmpistrm(A, B, imm));                                           \
        index_explicit = (uint32_t)_mm_cmpestri(A, length_a, B, length_b, imm);                                        \
        flags_explicit = (uint32_t)(_mm_cmpestrc(A, length_a, B, length_b, imm)                                        \
                                    | _mm_cmpestrz(A, length_a, B, length_b, imm) << 1                                 \
                                    | _mm_cmpestrs(A, length_a, B, length_b, imm) << 2                                 \
                                    | _mm_cmpestro(A, length_a, B, length_b, imm) << 3);                               \
        _mm_storeu_si128((__m128i *)mask_explicit, _mm_cmpestrm(A, length_a, B, length_b, imm));                      \
        break;                                                                                                         \
    }
#define EIGHT(first)                                                                                                   \
    ONE(first) ONE(first + 1) ONE(first + 2) ONE(first + 3) ONE(first + 4) ONE(first + 5) ONE(first + 6) ONE(first + 7)
// the instructions take the control byte as an immediate: one case for each of the 128
static void run(int imm, const uint8_t *a, const uint8_t *b, int length_a, int length_b, uint32_t *results) {
    uint32_t index_implicit = 0;
    uint32_t flags_implicit = 0;
    uint32_t index_explicit = 0;
    uint32_t flags_explicit = 0;
    uint8_t mask_implicit[16];
    uint8_t mask_explicit[16];
    switch (imm) {
        EIGHT(0) EIGHT(8) EIGHT(16) EIGHT(24) EIGHT(32) EIGHT(40) EIGHT(48) EIGHT(56)
        EIGHT(64) EIGHT(72) EIGHT(80) EIGHT(88) EIGHT(96) EIGHT(104) EIGHT(112) EIGHT(120)
    }
    results[0] = index_implicit;
    results[1] = flags_implicit;
    results[2] = index_explicit;
    results[3] = flags_explicit;
    memcpy(results + 4, mask_implicit, 16);
    memcpy(results + 8, mask_explicit, 16);
}
#else
#include "cpu.h"
static void run(int imm, const uint8_t *a, const uint8_t *b, int length_a, int length_b, uint32_t *results) {
    XMM A;
    XMM B;
    memcpy(&A, a, 16);
    memcpy(&B, b, 16);
    uint32_t flags_implicit;
    uint32_t flags_explicit;
    uint32_t result_implicit = rt_pcmpstr(A, B, 1, 0, 0, (uint32_t)imm, &flags_implicit);
    uint32_t result_explicit = rt_pcmpstr(A, B, 0, length_a, length_b, (uint32_t)imm, &flags_explicit);
    results[0] = rt_pcmpstr_index(result_implicit, (uint32_t)imm);
    results[1] = flags_implicit;
    results[2] = rt_pcmpstr_index(result_explicit, (uint32_t)imm);
    results[3] = flags_explicit;
    XMM mask_implicit = rt_pcmpstr_mask(result_implicit, (uint32_t)imm);
    XMM mask_explicit = rt_pcmpstr_mask(result_explicit, (uint32_t)imm);
    memcpy(results + 4, &mask_implicit, 16);
    memcpy(results + 8, &mask_explicit, 16);
}
#endif

int main(void) {
    uint8_t a[16];
    uint8_t b[16];
    uint32_t results[12];
    for (int t = 0; t < 4000; t++) {
        fill(a);
        fill(b);
        // negative and over-long lengths too
        int length_a = (int)(next() % 40) - 20;
        int length_b = (int)(next() % 40) - 20;
        for (int imm = 0; imm < 128; imm++) {
            run(imm, a, b, length_a, length_b, results);
            printf("%d %02x %d %d:", t, imm, length_a, length_b);
            for (int k = 0; k < 12; k++)
                printf(" %08x", results[k]);
            printf("\n");
        }
    }
    return 0;
}
