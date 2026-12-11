// SPIR-V fixes applied to the game's shaders before they reach the Vulkan driver.
//
// Atomic resets. A common GPU particle simulation pattern (id Tech 6's, for one) resets its indirect draw count with a
// plain store from thread 0 of the dispatch, then every visible particle adds to it with atomicAdd. Only a workgroup
// barrier separates the two, so nothing orders the reset against the atomics of other workgroups. On desktop GPUs the
// store lands first in practice. On Apple GPUs a plain store can reach memory after other workgroups' atomics and wipe
// their counts, so the draws get 0 indices and the particles are never drawn.
// The fix makes such stores atomic: a plain OpStore through an access chain into a buffer variable that the same shader
// also updates with atomics becomes OpAtomicStore (relaxed, at the scope of the shader's own atomics), so it is
// performed at the same point of coherence as the atomicAdds.
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define SPIRV_MAGIC 0x07230203u
#define SPIRV_HEADER_WORDS 5   // magic, version, generator, bound, schema
#define SPIRV_BOUND 3   // the header word holding the id bound

enum {
    OpTypeInt = 21,
    OpTypePointer = 32,
    OpConstant = 43,
    OpVariable = 59,
    OpStore = 62,
    OpAccessChain = 65,
    OpInBoundsAccessChain = 66,
    OpAtomicStore = 228,
    OpAtomicExchange = 229,
    OpAtomicCompareExchange = 230,
    OpAtomicIIncrement = 232,
    OpAtomicXor = 242
};

// Returns a patched copy (malloc'd, *out_words set) or NULL when nothing needed changing. *nfixed counts stores.
uint32_t *spv_fix_atomic_resets(const uint32_t *code, size_t words, size_t *out_words, int *nfixed) {
    *nfixed = 0;
    if (words < SPIRV_HEADER_WORDS || code[0] != SPIRV_MAGIC)
        return NULL;
    uint32_t bound = code[SPIRV_BOUND];
    if (bound > (1u << 22))
        return NULL;
    uint32_t *base = calloc(bound, sizeof *base);   // access chain or variable -> root variable
    uint32_t *ptype = calloc(bound, sizeof *ptype);   // pointer id -> its pointer type id
    uint32_t *pointee = calloc(bound, sizeof *pointee);   // pointer type -> pointee type
    uint32_t *scope = calloc(bound, sizeof *scope);   // root variable -> scope id of its atomics (0: none)
    uint32_t *atype = calloc(bound, sizeof *atype);   // root variable -> result type of its atomics
    uint8_t *isint32 = calloc(bound, 1);
    uint32_t zero = 0;   // an OpConstant 0 of a 32-bit int type, for the semantics
    uint32_t *out = NULL;
    if (!base || !ptype || !pointee || !scope || !atype || !isint32)
        goto done;
    for (size_t i = SPIRV_HEADER_WORDS; i < words;) {
        uint32_t word_count = code[i] >> 16;
        uint32_t op = code[i] & 0xffff;
        if (!word_count || i + word_count > words)
            goto done;
        const uint32_t *inst = code + i;
        if (op == OpTypeInt && word_count >= 4 && inst[1] < bound && inst[2] == 32)
            isint32[inst[1]] = 1;
        else if (op == OpTypePointer && word_count >= 4 && inst[1] < bound)
            pointee[inst[1]] = inst[3];
        else if (op == OpConstant && word_count == 4 && inst[1] < bound && isint32[inst[1]] && inst[3] == 0 && !zero)
            zero = inst[2];
        else if (op == OpVariable && word_count >= 4 && inst[2] < bound) {
            base[inst[2]] = inst[2];
            ptype[inst[2]] = inst[1];
        } else if ((op == OpAccessChain || op == OpInBoundsAccessChain) && word_count >= 4 && inst[2] < bound &&
                   inst[3] < bound) {
            base[inst[2]] = base[inst[3]];
            ptype[inst[2]] = inst[1];
        } else if (op >= OpAtomicExchange && op <= OpAtomicXor && word_count >= 6 && inst[3] < bound) {
            // result type, result, pointer, scope, semantics...
            uint32_t root = base[inst[3]];
            if (root && root < bound) {
                scope[root] = inst[4];
                atype[root] = inst[1];
            }
        }
        i += word_count;
    }
    if (!zero)
        goto done;
    size_t capacity = words + 64;
    size_t out_count = 0;
    out = malloc(capacity * sizeof *out);
    if (!out)
        goto done;
    memcpy(out, code, SPIRV_HEADER_WORDS * sizeof *out);
    out_count = SPIRV_HEADER_WORDS;
    for (size_t i = SPIRV_HEADER_WORDS; i < words;) {
        uint32_t word_count = code[i] >> 16;
        uint32_t op = code[i] & 0xffff;
        const uint32_t *inst = code + i;
        if (out_count + word_count + 2 > capacity) {
            capacity = capacity * 2 + word_count;
            uint32_t *grown = realloc(out, capacity * sizeof *out);
            if (!grown) {
                free(out);
                out = NULL;
                goto done;
            }
            out = grown;
        }
        uint32_t root = (op == OpStore && word_count >= 3 && inst[1] < bound) ? base[inst[1]] : 0;
        if (root && root < bound && root != inst[1] && scope[root] && ptype[inst[1]] < bound &&
            pointee[ptype[inst[1]]] == atype[root]) {
            // OpStore ptr value [memory access] -> OpAtomicStore ptr scope semantics value
            out[out_count++] = (5u << 16) | OpAtomicStore;
            out[out_count++] = inst[1];
            out[out_count++] = scope[root];
            out[out_count++] = zero;
            out[out_count++] = inst[2];
            (*nfixed)++;
        } else {
            memcpy(out + out_count, inst, word_count * sizeof *out);
            out_count += word_count;
        }
        i += word_count;
    }
    if (!*nfixed) {
        free(out);
        out = NULL;
    } else
        *out_words = out_count;
done:
    free(base);
    free(ptype);
    free(pointee);
    free(scope);
    free(atype);
    free(isint32);
    return out;
}
