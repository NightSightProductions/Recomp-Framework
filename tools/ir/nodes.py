"""The IR: what an x86 instruction does, independent of how a target's C spells it.

An instruction lifts to a list of statements: Writes, Ifs and Whiles around some of them, the block copy and fill of
the string instructions, and the pushes and pops of the x87 register stack. Each Write stores the value of an
expression in a location: a register, memory, a flag, an XMM, MMX or x87 register, or a temporary (a C local of the
instruction's block).
Expressions are small trees of constants, reads of locations and operators.

Every value has a size in bytes and a kind:
  "u"    an unsigned integer of 1, 2, 4 or 8 bytes (most values; a condition is a 0/1 "u" of size 4)
  "f"    a float (4 bytes), "d" a double (8); a Memory of size 10 and kind "d" is an x87 80-bit float, read and
         written as a double
  "x"    a whole XMM register's 16 bytes
  a vector, 16 bytes as lanes: "vb", "vw", "vu", "vq" (unsigned 8, 16, 32, 64-bit integers), "vc", "vh", "vi",
         "vl" (the same, signed), "vf" (4 floats), "vd" (2 doubles)
"""
from dataclasses import dataclass
from typing import Optional, Tuple

FLAG_SIZE = 4

# the parts of an XMM value (the fields of cpu32.h's XMM union) -> their size and kind; a lane field takes an index
XMM_FIELDS = {"b": (1, "u"), "w": (2, "u"), "u": (4, "u"), "q": (8, "u"), "f": (4, "f"), "d": (8, "d")}
VECTOR_KINDS = ("vb", "vw", "vu", "vq", "vc", "vh", "vi", "vl", "vf", "vd")
for _vector in VECTOR_KINDS:
    XMM_FIELDS[_vector] = (16, _vector)
# a vector kind -> the signed integer vector of its lane width, the kind of its lane masks
MASK_KIND = {"vb": "vc", "vc": "vc", "vw": "vh", "vh": "vh", "vu": "vi", "vi": "vi", "vq": "vl", "vl": "vl",
             "vf": "vi", "vd": "vl"}


# ---------------- locations ----------------

@dataclass(frozen=True)
class Register:
    """A general register or part of one: full is the whole register ("eax", "rax"), size the bytes accessed (al:
    1). A write of 1 or 2 bytes keeps the rest of the register; in 64-bit code, a write of 4 bytes clears the upper
    half (as x86-64 does)."""
    full: str
    size: int
    high_byte: bool = False   # bits 8-15 (ah, ch, dh, bh)


@dataclass(frozen=True)
class Address:
    """base + index*scale + displacement, in the segment (None: flat memory, "fs": the thread's TEB)."""
    base: Optional[str]
    index: Optional[str]
    scale: int
    displacement: int
    segment: Optional[str] = None


@dataclass(frozen=True)
class Memory:
    address: Address
    size: int
    kind: str = "u"


@dataclass(frozen=True)
class Flag:
    """One of cf, of, zf, sf, pf, df (the direction flag), each 0 or 1. A write to pf is given the result whose
    parity it is (see Parity)."""
    name: str
    size: int = FLAG_SIZE


@dataclass(frozen=True)
class Temp:
    """A local of the instruction's block."""
    name: str
    size: int
    kind: str = "u"


@dataclass(frozen=True)
class Xmm:
    """XMM register `number` (0-7), all 16 bytes."""
    number: int
    size: int = 16
    kind: str = "x"


@dataclass(frozen=True)
class Mm:
    """MMX register `number` (0-7), a 64-bit integer. The targets keep the MMX registers apart from the x87 ones."""
    number: int
    size: int = 8
    kind: str = "u"


@dataclass(frozen=True)
class Mxcsr:
    """The SSE control and status register."""
    size: int = 4
    kind: str = "u"


@dataclass(frozen=True)
class X87Register:
    """ST(index): the x87 register `index` places from the top of the register stack. The targets keep x87 values
    as doubles."""
    index: int
    size: int = 8
    kind: str = "d"


