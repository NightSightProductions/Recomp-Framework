"""MMX instructions (64-bit integer SIMD on mm0-7).

The mm registers are uint64_t fields of the CPU struct (C.mm[n]); lane operations go through the MM64 union (cpu.h),
which has the same lane fields as XMM. The lane operations reuse the SSE tables (sse_packed.py LANES) at half the lane
count.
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
        return "C.mm[%d]" % int(self.reg_name(op.reg)[2])

    def mmx_source(self, op):
        """An MMX instruction's source as a uint64_t: an mm register, an immediate, or memory/a general register."""
        if self.is_mmx(op):
            return self.mmx_ref(op)
        if op.type == X.X86_OP_IMM:
            return "%dull" % (op.imm & 0xFFFFFFFFFFFFFFFF)
        return "(uint64_t)%s" % self.read(op)

    def mmx(self, instruction, mnemonic, ops):
        if mnemonic == "emms":
            return True
        if not any(self.is_mmx(op) for op in ops):
            return False
        destination = ops[0]
        if mnemonic in ("movd", "movq"):
            self.mmx_move(mnemonic, destination, ops[1])
            return True
        if mnemonic == "movdq2q" and self.is_mmx(destination) and self.is_xmm(ops[1]):
            self.emit("%s = %s.q[0];" % (self.mmx_ref(destination), self.xmm_ref(ops[1])))
            return True
        if not self.is_mmx(destination):
            raise Unsupported("mmx dest " + mnemonic)
        if self.mmx_operation(mnemonic, ops):
            return True
        raise Unsupported("mmx " + mnemonic)

    def mmx_move(self, mnemonic, destination, source):
        if self.is_mmx(destination):
            if mnemonic == "movq" or self.is_mmx(source):
                value = self.mmx_source(source)
            else:
                value = "(uint64_t)(uint32_t)%s" % self.read(source, 4)   # movd zero-extends
            self.emit("%s = %s;" % (self.mmx_ref(destination), value))
        elif mnemonic == "movd":
            self.emit(self.write(destination, "(uint32_t)%s" % self.mmx_ref(source), 4))
        else:
            self.emit(self.write(destination, self.mmx_ref(source), 8))

    def mmx_operation(self, mnemonic, ops):
        destination = self.mmx_ref(ops[0])
        source = self.mmx_source(ops[1]) if len(ops) > 1 else None
        immediate = ops[-1].imm if ops[-1].type == X.X86_OP_IMM else None
        names = {"src": source, "dst": destination}

        if mnemonic in BITWISE:
            self.emit("{ uint64_t a = %s, b = %s; %s = %s; }" % (destination, source, destination, BITWISE[mnemonic]))
            return True

        if mnemonic in LANES and mnemonic.startswith("p") and source:
            field, lanes, expression = LANES[mnemonic]
            names.update(field=field, lanes=lanes // 2, expression=expression)
            self.emit("{ MM64 s_ = {.q = {%(src)s}}, d_ = {.q = {%(dst)s}}, r_;"
                      " for (int k = 0; k < %(lanes)d; k++) {"
                      " __typeof__(d_.%(field)s[0]) a = d_.%(field)s[k], b = s_.%(field)s[k]; (void)a;"
                      " r_.%(field)s[k] = (%(expression)s); }"
                      " %(dst)s = r_.q[0]; }" % names)
            return True

        shift = SHIFT_FORM.match(mnemonic)
        if shift:
            kind, width = shift.groups()
            field, lanes, bits = SHIFT_LANES[width]
            if kind == "ll":
                expression = "c_ >= %d ? 0 : d_.%s[k] << c_" % (bits, field)
            elif kind == "rl":
                expression = "c_ >= %d ? 0 : d_.%s[k] >> c_" % (bits, field)
            else:
                # arithmetic: counts past the lane width fill with the sign
                expression = "(d_.%s[k] >> (c_ >= %d ? %d : c_))" % (SIGNED_LANE[width], bits, bits - 1)
            count = "%dull" % immediate if immediate is not None else source
            names.update(count=count, lanes=lanes, field=field, expression=expression)
            self.emit("{ MM64 d_ = {.q = {%(dst)s}}; uint64_t c_ = %(count)s;"
                      " for (int k = 0; k < %(lanes)d; k++) d_.%(field)s[k] = %(expression)s;"
                      " %(dst)s = d_.q[0]; }" % names)
            return True

        unpack = UNPACK_FORM.match(mnemonic)
        if unpack and source:
            half, width = unpack.groups()
            field, lanes = UNPACK_LANES[width]
            first = 0 if half == "l" else lanes // 2
            names.update(pairs=lanes // 2, field=field, first=first)
            self.emit("{ MM64 s_ = {.q = {%(src)s}}, d_ = {.q = {%(dst)s}}, r_;"
                      " for (int k = 0; k < %(pairs)d; k++) {"
                      " r_.%(field)s[2*k] = d_.%(field)s[%(first)d+k];"
                      " r_.%(field)s[2*k+1] = s_.%(field)s[%(first)d+k]; }"
                      " %(dst)s = r_.q[0]; }" % names)
            return True

        if mnemonic in PACK and source:
            field_in, field_out, lanes, low, high = PACK[mnemonic]
            saturate = "(v < %d ? %d : v > %d ? %d : v)" % (low, low, high, high)
            names.update(field_in=field_in, field_out=field_out, lanes=lanes, saturate=saturate)
            self.emit("{ MM64 s_ = {.q = {%(src)s}}, d_ = {.q = {%(dst)s}}, r_;"
                      " for (int k = 0; k < %(lanes)d; k++) {"
                      " int32_t v = d_.%(field_in)s[k]; r_.%(field_out)s[k] = %(saturate)s;"
                      " v = s_.%(field_in)s[k]; r_.%(field_out)s[%(lanes)d+k] = %(saturate)s; }"
                      " %(dst)s = r_.q[0]; }" % names)
            return True

        if mnemonic == "pmaddwd" and source:
            self.emit("{ MM64 s_ = {.q = {%(src)s}}, d_ = {.q = {%(dst)s}}, r_;"
                      " for (int k = 0; k < 2; k++)"
                      " r_.i[k] = (int32_t)((uint32_t)(d_.h[2*k] * s_.h[2*k]) + (uint32_t)(d_.h[2*k+1] * s_.h[2*k+1]));"
                      " %(dst)s = r_.q[0]; }" % names)
            return True

        if mnemonic == "psadbw" and source:
            self.emit("{ MM64 s_ = {.q = {%(src)s}}, d_ = {.q = {%(dst)s}}; uint64_t t = 0;"
                      " for (int k = 0; k < 8; k++) { int v = d_.b[k] - s_.b[k]; t += v < 0 ? -v : v; }"
                      " %(dst)s = t; }" % names)
            return True

        if mnemonic == "pmaddubsw" and source:
            self.emit("{ MM64 s_ = {.q = {%(src)s}}, d_ = {.q = {%(dst)s}}, r_;"
                      " for (int k = 0; k < 4; k++) {"
                      " int t = d_.b[2*k] * s_.c[2*k] + d_.b[2*k+1] * s_.c[2*k+1];"
                      " r_.h[k] = (int16_t)(t > 32767 ? 32767 : t < -32768 ? -32768 : t); }"
                      " %(dst)s = r_.q[0]; }" % names)
            return True
        return False
