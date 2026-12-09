// Instruction fuzzer harness for the win32 translator (see w32_fuzz.py). Built twice: -arch x86_64 -DX86 runs the
// original bytes under Rosetta (win64/tests/fuzz_x86.S); -arch arm64 runs their translation against cpu32.h. Both read
// inputs.bin and write one record per trial: registers, XMM registers and up to 64 changed bytes of the buffer.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <signal.h>
#include <setjmp.h>
#define BUF 0x20000000u
#define BUF_SIZE (1u << 20)
#define WIN (64u << 10)   // the compared window in the middle of the buffer
typedef struct {
    uint64_t gpr[16];
    uint8_t xmm[256];
} State;
// the output record; w32_fuzz.py reads it at fixed offsets
typedef struct {
    uint64_t gpr[16];
    uint8_t xmm[256];
    uint64_t pad;
    uint32_t change_count;   // 0xFFFFFFFF: the snippet faulted
    struct {
        uint32_t offset;
        uint8_t value;
    } __attribute__((packed)) changes[64];
} __attribute__((packed)) Record;
static uint8_t *buffer;
static uint8_t reference[WIN];
// fill the window with xorshift bytes (w32_x87_fuzz.py repeats this to rebuild the memory)
static void fill(uint32_t seed) {
    uint32_t state = seed | 1;
    for (uint32_t i = 0; i < WIN; i++) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        reference[i] = (uint8_t)state;
    }
    memcpy(buffer + BUF_SIZE / 2 - WIN / 2, reference, WIN);
}
static void diffs(Record *record) {
    record->change_count = 0;
    uint8_t *window = buffer + BUF_SIZE / 2 - WIN / 2;
    for (uint32_t i = 0; i < WIN && record->change_count < 64; i++)
        if (window[i] != reference[i]) {
            record->changes[record->change_count].offset = i;
            record->changes[record->change_count].value = window[i];
            record->change_count++;
        }
}
#ifdef X86
void run_snippet(State *state, void *code);
#define CODE_HOST 0x150000000ull
#else
#include "cpu32.h"
extern const gfn fuzz_fns[];
extern const int fuzz_n;
// stand-ins for the runtime functions translated code calls
gfn *rt_fast_tab;
uint32_t rt_fast_lo;
uint32_t rt_fast_n;
void call_ind_slow(CPU *c, uint32_t target) {
    fprintf(stderr, "call_ind 0x%x\n", target);
    exit(2);
}
void bad_insn(CPU *c, uint32_t addr, const char *what) {
    c->eax = 0xBAD1BAD1u;
}
void bad_jump(CPU *c, uint32_t target, uint32_t from) {
    exit(3);
}
void missing_func(CPU *c, uint32_t target, uint32_t from) {
    exit(4);
}
void cpu_cpuid(CPU *c) {
}
void cpu_int(CPU *c, uint32_t addr, int n) {
    exit(5);
}
void unimpl_import(CPU *c, const char *name) {
    exit(6);
}
double sse_round(CPU *c, double v) {
    return __builtin_nearbyint(v);
}
double fpu_round(CPU *c, double v) {
    return __builtin_nearbyint(v);
}
double rd80(uint32_t addr) {
    return 0;
}
void wr80(uint32_t addr, double v) {
}
#define STACK 0x30000000u
#endif
static sigjmp_buf fault_jump;
static void on_fault(int sig) {
    siglongjmp(fault_jump, sig);
}
int main(int argc, char **argv) {
    char path[1024];
    signal(SIGSEGV, on_fault);
    signal(SIGBUS, on_fault);
    signal(SIGILL, on_fault);
    signal(SIGFPE, on_fault);
#ifdef X86
    buffer = mmap((void *)(uintptr_t)BUF, BUF_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
#else
    buffer = mmap((void *)(uintptr_t)(GUEST_BASE + BUF), BUF_SIZE, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    mmap((void *)(uintptr_t)(GUEST_BASE + STACK), 1 << 16, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED,
         -1, 0);
#endif
    if (buffer == MAP_FAILED) {
        perror("buf");
        return 1;
    }
    snprintf(path, sizeof path, "%s/inputs.bin", argv[1]);
    FILE *in = fopen(path, "rb");
    uint32_t test_count;
    uint32_t trial_count;
    uint32_t slot;
    fread(&test_count, 4, 1, in);
    fread(&trial_count, 4, 1, in);
    fread(&slot, 4, 1, in);
#ifdef X86
    snprintf(path, sizeof path, "%s/code.bin", argv[1]);
    FILE *code_file = fopen(path, "rb");
    fseek(code_file, 0, SEEK_END);
    long code_length = ftell(code_file);
    fseek(code_file, 0, SEEK_SET);
    uint8_t *code = mmap((void *)CODE_HOST, (size_t)code_length + 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    fread(code, 1, (size_t)code_length, code_file);
    fclose(code_file);
#endif
    Record record;
    for (uint32_t test = 0; test < test_count; test++)
        for (uint32_t trial = 0; trial < trial_count; trial++) {
            State state;
            uint32_t seed;
            fread(state.gpr, 8, 16, in);
            fread(state.xmm, 1, 256, in);
            fread(&seed, 4, 1, in);
            fill(seed);
            memset(&record, 0, sizeof record);
            if (sigsetjmp(fault_jump, 1)) {
                record.change_count = 0xFFFFFFFFu;
                fwrite(&record, sizeof record, 1, stdout);
                continue;
            }
#ifdef X86
            run_snippet(&state, (void *)(CODE_HOST + (uint64_t)test * slot));
#else
            static CPU c;
            memset(&c, 0, sizeof c);
            uint32_t *registers[8] = { &c.eax, &c.ecx, &c.edx, &c.ebx, &c.esp, &c.ebp, &c.esi, &c.edi };
            for (int i = 0; i < 8; i++)
                *registers[i] = (uint32_t)state.gpr[i];
            memcpy(c.xmm, state.xmm, 128);
            c.mxcsr = 0x1F80;
            c.fcw = 0x27F;
            c.esp = STACK + 0x8000;
            c.esp -= 4;
            wr32(c.esp, 0x1234);   // the return address the snippet's ret pops
            fuzz_fns[test](&c);
            for (int i = 0; i < 8; i++)
                state.gpr[i] = *registers[i];
            memcpy(state.xmm, c.xmm, 128);
#endif
            memset(&record, 0, sizeof record);
            for (int i = 0; i < 8; i++)
                record.gpr[i] = state.gpr[i] & 0xFFFFFFFFu;
            record.gpr[4] = 0;   // esp
            memcpy(record.xmm, state.xmm, 128);
            diffs(&record);
            fwrite(&record, sizeof record, 1, stdout);
        }
    return 0;
}
