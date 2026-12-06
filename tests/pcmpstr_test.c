// Differential test of the SSE4.2 string-compare helper (runtime/cpu.h: rt_pcmpstr) against the real instructions.
// The same source is built twice: for x86_64 (the real pcmpistri/pcmpestri/pcmpistrm/pcmpestrm through intrinsics, run
// under Rosetta) and for arm64 (the helper). Both print every result for all 128 control bytes on random inputs
// with short strings (embedded zeros) and random explicit lengths; the outputs must be identical.
//   clang -O1 -arch x86_64 -msse4.2 -Iruntime tests/pcmpstr_test.c -o /tmp/pcs_x86 && /tmp/pcs_x86 > x86.txt
//   clang -O1 -arch arm64 -Iruntime tests/pcmpstr_test.c -o /tmp/pcs_arm && /tmp/pcs_arm > arm.txt
//   cmp x86.txt arm.txt
#include <stdio.h>
#include <stdint.h>
#include <string.h>

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint64_t next(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

// inputs that exercise every case: small alphabets (so matches happen), zeros at random places (implicit lengths)
static void fill(uint8_t *p) {
    int kind = (int)(next() % 4);
    for (int i = 0; i < 16; i++) {
        uint8_t v = kind == 0 ? (uint8_t)next() : kind == 1 ? (uint8_t)('a' + next() % 4) : (uint8_t)(0x7e + next() % 4);
        if (kind == 3) v = (uint8_t)(next() % 3);   // many zeros and tiny values
        p[i] = v;
    }
    if (next() % 3 == 0) p[next() % 16] = 0;
}

#if defined(__x86_64__)
#include <nmmintrin.h>
#define ONE(imm) case imm: { \
    __m128i A = _mm_loadu_si128((const __m128i *)a), B = _mm_loadu_si128((const __m128i *)b); \
    ii = (uint32_t)_mm_cmpistri(A, B, imm); \
    fi = (uint32_t)(_mm_cmpistrc(A, B, imm) | _mm_cmpistrz(A, B, imm) << 1 | _mm_cmpistrs(A, B, imm) << 2 | _mm_cmpistro(A, B, imm) << 3); \
    _mm_storeu_si128((__m128i *)mi, _mm_cmpistrm(A, B, imm)); \
    ie = (uint32_t)_mm_cmpestri(A, la, B, lb, imm); \
    fe = (uint32_t)(_mm_cmpestrc(A, la, B, lb, imm) | _mm_cmpestrz(A, la, B, lb, imm) << 1 | \
                    _mm_cmpestrs(A, la, B, lb, imm) << 2 | _mm_cmpestro(A, la, B, lb, imm) << 3); \
    _mm_storeu_si128((__m128i *)me, _mm_cmpestrm(A, la, B, lb, imm)); \
    break; }
#define R8(b) ONE(b) ONE(b + 1) ONE(b + 2) ONE(b + 3) ONE(b + 4) ONE(b + 5) ONE(b + 6) ONE(b + 7)
static void run(int imm, const uint8_t *a, const uint8_t *b, int la, int lb,
                uint32_t *rs) {
    uint32_t ii = 0, fi = 0, ie = 0, fe = 0; uint8_t mi[16], me[16];
    switch (imm) { R8(0) R8(8) R8(16) R8(24) R8(32) R8(40) R8(48) R8(56) R8(64) R8(72) R8(80) R8(88) R8(96) R8(104) R8(112) R8(120) }
    rs[0] = ii; rs[1] = fi; rs[2] = ie; rs[3] = fe;
    memcpy(rs + 4, mi, 16); memcpy(rs + 8, me, 16);
}
#else
#include "cpu.h"
static void run(int imm, const uint8_t *a, const uint8_t *b, int la, int lb, uint32_t *rs) {
    XMM A, B; memcpy(&A, a, 16); memcpy(&B, b, 16);
    uint32_t fi, fe;
    uint32_t ri = rt_pcmpstr(A, B, 1, 0, 0, (uint32_t)imm, &fi);
    uint32_t re = rt_pcmpstr(A, B, 0, la, lb, (uint32_t)imm, &fe);
    rs[0] = rt_pcmpstr_index(ri, (uint32_t)imm); rs[1] = fi;
    rs[2] = rt_pcmpstr_index(re, (uint32_t)imm); rs[3] = fe;
    XMM mi = rt_pcmpstr_mask(ri, (uint32_t)imm), me = rt_pcmpstr_mask(re, (uint32_t)imm);
    memcpy(rs + 4, &mi, 16); memcpy(rs + 8, &me, 16);
}
#endif

int main(void) {
    uint8_t a[16], b[16]; uint32_t rs[12];
    for (int t = 0; t < 4000; t++) {
        fill(a); fill(b);
        int la = (int)(next() % 40) - 20, lb = (int)(next() % 40) - 20;   // negative and over-long lengths too
        for (int imm = 0; imm < 128; imm++) {
            run(imm, a, b, la, lb, rs);
            printf("%d %02x %d %d:", t, imm, la, lb);
            for (int k = 0; k < 12; k++) printf(" %08x", rs[k]);
            printf("\n");
        }
    }
    return 0;
}
