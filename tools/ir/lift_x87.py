"""x87 instructions (as capstone decodes them) -> IR: loads and stores, the control and status words, arithmetic,
the transcendental functions, compares and conditional moves.

The values are doubles (see X87Register). Compares that 32-bit MSVC code reads through fnstsw ax / sahf / test ah
set the condition bits of the status word; fcomi and fucomi set the flags directly.

The Lifter (lift.py) uses X87Lifter's methods. Not lifted yet: fxtract, and the x87 instructions outside the x87
family (fwait, fxsave, fxrstor), which the translators keep translating themselves.
"""
import math
import re

from capstone import x86 as X

from .errors import NotLifted
from .nodes import (Const, Flag, FloatConst, If, Memory, Op, Parity, Read, Temp, Write, X87Pop, X87Push, X87Register,
                    X87State, FLAG_SIZE)

ST0, ST1 = X87Register(0), X87Register(1)
STATUS, CONTROL, TOP = X87State("status"), X87State("control"), X87State("top")

# the condition bits of the status word: C0 (0x100), C1 (0x200), C2 (0x400) and C3 (0x4000)
C0, C1, C2, C3 = 0x100, 0x200, 0x400, 0x4000
# the stack top's bits in the status word
TOP_BITS = 0x3800

CONSTANTS = {"fld1": 1.0, "fldz": 0.0, "fldpi": math.pi, "fldl2e": math.log2(math.e), "fldln2": math.log(2),
             "fldlg2": 0.30102999566398119521, "fldl2t": 3.32192809488736234787}
ARITHMETIC_FORM = re.compile(r"f(i?)(add|subr|sub|mul|divr|div)(p?)$")
# the operation of each arithmetic form on a (the destination's value) and b (the source's)
ARITHMETIC = {"add": ("+", "a", "b"), "sub": ("-", "a", "b"), "subr": ("-", "b", "a"),
              "mul": ("*", "a", "b"), "div": ("/", "a", "b"), "divr": ("/", "b", "a")}
UNARY = {"fchs": "neg", "fabs": "abs", "fsqrt": "sqrt", "fsin": "sin", "fcos": "cos", "frndint": "x87_round"}
COMPARE_FORM = re.compile(r"f(i?)u?com(p{0,2})$")
FLAG_COMPARES = ("fucomip", "fcomip", "fucomi", "fcomi")
# capstone's spellings of fcomip and fucomip
RESPELLED = {"fcompi": "fcomip", "fucompi": "fucomip"}
CONDITIONAL_MOVE_FORM = re.compile(r"fcmov(n?)(b|e|be|u)$")
CONDITIONAL_MOVE_FLAGS = {"b": ("cf",), "e": ("zf",), "be": ("cf", "zf"), "u": ("pf",)}
NO_EFFECT = ("ffree", "fnop", "fdisi8087_nop", "feni8087_nop", "fsetpm287_nop")


def double(operator, *operands):
    return Op(operator, operands, 8, "d")


def status_bits(value):
    """The status word with its condition bits C0, C2 and C3 replaced by `value`'s."""
    kept = Op("&", (Read(STATUS), Const(~(C0 | C2 | C3) & 0xFFFF, 2)), 2)
    return Op("|", (kept, value), 2)


def select(condition, a, b):
    return Op("select", (condition, a, b), a.size)


def is_nan(value):
    return Op("!=", (value, value), FLAG_SIZE)


def compare_status(a, b):
    """The condition bits after comparing a with b: unordered sets C0, C2 and C3; a < b C0; a == b C3."""
    unordered = Op("||", (is_nan(a), is_nan(b)), FLAG_SIZE)
    ordered = select(Op("<", (a, b), FLAG_SIZE), Const(C0, 2),
                     select(Op("==", (a, b), FLAG_SIZE), Const(C3, 2), Const(0, 2)))
    return select(unordered, Const(C0 | C2 | C3, 2), ordered)


def pops(count):
    """`count` pops of the register stack."""
    return [X87Pop() for _ in range(count)]


