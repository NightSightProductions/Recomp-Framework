"""Flags that a jump carries into another function.

A function's flags are locals of its C function (codegen.py), so they don't survive a jump to another function. For
a call that is right: no caller leaves flags for the function it calls. But MSVC moves a function's rare paths out of
line, and a cold block can end by setting the flags and jumping back into the hot code at an instruction that reads
them (`test rax, rax; jmp back`, back being a `sete al; ret`). When discovery makes that address a function start of
its own, the flags have to go with the jump: a jump to an entry that reads a flag before it sets one stores the flags
in the CPU (C.carried_*), and that entry loads them.

Opt-in per game (recomp64.py --carry-flags, RECOMP_CARRY_FLAGS=1 in the game's Makefile): it changes the generated C
of every function such an entry starts.
"""
from capstone import x86 as X

from .function_body import ends_path, MAX_INSTRUCTION_BYTES

# each flag the translation keeps (pr stands for PF): the capstone bit for reading it, and the bits for setting it
FLAG_EFFECTS = {
    "cf": (X.X86_EFLAGS_TEST_CF,
           X.X86_EFLAGS_MODIFY_CF | X.X86_EFLAGS_SET_CF | X.X86_EFLAGS_RESET_CF | X.X86_EFLAGS_UNDEFINED_CF),
    "zf": (X.X86_EFLAGS_TEST_ZF,
           X.X86_EFLAGS_MODIFY_ZF | X.X86_EFLAGS_SET_ZF | X.X86_EFLAGS_RESET_ZF | X.X86_EFLAGS_UNDEFINED_ZF),
    "sf": (X.X86_EFLAGS_TEST_SF,
           X.X86_EFLAGS_MODIFY_SF | X.X86_EFLAGS_SET_SF | X.X86_EFLAGS_RESET_SF | X.X86_EFLAGS_UNDEFINED_SF),
    "of": (X.X86_EFLAGS_TEST_OF,
           X.X86_EFLAGS_MODIFY_OF | X.X86_EFLAGS_SET_OF | X.X86_EFLAGS_RESET_OF | X.X86_EFLAGS_UNDEFINED_OF),
    "pr": (X.X86_EFLAGS_TEST_PF,
           X.X86_EFLAGS_MODIFY_PF | X.X86_EFLAGS_SET_PF | X.X86_EFLAGS_RESET_PF | X.X86_EFLAGS_UNDEFINED_PF),
}
# how far from a function's start to look for a flag it reads
ENTRY_SCAN_INSTRUCTIONS = 32

STORE_FLAGS = "C.carried_cf = cf; C.carried_zf = zf; C.carried_sf = sf; C.carried_of = of; C.carried_pr = pr;"
LOAD_FLAGS = "cf = C.carried_cf; zf = C.carried_zf; sf = C.carried_sf; of = C.carried_of; pr = C.carried_pr;"


def reads_flags_on_entry(tr, address):
    """Whether the function at address reads a flag before setting it, on the straight path from its start (always
    False unless the game carries flags)."""
    if not tr.carry_flags:
        return False
    if address not in tr.flag_reading_entries:
        tr.flag_reading_entries[address] = scan_entry(tr, address)
    return tr.flag_reading_entries[address]


def scan_entry(tr, address):
    low, high = tr.regions[address][0]
    flags_not_set = set(FLAG_EFFECTS)
    for _ in range(ENTRY_SCAN_INSTRUCTIONS):
        if not low <= address < high:
            return False
        code = tr.pe.read(address, min(MAX_INSTRUCTION_BYTES, high - address))
        instruction = next(tr.md.disasm(code, address, 1), None)
        if instruction is None:
            return False
        for flag in flags_not_set:
            read_bit, _ = FLAG_EFFECTS[flag]
            if instruction.eflags & read_bit:
                return True
        for flag in list(flags_not_set):
            _, set_bits = FLAG_EFFECTS[flag]
            if instruction.eflags & set_bits:
                flags_not_set.discard(flag)
        if not flags_not_set:
            return False
        # after a call the flags are the callee's; on a path that ends, nothing here reads them
        if instruction.mnemonic == "call" or ends_path(instruction.mnemonic):
            return False
        address += instruction.size
    return False
