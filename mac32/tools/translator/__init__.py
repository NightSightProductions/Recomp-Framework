"""The mac32 translator: i386 Mach-O functions -> C operating on the guest CPU state (see mac32/runtime/rt.h).

  program.py        the whole program: the image, the range to translate, HLE replacements, C++ EH tables
  codegen.py        FuncGen: one function's C, and which family translates each instruction
  function_body.py  which instructions a function has, and its switch tables (absolute and PIC)
  registers.py      register names, operand sizes and condition codes
  operands.py      registers, memory operands and flags as C expressions
  control.py        calls, jumps and tail calls
  integer.py        moves, arithmetic, shifts, bit operations, flags
  strings.py        movs/stos/lods/scas/cmps, with and without rep
  atomics.py        lock-prefixed instructions and cmpxchg8b
  sse_scalar.py     scalar float and double SSE
  sse_packed.py     packed SSE: moves, lanes, shuffles, packs, shifts
  mmx.py            the 64-bit mm registers
  x87.py            the x87 instructions gcc emits for float returns and conversions
  postpasses.py     rewrites of the finished C
"""
