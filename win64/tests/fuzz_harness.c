// Instruction fuzzer harness (see tests/insn_fuzz.py). Built twice: -arch x86_64 -DX86 runs the original
// instruction bytes under Rosetta; -arch arm64 runs their translation. Both read build/fuzz/inputs.bin and
// write one record per trial: registers, XMM registers, and up to 64 changed bytes of the data buffer. With -DAVX
// (insn_fuzz.py --avx) the upper halves of the ymm registers are set and recorded too.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#define BUF 0x2a0000000ull
#define BUF_SIZE (1u << 20)
#define WIN (64u << 10)              // the randomized window around the middle of the buffer
#define CODE_BASE 0x150000000ull
typedef struct {
    uint64_t gprs[16];
    uint8_t xmms[256];
#ifdef AVX
    uint8_t ymm_highs[256];
#endif
} State;
typedef struct {
    uint64_t gprs[16];
    uint8_t xmms[256];
#ifdef AVX
    uint8_t ymm_highs[256];
#endif
    uint64_t pad;
    uint32_t change_count;   // 0xFFFFFFFF: the trial faulted
    struct {
        uint32_t offset;
        uint8_t value;
    } __attribute__((packed)) changes[64];
} __attribute__((packed)) Rec;
static uint8_t *buf, reference[WIN];
static void fill(uint32_t seed) {
    uint32_t state = seed | 1;
    for (uint32_t i = 0; i < WIN; i++) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        reference[i] = (uint8_t)state;
    }
    memcpy(buf + BUF_SIZE / 2 - WIN / 2, reference, WIN);
}
static void find_changes(Rec *r) {
    r->change_count = 0;
    uint8_t *window = buf + BUF_SIZE / 2 - WIN / 2;
    for (uint32_t i = 0; i < WIN && r->change_count < 64; i++) {
        if (window[i] != reference[i]) {
            r->changes[r->change_count].offset = i;
            r->changes[r->change_count].value = window[i];
            r->change_count++;
        }
    }
    // bytes outside the window should stay zero
    uint8_t *after_window = buf + BUF_SIZE / 2 + WIN / 2;
    for (uint32_t i = 0; i < BUF_SIZE / 2 - WIN / 2 && r->change_count < 64; i += 1) {
        if (buf[i] && r->change_count < 64) {
            r->changes[r->change_count].offset = 0x80000000u | i;
            r->changes[r->change_count].value = buf[i];
            r->change_count++;
            buf[i] = 0;
        }
        if (after_window[i] && r->change_count < 64) {
            r->changes[r->change_count].offset = 0x40000000u | i;
            r->changes[r->change_count].value = after_window[i];
            r->change_count++;
            after_window[i] = 0;
        }
    }
}
#ifdef X86
void run_snippet(State *s, void *code);
#else
#include "cpu.h"
typedef void (*fn_t)(CPU *);
extern const fn_t fuzz_fns[];
extern const int fuzz_n;
// runtime pieces the generated code may reference
void (**rt_fast_tab)(CPU *);
uint64_t rt_fast_lo, rt_fast_n;
void call_ind_slow(CPU *c, uint64_t target) {
    fprintf(stderr, "call_ind\n");
    exit(2);
}
void bad_insn(CPU *c, uint64_t address, const char *what) {
    c->rax = 0xBAD1BAD1BAD1BAD1ull;
}
void bad_jump(CPU *c, uint64_t target, uint64_t from) {
    exit(3);
}
void missing_func(CPU *c, uint64_t target, uint64_t from) {
    exit(4);
}
void cpu_cpuid(CPU *c) {
}
void cpu_syscall_trap(CPU *c, uint64_t address) {
    exit(5);
}
void unimpl_import(CPU *c, const char *name) {
    exit(6);
}
double sse_round(CPU *c, double value) {
    return __builtin_nearbyint(value);
}
double fpu_round(CPU *c, double value) {
    return __builtin_nearbyint(value);
}
double rd80(uint64_t address) {
    return 0;
}
void wr80(uint64_t address, double value) {
}
#endif
#include <signal.h>
#include <unistd.h>
#include <setjmp.h>
static volatile uint32_t current_test;
static sigjmp_buf fault_jump;
// a privileged or garbage instruction: skip the trial
static void on_fault(int sig) {
    siglongjmp(fault_jump, sig);
}
int main(int argc, char **argv) {
    char path[1024];
    signal(SIGSEGV, on_fault);
    signal(SIGBUS, on_fault);
    signal(SIGILL, on_fault);
    signal(SIGFPE, on_fault);
    buf = mmap((void *)BUF, BUF_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    if (buf != (void *)BUF) {
        perror("buf");
        return 1;
    }
    snprintf(path, sizeof path, "%s/inputs.bin", argv[1]);
    FILE *in = fopen(path, "rb");
    uint32_t test_count, trial_count, slot;
    fread(&test_count, 4, 1, in);
    fread(&trial_count, 4, 1, in);
    fread(&slot, 4, 1, in);
#ifdef X86
    snprintf(path, sizeof path, "%s/code.bin", argv[1]);
    FILE *code_file = fopen(path, "rb");
    fseek(code_file, 0, SEEK_END);
    long code_size = ftell(code_file);
    fseek(code_file, 0, SEEK_SET);
    uint8_t *code = mmap((void *)CODE_BASE, (size_t)code_size + 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    fread(code, 1, (size_t)code_size, code_file);
    fclose(code_file);
#else
    static uint8_t stack[1 << 16] __attribute__((aligned(16)));
#endif
    Rec r;
    for (uint32_t t = 0; t < test_count; t++)
        for (uint32_t k = 0; k < trial_count; k++) {
            State s;
            uint32_t seed;
            fread(s.gprs, 8, 16, in);
            fread(s.xmms, 1, 256, in);
#ifdef AVX
            fread(s.ymm_highs, 1, 256, in);
#endif
            fread(&seed, 4, 1, in);
            fill(seed);
            current_test = t;
            memset(&r, 0, sizeof r);
            if (sigsetjmp(fault_jump, 1)) {
                r.change_count = 0xFFFFFFFFu;
                fwrite(&r, sizeof r, 1, stdout);
                continue;
            }
#ifdef X86
            run_snippet(&s, (void *)(CODE_BASE + (uint64_t)t * slot));
#else
            static CPU c;
            memset(&c, 0, sizeof c);
            uint64_t *gpr_fields[16] = { &c.rax, &c.rcx, &c.rdx, &c.rbx, &c.rsp, &c.rbp, &c.rsi, &c.rdi,
                                 &c.r8,  &c.r9,  &c.r10, &c.r11, &c.r12, &c.r13, &c.r14, &c.r15 };
            for (int i = 0; i < 16; i++)
                *gpr_fields[i] = s.gprs[i];
            memcpy(c.xmm, s.xmms, 256);
#ifdef AVX
            memcpy(c.ymmh, s.ymm_highs, 256);
#endif
            c.mxcsr = 0x1F80;
            c.rsp = (uint64_t)(stack + sizeof stack - 64);
            c.rsp -= 8;
            *(uint64_t *)c.rsp = 0x1234;
            fuzz_fns[t](&c);
            for (int i = 0; i < 16; i++)
                s.gprs[i] = *gpr_fields[i];
            memcpy(s.xmms, c.xmm, 256);
#ifdef AVX
            memcpy(s.ymm_highs, c.ymmh, 256);
#endif
#endif
            memset(&r, 0, sizeof r);
            memcpy(r.gprs, s.gprs, sizeof s.gprs);
            r.gprs[4] = 0;
            memcpy(r.xmms, s.xmms, 256);
#ifdef AVX
            memcpy(r.ymm_highs, s.ymm_highs, 256);
#endif
            find_changes(&r);
            fwrite(&r, sizeof r, 1, stdout);
        }
    return 0;
}
