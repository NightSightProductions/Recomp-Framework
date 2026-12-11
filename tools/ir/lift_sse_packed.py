"""Packed SSE instructions (as capstone decodes them) -> IR: lane arithmetic, compares, min and max on vectors,
shifts, shuffles, unpacks, blends, inserts and extracts, saturating and averaging arithmetic, packing, conversions,
widening moves (pmovzx/pmovsx).

The Lifter (lift.py) uses PackedSseLifter's methods. A block works on copies of the operands, the source (s) read
before the destination (d), and ends by storing the result in the destination.
"""
import re

from capstone import x86 as X

from .errors import NotLifted
from .nodes import Const, Field, ForLanes, Op, Read, Shuffle, Temp, Write, Xmm, FLAG_SIZE, MASK_KIND

# mnemonic -> (vector field, operation): "+", "-", "*", "==", ">" (signed or not as the field), "min", "max"
VECTOR_LANES = {
    "paddb": ("vb", "+"), "paddw": ("vw", "+"), "paddd": ("vu", "+"), "paddq": ("vq", "+"),
    "psubb": ("vb", "-"), "psubw": ("vw", "-"), "psubd": ("vu", "-"), "psubq": ("vq", "-"),
    "pmullw": ("vw", "*"), "pmulld": ("vu", "*"),
    "pcmpeqb": ("vb", "=="), "pcmpeqw": ("vw", "=="), "pcmpeqd": ("vu", "=="),
    "pcmpgtb": ("vc", ">"), "pcmpgtw": ("vh", ">"), "pcmpgtd": ("vi", ">"),
    "pmaxsw": ("vh", "max"), "pminsw": ("vh", "min"), "pmaxub": ("vb", "max"), "pminub": ("vb", "min"),
    "minps": ("vf", "min"), "maxps": ("vf", "max"), "minpd": ("vd", "min"), "maxpd": ("vd", "max"),
    # SSE4.1
    "pcmpeqq": ("vq", "=="),
    "pmaxsb": ("vc", "max"), "pminsb": ("vc", "min"), "pmaxuw": ("vw", "max"), "pminuw": ("vw", "min"),
    "pmaxsd": ("vi", "max"), "pminsd": ("vi", "min"), "pmaxud": ("vu", "max"), "pminud": ("vu", "min"),
}
PACKED_COMPARE = re.compile(r"cmp(eq|lt|le|unord|neq|nlt|nle|ord)(ps|pd)$")
PREDICATES = ["eq", "lt", "le", "unord", "neq", "nlt", "nle", "ord"]
SHIFT_FORM = re.compile(r"ps(ll|rl|ra)(w|d|q)$")
# lane width -> (unsigned vector, signed vector, bits)
SHIFT_LANES = {"w": ("vw", "vh", 16), "d": ("vu", "vi", 32), "q": ("vq", "vl", 64)}
UNPACK_FORM = re.compile(r"p?unpck(l|h)(bw|wd|dq|qdq|ps|pd)$")
UNPACK_LANES = {"bw": ("vb", 16), "wd": ("vw", 8), "dq": ("vu", 4), "qdq": ("vq", 2), "ps": ("vu", 4), "pd": ("vq", 2)}
# two-operand shuffles: mnemonic -> (vector field, indices into destination + source)
TWO_SOURCE_SHUFFLES = {"movlhps": ("vq", (0, 2)), "movhlps": ("vq", (3, 1))}
# one-source shuffles of the source: mnemonic -> (vector field, indices)
SOURCE_SHUFFLES = {"movshdup": ("vu", (1, 1, 3, 3)), "movsldup": ("vu", (0, 0, 2, 2)), "movddup": ("vq", (0, 0))}
HORIZONTAL = {"haddps": "+", "hsubps": "-"}
EXTRACTS = {"pextrd": ("u", 4), "extractps": ("u", 4), "pextrb": ("b", 16), "pextrq": ("q", 2)}
# a general register or memory into a lane, by the immediate: mnemonic -> (lane field, lanes)
INSERTS = {"pinsrb": ("b", 16), "pinsrw": ("w", 8), "pinsrd": ("u", 4), "pinsrq": ("q", 2)}
# bit k of the immediate takes lane k from the source: mnemonic -> (vector field, lanes)
BLENDS = {"blendps": ("vu", 4), "blendpd": ("vq", 2), "pblendw": ("vw", 8)}
# lane k from the source where xmm0's lane k has its sign bit set: mnemonic -> (signed vector field, lane bits)
VARIABLE_BLENDS = {"blendvps": ("vi", 32), "blendvpd": ("vl", 64), "pblendvb": ("vc", 8)}
WIDENING_MOVE = re.compile(r"pmov(s|z)x(bw|bd|bq|wd|wq|dq)$")
# a lane width letter -> (unsigned lane field, size)
WIDTHS = {"b": ("b", 1), "w": ("w", 2), "d": ("u", 4), "q": ("q", 8)}
# lane by lane: mnemonic -> (lane field, lanes, operation); see lane_value
LANES = {
    "pmulhw": ("w", 8, "multiply high signed"), "pmulhuw": ("w", 8, "multiply high"),
    "paddsw": ("w", 8, "add saturate signed"), "psubsw": ("w", 8, "subtract saturate signed"),
    "paddsb": ("b", 16, "add saturate signed"), "psubsb": ("b", 16, "subtract saturate signed"),
    "paddusb": ("b", 16, "add saturate"), "paddusw": ("w", 8, "add saturate"),
    "psubusb": ("b", 16, "subtract saturate"), "psubusw": ("w", 8, "subtract saturate"),
    "pavgb": ("b", 16, "average"), "pavgw": ("w", 8, "average"),
    "sqrtps": ("f", 4, "sqrt"), "sqrtpd": ("d", 2, "sqrt"),
    "rcpps": ("f", 4, "reciprocal"), "rsqrtps": ("f", 4, "reciprocal sqrt"),
}
PACKS = {"packsswb": ("w", "b", True), "packuswb": ("w", "b", False), "packssdw": ("u", "w", True)}
CONVERSIONS = ("cvtps2pd", "cvtpd2ps", "cvtdq2ps", "cvtdq2pd", "cvtps2dq", "cvttps2dq", "cvtpd2dq", "cvttpd2dq")
LANE_SIZE = {"b": 1, "w": 2, "u": 4, "q": 8, "f": 4, "d": 8}


