"""MMX instructions (64-bit integer SIMD on mm0-7).

The mm registers are uint64_t fields of the CPU struct (C.mm[n]); lane operations go through the MM64 union
(cpu32.h), which has the same lane fields as XMM. The lane operations reuse the SSE table (sse_packed.py LANES) at
half the lane count.
"""
import re

from capstone import x86 as X

from .registers import Unsupported
from .sse_packed import LANES

BITWISE = {"pand": "a & b", "por": "a | b", "pxor": "a ^ b", "pandn": "~a & b"}
SHIFT_FORM = re.compile(r"ps(ll|rl|ra)(w|d|q)$")
# lane width -> (unsigned lane field, lanes in 64 bits, bits per lane)
SHIFT_LANES = {"w": ("w", 4, 16), "d": ("u", 2, 32), "q": ("q", 1, 64)}
SIGNED_LANE = {"w": "h", "d": "i", "q": "l"}
UNPACK_FORM = re.compile(r"punpck(l|h)(bw|wd|dq)$")
UNPACK_LANES = {"bw": ("b", 8), "wd": ("w", 4), "dq": ("u", 2)}
# pack: (input lane field, output lane field, input lanes, saturation low, high)
PACK = {"packuswb": ("h", "b", 4, 0, 255), "packsswb": ("h", "c", 4, -128, 127),
        "packssdw": ("i", "h", 2, -32768, 32767)}
MMX_REGISTER = re.compile(r"mm[0-7]$")


