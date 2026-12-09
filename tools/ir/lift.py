"""x86 instructions (as capstone decodes them) -> IR. The semantics of each instruction are written here, once, for
every target.

lift() returns None for an instruction (or an operand) it doesn't cover yet: the translator then uses its own code for
it, so instructions can move to the IR a family at a time. Covered so far: mov, movabs, movzx, movsx, movsxd, lea,
add, adc, sub, sbb, cmp, and, or, xor, test, inc, dec, neg, not, shl, sal, shr, sar, rol, ror, rcl, rcr, shld, shrd
(32-bit), mul, imul, div, idiv, cbw, cwde, cdqe, cwd, cdq, cqo, xchg (of registers), push, pop, pushal, popal,
leave, enter (nesting level 0), setcc, cmovcc, movs, stos, lods, cmps, scas (with and without rep); and
condition_code() gives a jcc's condition (the jump itself is the translator's). In 64-bit code (a Machine of
lift_common.py) rcl/rcr of 64-bit operands and pushal/popal aren't covered yet. The other
families are in their own modules: lift_bits.py (bit tests and scans, bswap), lift_flags.py (the flag instructions,
pushfd and popfd), lift_atomics.py (lock, xadd, cmpxchg, xchg with memory), lift_sse.py and lift_sse_packed.py (SSE),
lift_mmx.py (MMX, through the SSE lifts), lift_x87.py (x87).
"""
from capstone import x86 as X

import re

from .errors import NotLifted
from .lift_bits import BitLifter
from .lift_flags import FlagLifter
from .lift_mmx import MmxLifter
from .lift_sse import SseLifter
from .lift_sse_packed import PackedSseLifter
from .lift_x87 import X87Lifter
from .lift_atomics import AtomicLifter
from .lift_common import (ESP, MACHINE_32, add_or_subtract, bit, condition, flag, low_bit, mask, negation, push_value,
                          result_flags, signed_widen, top_bit, truncate, widen)
from .nodes import (Address, AddressOf, Break, Const, Copy, Fill, Flag, If, Memory, Op, Read, Register, Temp, While,
                    Write, FLAG_SIZE)

ARITHMETIC = ("add", "adc", "sub", "sbb", "cmp")
LOGIC = {"and": "&", "or": "|", "xor": "^", "test": "&"}
UNARY = ("inc", "dec", "neg", "not")
SHIFTS = ("shl", "sal", "shr", "sar", "rol", "ror")
CARRY_ROTATES = ("rcl", "rcr")
MULTIPLY_DIVIDE = ("mul", "imul", "div", "idiv")
STRING_FORM = re.compile(r"(rep |repe |repne |repz |repnz )?(movs|stos|lods|cmps|scas)([bwdq])$")
ELEMENT_SIZE = {"b": 1, "w": 2, "d": 4, "q": 8}
# the operand of a one-operand mul/div by its size -> the low and high halves of the accumulator (8-bit: al and ah)
ACCUMULATOR = {1: ("al", "ah"), 2: ("ax", "dx"), 4: ("eax", "edx"), 8: ("rax", "rdx")}
DOUBLE_SHIFTS = ("shld", "shrd")
# capstone's segment registers -> the Address segment; the target decides what it supports (es, ds: flat memory)
SEGMENTS = {X.X86_REG_FS: "fs", X.X86_REG_GS: "gs"}
# cbw, cwde, cdqe, cwd, cdq, cqo: (the destination, the source) of the sign extension; cwd, cdq and cqo fill
# dx/edx/rdx with the sign of ax/eax/rax (cdqe and cqo: 64-bit code)
SIGN_EXTENSIONS = {"cbw": ("ax", "al"), "cwde": ("eax", "ax"), "cdqe": ("rax", "eax"),
                   "cwd": ("dx", "ax"), "cdq": ("edx", "eax"), "cqo": ("rdx", "rax")}
# pushal's order (esp: its value before the instruction); popal skips esp
ALL_REGISTERS = ("eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi")


# ---------------- condition codes ----------------

# the conditions of jcc, setcc and cmovcc, by suffix; each one's negation is the same suffix with "n" in front
CONDITION_CODES = {
    "o": lambda: flag("of"),
    "b": lambda: flag("cf"),
    "e": lambda: flag("zf"),
    "be": lambda: condition("||", flag("cf"), flag("zf")),
    "s": lambda: flag("sf"),
    "p": lambda: flag("pf"),
    "l": lambda: condition("!=", flag("sf"), flag("of")),
    "le": lambda: condition("||", flag("zf"), condition("!=", flag("sf"), flag("of"))),
}
CONDITION_ALIASES = {"c": "b", "nae": "b", "ae": "nb", "nc": "nb", "z": "e", "nz": "ne", "na": "be", "a": "nbe",
                     "pe": "p", "po": "np", "nge": "l", "ge": "nl", "ng": "le", "g": "nle"}