def vector(base, field):
    return Read(Field(base, field))


def lane(base, field, index):
    return Read(Field(base, field, index))


def number(value, size=4):
    """value (maybe negative) as a constant of `size` bytes."""
    return Const(value & ((1 << (8 * size)) - 1), size)


def widen(value, signed):
    """An integer lane widened to 32 bits."""
    return Op("sext" if signed else "zext", (value,), 4)


def clamp(value, low, high):
    """A signed 32-bit value limited to low..high."""
    below = Op("s<", (value, number(low)), FLAG_SIZE)
    above = Op("s<", (number(high), value), FLAG_SIZE)
    return Op("select", (below, number(low), Op("select", (above, number(high), value), 4)), 4)


def lane_value(operation, a, b, size):
    """One lane of a LANES operation, a the destination's lane and b the source's (unsigned of `size` bytes, or
    floats). Integer lanes are worked out in 32 bits and truncated."""
    if operation in ("sqrt", "reciprocal", "reciprocal sqrt"):
        kind = b.kind   # "f" or "d"
        if operation == "sqrt":
            return Op("sqrt", (b,), size, kind)
        if operation == "reciprocal":
            return Op("reciprocal", (b,), size, kind)
        return Op("reciprocal", (Op("sqrt", (b,), size, kind),), size, kind)
    signed = operation.endswith("signed")
    left, right = widen(a, signed), widen(b, signed)
    bits = 8 * size
    if operation.startswith("multiply high"):
        product = Op("*", (left, right), 4)
        result = Op("sar" if signed else ">>", (product, Const(bits, 4)), 4)
    elif operation.startswith(("add saturate", "subtract saturate")):
        combined = Op("+" if operation.startswith("add") else "-", (left, right), 4)
        if signed:
            result = clamp(combined, -(1 << (bits - 1)), (1 << (bits - 1)) - 1)
        elif operation.startswith("add"):
            largest = Const((1 << bits) - 1, 4)
            result = Op("select", (Op("<", (largest, combined), FLAG_SIZE), largest, combined), 4)
        else:
            result = Op("select", (Op("<", (right, left), FLAG_SIZE), combined, Const(0, 4)), 4)
    else:   # average, rounding up
        result = Op(">>", (Op("+", (Op("+", (left, right), 4), Const(1, 4)), 4), Const(1, 4)), 4)
    return Op("trunc", (result,), size)


