"""x86-64 registers, operand sizes and condition codes, as the generated C names them."""
import re


class Unsupported(Exception):
    """An instruction (or operand) the translator can't translate: it becomes a bad_insn() call."""


def cname(name):
    """A C identifier made from an import or module name (KERNEL32.dll!Sleep -> KERNEL32_dll_Sleep)."""
    return re.sub(r"[^A-Za-z0-9_]", "_", name)


# ---------------- registers ----------------

# The 16 general-purpose registers, as the CPU struct names them (C.rax, ... C.r15).
GPR64 = ["rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi"] + ["r%d" % i for i in range(8, 16)]

# Every name of a general-purpose register or a part of one -> (the 64-bit register, size in bytes, whether it is
# bits 8-15: ah, ch, dh, bh).
REG = {}
for name in GPR64:
    REG[name] = (name, 8, False)
for name, full in zip(["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"], GPR64):
    REG[name] = (full, 4, False)
for name, full in zip(["ax", "cx", "dx", "bx", "sp", "bp", "si", "di"], GPR64):
    REG[name] = (full, 2, False)
for name, full in zip(["al", "cl", "dl", "bl", "spl", "bpl", "sil", "dil"], GPR64):
    REG[name] = (full, 1, False)
for name, full in zip(["ah", "ch", "dh", "bh"], GPR64[:4]):
    REG[name] = (full, 1, True)
for i in range(8, 16):
    REG["r%dd" % i] = ("r%d" % i, 4, False)
    REG["r%dw" % i] = ("r%d" % i, 2, False)
    REG["r%db" % i] = ("r%d" % i, 1, False)

# ---------------- operand sizes (in bytes) ----------------

UNSIGNED = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t", 8: "uint64_t"}
SIGNED = {1: "int8_t", 2: "int16_t", 4: "int32_t", 8: "int64_t"}
SIZE_MASK = {1: "0xFFu", 2: "0xFFFFu", 4: "0xFFFFFFFFu", 8: "0xFFFFFFFFFFFFFFFFull"}
SIZE_BITS = {1: 8, 2: 16, 4: 32, 8: 64}
# guest memory accessors (cpu.h)
LOAD = {1: "rd8", 2: "rd16", 4: "rd32", 8: "rd64"}
STORE = {1: "wr8", 2: "wr16", 4: "wr32", 8: "wr64"}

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
