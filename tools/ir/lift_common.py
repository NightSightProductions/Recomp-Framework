"""What the lifter modules share: the machine (32 or 64-bit code), the stack, the flags of an add or a
subtract, and small expression helpers."""
from dataclasses import dataclass

from .nodes import Address, Const, Flag, Memory, Op, Parity, Read, Register, Temp, Write, FLAG_SIZE

GPRS_32 = ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"]

# capstone's name of every general register or part of one -> the Register it is
REGISTERS_32 = {}
for _full, _word, _low in zip(GPRS_32, ["ax", "cx", "dx", "bx", "sp", "bp", "si", "di"],
                              ["al", "cl", "dl", "bl", None, None, None, None]):
    REGISTERS_32[_full] = Register(_full, 4)
    REGISTERS_32[_word] = Register(_full, 2)
    if _low:
        REGISTERS_32[_low] = Register(_full, 1)
for _high, _full in zip(["ah", "ch", "dh", "bh"], GPRS_32):
    REGISTERS_32[_high] = Register(_full, 1, high_byte=True)

EAX, ECX, EDX = REGISTERS_32["eax"], REGISTERS_32["ecx"], REGISTERS_32["edx"]
ESP, EBP = REGISTERS_32["esp"], REGISTERS_32["ebp"]
ESI, EDI = REGISTERS_32["esi"], REGISTERS_32["edi"]
STACK_TOP = Address("esp", None, 1, 0)

GPRS_64 = ["rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi"] + ["r%d" % number for number in range(8, 16)]

# the same for 64-bit code: the 16 registers, their 32, 16 and 8-bit parts (spl, bpl, sil, dil and r8b-r15b need a
# REX prefix), and ah, ch, dh, bh
REGISTERS_64 = {}
for _full, _double, _word, _low in zip(GPRS_64[:8], GPRS_32, ["ax", "cx", "dx", "bx", "sp", "bp", "si", "di"],
                                       ["al", "cl", "dl", "bl", "spl", "bpl", "sil", "dil"]):
    REGISTERS_64[_full] = Register(_full, 8)
    REGISTERS_64[_double] = Register(_full, 4)
    REGISTERS_64[_word] = Register(_full, 2)
    REGISTERS_64[_low] = Register(_full, 1)
for _full in GPRS_64[8:]:
    REGISTERS_64[_full] = Register(_full, 8)
    REGISTERS_64[_full + "d"] = Register(_full, 4)
    REGISTERS_64[_full + "w"] = Register(_full, 2)
    REGISTERS_64[_full + "b"] = Register(_full, 1)
for _high, _full in zip(["ah", "ch", "dh", "bh"], GPRS_64):
    REGISTERS_64[_high] = Register(_full, 1, high_byte=True)


@dataclass(frozen=True)
class Machine:
    """What the lifter needs to know of the code's mode."""
    registers: dict          # capstone's name of every general register or part of one -> the Register it is
    word: int                # the size in bytes of an address, and of what push and pop move
    stack_pointer: Register
    frame_pointer: Register

    @property
    def stack_top(self):
        """The address of the value at the top of the stack."""
        return Address(self.stack_pointer.full, None, 1, 0)


MACHINE_32 = Machine(REGISTERS_32, 4, ESP, EBP)
MACHINE_64 = Machine(REGISTERS_64, 8, REGISTERS_64["rsp"], REGISTERS_64["rbp"])


def flag(name):
    """A flag's value (0 or 1)."""
    return Read(Flag(name))


def negation(value):
    return Op("!", (value,), FLAG_SIZE)


def mask(size):
    return (1 << (8 * size)) - 1


def top_bit(size):
    return 8 * size - 1


def bit(value, number):
    return Op("bit", (value, Const(number, 4)), FLAG_SIZE)


def condition(operator, a, b):
    return Op(operator, (a, b), FLAG_SIZE)


def low_bit(value):
    return Op("&", (value, Const(1, value.size)), value.size)


def widen(value, size=4):
    """value zero-extended to `size` bytes (a 32-bit value stays as it is)."""
    if value.size == size:
        return value
    return Op("zext", (value,), size)


def signed_widen(value, size=4):
    """value sign-extended to `size` bytes."""
    if value.size == size:
        return value
    return Op("sext", (value,), size)


def truncate(value, size):
    """value's low `size` bytes."""
    if value.size == size:
        return value
    return Op("trunc", (value,), size)


def add_or_subtract(operator, a, b, carry_in=None):
    """r = a + b or a - b (temps a and b already set; with a carry/borrow in), and all the flags of it."""
    size = a.size
    r = Temp("r", size)
    result = Op(operator, (Read(a), Read(b)), size)
    if carry_in:
        result = Op(operator, (result, Read(carry_in)), size)
    if operator == "+":
        # carry: the result wrapped around (with a carry in, it may equal a)
        carry = condition("<", Read(r), Read(a))
        if carry_in:
            carry = condition("||", carry, condition("&&", Read(carry_in), condition("==", Read(r), Read(a))))
        # overflow: a and b have the same sign, and r another
        same_signs = Op("~", (Op("^", (Read(a), Read(b)), size),), size)
    else:
        # borrow: b (with the borrow in) was larger than a
        carry = condition("<", Read(a), Read(b))
        if carry_in:
            carry = condition("||", carry, condition("&&", Read(carry_in), condition("==", Read(a), Read(b))))
        # overflow: a and b have different signs, and r has b's
        same_signs = Op("^", (Read(a), Read(b)), size)
    overflow = bit(Op("&", (same_signs, Op("^", (Read(a), Read(r)), size)), size), top_bit(size))
    statements = [Write(r, result), Write(Flag("cf"), carry), Write(Flag("of"), overflow)]
    return statements + result_flags(Read(r), size)


def result_flags(result, size):
    """ZF, SF and PF of an integer result."""
    return [Write(Flag("zf"), condition("==", result, Const(0, size))),
            Write(Flag("sf"), bit(result, top_bit(size))),
            Write(Flag("pf"), Parity(result))]


def push_value(machine, value):
    """value pushed on the stack (its size: 2 bytes, or the machine's word)."""
    size = value.size
    v = Temp("v", size)
    stack_pointer, word = machine.stack_pointer, machine.word
    return [Write(v, value),
            Write(stack_pointer, Op("-", (Read(stack_pointer), Const(size, word)), word)),
            Write(Memory(machine.stack_top, size), Read(v))]