class X87Lifter:
    """The x87 part of the Lifter."""

    # ---------------- operands ----------------

    def x87_register(self, op):
        """An x87 register operand st(i)."""
        name = self.reg_name(op.reg) or ""
        if not name.startswith("st"):
            raise NotLifted("x87 register " + name)
        return X87Register(int(name[2:].strip("()") or 0))

    def float_memory(self, op):
        """A float, double or 80-bit memory operand, as a double."""
        address = self.address(op.mem)
        if op.size == 4:
            return double("convert", Read(Memory(address, 4, "f")))
        if op.size in (8, 10):
            return Read(Memory(address, op.size, "d"))
        raise NotLifted("x87 memory size")

    def integer_memory(self, op):
        """A signed integer memory operand, as a double."""
        return double("from_signed", Read(Memory(self.address(op.mem), op.size)))

    # ---------------- instructions ----------------

    def x87(self, mnemonic, ops):
        """The statements of an x87 instruction, or None when it isn't one."""
        if not mnemonic.startswith("f"):
            return None
        mnemonic = RESPELLED.get(mnemonic, mnemonic)
        groups = (self.x87_load_or_store, self.x87_control, self.x87_arithmetic, self.x87_other,
                  self.x87_compare, self.x87_stack)
        for group in groups:
            statements = group(mnemonic, ops)
            if statements is not None:
                return statements
        raise NotLifted(mnemonic)

    # Each group returns the statements, or None for an instruction it doesn't cover (the later groups then see it).

    def x87_load_or_store(self, mnemonic, ops):
        is_memory = bool(ops) and ops[0].type == X.X86_OP_MEM
        if mnemonic == "fild" and is_memory:
            return [X87Push(self.integer_memory(ops[0]))]
        if mnemonic == "fld" and is_memory:
            return [X87Push(self.float_memory(ops[0]))]
        if mnemonic == "fld" and ops:
            value = Temp("v", 8, "d")
            return [Write(value, Read(self.x87_register(ops[0]))), X87Push(Read(value))]
        if mnemonic in ("fst", "fstp") and ops:
            popped = pops(1 if mnemonic == "fstp" else 0)
            if is_memory:
                return [self.store_float(ops[0])] + popped
            return [Write(self.x87_register(ops[0]), Read(ST0))] + popped
        if mnemonic in ("fist", "fistp", "fisttp") and is_memory:
            return [self.store_integer(mnemonic, ops[0])] + pops(0 if mnemonic == "fist" else 1)
        return None

    def store_float(self, op):
        """ST(0) stored as a float, double or 80-bit float."""
        address = self.address(op.mem)
        if op.size == 4:
            return Write(Memory(address, 4, "f"), Op("convert", (Read(ST0),), 4, "f"))
        if op.size in (8, 10):
            return Write(Memory(address, op.size, "d"), Read(ST0))
        raise NotLifted("x87 memory size")

    def store_integer(self, mnemonic, op):
        """ST(0) stored as an integer: fisttp truncates, fist and fistp round as the control word says."""
        value = Read(ST0)
        if mnemonic != "fisttp":
            value = double("x87_round", value)
        if op.size == 8:
            converted = Op("to_int64_truncated", (value,), 8)
        elif op.size in (2, 4):
            # a 16-bit store keeps the low half of the 32-bit conversion
            converted = Op("to_int32_truncated", (value,), 4)
            if op.size == 2:
                converted = Op("trunc", (converted,), 2)
        else:
            raise NotLifted("x87 integer size")
        return Write(Memory(self.address(op.mem), op.size), converted)

    def x87_control(self, mnemonic, ops):
        if mnemonic in ("fnstcw", "fstcw") and ops:
            return [Write(self.location(ops[0]), Read(CONTROL))]
        if mnemonic == "fldcw" and ops:
            return [Write(CONTROL, self.value(ops[0], 2))]
        if mnemonic in ("fnstsw", "fstsw") and ops:
            return [Write(self.location(ops[0]), self.status_word())]
        if mnemonic in ("fnclex", "fclex"):
            # clears the exception bits (0-7) and the busy bit (15)
            return [Write(STATUS, Op("&", (Read(STATUS), Const(0x7F00, 2)), 2))]
        if mnemonic in ("fninit", "finit"):
            return [Write(CONTROL, Const(0x37F, 2)), Write(STATUS, Const(0, 2)), Write(TOP, Const(0, 4))]
        if mnemonic in CONSTANTS:
            return [X87Push(FloatConst(CONSTANTS[mnemonic]))]
        return None

    @staticmethod
    def status_word():
        """The status word as fnstsw stores it, with the stack top in bits 11-13."""
        top = Op("<<", (Op("&", (Read(TOP), Const(7, 4)), 4), Const(11, 4)), 4)
        without_top = Op("&", (Op("zext", (Read(STATUS),), 4), Const(~TOP_BITS & 0xFFFFFFFF, 4)), 4)
        return Op("trunc", (Op("|", (without_top, top), 4),), 2)

    def x87_arithmetic(self, mnemonic, ops):
        form = ARITHMETIC_FORM.match(mnemonic)
        if form:
            integer, operation, pop = form.groups()
            return self.x87_binary(integer == "i", ARITHMETIC[operation], pop == "p", ops)
        if mnemonic in UNARY:
            return [Write(ST0, double(UNARY[mnemonic], Read(ST0)))]
        if mnemonic == "f2xm1":
            return [Write(ST0, double("-", double("exp2", Read(ST0)), FloatConst(1.0)))]
        return None

    def x87_binary(self, integer, operation, pop, ops):
        """fadd, fsub, fsubr, fmul, fdiv, fdivr and their fi.../...p forms."""
        if ops and ops[0].type == X.X86_OP_MEM:   # st(0) op memory
            source = self.integer_memory(ops[0]) if integer else self.float_memory(ops[0])
            return self.operate(ST0, ST0, source, operation, False)
        if len(ops) == 2:
            destination = self.x87_register(ops[0])
            return self.operate(destination, destination, Read(self.x87_register(ops[1])), operation, pop)
        if len(ops) == 1:
            # capstone prints both register forms with one operand: the popping ones (DE: faddp st(i)) are
            # st(i) = st(i) op st(0), pop; the plain ones (D8: fadd st(i)) are st(0) = st(0) op st(i)
            register = self.x87_register(ops[0])
            if pop:
                return self.operate(register, register, Read(ST0), operation, True)
            return self.operate(ST0, ST0, Read(register), operation, False)
        if not ops and pop:
            return self.operate(ST1, ST1, Read(ST0), operation, True)
        return None

    @staticmethod
    def operate(destination, first, second, operation, pop):
        """destination = first op second (as ARITHMETIC says), then a pop if `pop`."""
        a, b = Temp("a", 8, "d"), Temp("b", 8, "d")
        operator, left, right = operation
        values = {"a": Read(a), "b": Read(b)}
        result = double(operator, values[left], values[right])
        return [Write(a, Read(first)), Write(b, second), Write(destination, result)] + pops(1 if pop else 0)

    def x87_other(self, mnemonic, ops):
        if mnemonic == "fxch":
            # capstone may list the implicit st(0) first: the register exchanged is the last operand
            other = self.x87_register(ops[-1]) if ops else ST1
            if other == ST0 and len(ops) < 2:
                other = ST1
            saved = Temp("t", 8, "d")
            return [Write(saved, Read(ST0)), Write(ST0, Read(other)), Write(other, Read(saved))]
        if mnemonic in ("fpatan", "fyl2x", "fyl2xp1"):
            # ST(1) = f(ST(1), ST(0)), pop
            value = Temp("v", 8, "d")
            if mnemonic == "fpatan":
                result = double("atan2", Read(ST1), Read(ST0))
            elif mnemonic == "fyl2x":
                result = double("*", Read(ST1), double("log2", Read(ST0)))
            else:
                result = double("*", Read(ST1), double("log2", double("+", Read(ST0), FloatConst(1.0))))
            return [Write(value, result), X87Pop(), Write(ST0, Read(value))]
        if mnemonic == "fptan":
            # pushes 1.0 after the tangent, so ST(1) / ST(0) is the tangent
            return [Write(ST0, double("tan", Read(ST0))), X87Push(FloatConst(1.0))]
        if mnemonic == "fsincos":
            value = Temp("v", 8, "d")
            return [Write(value, Read(ST0)), Write(ST0, double("sin", Read(value))),
                    X87Push(double("cos", Read(value)))]
        if mnemonic == "fscale":
            return [Write(ST0, double("scale", Read(ST0), Read(ST1)))]
        if mnemonic in ("fprem", "fprem1"):
            # C2 clear: the reduction is complete
            function = "fmod" if mnemonic == "fprem" else "remainder"
            remainder = Temp("r", 8, "d")
            return [Write(remainder, double(function, Read(ST0), Read(ST1))), Write(ST0, Read(remainder)),
                    Write(STATUS, Op("&", (Read(STATUS), Const(~C2 & 0xFFFF, 2)), 2))]
        return None

    def x87_compare(self, mnemonic, ops):
        if mnemonic in FLAG_COMPARES:
            if ops and self.x87_register(ops[-1]) != ST0:
                other = self.x87_register(ops[-1])
            else:
                other = ST1
            return self.flag_compare(other, mnemonic.endswith("p"))
        form = COMPARE_FORM.match(mnemonic)
        if form:
            integer, popping = form.groups()
            if ops and ops[0].type == X.X86_OP_MEM:
                other = self.integer_memory(ops[0]) if integer else self.float_memory(ops[0])
            elif ops:
                other = Read(self.x87_register(ops[-1]))
            else:
                other = Read(ST1)
            return self.status_compare(other) + pops(len(popping))
        if mnemonic == "ftst":
            return self.status_compare(FloatConst(0.0))
        if mnemonic == "fxam":
            return self.examine()
        conditional_move = CONDITIONAL_MOVE_FORM.match(mnemonic)
        if conditional_move:
            negate, condition = conditional_move.groups()
            source = self.x87_register(ops[1]) if len(ops) > 1 else self.x87_register(ops[0])
            return [If(self.flags_condition(CONDITIONAL_MOVE_FLAGS[condition], negate == "n"),
                       (Write(ST0, Read(source)),))]
        return None

    @staticmethod
    def flags_condition(flags, negate):
        """Whether any of the flags is set (negate: none of them)."""
        condition = Read(Flag(flags[0]))
        for name in flags[1:]:
            condition = Op("||", (condition, Read(Flag(name))), FLAG_SIZE)
        if negate:
            condition = Op("!", (condition,), FLAG_SIZE)
        return condition

    @staticmethod
    def status_compare(other):
        """fcom, fucom, ficom and ftst: ST(0) compared with `other`, in the status word's condition bits."""
        a, b = Temp("a", 8, "d"), Temp("b", 8, "d")
        return [Write(a, Read(ST0)), Write(b, other), Write(STATUS, status_bits(compare_status(Read(a), Read(b))))]

    @staticmethod
    def flag_compare(other, pop):
        """fcomi and fucomi: like comisd, unordered sets ZF, PF and CF."""
        a, b = Temp("a", 8, "d"), Temp("b", 8, "d")
        one, zero = Const(1, FLAG_SIZE), Const(0, FLAG_SIZE)
        unordered = Op("||", (is_nan(Read(a)), is_nan(Read(b))), FLAG_SIZE)
        # PF is set by an even parity of the byte recorded for it: 0 sets it, 1 clears it
        when_unordered = (Write(Flag("zf"), one), Write(Flag("cf"), one), Write(Flag("pf"), Parity(Const(0, 1))))
        when_ordered = (Write(Flag("zf"), Op("==", (Read(a), Read(b)), FLAG_SIZE)),
                        Write(Flag("cf"), Op("<", (Read(a), Read(b)), FLAG_SIZE)),
                        Write(Flag("pf"), Parity(Const(1, 1))))
        return ([Write(a, Read(ST0)), Write(b, Read(other)), If(unordered, when_unordered, when_ordered),
                 Write(Flag("of"), zero), Write(Flag("sf"), zero)] + pops(1 if pop else 0))

    @staticmethod
    def examine():
        """fxam: C1 is ST(0)'s sign; C3, C2 and C0 say whether it is a NaN, an infinity, zero or a normal number."""
        value = Temp("v", 8, "d")
        sign = select(Op("signbit", (Read(value),), FLAG_SIZE), Const(C1, 2), Const(0, 2))
        kind = select(is_nan(Read(value)), Const(C0, 2),
                      select(Op("isinf", (Read(value),), FLAG_SIZE), Const(C0 | C2, 2),
                             select(Op("==", (Read(value), FloatConst(0.0)), FLAG_SIZE), Const(C3, 2),
                                    Const(C2, 2))))
        kept = Op("&", (Read(STATUS), Const(~(C0 | C1 | C2 | C3) & 0xFFFF, 2)), 2)
        return [Write(value, Read(ST0)), Write(STATUS, Op("|", (Op("|", (kept, sign), 2), kind), 2))]

    @staticmethod
    def x87_stack(mnemonic, ops):
        if mnemonic == "fstp" and not ops:
            return [X87Pop()]
        if mnemonic == "fincstp":
            return [Write(TOP, Op("&", (Op("+", (Read(TOP), Const(1, 4)), 4), Const(7, 4)), 4))]
        if mnemonic == "fdecstp":
            return [Write(TOP, Op("&", (Op("-", (Read(TOP), Const(1, 4)), 4), Const(7, 4)), 4))]
        if mnemonic == "ffreep":
            return [X87Pop()]
        if mnemonic in NO_EFFECT:
            return []
        return None