# the parts of the x87 state besides its registers -> their size: the control word, the status word (whose stack
# top bits, 11-13, aren't kept there: see "top") and the number of the register at the top of the stack (0-7)
X87_STATE = {"control": 2, "status": 2, "top": 4}


@dataclass(frozen=True)
class X87State:
    """A part of the x87 state: "control", "status" or "top" (see X87_STATE)."""
    part: str
    kind: str = "u"

    @property
    def size(self):
        return X87_STATE[self.part]


@dataclass(frozen=True)
class Field:
    """A part of an XMM value: `base` (an Xmm or a Temp of kind "x"), field one of XMM_FIELDS; a lane field ("b",
    "w", "u", "q", "f", "d") takes the lane's index: a number, or an expression (a ForLanes index, say) below the
    lane count."""
    base: object
    field: str
    index: object = None

    @property
    def size(self):
        return XMM_FIELDS[self.field][0]

    @property
    def kind(self):
        return XMM_FIELDS[self.field][1]


# ---------------- expressions ----------------

@dataclass(frozen=True)
class Const:
    """An unsigned integer; of size 16, the XMM value of all zeros (value 0)."""
    value: int
    size: int

    @property
    def kind(self):
        return "x" if self.size == 16 else "u"


@dataclass(frozen=True)
class FloatConst:
    """A floating-point number of kind "f" or "d"."""
    value: float
    kind: str = "d"

    @property
    def size(self):
        return 4 if self.kind == "f" else 8


@dataclass(frozen=True)
class Read:
    location: object   # Register, Memory, Flag, Temp, Xmm, Mm or Field

    @property
    def size(self):
        return self.location.size

    @property
    def kind(self):
        return getattr(self.location, "kind", "u")


@dataclass(frozen=True)
class AddressOf:
    """The address itself, without its segment (lea)."""
    address: Address
    size: int


@dataclass(frozen=True)
class Op:
    """An operator applied to operands, giving a value of `size` bytes and the `kind` (see the top).

    arithmetic and logic: "+", "-", "&", "|", "^" (two operands), "~" (one); "+", "-", "*" and "/" also on floats
    and vectors, "&", "|", "^" and "~" on "vq" vectors
    floats ("f", "d"): "sqrt"; "reciprocal" (1 / operand 0, floats only); "convert" (from another float kind);
    "from_signed" (from an integer, taken as signed); "nearbyint", "floor", "ceil", "trunc" (rounding)
    doubles ("d"): "neg", "abs", "sin", "cos", "tan", "exp2", "log2" (one operand); "atan2" (operand 0 / operand
    1), "fmod", "remainder" (C's, two operands); "scale" (operand 0 times 2 to the power of operand 1 truncated
    to an integer); "x87_round" (to an integer as the x87 control word says)
    floats to integers (size 4, kind "u"): "to_int32" rounds as MXCSR says, "to_int32_truncated" towards 0; a value
    out of range gives 0x80000000, as on x86; "to_int64_truncated" (size 8) the same in 64 bits
    tests of a float (size FLAG_SIZE): "signbit", "isinf"
    a condition on floats: "<", "<=", "==" and the others compare them as numbers
    vectors: "+", "-", "*" lane by lane; "<<", ">>" every lane by a count (">>" is arithmetic on signed vectors);
    a condition ("<", "<=", "==", "!=") gives each lane all ones where it holds, else zero, as a vector of the
    `kind` (MASK_KIND of the operands' kind, or another integer vector of that lane width); "select" takes such
    a mask lane by lane; "convert" from another vector kind of as many lanes; "to_int32_truncated" from "vf" to
    "vi", each lane as the scalar operator does
    shifts: "<<", ">>" (logical), "sar" (arithmetic); operand 1 is the count, below operand 0's width in bits
    multiply and divide: "*", "/", "%" (unsigned), "sdiv", "srem" (signed); dividing by 0 is undefined
    the same with a 128-bit product or dividend, on 64-bit operands: "mul_high", "smul_high" (the high 64 bits of
    the unsigned or signed product of operands 0 and 1); "div_wide", "rem_wide", "sdiv_wide", "srem_wide" (operand 0
    the high 64 bits and operand 1 the low 64 bits of the dividend, operand 2 the divisor; the quotient or
    remainder truncated to 64 bits)
    conditions (size FLAG_SIZE): "<", "<=" (unsigned), "s<" (signed), "==", "!=", "&&", "||", "!" (one operand)
    "bit": operand 0's bit number operand 1 (a Const)
    on 32 and 64-bit integers: "ctz", "clz" (the trailing and leading zero bits; undefined for 0), "popcount" (the
    1 bits), "bswap" (the bytes in reverse order)
    "zext", "sext": operand 0 widened to `size`; "trunc": its low `size` bytes
    "select": operand 1 when operand 0 (a condition) is nonzero, otherwise operand 2
    """
    operator: str
    operands: Tuple
    size: int
    kind: str = "u"