def condition_code(suffix):
    """The condition of a condition-code suffix ("ne", "be"...), or None for an unknown one."""
    suffix = CONDITION_ALIASES.get(suffix, suffix)
    if suffix in CONDITION_CODES:
        return CONDITION_CODES[suffix]()
    if suffix.startswith("n") and suffix[1:] in CONDITION_CODES:
        return negation(CONDITION_CODES[suffix[1:]]())
    return None


def lift(instruction, mnemonic, reg_name, machine=MACHINE_32):
    """The IR statements of an instruction, or None. mnemonic is the translator's (it may normalise capstone's);
    reg_name gives capstone's name of a register id; machine is MACHINE_32 or MACHINE_64 (lift_common.py)."""
    try:
        return Lifter(reg_name, machine, instruction).instruction(mnemonic, instruction.operands)
    except NotLifted:
        return None


# ---------------- counts and flags ----------------

FOLDED = {"-": lambda a, b: a - b, "&": lambda a, b: a & b, "%": lambda a, b: a % b}


def count_arithmetic(operator, a, b):
    """a - b, a & b or a % b on 32-bit shift counts, worked out here when both are constants."""
    if isinstance(a, Const) and isinstance(b, Const):
        return Const(FOLDED[operator](a.value, b.value) & mask(4), 4)
    return Op(operator, (a, b), 4)