def mask(operator, a, b, kind):
    return Op(operator, (a, b), 16, kind)


class PackedSseLifter:
    """The packed SSE part of the Lifter."""

    def packed_source(self, op):
        """(statements, the source as an XMM value): a register, 16 bytes of memory, or a smaller memory operand in
        the low lane (the rest zero)."""
        if self.is_xmm(op):
            return [], Read(self.xmm(op))
        if op.type != X.X86_OP_MEM:
            raise NotLifted("packed source")
        if op.size == 16:
            return [], Read(self.memory(op, 16, "x"))
        low = Temp("low", 16, "x")
        value = Read(self.location(op))
        if value.size != 8:
            value = Op("zext", (value,), 8)
        return [Write(low, Const(0, 16)), Write(Field(low, "q", 0), value)], Read(low)

    def packed_sse(self, mnemonic, ops):
        """The statements of a packed SSE instruction covered here, or None."""
        if not ops:
            return None
        if not self.is_xmm(ops[0]):
            return self.packed_to_general(mnemonic, ops)
        immediate = ops[-1].imm if ops[-1].type == X.X86_OP_IMM else None
        has_source = len(ops) > 1 and (self.is_xmm(ops[1]) or ops[1].type == X.X86_OP_MEM)
        if mnemonic in VECTOR_LANES and has_source:
            return self.vector_lanes(*VECTOR_LANES[mnemonic], ops[0], ops[1])
        compare = PACKED_COMPARE.match(mnemonic)
        if compare and has_source:
            return self.packed_compare(*compare.groups(), ops[0], ops[1])
        if mnemonic in ("cmpps", "cmppd") and len(ops) == 3:
            return self.packed_compare(PREDICATES[ops[2].imm & 7], mnemonic[3:], ops[0], ops[1])
        shift = SHIFT_FORM.match(mnemonic)
        if shift and immediate is not None:
            return self.shift_by_constant(*shift.groups(), self.xmm(ops[0]), immediate)
        if mnemonic in ("pslldq", "psrldq") and immediate is not None:
            return self.byte_shift(mnemonic, self.xmm(ops[0]), immediate)
        unpack = UNPACK_FORM.match(mnemonic)
        if unpack and has_source:
            return self.unpack(*unpack.groups(), ops[0], ops[1])
        if mnemonic in TWO_SOURCE_SHUFFLES and has_source:
            field, indices = TWO_SOURCE_SHUFFLES[mnemonic]
            return self.two_source_shuffle(field, indices, ops[0], ops[1])
        if mnemonic in SOURCE_SHUFFLES and has_source:
            field, indices = SOURCE_SHUFFLES[mnemonic]
            return self.source_shuffle(field, indices, ops[0], ops[1])
        if mnemonic in HORIZONTAL and has_source:
            return self.horizontal(HORIZONTAL[mnemonic], ops[0], ops[1])
        if mnemonic in VARIABLE_BLENDS and has_source:
            # the mask register xmm0 may be written out as a third operand
            return self.variable_blend(*VARIABLE_BLENDS[mnemonic], ops[0], ops[1])
        widening = WIDENING_MOVE.match(mnemonic)
        if widening and has_source:
            return self.widening_move(*widening.groups(), ops[0], ops[1])
        if immediate is not None and len(ops) == 3:
            return self.immediate_shuffle(mnemonic, ops[0], ops[1], immediate)
        if not has_source:
            return None
        if mnemonic in LANES:
            return self.lanes(*LANES[mnemonic], ops[0], ops[1])
        if shift:
            return self.shift_by_register(*shift.groups(), ops[0], ops[1])
        if mnemonic in PACKS:
            return self.pack(*PACKS[mnemonic], ops[0], ops[1])
        if mnemonic in CONVERSIONS:
            return self.conversion(mnemonic, ops[0], ops[1])
        if mnemonic in ("pmuludq", "pmaddwd", "psadbw", "pshufb"):
            return getattr(self, mnemonic)(ops[0], ops[1])
        return None

    # ---------------- lane arithmetic and compares ----------------

    def vector_lanes(self, field, operation, destination_op, source_op):
        statements, source = self.packed_source(source_op)
        s, d = Temp("s", 16, "x"), Temp("d", 16, "x")
        a, b = vector(d, field), vector(s, field)
        if operation in ("+", "-", "*"):
            result = Op(operation, (a, b), 16, field)
        elif operation == "==":
            result = mask("==", a, b, field)
        elif operation == ">":
            result = mask("<", b, a, field)
        else:
            # min: a where a < b, else b (equal or NaN: the source); max: a where b < a
            keeps_destination = mask("<", a, b, MASK_KIND[field]) if operation == "min" else \
                mask("<", b, a, MASK_KIND[field])
            result = Op("select", (keeps_destination, a, b), 16, field)
        return statements + [Write(s, source), Write(d, Read(self.xmm(destination_op))),
                             Write(Field(d, field), result), Write(self.xmm(destination_op), Read(d))]

    def packed_compare(self, name, width, destination_op, source_op):
        """cmp<predicate>ps/pd: each lane all ones where the predicate holds, else zero."""
        statements, source = self.packed_source(source_op)
        field = "vf" if width == "ps" else "vd"
        kind = MASK_KIND[field]
        s, d = Temp("s", 16, "x"), Temp("d", 16, "x")
        a, b = vector(d, field), vector(s, field)
        if name in ("unord", "ord"):
            either_nan = Op("|", (mask("!=", a, a, kind), mask("!=", b, b, kind)), 16, kind)
            result = either_nan if name == "unord" else Op("~", (either_nan,), 16, kind)
        else:
            negated = name.startswith("n")
            operator = {"eq": "==", "lt": "<", "le": "<="}[name[1:] if negated else name]
            result = mask(operator, a, b, kind)
            if negated:
                result = Op("~", (result,), 16, kind)
        return statements + [Write(s, source), Write(d, Read(self.xmm(destination_op))),
                             Write(Field(d, kind), result), Write(self.xmm(destination_op), Read(d))]

    # ---------------- shifts ----------------

    @staticmethod
    def shift_by_constant(kind, width, destination, count):
        """psll/psrl/psra by an immediate: every lane; past the lane width, logical shifts clear it and arithmetic
        ones fill it with the sign."""
        unsigned_field, signed_field, bits = SHIFT_LANES[width]
        if kind == "ra":
            shifted = Op(">>", (vector(destination, signed_field), Const(min(count, bits - 1), 4)), 16, signed_field)
            return [Write(Field(destination, signed_field), shifted)]
        if count >= bits:
            return [Write(destination, Const(0, 16))]
        operator = "<<" if kind == "ll" else ">>"
        shifted = Op(operator, (vector(destination, unsigned_field), Const(count, 4)), 16, unsigned_field)
        return [Write(Field(destination, unsigned_field), shifted)]

    @staticmethod
    def byte_shift(mnemonic, destination, count):
        """pslldq/psrldq: the whole register by bytes, zeros shifted in."""
        count = min(count, 16)
        d, zero = Temp("d", 16, "x"), Temp("zero", 16, "x")
        # lanes 0-15 are the destination's bytes, 16-31 zeros
        if mnemonic == "pslldq":
            indices = tuple(16 if k < count else k - count for k in range(16))
        else:
            indices = tuple(k + count if k + count < 16 else 16 for k in range(16))
        shuffled = Shuffle(vector(d, "vb"), vector(zero, "vb"), indices, "vb")
        return [Write(d, Read(destination)), Write(zero, Const(0, 16)), Write(Field(d, "vb"), shuffled),
                Write(destination, Read(d))]

    # ---------------- shuffles ----------------

    def unpack(self, half, width, destination_op, source_op):
        """Interleave the low (or high) halves of the destination and the source."""
        field, lanes = UNPACK_LANES[width]
        first = 0 if half == "l" else lanes // 2
        indices = []
        for k in range(lanes // 2):
            indices += [first + k, lanes + first + k]
        return self.two_source_shuffle(field, tuple(indices), destination_op, source_op)

    def two_source_shuffle(self, field, indices, destination_op, source_op):
        statements, source = self.packed_source(source_op)
        s, d = Temp("s", 16, "x"), Temp("d", 16, "x")
        shuffled = Shuffle(vector(d, field), vector(s, field), indices, field)
        return statements + [Write(s, source), Write(d, Read(self.xmm(destination_op))),
                             Write(Field(d, field), shuffled), Write(self.xmm(destination_op), Read(d))]

    def source_shuffle(self, field, indices, destination_op, source_op):
        statements, source = self.packed_source(source_op)
        s = Temp("s", 16, "x")
        shuffled = Shuffle(vector(s, field), vector(s, field), indices, field)
        return statements + [Write(s, source), Write(Field(s, field), shuffled),
                             Write(self.xmm(destination_op), Read(s))]

    def horizontal(self, operator, destination_op, source_op):
        """haddps/hsubps: neighbouring lanes of the destination, then of the source, added (or subtracted)."""
        statements, source = self.packed_source(source_op)
        s, d = Temp("s", 16, "x"), Temp("d", 16, "x")
        evens = Shuffle(vector(d, "vf"), vector(s, "vf"), (0, 2, 4, 6), "vf")
        odds = Shuffle(vector(d, "vf"), vector(s, "vf"), (1, 3, 5, 7), "vf")
        return statements + [Write(s, source), Write(d, Read(self.xmm(destination_op))),
                             Write(Field(d, "vf"), Op(operator, (evens, odds), 16, "vf")),
                             Write(self.xmm(destination_op), Read(d))]

    def immediate_shuffle(self, mnemonic, destination_op, source_op, immediate):
        """shufps, shufpd, pshufd, pshuflw, pshufhw, the inserts, the blends and insertps, by their immediate."""
        if mnemonic == "shufps":
            indices = (immediate & 3, (immediate >> 2) & 3, 4 + ((immediate >> 4) & 3), 4 + ((immediate >> 6) & 3))
            return self.two_source_shuffle("vu", indices, destination_op, source_op)
        if mnemonic == "shufpd":
            return self.two_source_shuffle("vq", (immediate & 1, 2 + ((immediate >> 1) & 1)), destination_op,
                                           source_op)
        if mnemonic == "pshufd":
            indices = tuple((immediate >> (2 * k)) & 3 for k in range(4))
            return self.source_shuffle("vu", indices, destination_op, source_op)
        if mnemonic in ("pshuflw", "pshufhw"):
            # four words of the low (or high) half; the other half is kept
            first = 0 if mnemonic == "pshuflw" else 4
            indices = list(range(8))
            indices[first:first + 4] = [first + ((immediate >> (2 * k)) & 3) for k in range(4)]
            return self.source_shuffle("vw", tuple(indices), destination_op, source_op)
        if mnemonic in INSERTS:
            field, lanes = INSERTS[mnemonic]
            value = self.value(source_op)
            size = LANE_SIZE[field]
            if value.size != size:
                value = Op("trunc", (value,), size)
            return [Write(Field(self.xmm(destination_op), field, immediate % lanes), value)]
        if mnemonic in BLENDS:
            field, lanes = BLENDS[mnemonic]
            indices = tuple(lanes + k if immediate >> k & 1 else k for k in range(lanes))
            return self.two_source_shuffle(field, indices, destination_op, source_op)
        if mnemonic == "insertps":
            return self.insertps(destination_op, source_op, immediate)
        return None

    def insertps(self, destination_op, source_op, immediate):
        """insertps: bits 6-7 of the immediate pick the source lane (a register's; memory gives one float), bits
        4-5 the destination lane it goes to, and bits 0-3 the lanes then cleared."""
        if self.is_xmm(source_op):
            value = Read(Field(self.xmm(source_op), "u", (immediate >> 6) & 3))
        else:
            value = Read(self.location(source_op))
        d = Temp("d", 16, "x")
        statements = [Write(d, Read(self.xmm(destination_op))), Write(Field(d, "u", (immediate >> 4) & 3), value)]
        statements += [Write(Field(d, "u", k), Const(0, 4)) for k in range(4) if immediate >> k & 1]
        return statements + [Write(self.xmm(destination_op), Read(d))]

    # ---------------- blends and widening moves ----------------

    def variable_blend(self, field, bits, destination_op, source_op):
        """blendvps, blendvpd, pblendvb: xmm0's lanes shifted by their width less one (arithmetically) are all ones
        where the sign bit is set, the mask that picks the source's lane."""
        statements, source = self.packed_source(source_op)
        s, d, m = Temp("s", 16, "x"), Temp("d", 16, "x"), Temp("m", 16, "x")
        sign = Op(">>", (vector(m, field), Const(bits - 1, 4)), 16, field)
        blended = Op("select", (sign, vector(s, field), vector(d, field)), 16, field)
        return statements + [Write(s, source), Write(d, Read(self.xmm(destination_op))), Write(m, Read(Xmm(0))),
                             Write(Field(d, field), blended), Write(self.xmm(destination_op), Read(d))]

    def widening_move(self, sign, widths, destination_op, source_op):
        """pmovsx/pmovzx<from><to>: the source's low lanes, sign- or zero-extended to the wider lanes."""
        from_field = WIDTHS[widths[0]][0]
        to_field, to_size = WIDTHS[widths[1]]
        statements, source = self.packed_source(source_op)
        s, r, k = Temp("s", 16, "x"), Temp("r", 16, "x"), Temp("k", 4)
        extended = Op("sext" if sign == "s" else "zext", (lane(s, from_field, Read(k)),), to_size)
        return statements + [Write(s, source), Write(r, Const(0, 16)),
                             ForLanes(k, 16 // to_size, (Write(Field(r, to_field, Read(k)), extended),)),
                             Write(self.xmm(destination_op), Read(r))]

    # ---------------- extracts ----------------

    def packed_to_general(self, mnemonic, ops):
        """pextrw/pextrd/pextrb/extractps: a lane of an xmm register to a general register (or memory)."""
        if len(ops) != 3 or not self.is_xmm(ops[1]) or ops[2].type != X.X86_OP_IMM:
            return None
        if mnemonic == "pextrw":
            if ops[0].type != X.X86_OP_REG:
                raise NotLifted("pextrw to memory")
            field, lanes = "w", 8
        elif mnemonic in EXTRACTS:
            field, lanes = EXTRACTS[mnemonic]
        else:
            return None
        destination = self.location(ops[0])
        value = Read(Field(self.xmm(ops[1]), field, ops[2].imm % lanes))
        if value.size < destination.size:
            value = Op("zext", (value,), destination.size)
        elif value.size > destination.size:
            value = Op("trunc", (value,), destination.size)
        return [Write(destination, value)]

    # ---------------- lane by lane ----------------

    def operands_and_result(self, destination_op, source_op):
        """The statements reading the source (s) and the destination (d) and clearing a result (r)."""
        statements, source = self.packed_source(source_op)
        s, d, r = Temp("s", 16, "x"), Temp("d", 16, "x"), Temp("r", 16, "x")
        statements += [Write(s, source), Write(d, Read(self.xmm(destination_op))), Write(r, Const(0, 16))]
        return statements, s, d, r

    def lanes(self, field, count, operation, destination_op, source_op):
        statements, s, d, r = self.operands_and_result(destination_op, source_op)
        k = Temp("k", 4)
        value = lane_value(operation, lane(d, field, Read(k)), lane(s, field, Read(k)), LANE_SIZE[field])
        return statements + [ForLanes(k, count, (Write(Field(r, field, Read(k)), value),)),
                             Write(self.xmm(destination_op), Read(r))]

    def shift_by_register(self, kind, width, destination_op, source_op):
        """psll/psrl/psra by the source's low quadword: counts past the lane width clear the lane (or fill it with
        the sign)."""
        statements, source = self.packed_source(source_op)
        field = {"w": "w", "d": "u", "q": "q"}[width]
        size, bits = LANE_SIZE[field], 8 * LANE_SIZE[field]
        s, d, count, k = Temp("s", 16, "x"), Temp("d", 16, "x"), Temp("count", 8), Temp("k", 4)
        statements += [Write(s, source), Write(d, Read(self.xmm(destination_op))),
                       Write(count, Read(Field(s, "q", 0)))]
        value = lane(d, field, Read(k))
        wide = max(size, 4)
        in_range = Op("<", (Read(count), Const(bits, 8)), FLAG_SIZE)
        if kind == "ra":
            by = Op("trunc", (Op("select", (in_range, Read(count), Const(bits - 1, 8)), 8),), 4)
            shifted = Op("sar", (Op("sext", (value,), wide), by), wide)
        else:
            by = Op("trunc", (Read(count),), 4)
            operator = "<<" if kind == "ll" else ">>"
            shifted = Op("select", (in_range, Op(operator, (Op("zext", (value,), wide), by), wide), Const(0, wide)),
                         wide)
        if wide != size:
            shifted = Op("trunc", (shifted,), size)
        return statements + [ForLanes(k, 16 // size, (Write(Field(d, field, Read(k)), shifted),)),
                             Write(self.xmm(destination_op), Read(d))]

    def pack(self, from_field, to_field, signed, destination_op, source_op):
        """packsswb/packuswb/packssdw: both operands' lanes narrowed with saturation (signed lanes in), the
        destination's in the low half of the result, the source's in the high half."""
        statements, s, d, r = self.operands_and_result(destination_op, source_op)
        from_size, to_size = LANE_SIZE[from_field], LANE_SIZE[to_field]
        bits = 8 * to_size
        low, high = (-(1 << (bits - 1)), (1 << (bits - 1)) - 1) if signed else (0, (1 << bits) - 1)
        lanes = 16 // from_size
        k = Temp("k", 4)
        body = []
        for base, first_lane in ((d, 0), (s, lanes)):
            value = lane(base, from_field, Read(k))
            if from_size < 4:
                value = Op("sext", (value,), 4)
            narrowed = Op("trunc", (clamp(value, low, high),), to_size)
            index = Op("+", (Read(k), Const(first_lane, 4)), 4) if first_lane else Read(k)
            body.append(Write(Field(r, to_field, index), narrowed))
        return statements + [ForLanes(k, lanes, tuple(body)), Write(self.xmm(destination_op), Read(r))]

    def conversion(self, mnemonic, destination_op, source_op):
        """The packed conversions between floats, doubles and 32-bit integers. A conversion to fewer lanes clears
        the high quadword."""
        statements, source = self.packed_source(source_op)
        s, r = Temp("s", 16, "x"), Temp("r", 16, "x")
        statements += [Write(s, source), Write(r, Const(0, 16))]
        if mnemonic == "cvtdq2ps":
            statements.append(Write(Field(r, "vf"), Op("convert", (vector(s, "vi"),), 16, "vf")))
        elif mnemonic == "cvttps2dq":
            statements.append(Write(Field(r, "vi"), Op("to_int32_truncated", (vector(s, "vf"),), 16, "vi")))
        else:
            for k in range(4 if mnemonic == "cvtps2dq" else 2):
                statements.append(Write(*self.converted_lane(mnemonic, s, r, k)))
        return statements + [Write(self.xmm(destination_op), Read(r))]

    @staticmethod
    def converted_lane(mnemonic, s, r, k):
        """(lane of r, value) of one lane of a conversion."""
        if mnemonic == "cvtps2pd":
            return Field(r, "d", k), Op("convert", (lane(s, "f", k),), 8, "d")
        if mnemonic == "cvtpd2ps":
            return Field(r, "f", k), Op("convert", (lane(s, "d", k),), 4, "f")
        if mnemonic == "cvtdq2pd":
            return Field(r, "d", k), Op("from_signed", (lane(s, "u", k),), 8, "d")
        operator = "to_int32_truncated" if mnemonic.startswith("cvtt") else "to_int32"
        field = "f" if mnemonic == "cvtps2dq" else "d"
        return Field(r, "u", k), Op(operator, (lane(s, field, k),), 4)

    def pmuludq(self, destination_op, source_op):
        """The even 32-bit lanes multiplied into 64-bit products."""
        statements, s, d, r = self.operands_and_result(destination_op, source_op)
        for k in range(2):
            product = Op("*", (Op("zext", (lane(d, "u", 2 * k),), 8), Op("zext", (lane(s, "u", 2 * k),), 8)), 8)
            statements.append(Write(Field(r, "q", k), product))
        return statements + [Write(self.xmm(destination_op), Read(r))]

    def pmaddwd(self, destination_op, source_op):
        """Signed 16-bit lanes multiplied, neighbouring products added into 32-bit lanes (wrapping)."""
        statements, s, d, r = self.operands_and_result(destination_op, source_op)
        for k in range(4):
            products = [Op("*", (Op("sext", (lane(d, "w", 2 * k + j),), 4), Op("sext", (lane(s, "w", 2 * k + j),), 4)),
                           4) for j in range(2)]
            statements.append(Write(Field(r, "u", k), Op("+", tuple(products), 4)))
        return statements + [Write(self.xmm(destination_op), Read(r))]

    def psadbw(self, destination_op, source_op):
        """For each half, the sum of the bytes' absolute differences, in the half's low 16 bits."""
        statements, s, d, r = self.operands_and_result(destination_op, source_op)
        total, k = Temp("total", 4), Temp("k", 4)
        for half in range(2):
            index = Op("+", (Read(k), Const(8 * half, 4)), 4) if half else Read(k)
            a, b = Op("zext", (lane(d, "b", index),), 4), Op("zext", (lane(s, "b", index),), 4)
            difference = Op("select", (Op("<", (a, b), FLAG_SIZE), Op("-", (b, a), 4), Op("-", (a, b), 4)), 4)
            statements += [Write(total, Const(0, 4)),
                           ForLanes(k, 8, (Write(total, Op("+", (Read(total), difference), 4)),)),
                           Write(Field(r, "q", half), Op("zext", (Read(total),), 8))]
        return statements + [Write(self.xmm(destination_op), Read(r))]

    def pshufb(self, destination_op, source_op):
        """Each byte: the destination's byte the source's byte selects (its low 4 bits), or 0 where its top bit
        is set."""
        statements, s, d, r = self.operands_and_result(destination_op, source_op)
        k = Temp("k", 4)
        selector = lane(s, "b", Read(k))
        picked = lane(d, "b", Op("&", (Op("zext", (selector,), 4), Const(15, 4)), 4))
        top_bit_set = Op("!=", (Op("&", (selector, Const(0x80, 1)), 1), Const(0, 1)), FLAG_SIZE)
        value = Op("select", (top_bit_set, Const(0, 1), picked), 1)
        return statements + [ForLanes(k, 16, (Write(Field(r, "b", Read(k)), value),)),
                             Write(self.xmm(destination_op), Read(r))]
