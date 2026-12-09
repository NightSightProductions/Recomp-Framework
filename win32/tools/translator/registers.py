"""i386 registers, operand sizes and condition codes, as the generated C names them."""
import re

from pe32 import dll_key


class Unsupported(Exception):
    """An instruction (or operand) the translator can't translate: it becomes a bad_insn() call."""


def cname(name):
    """A C identifier made from a name (any other character becomes _)."""
    return re.sub(r"[^A-Za-z0-9_]", "_", name)


def import_symbol(full):
    """The C name of an import: 'KERNEL32.dll!CreateFileA' -> 'kernel32_CreateFileA', 'XINPUT1_4.dll!#3' ->
    'xinput1_4_ord3'."""
    dll, name = full.split("!", 1)
    if name.startswith("#"):
        name = "ord%s" % name[1:]
    return cname("%s_%s" % (dll_key(dll), name))


# ---------------- registers ----------------

# The eight general-purpose registers, as the CPU struct names them (C.eax, ... C.edi).
GPRS = ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"]

# Every name of a general-purpose register or a part of one -> (the 32-bit register, size in bytes, whether it is
# bits 8-15: ah, ch, dh, bh).
REG = {}
for name in GPRS:
    REG[name] = (name, 4, False)
for name, full in zip(["ax", "cx", "dx", "bx", "sp", "bp", "si", "di"], GPRS):
    REG[name] = (full, 2, False)
for name, full in zip(["al", "cl", "dl", "bl"], GPRS):
    REG[name] = (full, 1, False)
for name, full in zip(["ah", "ch", "dh", "bh"], GPRS):
    REG[name] = (full, 1, True)

# the accumulator of each operand size
ACCUMULATOR = {1: "al", 2: "ax", 4: "eax"}

# ---------------- operand sizes (in bytes) ----------------

UNSIGNED = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t", 8: "uint64_t"}
SIGNED = {1: "int8_t", 2: "int16_t", 4: "int32_t", 8: "int64_t"}
SIZE_MASK = {1: "0xFFu", 2: "0xFFFFu", 4: "0xFFFFFFFFu", 8: "0xFFFFFFFFFFFFFFFFull"}
SIZE_BITS = {1: 8, 2: 16, 4: 32, 8: 64}
# guest memory accessors (cpu32.h)
LOAD = {1: "rd8", 2: "rd16", 4: "rd32", 8: "rd64"}
STORE = {1: "wr8", 2: "wr16", 4: "wr32", 8: "wr64"}
ADDRESS_MASK = 0xFFFFFFFF

# ---------------- condition codes ----------------

# jcc / setcc / cmovcc suffix -> the condition in C, on the function's flag variables (cf, zf, sf, of, and pr: the
# low byte of the last result, whose parity is PF)
CONDITIONS = {
    "o": "of", "no": "!of",
    "b": "cf", "c": "cf", "nae": "cf",
    "ae": "!cf", "nb": "!cf", "nc": "!cf",
    "e": "zf", "z": "zf",
    "ne": "!zf", "nz": "!zf",
    "be": "(cf||zf)", "na": "(cf||zf)",
    "a": "(!cf&&!zf)", "nbe": "(!cf&&!zf)",
    "s": "sf", "ns": "!sf",
    "p": "parity8(pr)", "pe": "parity8(pr)",
    "np": "!parity8(pr)", "po": "!parity8(pr)",
    "l": "(sf!=of)", "nge": "(sf!=of)",
    "ge": "(sf==of)", "nl": "(sf==of)",
    "le": "(zf||sf!=of)", "ng": "(zf||sf!=of)",
    "g": "(!zf&&sf==of)", "nle": "(!zf&&sf==of)",
}

# imports that never return: a call to one ends the block
NORETURN_IMPORTS = {"ExitProcess", "TerminateProcess", "FatalExit", "_exit", "exit", "abort", "terminate",
                    "_invoke_watson", "_invalid_parameter_noinfo_noreturn", "_CxxThrowException",
                    "RaiseException__noreturn"}
