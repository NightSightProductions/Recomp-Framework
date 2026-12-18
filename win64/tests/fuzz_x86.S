// x86-64 trampoline for the instruction fuzzer: run_snippet(State *s, void *code)
// State: 16 GPRs (rax rcx rdx rbx rsp rbp rsi rdi r8-r15; rsp ignored) at 0, xmm0-15 at 128, and with -DAVX the
// upper halves of ymm0-15 at 384.
    .text
    .globl _run_snippet
_run_snippet:
    push %rbx
    push %rbp
    push %r12
    push %r13
    push %r14
    push %r15
    mov %rdi, g_state(%rip)
    mov %rsi, g_code(%rip)
    movdqu 128(%rdi), %xmm0
    movdqu 144(%rdi), %xmm1
    movdqu 160(%rdi), %xmm2
    movdqu 176(%rdi), %xmm3
    movdqu 192(%rdi), %xmm4
    movdqu 208(%rdi), %xmm5
    movdqu 224(%rdi), %xmm6
    movdqu 240(%rdi), %xmm7
    movdqu 256(%rdi), %xmm8
    movdqu 272(%rdi), %xmm9
    movdqu 288(%rdi), %xmm10
    movdqu 304(%rdi), %xmm11
    movdqu 320(%rdi), %xmm12
    movdqu 336(%rdi), %xmm13
    movdqu 352(%rdi), %xmm14
    movdqu 368(%rdi), %xmm15
#ifdef AVX
    vinsertf128 $1, 384(%rdi), %ymm0, %ymm0
    vinsertf128 $1, 400(%rdi), %ymm1, %ymm1
    vinsertf128 $1, 416(%rdi), %ymm2, %ymm2
    vinsertf128 $1, 432(%rdi), %ymm3, %ymm3
    vinsertf128 $1, 448(%rdi), %ymm4, %ymm4
    vinsertf128 $1, 464(%rdi), %ymm5, %ymm5
    vinsertf128 $1, 480(%rdi), %ymm6, %ymm6
    vinsertf128 $1, 496(%rdi), %ymm7, %ymm7
    vinsertf128 $1, 512(%rdi), %ymm8, %ymm8
    vinsertf128 $1, 528(%rdi), %ymm9, %ymm9
    vinsertf128 $1, 544(%rdi), %ymm10, %ymm10
    vinsertf128 $1, 560(%rdi), %ymm11, %ymm11
    vinsertf128 $1, 576(%rdi), %ymm12, %ymm12
    vinsertf128 $1, 592(%rdi), %ymm13, %ymm13
    vinsertf128 $1, 608(%rdi), %ymm14, %ymm14
    vinsertf128 $1, 624(%rdi), %ymm15, %ymm15
#endif
    pushq $0x206                 // flags as the translated code starts them: all clear, PF set
    popfq
    mov 0(%rdi), %rax
    mov 8(%rdi), %rcx
    mov 16(%rdi), %rdx
    mov 24(%rdi), %rbx
    mov 40(%rdi), %rbp
    mov 48(%rdi), %rsi
    mov 64(%rdi), %r8
    mov 72(%rdi), %r9
    mov 80(%rdi), %r10
    mov 88(%rdi), %r11
    mov 96(%rdi), %r12
    mov 104(%rdi), %r13
    mov 112(%rdi), %r14
    mov 120(%rdi), %r15
    mov 56(%rdi), %rdi
    call *g_code(%rip)
    push %rdi
    mov g_state(%rip), %rdi
    mov %rax, 0(%rdi)
    pop %rax
    mov %rax, 56(%rdi)
    mov %rcx, 8(%rdi)
    mov %rdx, 16(%rdi)
    mov %rbx, 24(%rdi)
    mov %rbp, 40(%rdi)
    mov %rsi, 48(%rdi)
    mov %r8, 64(%rdi)
    mov %r9, 72(%rdi)
    mov %r10, 80(%rdi)
    mov %r11, 88(%rdi)
    mov %r12, 96(%rdi)
    mov %r13, 104(%rdi)
    mov %r14, 112(%rdi)
    mov %r15, 120(%rdi)
    movdqu %xmm0, 128(%rdi)
    movdqu %xmm1, 144(%rdi)
    movdqu %xmm2, 160(%rdi)
    movdqu %xmm3, 176(%rdi)
    movdqu %xmm4, 192(%rdi)
    movdqu %xmm5, 208(%rdi)
    movdqu %xmm6, 224(%rdi)
    movdqu %xmm7, 240(%rdi)
    movdqu %xmm8, 256(%rdi)
    movdqu %xmm9, 272(%rdi)
    movdqu %xmm10, 288(%rdi)
    movdqu %xmm11, 304(%rdi)
    movdqu %xmm12, 320(%rdi)
    movdqu %xmm13, 336(%rdi)
    movdqu %xmm14, 352(%rdi)
    movdqu %xmm15, 368(%rdi)
#ifdef AVX
    vextractf128 $1, %ymm0, 384(%rdi)
    vextractf128 $1, %ymm1, 400(%rdi)
    vextractf128 $1, %ymm2, 416(%rdi)
    vextractf128 $1, %ymm3, 432(%rdi)
    vextractf128 $1, %ymm4, 448(%rdi)
    vextractf128 $1, %ymm5, 464(%rdi)
    vextractf128 $1, %ymm6, 480(%rdi)
    vextractf128 $1, %ymm7, 496(%rdi)
    vextractf128 $1, %ymm8, 512(%rdi)
    vextractf128 $1, %ymm9, 528(%rdi)
    vextractf128 $1, %ymm10, 544(%rdi)
    vextractf128 $1, %ymm11, 560(%rdi)
    vextractf128 $1, %ymm12, 576(%rdi)
    vextractf128 $1, %ymm13, 592(%rdi)
    vextractf128 $1, %ymm14, 608(%rdi)
    vextractf128 $1, %ymm15, 624(%rdi)
#endif
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbp
    pop %rbx
    ret
    .data
g_state: .quad 0
g_code: .quad 0
