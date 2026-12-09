"""The i386 registers, operand sizes and condition codes, as the generated C spells them."""
import re

GPRS = ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"]
# the 16-bit and 8-bit registers, and the 32-bit register that holds each
WORD_REGISTERS = {register[1:]: register for register in GPRS}
LOW_BYTE_REGISTERS = {"al": "eax", "cl": "ecx", "dl": "edx", "bl": "ebx"}
HIGH_BYTE_REGISTERS = {"ah": "eax", "ch": "ecx", "dh": "edx", "bh": "ebx"}

UNSIGNED = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t", 8: "uint64_t"}
SIGNED = {1: "int8_t", 2: "int16_t", 4: "int32_t", 8: "int64_t"}
SIZE_MASK = {1: "0xFFu", 2: "0xFFFFu", 4: "0xFFFFFFFFu"}

# condition-code suffixes (jcc, setcc, cmovcc) as C expressions of the flag variables
CONDITIONS = {"e": "zf", "ne": "!zf", "b": "cf", "ae": "!cf", "be": "(cf|zf)", "a": "(!cf&&!zf)",
              "l": "(sf!=of)", "ge": "(sf==of)", "le": "(zf||sf!=of)", "g": "(!zf&&sf==of)",
              "s": "sf", "ns": "!sf", "p": "pf", "np": "!pf", "o": "of", "no": "!of"}
CONDITION_ALIASES = {"z": "e", "nz": "ne", "c": "b", "nae": "b", "nb": "ae", "nc": "ae", "na": "be",
                     "nbe": "a", "nge": "l", "nl": "ge", "ng": "le", "nle": "g", "pe": "p", "po": "np"}

# instructions after which the flow doesn't continue to the next instruction
FLOW_ENDS = ("ret", "jmp", "ud2", "hlt", "retf", "ljmp")


def ends_flow(mnemonic):
    return mnemonic in FLOW_ENDS or mnemonic.startswith("ret")


def cname(name):
    """A symbol name made into a C identifier."""
    return re.sub(r"[^A-Za-z0-9_]", "_", name)


class Unsupported(Exception):
    """An instruction or operand the translator has no C for: the instruction becomes a bad_insn call."""
