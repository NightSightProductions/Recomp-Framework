"""SSE instructions (as capstone decodes them) -> IR: moves, scalar and packed float arithmetic, bitwise logic,
scalar compares and conversions, rounding, sign masks and MXCSR.

The Lifter (lift.py) uses SseLifter's methods. They read their operands in the order the translators do, so a
translation reads guest memory in the same order.
"""
import re

from capstone import x86 as X

from .errors import NotLifted
from .lift_mmx import XmmStandIn
from .nodes import Const, Field, Flag, If, Memory, Mxcsr, Op, Parity, Read, Temp, Write, Xmm, FLAG_SIZE

FULL_MOVES = ("movaps", "movups", "movdqa", "movdqu", "movapd", "movupd", "movntps", "movntdq", "movntpd", "lddqu",
              "movntdqa")
HALF_MOVES = ("movlps", "movlpd", "movhps", "movhpd")
SCALAR_OPERATION = re.compile(r"(add|sub|mul|div|min|max|sqrt)(ss|sd)$")
PACKED_ARITHMETIC = re.compile(r"(add|sub|mul|div)(ps|pd)$")
ARITHMETIC = {"add": "+", "sub": "-", "mul": "*", "div": "/"}
BITWISE = {"andps": "&", "andpd": "&", "pand": "&", "orps": "|", "orpd": "|", "por": "|",
           "xorps": "^", "xorpd": "^", "pxor": "^", "andnps": "andn", "andnpd": "andn", "pandn": "andn"}
# ss / sd -> the lane field (and kind) of the low lane
SCALAR_FIELD = {"ss": "f", "sd": "d"}
LANE_SIZE = {"f": 4, "d": 8}
COMPARES = ("comiss", "ucomiss", "comisd", "ucomisd")
TO_INTEGER = re.compile(r"cvt(t?)(ss|sd)2si$")
SCALAR_COMPARE = re.compile(r"cmp(eq|lt|le|unord|neq|nlt|nle|ord)(ss|sd)$")
# cmpss/cmpsd/cmpps/cmppd imm8 -> the predicate of the named forms (cmpltss...)
PREDICATES = ["eq", "lt", "le", "unord", "neq", "nlt", "nle", "ord"]
# roundss/sd/ps/pd imm8 bits 0-1 (bit 2 set: the MXCSR mode, taken as nearest)
ROUNDING = {0: "nearbyint", 1: "floor", 2: "ceil", 3: "trunc"}
LANES = {"f": 4, "d": 2}
# movmskps, movmskpd, pmovmskb -> the lane field, the number of lanes and a lane's sign bit
SIGN_MASKS = {"movmskps": ("u", 4, 31), "movmskpd": ("q", 2, 63), "pmovmskb": ("b", 16, 7)}


def is_nan(value):
    return Op("!=", (value, value), FLAG_SIZE)


def predicate(name, a, b):
    """The condition of a compare predicate on a and b."""
    if name == "unord":
        return Op("||", (is_nan(a), is_nan(b)), FLAG_SIZE)
    if name == "ord":
        return Op("!", (Op("||", (is_nan(a), is_nan(b)), FLAG_SIZE),), FLAG_SIZE)
    negated = name.startswith("n")
    operator = {"eq": "==", "lt": "<", "le": "<="}[name[1:] if negated else name]
    condition = Op(operator, (a, b), FLAG_SIZE)
    if negated:
        return Op("!", (condition,), FLAG_SIZE)
    return condition