class MmxOps:
    """MMX instructions for FuncGen."""

    def is_mmx(self, op):
        return op.type == X.X86_OP_REG and MMX_REGISTER.match(self.reg_name(op.reg) or "") is not None

    def mmx_ref(self, op):
        """An mm register operand: C.mm[n]."""
        return "C.mm[%d]" % int(self.reg_name(op.reg)[2])

    def mmx_source(self, op):
        """A 64-bit source: an mm register, an immediate, the low quadword of an xmm register, or memory."""
        if self.is_mmx(op):
            return self.mmx_ref(op)
        if op.type == X.X86_OP_IMM:
            return "%dull" % (op.imm & 0xFFFFFFFFFFFFFFFF)
        if self.is_xmm(op):
            return "%s.q[0]" % self.xmm_ref(op)
        if op.type == X.X86_OP_MEM:
            return "(uint64_t)%s" % self.read(op, 8)
        return "(uint64_t)%s" % self.read(op)

    def mmx(self, instruction, mnemonic, ops):
        """The instructions with an mm operand (and emms). Returns False for the others."""
        if mnemonic == "emms":
            return True
        if mnemonic in ("cvtps2pi", "cvttps2pi") and len(ops) == 2 and self.is_mmx(ops[0]):
            self.floats_to_mmx(mnemonic, ops)
            return True
        if not any(self.is_mmx(op) for op in ops):
            return False
        if mnemonic == "movntq":
            self.emit(self.write(ops[0], self.mmx_ref(ops[1]), 8))
            return True
        if self.mmx_move(mnemonic, ops):
            return True
        destination = ops[0]
        if not self.is_mmx(destination):
            raise Unsupported("mmx dest " + mnemonic)
        target = self.mmx_ref(destination)
        source = self.mmx_source(ops[1]) if len(ops) > 1 else None
        immediate = ops[-1].imm if ops[-1].type == X.X86_OP_IMM else None
        if self.mmx_operation(mnemonic, target, source, immediate):
            return True
        raise Unsupported("mmx " + mnemonic)

    def floats_to_mmx(self, mnemonic, ops):
        """cvtps2pi / cvttps2pi: the two low floats of an xmm register or of memory to two int32 lanes."""
        if self.is_xmm(ops[1]):
            floats = "%s.f" % self.xmm_ref(ops[1])
            self.emit("{ float f_[2] = {%s[0], %s[1]};" % (floats, floats))
        else:
            self.emit("{ uint64_t q_ = %s; float f_[2]; memcpy(f_, &q_, 8);" % self.mmx_source(ops[1]))
        if mnemonic == "cvttps2pi":
            lane = "(uint32_t)(int32_t)f_[%d]"
        else:
            lane = "(uint32_t)(int32_t)nearbyintf(f_[%d])"
        self.emit("  %s = (uint64_t)%s | ((uint64_t)%s << 32); }" % (self.mmx_ref(ops[0]), lane % 0, lane % 1))

    def mmx_move(self, mnemonic, ops):
        destination = ops[0]
        if mnemonic in ("movd", "movq"):
            if self.is_mmx(destination):
                if mnemonic == "movq" or self.is_mmx(ops[1]):
                    value = self.mmx_source(ops[1])
                else:
                    value = "(uint64_t)(uint32_t)%s" % self.read(ops[1], 4)   # movd: zero-extended
                self.emit("%s = %s;" % (self.mmx_ref(destination), value))
            elif mnemonic == "movd":
                self.emit(self.write(destination, "(uint32_t)%s" % self.mmx_ref(ops[1]), 4))
            else:
                self.emit(self.write(destination, self.mmx_ref(ops[1]), 8))
            return True
        if mnemonic == "movdq2q":
            self.emit("%s = %s.q[0];" % (self.mmx_ref(destination), self.xmm_ref(ops[1])))
            return True
        if mnemonic == "movq2dq":
            self.emit("{ XMM x = {0}; x.q[0] = %s; %s = x; }" % (self.mmx_ref(ops[1]), self.xmm_ref(destination)))
            return True
        return False

    def mmx_operation(self, mnemonic, destination, source, immediate):
        names = dict(src=source, dst=destination)
        if mnemonic in BITWISE:
            self.emit("{ uint64_t a = %s, b = %s; %s = %s; }" % (destination, source, destination, BITWISE[mnemonic]))
            return True
        if mnemonic in LANES and mnemonic.startswith("p") and source:
            field, lanes, expression = LANES[mnemonic]
            names.update(field=field, lanes=lanes // 2, expression=expression)
            self.emit("{ MM64 s_ = {.q = {%(src)s}}, d_ = {.q = {%(dst)s}}, r_; for (int k = 0; k < %(lanes)d; k++) {"
                      " __typeof__(d_.%(field)s[0]) a = d_.%(field)s[k], b = s_.%(field)s[k]; (void)a;"
                      " r_.%(field)s[k] = (%(expression)s); } %(dst)s = r_.q[0]; }" % names)
            return True
        shift = SHIFT_FORM.match(mnemonic)
        if shift:
            kind, width = shift.groups()
            field, lanes, bits = SHIFT_LANES[width]
            if immediate is not None:
                count = "%dull" % immediate
            else:
                count = source
            if kind == "ll":
                expression = "c_ >= %d ? 0 : d_.%s[k] << c_" % (bits, field)
            elif kind == "rl":
                expression = "c_ >= %d ? 0 : d_.%s[k] >> c_" % (bits, field)
            else:
                expression = "(d_.%s[k] >> (c_ >= %d ? %d : c_))" % (SIGNED_LANE[width], bits, bits - 1)
            names.update(count=count, lanes=lanes, field=field, expression=expression)
            self.emit("{ MM64 d_ = {.q = {%(dst)s}}; uint64_t c_ = %(count)s; for (int k = 0; k < %(lanes)d; k++)"
                      " d_.%(field)s[k] = %(expression)s; %(dst)s = d_.q[0]; }" % names)
            return True
        unpack = UNPACK_FORM.match(mnemonic)
        if unpack and source:
            # interleave the low (or high) halves
            half, width = unpack.groups()
            field, lanes = UNPACK_LANES[width]
            names.update(field=field, pairs=lanes // 2, first=0 if half == "l" else lanes // 2)
            self.emit("{ MM64 s_ = {.q = {%(src)s}}, d_ = {.q = {%(dst)s}}, r_; for (int k = 0; k < %(pairs)d; k++) {"
                      " r_.%(field)s[2*k] = d_.%(field)s[%(first)d+k];"
                      " r_.%(field)s[2*k+1] = s_.%(field)s[%(first)d+k]; }"
                      " %(dst)s = r_.q[0]; }" % names)
            return True
        if mnemonic in PACK and source:
            # narrow with saturation: the destination's lanes in the low half, the source's in the high
            in_field, out_field, lanes, low, high = PACK[mnemonic]
            saturated = "(v < %d ? %d : v > %d ? %d : v)" % (low, low, high, high)
            names.update(input=in_field, output=out_field, lanes=lanes, saturated=saturated)
            self.emit("{ MM64 s_ = {.q = {%(src)s}}, d_ = {.q = {%(dst)s}}, r_; for (int k = 0; k < %(lanes)d; k++) {"
                      " int32_t v = d_.%(input)s[k]; r_.%(output)s[k] = %(saturated)s; v = s_.%(input)s[k];"
                      " r_.%(output)s[%(lanes)d+k] = %(saturated)s; } %(dst)s = r_.q[0]; }" % names)
            return True
        if mnemonic == "pmaddwd" and source:
            self.emit("{ MM64 s_ = {.q = {%(src)s}}, d_ = {.q = {%(dst)s}}, r_; for (int k = 0; k < 2; k++)"
                      " r_.i[k] = (int32_t)((uint32_t)(d_.h[2*k] * s_.h[2*k]) + (uint32_t)(d_.h[2*k+1] * s_.h[2*k+1]));"
                      " %(dst)s = r_.q[0]; }" % names)
            return True
        if mnemonic == "pmuludq" and source:
            # the low dwords multiplied into a quadword (OpenSSL's Montgomery multiplication)
            self.emit("%s = (uint64_t)(uint32_t)%s * (uint32_t)(%s);" % (destination, destination, source))
            return True
        if mnemonic == "pshufw" and immediate is not None:
            names["immediate"] = immediate
            self.emit("{ MM64 s_ = {.q = {%(src)s}}, r_; for (int k = 0; k < 4; k++)"
                      " r_.w[k] = s_.w[(%(immediate)d >> (2 * k)) & 3]; %(dst)s = r_.q[0]; }" % names)
            return True
        return False