@dataclass(frozen=True)
class Shuffle:
    """The lanes of `first` and `second` (vectors of one kind) picked by `indices`: 0..n-1 are first's, n..2n-1
    second's. The result is a vector of the same kind, with as many lanes as indices."""
    first: object
    second: object
    indices: Tuple
    kind: str
    size: int = 16


@dataclass(frozen=True)
class Parity:
    """The value written to pf: PF is set when the low byte of `result` has an even number of 1 bits. Targets keep
    it as they like (win32 stores the byte and computes the parity only when PF is read)."""
    result: object
    size: int = FLAG_SIZE


# ---------------- statements ----------------

@dataclass(frozen=True)
class Write:
    location: object
    value: object


@dataclass(frozen=True)
class If:
    """The statements of `body` when `condition` is nonzero, otherwise those of `otherwise`."""
    condition: object
    body: Tuple
    otherwise: Tuple = ()


@dataclass(frozen=True)
class While:
    """The statements of `body`, again and again while `condition` is nonzero (or until a Break)."""
    condition: object
    body: Tuple


@dataclass(frozen=True)
class ForLanes:
    """The statements of `body` for each lane: `index` (a Temp) goes from 0 to count - 1."""
    index: object
    count: int
    body: Tuple


@dataclass(frozen=True)
class Break:
    """Leaves the innermost While."""


@dataclass(frozen=True)
class Copy:
    """`count` elements of `size` bytes from guest address `source` to guest address `destination`, upwards, one
    element after another as rep movs does: where the destination starts inside the source, the copied values
    repeat. The target may do it in one go where that gives the same memory."""
    destination: object
    source: object
    count: object
    size: int


@dataclass(frozen=True)
class X87Push:
    """Pushes `value` (a double) on the x87 register stack: it becomes ST(0), and the old ST(i) ST(i + 1)."""
    value: object


@dataclass(frozen=True)
class X87Pop:
    """Pops the x87 register stack: the old ST(i + 1) becomes ST(i)."""


@dataclass(frozen=True)
class Fill:
    """`count` bytes from guest address `destination` upwards set to `value` (a byte), as rep stosb does."""
    destination: object
    value: object
    count: object


@dataclass(frozen=True)
class AtomicUpdate:
    """An atomic read-modify-write of `memory` (an integer of 1 to 8 bytes): `old` (a Temp) gets the value it had,
    and it becomes old `operator` value ("+", "-", "&", "|", "^"), or value itself for "exchange". Other threads
    see it as one access, as with x86's lock prefix."""
    old: Temp
    memory: Memory
    operator: str
    value: object


@dataclass(frozen=True)
class AtomicCompareExchange:
    """Atomically: where `memory` holds `expected` (a Temp, already set), it becomes `new` and `ok` (a Temp) is 1;
    otherwise `expected` gets the value memory holds and `ok` is 0."""
    ok: Temp
    memory: Memory
    expected: Temp
    new: object