class Lifter(MmxLifter, SseLifter, PackedSseLifter, X87Lifter, BitLifter, FlagLifter, AtomicLifter):
    def __init__(self, reg_name, machine, instruction):
        self.reg_name = reg_name
        self.machine = machine
        self.current = instruction   # for rip-relative addresses

    # ---------------- operands ----------------

    def register(self, reg):
        register = self.machine.registers.get(self.reg_name(reg))
        if register is None:
            raise NotLifted("register " + str(self.reg_name(reg)))
        return register

    def named_register(self, name):
        """A register of this machine by name ("eax", "rdx")."""
        if name not in self.machine.registers:
            raise NotLifted("register " + name)
        return self.machine.registers[name]

    def address_register(self, reg):
        """A base or index register: a full register (32-bit addresses in 64-bit code aren't lifted)."""
        register = self.register(reg)
        if register.size != self.machine.word:
            raise NotLifted("address register")
        return register.full

    def address(self, mem):
        word = self.machine.word
        if mem.base == X.X86_REG_RIP:
            # rip-relative: a fixed address, counted from the end of the instruction
            if word != 8:
                raise NotLifted("rip outside 64-bit code")
            absolute = self.current.address + self.current.size + mem.disp
            return Address(None, None, 1, absolute & mask(8))
        segment = SEGMENTS.get(mem.segment)
        base = self.address_register(mem.base) if mem.base else None
        index = self.address_register(mem.index) if mem.index else None
        return Address(base, index, mem.scale, mem.disp & mask(word), segment)

    def location(self, op):
        """A register or memory operand as a location."""
        if op.type == X.X86_OP_REG:
            return self.register(op.reg)
        if op.type == X.X86_OP_MEM:
            return Memory(self.address(op.mem), op.size)
        raise NotLifted("not a location")

    def value(self, op, size=None):
        """An operand's value; an immediate is taken as `size` bytes (default: its own)."""
        if op.type == X.X86_OP_IMM:
            size = size or op.size
            return Const(op.imm & mask(size), size)
        return Read(self.location(op))

    # ---------------- instructions ----------------

    def instruction(self, mnemonic, ops):
        # MMX first: the SSE lifts give up on an mm operand (pxor mm0, mm1)
        for family in (self.mmx, self.sse, self.packed_sse, self.x87, self.bits, self.flag_instruction, self.atomic):
            statements = family(mnemonic, ops)
            if statements is not None:
                return statements
        if mnemonic in ("mov", "movabs", "movzx", "movsx", "movsxd", "lea"):
            return self.move(mnemonic, *self.two(ops))
        if mnemonic in ARITHMETIC:
            return self.arithmetic(mnemonic, *self.two(ops))
        if mnemonic in LOGIC:
            return self.logic(mnemonic, *self.two(ops))
        if mnemonic in UNARY:
            if len(ops) != 1:
                raise NotLifted("operands")
            return self.unary(mnemonic, ops[0])
        if mnemonic in SHIFTS:
            return self.shift(mnemonic, ops)
        if mnemonic in CARRY_ROTATES:
            return self.carry_rotate(mnemonic, ops)
        if mnemonic in DOUBLE_SHIFTS:
            return self.double_shift(mnemonic, ops)
        if mnemonic == "imul" and len(ops) in (2, 3):
            return self.signed_multiply(ops)
        if mnemonic == "push" and len(ops) == 1:
            return self.push(ops[0])
        if mnemonic == "pop" and len(ops) == 1:
            return self.pop(self.location(ops[0]))
        if mnemonic == "pushal" and not ops and self.machine.word == 4:
            return self.push_all()
        if mnemonic == "popal" and not ops and self.machine.word == 4:
            return self.pop_all()
        if mnemonic in SIGN_EXTENSIONS and not ops:
            return self.sign_extension(mnemonic)
        if mnemonic == "xchg" and len(ops) == 2:
            return self.exchange(*ops)
        if mnemonic == "leave" and not ops:
            stack_pointer, frame_pointer = self.machine.stack_pointer, self.machine.frame_pointer
            return [Write(stack_pointer, Read(frame_pointer))] + self.pop(frame_pointer)
        if mnemonic == "enter" and len(ops) == 2:
            return self.enter(ops[0].imm, ops[1].imm)
        if mnemonic.startswith("set") and condition_code(mnemonic[3:]) and len(ops) == 1:
            destination = self.location(ops[0])
            return [Write(destination, truncate(condition_code(mnemonic[3:]), destination.size))]
        if mnemonic.startswith("cmov") and condition_code(mnemonic[4:]) and len(ops) == 2:
            return self.conditional_move(condition_code(mnemonic[4:]), *ops)
        if STRING_FORM.match(mnemonic):
            return self.string(mnemonic, ops)
        if mnemonic in MULTIPLY_DIVIDE:
            if len(ops) != 1:
                raise NotLifted("operands")
            if mnemonic in ("mul", "imul"):
                return self.widening_multiply(mnemonic, ops[0])
            return self.divide(mnemonic, ops[0])
        raise NotLifted(mnemonic)

    def conditional_move(self, condition_value, destination_op, source_op):
        """cmovcc. In 64-bit code a 32-bit destination register is zero-extended even when the condition is false."""
        destination = self.location(destination_op)
        value = self.value(source_op, destination.size)
        if self.machine.word == 8 and destination.size == 4:
            return [Write(destination, Op("select", (condition_value, value, Read(destination)), 4))]
        # the source isn't read when the condition is false
        return [If(condition_value, (Write(destination, value),))]

    @staticmethod
    def two(ops):
        if len(ops) != 2:
            raise NotLifted("operands")
        return ops

    def move(self, mnemonic, destination_op, source_op):
        destination = self.location(destination_op)
        size = destination.size
        if mnemonic in ("mov", "movabs"):
            value = self.value(source_op, size)
        elif mnemonic == "lea":
            if source_op.type != X.X86_OP_MEM:
                raise NotLifted("lea")
            # an fs: operand gives its offset in the TEB
            word = self.machine.word
            value = Op("trunc", (AddressOf(self.address(source_op.mem), word),), size)
        elif mnemonic == "movzx":
            value = Op("zext", (self.value(source_op),), size)
        else:   # movsx, movsxd
            value = Op("sext", (self.value(source_op),), size)
        return [Write(destination, value)]

    def arithmetic(self, mnemonic, destination_op, source_op):
        """add, adc, sub, sbb and cmp (a sub that only sets the flags)."""
        destination = self.location(destination_op)
        size = destination.size
        a, b, carry_in = Temp("a", size), Temp("b", size), Temp("cf_in", FLAG_SIZE)
        statements = [Write(a, Read(destination)), Write(b, self.value(source_op, size))]
        with_carry = mnemonic in ("adc", "sbb")
        if with_carry:
            statements.append(Write(carry_in, Read(Flag("cf"))))
        operator = "+" if mnemonic in ("add", "adc") else "-"
        statements += add_or_subtract(operator, a, b, carry_in if with_carry else None)
        if mnemonic != "cmp":
            statements.append(Write(destination, Read(Temp("r", size))))
        return statements

    def logic(self, mnemonic, destination_op, source_op):
        """and, or, xor and test (an and that only sets the flags). CF and OF are cleared."""
        destination = self.location(destination_op)
        size = destination.size
        cleared = [Write(Flag("cf"), Const(0, FLAG_SIZE)), Write(Flag("of"), Const(0, FLAG_SIZE))]
        if mnemonic == "xor" and source_op.type == X.X86_OP_REG and destination_op.type == X.X86_OP_REG \
                and source_op.reg == destination_op.reg:
            # the zeroing idiom: the old value isn't read
            zero = Const(0, size)
            return [Write(destination, zero)] + cleared + result_flags(zero, size)
        r = Temp("r", size)
        result = Op(LOGIC[mnemonic], (Read(destination), self.value(source_op, size)), size)
        statements = [Write(r, result)] + cleared + result_flags(Read(r), size)
        if mnemonic != "test":
            statements.append(Write(destination, Read(r)))
        return statements

    def unary(self, mnemonic, op):
        """inc, dec, neg and not. inc and dec keep CF; not changes no flags."""
        destination = self.location(op)
        size = destination.size
        if mnemonic == "not":
            return [Write(destination, Op("~", (Read(destination),), size))]
        a, r = Temp("a", size), Temp("r", size)
        smallest_negative = Const(1 << top_bit(size), size)
        statements = [Write(a, Read(destination))]
        if mnemonic == "neg":
            statements.append(Write(r, Op("-", (Const(0, size), Read(a)), size)))
            statements.append(Write(Flag("cf"), condition("!=", Read(a), Const(0, size))))
            statements.append(Write(Flag("of"), condition("==", Read(a), smallest_negative)))
        elif mnemonic == "inc":
            statements.append(Write(r, Op("+", (Read(a), Const(1, size)), size)))
            statements.append(Write(Flag("of"), condition("==", Read(r), smallest_negative)))
        else:
            statements.append(Write(r, Op("-", (Read(a), Const(1, size)), size)))
            statements.append(Write(Flag("of"), condition("==", Read(a), smallest_negative)))
        statements += result_flags(Read(r), size)
        statements.append(Write(destination, Read(r)))
        return statements

    # ---------------- shifts and rotates ----------------

    @staticmethod
    def count_mask(size):
        """A shift count is masked to 5 bits, or 6 for a 64-bit operand."""
        return 63 if size == 8 else 31

    def upper_half_cleared(self, destination):
        """In 64-bit code, x86 zero-extends a 32-bit register destination even when the instruction leaves its value
        as it is (a shift by 0): the register written back to itself."""
        if self.machine.word == 8 and isinstance(destination, Register) and destination.size == 4:
            return [Write(destination, Read(destination))]
        return []

    def shift_count(self, count_op, size):
        """The count of a shift of a `size`-byte operand, masked: (statements computing it, its value or None when
        it's a constant 0, whether it's a constant)."""
        if count_op is None:   # the one-operand forms shift by 1
            return [], Const(1, 4), True
        if count_op.type == X.X86_OP_IMM:
            count = count_op.imm & self.count_mask(size)
            return [], (Const(count, 4) if count else None), True
        k = Temp("k", 4)
        masked = Op("&", (widen(self.value(count_op)), Const(self.count_mask(size), 4)), 4)
        return [Write(k, masked)], Read(k), False

    def counted(self, count_op, destination, before, body):
        """An instruction that leaves its destination as it is for a count of 0: `before` (it reads the operands),
        then `body`, which uses the count."""
        statements, count, constant = self.shift_count(count_op, destination.size)
        statements += self.upper_half_cleared(destination)
        if count is None:
            return statements
        statements += before(count)
        if constant:
            return statements + body(count)
        return statements + [If(condition("!=", count, Const(0, 4)), tuple(body(count)))]

    def shift(self, mnemonic, ops):
        """shl/sal, shr, sar, rol and ror. A rotate sets only CF and OF."""
        if len(ops) not in (1, 2):
            raise NotLifted("operands")
        destination = self.location(ops[0])
        count_op = ops[1] if len(ops) == 2 else None
        size = destination.size
        bits, top = 8 * size, top_bit(size)
        a, r = Temp("a", size), Temp("r", size)

        def before(count):
            return [Write(a, Read(destination))]

        def body(count):
            # done in 32-bit arithmetic (counts go up to 31 on 8 and 16-bit operands too), or 64-bit for a 64-bit
            # operand
            work = max(size, 4)
            wide = widen(Read(a), work)
            count_less_one = count_arithmetic("-", count, Const(1, 4))
            if mnemonic in ("shl", "sal"):
                result = Op("<<", (wide, count), work)
                overflow = Op("^", (bit(Read(r), top), Read(Flag("cf"))), FLAG_SIZE)
                if size == 8:
                    # the last bit shifted out (the count is 1 to 63)
                    carry = low_bit(Op(">>", (wide, count_arithmetic("-", Const(64, 4), count)), 8))
                else:
                    # the last bit shifted out; 0 when the count is larger than the operand (in 64 bits, it shifts
                    # past)
                    carry = bit(Op("<<", (widen(Read(a), 8), count), 8), bits)
            elif mnemonic == "shr":
                result = Op(">>", (wide, count), work)
                carry = low_bit(Op(">>", (wide, count_less_one), work))
                overflow = bit(Read(a), top)
            elif mnemonic == "sar":
                # past the operand's width, the sign fills it
                signed = signed_widen(Read(a), work)
                result = Op("sar", (signed, count), work)
                carry = low_bit(Op("sar", (signed, count_less_one), work))
                overflow = Const(0, FLAG_SIZE)
            else:
                # by the count modulo the width: by 0, the result is a, but the flags are still set
                turn = count_arithmetic("&", count, Const(bits - 1, 4))
                back = count_arithmetic("&", count_arithmetic("-", Const(bits, 4), turn), Const(bits - 1, 4))
                if mnemonic == "rol":
                    result = Op("|", (Op("<<", (wide, turn), work), Op(">>", (wide, back), work)), work)
                    carry = low_bit(Read(r))
                    overflow = Op("^", (bit(Read(r), top), Read(Flag("cf"))), FLAG_SIZE)
                else:
                    result = Op("|", (Op(">>", (wide, turn), work), Op("<<", (wide, back), work)), work)
                    carry = bit(Read(r), top)
                    overflow = Op("^", (Read(Flag("cf")), bit(Read(r), top - 1)), FLAG_SIZE)
            if size != work:
                result = Op("trunc", (result,), size)
            statements = [Write(r, result), Write(Flag("cf"), carry), Write(Flag("of"), overflow)]
            if mnemonic not in ("rol", "ror"):
                statements += result_flags(Read(r), size)
            return statements + [Write(destination, Read(r))]

        return self.counted(count_op, destination, before, body)

    def carry_rotate(self, mnemonic, ops):
        """rcl and rcr: the operand and CF rotated together, as one value a bit wider than the operand. OF is set for
        a count of 1 (for other counts x86 leaves it undefined, and it is kept)."""
        if len(ops) not in (1, 2):
            raise NotLifted("operands")
        destination = self.location(ops[0])
        count_op = ops[1] if len(ops) == 2 else None
        size = destination.size
        if size == 8:
            raise NotLifted("64-bit rcl/rcr")   # 65 bits: more than the IR's integers hold
        bits, top = 8 * size, top_bit(size)
        width = bits + 1
        a, joined, rotated = Temp("a", size), Temp("j", 8), Temp("t", 8)

        def before(count):
            return [Write(a, Read(destination))]

        def body(count):
            # the masked count (up to 31) modulo the width: rotating `width` times gives the same value back
            turn = count if bits == 32 else count_arithmetic("%", count, Const(width, 4))
            back = count_arithmetic("-", Const(width, 4), turn)
            # CF above the operand's bits, in 64 bits; bits shifted past the width are dropped by the truncation
            statements = [Write(joined, Op("|", (Op("<<", (widen(Read(Flag("cf")), 8), Const(bits, 4)), 8),
                                                 widen(Read(a), 8)), 8))]
            if mnemonic == "rcl":
                value = Op("|", (Op("<<", (Read(joined), turn), 8), Op(">>", (Read(joined), back), 8)), 8)
            else:
                value = Op("|", (Op(">>", (Read(joined), turn), 8), Op("<<", (Read(joined), back), 8)), 8)
            statements.append(Write(rotated, value))
            result = truncate(Read(rotated), size)
            if mnemonic == "rcl":
                # OF: the result's top bit differs from the new CF
                overflow = Op("^", (bit(result, top), bit(Read(rotated), bits)), FLAG_SIZE)
            else:
                # OF: the operand's top bit differed from the old CF
                overflow = Op("^", (bit(Read(a), top), Read(Flag("cf"))), FLAG_SIZE)
            set_overflow = Write(Flag("of"), overflow)
            if isinstance(count, Const):
                statements += [set_overflow] if count.value == 1 else []
            else:
                statements.append(If(condition("==", count, Const(1, 4)), (set_overflow,)))
            return statements + [Write(Flag("cf"), bit(Read(rotated), bits)), Write(destination, result)]

        return self.counted(count_op, destination, before, body)

    def double_shift(self, mnemonic, ops):
        """shld/shrd: the destination shifted, filling from the source. 32-bit operands only."""
        if len(ops) != 3:
            raise NotLifted("operands")
        destination = self.location(ops[0])
        if destination.size != 4:
            raise NotLifted(mnemonic + "16")
        a, b, r = Temp("a", 4), Temp("b", 4), Temp("r", 4)

        def before(count):
            return [Write(a, Read(destination)), Write(b, self.value(ops[1]))]

        def body(count):
            # the count is 1 to 31
            rest = count_arithmetic("-", Const(32, 4), count)
            count_less_one = count_arithmetic("-", count, Const(1, 4))
            if mnemonic == "shld":
                result = Op("|", (Op("<<", (Read(a), count), 4), Op(">>", (Read(b), rest), 4)), 4)
                carry = low_bit(Op(">>", (Read(a), rest), 4))
            else:
                result = Op("|", (Op(">>", (Read(a), count), 4), Op("<<", (Read(b), rest), 4)), 4)
                carry = low_bit(Op(">>", (Read(a), count_less_one), 4))
            # OF (defined for a count of 1): the sign changed
            overflow = bit(Op("^", (Read(a), Read(r)), 4), 31)
            statements = [Write(r, result), Write(Flag("cf"), carry), Write(Flag("of"), overflow)]
            statements += result_flags(Read(r), 4)
            return statements + [Write(destination, Read(r))]

        return self.counted(ops[2], destination, before, body)

    # ---------------- multiply and divide ----------------

    def signed_multiply(self, ops):
        """imul with two or three operands: the product truncated to the destination; CF and OF tell whether it
        was. ZF, SF and PF are set from the result (undefined on the CPU)."""
        destination = self.location(ops[0])
        size = destination.size
        if len(ops) == 3:
            a, b = self.value(ops[1], size), self.value(ops[2], size)
        else:
            a, b = Read(destination), self.value(ops[1], size)
        r = Temp("r", size)
        if size == 8:
            # the product fits when its high half is the sign of the low half
            x, y = Temp("x", 8), Temp("y", 8)
            statements = [Write(x, a), Write(y, b), Write(r, Op("*", (Read(x), Read(y)), 8)),
                          Write(Flag("cf"), condition("!=", Op("smul_high", (Read(x), Read(y)), 8),
                                                      Op("sar", (Read(r), Const(63, 4)), 8))),
                          Write(Flag("of"), Read(Flag("cf")))]
            statements += result_flags(Read(r), size)
            return statements + [Write(destination, Read(r))]
        p = Temp("p", 8)
        statements = [Write(p, Op("*", (signed_widen(a, 8), signed_widen(b, 8)), 8)),
                      Write(r, truncate(Read(p), size)),
                      Write(Flag("cf"), condition("!=", Read(p), signed_widen(Read(r), 8))),
                      Write(Flag("of"), Read(Flag("cf")))]
        statements += result_flags(Read(r), size)
        return statements + [Write(destination, Read(r))]

    def widening_multiply(self, mnemonic, op):
        """mul and imul with one operand: the accumulator's low half times the operand, the product in both halves
        (8-bit: in ax). CF and OF tell whether the high half is needed; the other flags are kept."""
        source = self.value(op)
        size = source.size
        low, high = (self.named_register(name) for name in ACCUMULATOR[size])
        if size == 8:
            return self.widening_multiply_64(mnemonic, source, low, high)
        extend = widen if mnemonic == "mul" else signed_widen
        p = Temp("p", 8)
        statements = [Write(p, Op("*", (extend(Read(low), 8), extend(source, 8)), 8))]
        if mnemonic == "mul":
            needs_high = condition("!=", Op(">>", (Read(p), Const(8 * size, 4)), 8), Const(0, 8))
        else:
            needs_high = condition("!=", Read(p), signed_widen(truncate(Read(p), size), 8))
        if size == 1:
            statements.append(Write(self.named_register("ax"), truncate(Read(p), 2)))
        else:
            statements.append(Write(low, truncate(Read(p), size)))
            statements.append(Write(high, truncate(Op(">>", (Read(p), Const(8 * size, 4)), 8), size)))
        statements.append(Write(Flag("cf"), needs_high))
        statements.append(Write(Flag("of"), Read(Flag("cf"))))
        return statements

    @staticmethod
    def widening_multiply_64(mnemonic, source, low, high):
        """mul and imul of rax by a 64-bit operand: the 128-bit product in rdx:rax."""
        a, b, r = Temp("a", 8), Temp("b", 8), Temp("r", 8)
        statements = [Write(a, Read(low)), Write(b, source), Write(r, Op("*", (Read(a), Read(b)), 8))]
        if mnemonic == "mul":
            statements.append(Write(high, Op("mul_high", (Read(a), Read(b)), 8)))
            needs_high = condition("!=", Read(high), Const(0, 8))
        else:
            statements.append(Write(high, Op("smul_high", (Read(a), Read(b)), 8)))
            needs_high = condition("!=", Read(high), Op("sar", (Read(r), Const(63, 4)), 8))
        statements.append(Write(low, Read(r)))
        statements.append(Write(Flag("cf"), needs_high))
        statements.append(Write(Flag("of"), Read(Flag("cf"))))
        return statements

    def divide(self, mnemonic, op):
        """div and idiv: the accumulator's two halves (8-bit: ax) divided by the operand, the quotient in the low half
        and the remainder in the high one. The flags are kept. A quotient too large for the low half is truncated,
        and a divisor of 0 isn't trapped (#DE isn't raised)."""
        divisor = self.value(op)
        size = divisor.size
        low, high = (self.named_register(name) for name in ACCUMULATOR[size])
        if size == 8:
            return self.divide_64(mnemonic, divisor, low, high)
        # done in at least 32 bits
        wide = max(4, 2 * size)
        if size == 1:
            dividend = Read(self.named_register("ax"))
        else:
            high_part = Op("<<", (widen(Read(high), wide), Const(8 * size, 4)), wide)
            dividend = Op("|", (high_part, widen(Read(low), wide)), wide)
        if mnemonic == "div":
            extend, quotient, remainder = widen, "/", "%"
        else:
            extend, quotient, remainder = signed_widen, "sdiv", "srem"
        n, d = Temp("n", wide), Temp("d", wide)
        q, r = Temp("q", wide), Temp("r", wide)
        return [Write(n, extend(dividend, wide)),
                Write(d, extend(divisor, wide)),
                Write(q, Op(quotient, (Read(n), Read(d)), wide)),
                Write(r, Op(remainder, (Read(n), Read(d)), wide)),
                Write(low, truncate(Read(q), size)),
                Write(high, truncate(Read(r), size))]

    @staticmethod
    def divide_64(mnemonic, divisor, low, high):
        """div and idiv of rdx:rax by a 64-bit operand."""
        quotient, remainder = ("div_wide", "rem_wide") if mnemonic == "div" else ("sdiv_wide", "srem_wide")
        n_high, n_low, d = Temp("h", 8), Temp("l", 8), Temp("d", 8)
        dividend = (Read(n_high), Read(n_low), Read(d))
        return [Write(n_high, Read(high)), Write(n_low, Read(low)), Write(d, divisor),
                Write(low, Op(quotient, dividend, 8)),
                Write(high, Op(remainder, dividend, 8))]

    # ---------------- the stack ----------------

    def push(self, op):
        """push: the value is read before the stack pointer moves (push esp pushes the old esp)."""
        word = self.machine.word
        if op.type == X.X86_OP_IMM:
            if op.size == 2:
                raise NotLifted("16-bit push of an immediate")
            value = Const(op.imm & mask(word), word)
        else:
            value = Read(self.location(op))
        return push_value(self.machine, value)

    def pop(self, destination):
        """pop: the destination is written after the stack pointer moves (pop [esp+4] uses the new esp)."""
        size = destination.size
        stack_pointer, word = self.machine.stack_pointer, self.machine.word
        v = Temp("v", size)
        return [Write(v, Read(Memory(self.machine.stack_top, size))),
                Write(stack_pointer, Op("+", (Read(stack_pointer), Const(size, word)), word)),
                Write(destination, Read(v))]

    def push_all(self):
        """pushal: the eight registers, esp as it was before the instruction."""
        saved_esp = Temp("s", 4)
        statements = [Write(saved_esp, Read(ESP))]
        for name in ALL_REGISTERS:
            value = Read(saved_esp) if name == "esp" else Read(self.named_register(name))
            statements += push_value(self.machine, value)
        return statements

    def pop_all(self):
        """popal: the registers pushal pushed, in reverse; the saved esp is skipped."""
        statements = []
        for name in reversed(ALL_REGISTERS):
            if name == "esp":
                statements.append(Write(ESP, Op("+", (Read(ESP), Const(4, 4)), 4)))
            else:
                statements += self.pop(self.named_register(name))
        return statements

    def sign_extension(self, mnemonic):
        destination_name, source_name = SIGN_EXTENSIONS[mnemonic]
        destination, source = self.named_register(destination_name), self.named_register(source_name)
        if destination.full == source.full:
            return [Write(destination, signed_widen(Read(source), destination.size))]
        # cwd, cdq: the sign, in every bit
        return [Write(destination, Op("sar", (Read(source), Const(top_bit(source.size), 4)), source.size))]

    def exchange(self, first_op, second_op):
        """xchg of two registers (with memory, xchg is atomic, which the IR doesn't express yet)."""
        if X.X86_OP_MEM in (first_op.type, second_op.type):
            raise NotLifted("xchg with memory")
        first, second = self.location(first_op), self.location(second_op)
        t = Temp("t", first.size)
        return [Write(t, Read(first)), Write(first, Read(second)), Write(second, Read(t))]

    def enter(self, frame_size, nesting_level):
        """enter with nesting level 0: push ebp; mov ebp, esp; sub esp, frame_size (without the flags)."""
        if nesting_level:
            raise NotLifted("enter level")
        stack_pointer, frame_pointer, word = self.machine.stack_pointer, self.machine.frame_pointer, self.machine.word
        frame = Const(frame_size & mask(word), word)
        return push_value(self.machine, Read(frame_pointer)) + [
            Write(frame_pointer, Read(stack_pointer)),
            Write(stack_pointer, Op("-", (Read(stack_pointer), frame), word))]


    # ---------------- strings ----------------

    def word_register(self, name):
        """The full register of this machine for "cx", "si", "di"...: ecx in 32-bit code, rcx in 64-bit code."""
        return self.named_register(("r" if self.machine.word == 8 else "e") + name)

    def string(self, mnemonic, ops):
        """movs, stos, lods, cmps and scas: one element at esi and/or edi (rsi, rdi), which then move by the
        element's size, up, or down when df is set. rep repeats it ecx (rcx) times; repe/repne stop cmps and scas
        early."""
        if any(op.type == X.X86_OP_REG and self.reg_name(op.reg) not in self.machine.registers for op in ops):
            raise NotLifted("SSE movsd/cmpsd")   # they share the mnemonics
        repeat, operation, width = STRING_FORM.match(mnemonic).groups()
        size = ELEMENT_SIZE[width]
        if repeat and operation == "movs":
            return [If(negation(flag("df")), tuple(self.copy_up(size)), (self.repeated(operation, size, None),))]
        if repeat and operation == "stos" and size == 1:
            return [If(negation(flag("df")), tuple(self.fill_up()), (self.repeated(operation, size, None),))]
        if repeat:
            return [self.repeated(operation, size, repeat.strip())]
        return self.string_element(operation, size)

    def string_element(self, operation, size):
        word = self.machine.word
        source_index, destination_index = self.word_register("si"), self.word_register("di")
        step = Op("select", (flag("df"), Const(-size & mask(word), word), Const(size, word)), word)
        at_esi = Memory(Address(source_index.full, None, 1, 0), size)
        at_edi = Memory(Address(destination_index.full, None, 1, 0), size)
        accumulator = self.named_register(ACCUMULATOR[size][0])
        move_esi = Write(source_index, Op("+", (Read(source_index), step), word))
        move_edi = Write(destination_index, Op("+", (Read(destination_index), step), word))
        if operation == "movs":
            return [Write(at_edi, Read(at_esi)), move_esi, move_edi]
        if operation == "stos":
            return [Write(at_edi, Read(accumulator)), move_edi]
        if operation == "lods":
            return [Write(accumulator, Read(at_esi)), move_esi]
        # cmps and scas set the flags as cmp does
        a, b = Temp("a", size), Temp("b", size)
        left = Read(at_esi) if operation == "cmps" else Read(accumulator)
        statements = [Write(a, left), Write(b, Read(at_edi))] + add_or_subtract("-", a, b)
        if operation == "cmps":
            statements.append(move_esi)
        return statements + [move_edi]

    def repeated(self, operation, size, repeat):
        """The element ecx times, one at a time; repe (rep) / repne cmps and scas also stop on a difference / an
        equality."""
        word = self.machine.word
        counter = self.word_register("cx")
        body = self.string_element(operation, size)
        body.append(Write(counter, Op("-", (Read(counter), Const(1, word)), word)))
        if operation in ("cmps", "scas"):
            stop = negation(flag("zf")) if repeat in ("rep", "repe", "repz") else flag("zf")
            body.append(If(stop, (Break(),)))
        return While(condition("!=", Read(counter), Const(0, word)), tuple(body))

    def copy_up(self, size):
        """rep movs with df clear."""
        word = self.machine.word
        counter, source_index, destination_index = (self.word_register(name) for name in ("cx", "si", "di"))
        length = Op("*", (Read(counter), Const(size, word)), word)
        return [Copy(Read(destination_index), Read(source_index), Read(counter), size),
                Write(source_index, Op("+", (Read(source_index), length), word)),
                Write(destination_index, Op("+", (Read(destination_index), length), word)),
                Write(counter, Const(0, word))]

    def fill_up(self):
        """rep stosb with df clear."""
        word = self.machine.word
        counter, destination_index = self.word_register("cx"), self.word_register("di")
        return [Fill(Read(destination_index), Read(self.named_register("al")), Read(counter)),
                Write(destination_index, Op("+", (Read(destination_index), Read(counter)), word)),
                Write(counter, Const(0, word))]
