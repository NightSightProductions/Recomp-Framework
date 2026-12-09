"""The shared IR of the translators (win64, win32, mac32): an x86 instruction is lifted once to target-independent
statements, then emitted as C in the target's conventions.

  nodes.py     the IR: locations (registers, memory, flags, XMM, MMX and x87 registers, temporaries), expressions,
               statements
  lift.py      capstone instructions -> IR: the semantics of each instruction
  lift_bits.py, lift_flags.py, lift_atomics.py, lift_sse.py, lift_sse_packed.py, lift_mmx.py, lift_x87.py
               the same for the bit instructions, the flag instructions, the atomics, SSE, packed SSE, MMX (through
               the SSE lifts) and x87
  lift_common.py  the 32 and 64-bit machines (their registers and stack), and small expression helpers
  errors.py    NotLifted, for what the lifter doesn't cover
  emit_c.py    IR -> C, given a target that spells the guest state
  c_target.py  what the targets spell alike (win32, mac32 and win64 subclass it), and translate(), the
               translators' entry to the IR

A translator uses it only when asked to (recomp_w32.py, recomp32.py and recomp64.py --ir: RECOMP_IR=1 in a game's
Makefile); for an instruction the IR or its target doesn't cover yet, it uses its own code. While the IR grows, the
default output is unchanged.
"""
