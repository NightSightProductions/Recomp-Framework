"""MMX instructions (as capstone decodes them) -> IR.

Most MMX instructions do to a 64-bit mm register what their SSE2 forms do to the low quadword of an xmm register,
lane for lane. So they aren't written twice: the MMX lifter puts each mm operand (and an 8 or 4-byte memory operand)
in the low quadword of an XMM temp, the high quadword zero, lifts the SSE2 form on those temps (lift_sse.py,
lift_sse_packed.py) and stores the temp's low quadword in the destination. Three kinds differ only in where the result
ends up:
  - the high unpacks (punpckh*) interleave the upper halves of the two quadwords: that is the high quadword of the low
    unpack's result;
  - the packs (packsswb...) narrow the destination into the low half of the result and the source into the high half:
    with both operands in one XMM temp (the destination in its low quadword), that is the low quadword of packing the
    temp with itself;
  - pshufw shuffles four words: pshuflw's low quadword.
The moves (movd, movq, movq2dq, movdq2q) are written here.
"""
import re
from dataclasses import dataclass

from capstone import x86 as X

from .errors import NotLifted
from .nodes import Const, Field, Memory, Mm, Op, Read, Temp, Write

MM_REGISTER = re.compile(r"mm[0-7]$")
# the MMX instructions whose SSE2 form does the same to the low quadword
SAME_AS_SSE = {
    "pand", "pandn", "por", "pxor",
    "paddb", "paddw", "paddd", "paddq", "psubb", "psubw", "psubd", "psubq",
    "paddsb", "paddsw", "paddusb", "paddusw", "psubsb", "psubsw", "psubusb", "psubusw",
    "pmullw", "pmulhw", "pmulhuw", "pmuludq", "pmaddwd", "psadbw", "pavgb", "pavgw",
    "pcmpeqb", "pcmpeqw", "pcmpeqd", "pcmpgtb", "pcmpgtw", "pcmpgtd",
    "pmaxsw", "pminsw", "pmaxub", "pminub",
    "psllw", "pslld", "psllq", "psrlw", "psrld", "psrlq", "psraw", "psrad",
    "punpcklbw", "punpcklwd", "punpckldq", "pmovmskb",
}
HIGH_UNPACKS = {"punpckhbw": "punpcklbw", "punpckhwd": "punpcklwd", "punpckhdq": "punpckldq"}
PACKS = ("packsswb", "packuswb", "packssdw")


@dataclass(frozen=True)
class XmmStandIn:
    """An operand of an MMX instruction handed to the SSE lifts as if it were an xmm register: is_xmm() takes it,
    and xmm() gives `temp`, the XMM temp holding the operand in its low quadword."""
    temp: Temp
    reg: int = None   # the mm register's capstone id (None for memory): the SSE lifts compare it (pxor mm0, mm0)
    type: int = X.X86_OP_REG
    size: int = 16


class MmxLifter:
    """The MMX part of the Lifter."""

    def is_mm(self, op):
        return op.type == X.X86_OP_REG and MM_REGISTER.match(self.reg_name(op.reg) or "") is not None

    def mm(self, op):
        return Mm(int(self.reg_name(op.reg)[2:]))

    def mmx(self, mnemonic, ops):
        """The statements of an instruction with an mm operand, or None for the other instructions."""
        if not any(self.is_mm(op) for op in ops):
            return None
        if mnemonic in ("movd", "movq"):
            return self.mm_move(*self.two(ops))
        if mnemonic == "movq2dq":
            destination, source = self.two(ops)
            x = Temp("x", 16, "x")
            return [Write(x, Const(0, 16)), Write(Field(x, "q", 0), Read(self.mm(source))),
                    Write(self.xmm(destination), Read(x))]
        if mnemonic == "movdq2q":
            destination, source = self.two(ops)
            return [Write(self.mm(destination), Read(Field(self.xmm(source), "q", 0)))]
        if mnemonic in HIGH_UNPACKS:
            return self.as_sse(HIGH_UNPACKS[mnemonic], ops, result_half=1)
        if mnemonic in PACKS:
            return self.mmx_pack(mnemonic, *self.two(ops))
        if mnemonic == "pshufw":
            return self.as_sse("pshuflw", ops)
        if mnemonic in SAME_AS_SSE:
            return self.as_sse(mnemonic, ops)
        raise NotLifted("mmx " + mnemonic)

    def mm_move(self, destination, source):
        """movd and movq with an mm operand: movd to an mm register zero-extends; from one it takes the low 32
        bits."""
        if self.is_mm(destination):
            value = Read(self.mm(source)) if self.is_mm(source) else Read(self.location(source))
            if value.size != 8:
                value = Op("zext", (value,), 8)
            return [Write(self.mm(destination), value)]
        target = self.location(destination)
        value = Read(self.mm(source))
        if target.size != 8:
            value = Op("trunc", (value,), target.size)
        return [Write(target, value)]

    # ---------------- through the SSE2 forms ----------------

    def low_quadword(self, op, name, statements):
        """An XmmStandIn holding an mm register or a memory operand in its low quadword (the high one zero); the
        statements filling its temp `name` are appended to `statements`."""
        temp = Temp(name, 16, "x")
        if self.is_mm(op):
            value, reg = Read(self.mm(op)), op.reg
        else:
            value, reg = Read(Memory(self.address(op.mem), op.size)), None
            if value.size != 8:
                value = Op("zext", (value,), 8)
        statements += [Write(temp, Const(0, 16)), Write(Field(temp, "q", 0), value)]
        return XmmStandIn(temp, reg)

    def as_sse(self, mnemonic, ops, result_half=0):
        """Lift the SSE2 form `mnemonic` with the mm and memory operands in XMM temps, then store quadword
        `result_half` of the destination's temp in the mm destination."""
        statements = []
        stand_ins = {}   # an mm register -> its stand-in, so that the same register is one temp
        sse_ops = []
        for position, op in enumerate(ops):
            if self.is_mm(op) and op.reg in stand_ins:
                sse_ops.append(stand_ins[op.reg])
            elif self.is_mm(op) or op.type == X.X86_OP_MEM:
                stand_in = self.low_quadword(op, ("mm_d", "mm_s")[position], statements)
                if self.is_mm(op):
                    stand_ins[op.reg] = stand_in
                sse_ops.append(stand_in)
            else:
                sse_ops.append(op)   # an immediate, or pmovmskb's general register
        lifted = self.sse(mnemonic, sse_ops) or self.packed_sse(mnemonic, sse_ops)
        if lifted is None:
            raise NotLifted("mmx " + mnemonic)
        statements += lifted
        if self.is_mm(ops[0]):
            statements.append(Write(self.mm(ops[0]), Read(Field(sse_ops[0].temp, "q", result_half))))
        return statements

    def mmx_pack(self, mnemonic, destination, source):
        """packsswb, packuswb and packssdw: the destination and the source in one XMM temp, packed with itself."""
        both = Temp("mm_d", 16, "x")
        if self.is_mm(source):
            source_value = Read(self.mm(source))
        else:
            source_value = Read(Memory(self.address(source.mem), 8))
        statements = [Write(both, Const(0, 16)), Write(Field(both, "q", 0), Read(self.mm(destination))),
                      Write(Field(both, "q", 1), source_value)]
        stand_in = XmmStandIn(both)
        statements += self.packed_sse(mnemonic, [stand_in, stand_in])
        return statements + [Write(self.mm(destination), Read(Field(both, "q", 0)))]