class SseLifter:
    """The SSE part of the Lifter."""

    # ---------------- operands ----------------

    def is_xmm(self, op):
        if isinstance(op, XmmStandIn):
            return True
        return op.type == X.X86_OP_REG and (self.reg_name(op.reg) or "").startswith("xmm")

    def xmm(self, op):
        if isinstance(op, XmmStandIn):
            return op.temp   # an MMX instruction's operand (lift_mmx.py)
        if not self.is_xmm(op):
            raise NotLifted("not an xmm register")
        return Xmm(int(self.reg_name(op.reg)[3:]))

    def memory(self, op, size, kind="u"):
        if op.type != X.X86_OP_MEM:
            raise NotLifted("not memory")
        return Memory(self.address(op.mem), size, kind)

    def vector_source(self, op):
        """A whole xmm register, or 16 bytes of memory."""
        if self.is_xmm(op):
            return Read(self.xmm(op))
        return Read(self.memory(op, 16, "x"))

    def lane_source(self, op, field):
        """The low lane of an xmm register (field "f" or "d"), or a float or double in memory."""
        if self.is_xmm(op):
            return Read(Field(self.xmm(op), field, 0))
        return Read(self.memory(op, LANE_SIZE[field], field))

    # ---------------- instructions ----------------

    def sse(self, mnemonic, ops):
        """The statements of an SSE instruction, or None when the mnemonic isn't one of the SSE instructions covered
        (movsd and cmpsd without an xmm operand are string instructions)."""
        has_xmm = any(self.is_xmm(op) for op in ops)
        if mnemonic in FULL_MOVES:
            return self.full_move(*self.two(ops))
        if mnemonic in ("movss", "movsd") and has_xmm:
            return self.scalar_move(SCALAR_FIELD[mnemonic[-2:]], *self.two(ops))
        if mnemonic in ("movd", "movq") and has_xmm:
            return self.integer_move(*self.two(ops))
        if mnemonic in HALF_MOVES:
            return self.half_move(mnemonic, *self.two(ops))
        scalar = SCALAR_OPERATION.match(mnemonic)
        if scalar:
            operation, width = scalar.groups()
            return self.scalar_arithmetic(operation, SCALAR_FIELD[width], *self.two(ops))
        packed = PACKED_ARITHMETIC.match(mnemonic)
        if packed:
            operation, width = packed.groups()
            return self.packed_arithmetic(ARITHMETIC[operation], "vf" if width == "ps" else "vd", *self.two(ops))
        if mnemonic in BITWISE:
            return self.bitwise(BITWISE[mnemonic], *self.two(ops))
        return self.sse_compare_and_convert(mnemonic, ops)

    def sse_compare_and_convert(self, mnemonic, ops):
        if mnemonic in COMPARES:
            return self.compare_to_flags(SCALAR_FIELD[mnemonic[-2:]], *self.two(ops))
        if mnemonic in ("cvtss2sd", "cvtsd2ss"):
            destination, source = self.two(ops)
            to_field, from_field = ("d", "f") if mnemonic == "cvtss2sd" else ("f", "d")
            value = Op("convert", (self.lane_source(source, from_field),), LANE_SIZE[to_field], to_field)
            return [Write(Field(self.xmm(destination), to_field, 0), value)]
        if mnemonic in ("cvtsi2ss", "cvtsi2sd"):
            destination, source = self.two(ops)
            field = SCALAR_FIELD[mnemonic[-2:]]
            value = Op("from_signed", (self.value(source, 4),), LANE_SIZE[field], field)
            return [Write(Field(self.xmm(destination), field, 0), value)]
        to_integer = TO_INTEGER.match(mnemonic)
        if to_integer:
            # cvtt*: towards 0; cvt*: as MXCSR says
            truncated, width = to_integer.groups()
            destination, source = self.two(ops)
            target = self.location(destination)
            lane = self.lane_source(source, SCALAR_FIELD[width])
            if target.size == 8:
                if not truncated:
                    raise NotLifted("cvtss2si/cvtsd2si to 64 bits")
                return [Write(target, Op("to_int64_truncated", (lane,), 8))]
            operator = "to_int32_truncated" if truncated else "to_int32"
            return [Write(target, Op(operator, (lane,), 4))]
        compare = SCALAR_COMPARE.match(mnemonic)
        if compare:
            name, width = compare.groups()
            return self.scalar_compare(name, SCALAR_FIELD[width], *self.two(ops))
        if mnemonic in ("cmpss", "cmpsd", "cmpps", "cmppd") and len(ops) == 3 and self.is_xmm(ops[0]):
            # the immediate form: as the named predicate (cmpltss...)
            return self.sse("cmp" + PREDICATES[ops[2].imm & 7] + mnemonic[3:], ops[:2])
        if mnemonic in ("rsqrtss", "rcpss"):
            # exact, where the CPU approximates
            destination, source = self.two(ops)
            value = self.lane_source(source, "f")
            if mnemonic == "rsqrtss":
                value = Op("sqrt", (value,), 4, "f")
            return [Write(Field(self.xmm(destination), "f", 0), Op("reciprocal", (value,), 4, "f"))]
        if mnemonic in ("roundss", "roundsd", "roundps", "roundpd") and len(ops) == 3:
            return self.round(mnemonic, *ops)
        if mnemonic in SIGN_MASKS:
            return self.sign_mask(mnemonic, *self.two(ops))
        if mnemonic == "stmxcsr" and len(ops) == 1:
            return [Write(self.location(ops[0]), Read(Mxcsr()))]
        if mnemonic == "ldmxcsr" and len(ops) == 1:
            return [Write(Mxcsr(), self.value(ops[0], 4))]
        return None

    # ---------------- moves ----------------

    def full_move(self, destination, source):
        if self.is_xmm(destination):
            return [Write(self.xmm(destination), self.vector_source(source))]
        return [Write(self.memory(destination, 16, "x"), Read(self.xmm(source)))]

    def scalar_move(self, field, destination, source):
        """movss/movsd: register to register keeps the destination's upper lanes; a load clears them."""
        size = LANE_SIZE[field]
        if self.is_xmm(destination) and self.is_xmm(source):
            return [Write(Field(self.xmm(destination), field, 0), Read(Field(self.xmm(source), field, 0)))]
        if self.is_xmm(destination):
            x = Temp("x", 16, "x")
            return [Write(x, Const(0, 16)),
                    Write(Field(x, field, 0), Read(self.memory(source, size, field))),
                    Write(self.xmm(destination), Read(x))]
        return [Write(self.memory(destination, size, field), Read(Field(self.xmm(source), field, 0)))]

    def integer_move(self, destination, source):
        """movd/movq between an xmm register and a general register or memory: a load clears the upper lanes."""
        if self.is_xmm(destination):
            if self.is_xmm(source):
                value = Read(Field(self.xmm(source), "q", 0))
            else:
                value = Read(self.location(source))
                if value.size != 8:
                    value = Op("zext", (value,), 8)
            x = Temp("x", 16, "x")
            return [Write(x, Const(0, 16)), Write(Field(x, "q", 0), value), Write(self.xmm(destination), Read(x))]
        target = self.location(destination)
        field = "q" if target.size == 8 else "u"
        return [Write(target, Read(Field(self.xmm(source), field, 0)))]

    def half_move(self, mnemonic, destination, source):
        """movl*/movh*: the low or high quadword, to or from memory."""
        half = 0 if mnemonic.startswith("movl") else 1
        if self.is_xmm(destination):
            return [Write(Field(self.xmm(destination), "q", half), Read(self.memory(source, 8)))]
        return [Write(self.memory(destination, 8), Read(Field(self.xmm(source), "q", half)))]

    # ---------------- arithmetic and logic ----------------

    def scalar_arithmetic(self, operation, field, destination, source):
        """The low lane only (the rest of the destination is kept)."""
        size = LANE_SIZE[field]
        value = self.lane_source(source, field)
        lane = Field(self.xmm(destination), field, 0)
        if operation in ARITHMETIC:
            return [Write(lane, Op(ARITHMETIC[operation], (Read(lane), value), size, field))]
        if operation == "sqrt":
            return [Write(lane, Op("sqrt", (value,), size, field))]
        # min and max: when the lanes are equal or either is NaN, the source, like SSE
        b = Temp("b", size, field)
        if operation == "min":
            keeps_destination = Op("<", (Read(lane), Read(b)), FLAG_SIZE)
        else:
            keeps_destination = Op("<", (Read(b), Read(lane)), FLAG_SIZE)
        chosen = Op("select", (keeps_destination, Read(lane), Read(b)), size, field)
        return [Write(b, value), Write(lane, chosen)]

    def packed_arithmetic(self, operator, field, destination, source):
        """Every lane: four floats (field "vf") or two doubles ("vd")."""
        b, a = Temp("b", 16, "x"), Temp("a", 16, "x")
        result = Op(operator, (Read(Field(a, field)), Read(Field(b, field))), 16, field)
        return [Write(b, self.vector_source(source)),
                Write(a, Read(self.xmm(destination))),
                Write(Field(a, field), result),
                Write(self.xmm(destination), Read(a))]

    def bitwise(self, operator, destination, source):
        """and, or, xor and andn (~destination & source) of all 128 bits."""
        destination_xmm = self.xmm(destination)
        if operator == "^" and self.is_xmm(source) and source.reg == destination.reg:
            # the zeroing idiom
            return [Write(destination_xmm, Const(0, 16))]
        b, a = Temp("b", 16, "x"), Temp("a", 16, "x")
        left, right = Read(Field(a, "vq")), Read(Field(b, "vq"))
        if operator == "andn":
            result = Op("&", (Op("~", (left,), 16, "vq"), right), 16, "vq")
        else:
            result = Op(operator, (left, right), 16, "vq")
        return [Write(b, self.vector_source(source)),
                Write(a, Read(destination_xmm)),
                Write(Field(a, "vq"), result),
                Write(destination_xmm, Read(a))]

    # ---------------- compares, conversions and rounding ----------------

    def compare_to_flags(self, field, left_op, right_op):
        """comis/ucomis: the flags of an unsigned compare of the low lanes; unordered (a NaN): ZF, PF and CF set.
        OF and SF are cleared."""
        a, b = Temp("a", 8, "d"), Temp("b", 8, "d")
        left = Read(Field(self.xmm(left_op), field, 0))
        right = self.lane_source(right_op, field)
        if field == "f":
            left, right = Op("convert", (left,), 8, "d"), Op("convert", (right,), 8, "d")
        unordered = Op("||", (is_nan(Read(a)), is_nan(Read(b))), FLAG_SIZE)
        # PF from the parity byte: 0 gives PF set, 1 PF clear
        when_unordered = (Write(Flag("zf"), Const(1, FLAG_SIZE)), Write(Flag("cf"), Const(1, FLAG_SIZE)),
                          Write(Flag("pf"), Parity(Const(0, 4))))
        when_ordered = (Write(Flag("zf"), Op("==", (Read(a), Read(b)), FLAG_SIZE)),
                        Write(Flag("cf"), Op("<", (Read(a), Read(b)), FLAG_SIZE)),
                        Write(Flag("pf"), Parity(Const(1, 4))))
        return [Write(a, left), Write(b, right), If(unordered, when_unordered, when_ordered),
                Write(Flag("of"), Const(0, FLAG_SIZE)), Write(Flag("sf"), Const(0, FLAG_SIZE))]

    def scalar_compare(self, name, field, destination, source):
        """cmp<predicate>ss/sd: the low lane becomes all ones where the predicate holds, else zero."""
        size = LANE_SIZE[field]
        a, b = Temp("a", size, field), Temp("b", size, field)
        destination_xmm = self.xmm(destination)
        statements = [Write(a, Read(Field(destination_xmm, field, 0))), Write(b, self.lane_source(source, field))]
        all_ones = Const((1 << (8 * size)) - 1, size)
        mask = Op("select", (predicate(name, Read(a), Read(b)), all_ones, Const(0, size)), size)
        lane = Field(destination_xmm, "u" if field == "f" else "q", 0)
        return statements + [Write(lane, mask)]

    def round(self, mnemonic, destination, source, immediate):
        """roundss/sd/ps/pd: the immediate's mode (bit 2: MXCSR's, taken as to nearest)."""
        if immediate.imm & 4:
            operator = "nearbyint"
        else:
            operator = ROUNDING[immediate.imm & 3]
        field = "f" if mnemonic[-1] == "s" else "d"
        size = LANE_SIZE[field]
        if mnemonic in ("roundss", "roundsd"):
            value = Op(operator, (self.lane_source(source, field),), size, field)
            return [Write(Field(self.xmm(destination), field, 0), value)]
        b = Temp("b", 16, "x")
        statements = [Write(b, self.vector_source(source))]
        for lane in range(LANES[field]):
            statements.append(Write(Field(b, field, lane), Op(operator, (Read(Field(b, field, lane)),), size, field)))
        return statements + [Write(self.xmm(destination), Read(b))]

    def sign_mask(self, mnemonic, destination, source):
        """movmskps, movmskpd and pmovmskb: the lanes' sign bits, as an integer."""
        source_xmm = self.xmm(source)
        field, lanes, top = SIGN_MASKS[mnemonic]
        size = 8 if field == "q" else 4
        mask = None
        for lane in range(lanes):
            sign = Op(">>", (Read(Field(source_xmm, field, lane)), Const(top, 4)), size)
            if lane:
                sign = Op("<<", (sign, Const(lane, 4)), size)
            mask = sign if mask is None else Op("|", (mask, sign), size)
        if size == 8:
            mask = Op("trunc", (mask,), 4)
        return [Write(self.location(destination), mask)]
