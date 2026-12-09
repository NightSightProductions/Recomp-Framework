"""MMX: the 64-bit mm registers (C.mm[n], uint64_t), and the conversions between them and xmm registers. The forms of
pxor, paddd, the shifts... with an xmm destination are in sse_packed.py, which is tried first."""
from capstone import x86 as X

MMX_LOGIC = {"pxor": "%s ^ s", "pand": "%s & s", "por": "%s | s", "pandn": "~%s & s"}
DWORD_SHIFTS = {"pslld": "n > 31 ? 0 : v[k] << n", "psrld": "n > 31 ? 0 : v[k] >> n",
                "psrad": "(uint32_t)((int32_t)v[k] >> (n > 31 ? 31 : n))"}
# the mnemonics translated here only when the destination is an mm register
MM_DESTINATION_ONLY = {"pxor", "pand", "por", "pandn", "pslld", "psrld", "psrad", "psllq", "psrlq", "paddd", "psubd"}


class MmxOps:
    def mm_source(self, op):
        """A 64-bit source: an mm register, the low half of an xmm register, or 8 bytes of memory."""
        if self.is_mm(op):
            return self.mm_register(op)
        if self.is_xmm(op):
            return "%s.q[0]" % self.xmm(op)
        return "rd64(%s)" % self.address(op)

    def shift_amount(self, op):
        if op.type == X.X86_OP_IMM:
            return str(op.imm)
        return self.mm_source(op)

    def mmx(self, instruction):
        mnemonic = instruction.mnemonic
        ops = instruction.operands
        if mnemonic in MM_DESTINATION_ONLY and not self.is_mm(ops[0]):
            return False
        destination = ops[0] if ops else None
        if mnemonic == "movq" and (self.is_mm(destination) or self.is_mm(ops[1])):
            if self.is_mm(destination):
                self.emit("%s = %s;" % (self.mm_register(destination), self.mm_source(ops[1])))
            else:
                self.emit("wr64(%s, %s);" % (self.address(destination), self.mm_register(ops[1])))
        elif mnemonic in MMX_LOGIC:
            operation = MMX_LOGIC[mnemonic] % self.mm_register(destination)
            self.emit("{ uint64_t s = %s; %s = %s; }"
                      % (self.mm_source(ops[1]), self.mm_register(destination), operation))
        elif mnemonic in DWORD_SHIFTS:
            amount = self.shift_amount(ops[1])
            dest = self.mm_register(destination)
            self.emit("{ uint64_t n = %s; uint32_t v[2]; memcpy(v, &%s, 8); for (int k = 0; k < 2; k++) v[k] = %s;"
                      " memcpy(&%s, v, 8); }" % (amount, dest, DWORD_SHIFTS[mnemonic], dest))
        elif mnemonic in ("psllq", "psrlq"):
            amount = self.shift_amount(ops[1])
            dest = self.mm_register(destination)
            operator = "<<" if mnemonic == "psllq" else ">>"
            self.emit("{ uint64_t n = %s; %s = n > 63 ? 0 : %s %s n; }" % (amount, dest, dest, operator))
        elif mnemonic in ("paddd", "psubd"):
            operator = "+" if mnemonic == "paddd" else "-"
            self.emit("{ uint64_t s = %s; uint32_t a[2], b[2]; memcpy(a, &%s, 8); memcpy(b, &s, 8);"
                      " for (int k = 0; k < 2; k++) a[k] %s= b[k]; memcpy(&%s, a, 8); }"
                      % (self.mm_source(ops[1]), self.mm_register(destination), operator,
                         self.mm_register(destination)))
        elif mnemonic == "pshufw":
            selector = ops[2].imm
            self.emit("{ uint64_t s = %s; uint16_t a[4], r[4]; memcpy(a, &s, 8); r[0] = a[%d]; r[1] = a[%d];"
                      " r[2] = a[%d]; r[3] = a[%d]; memcpy(&%s, r, 8); }"
                      % (self.mm_source(ops[1]), selector & 3, (selector >> 2) & 3, (selector >> 4) & 3,
                         (selector >> 6) & 3, self.mm_register(destination)))
        elif mnemonic == "cvtpi2ps":
            self.emit("{ uint64_t s = %s; int32_t v[2]; memcpy(v, &s, 8); %s.f[0] = (float)v[0];"
                      " %s.f[1] = (float)v[1]; }"
                      % (self.mm_source(ops[1]), self.xmm(destination), self.xmm(destination)))
        elif mnemonic == "cvtps2pi":
            # out of range (and NaN) gives the "integer indefinite" INT32_MIN
            self.emit("{ XMM s = %s; int32_t v[2]; for (int k = 0; k < 2; k++) { float f = s.f[k];"
                      " v[k] = (f > -2147483649.0f && f < 2147483648.0f) ? (int32_t)lrintf(f) : INT32_MIN; }"
                      " memcpy(&%s, v, 8); }" % (self.vector_source(ops[1]), self.mm_register(destination)))
        else:
            return False
        return True
