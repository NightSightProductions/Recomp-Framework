"""Packed SSE: whole xmm registers as 4 floats, 2 doubles or integer lanes.

Several mnemonics exist for both xmm and mm registers (pxor, paddd, psubd, the shifts...). Those are translated
here only for an xmm destination; mmx.py has the mm forms.
"""
import re

from capstone import x86 as X

from .sse_scalar import ARITHMETIC, COMPARE_PREDICATES

PACKED_ARITHMETIC = re.compile(r"(add|sub|mul|div)(ps|pd)$")
PACKED_COMPARE = re.compile(r"cmp(eq|lt|le|unord|neq|nlt|nle|ord)ps$")
FULL_MOVES = ("movaps", "movups", "movdqa", "movdqu", "movapd", "movupd")
HALF_MOVES = ("movhpd", "movhps", "movlpd", "movlps")
LOGIC = ("xorps", "andps", "orps", "por", "pxor", "pand", "andnps", "andnpd", "xorpd", "andpd", "orpd")
ZEROING_XORS = ("xorps", "pxor", "xorpd")
RECIPROCALS = {"sqrtps": "sqrtf(s.f[k])", "rcpps": "1.0f / s.f[k]", "rsqrtps": "1.0f / sqrtf(s.f[k])"}
DWORD_SHIFTS = {"pslld": "n > 31 ? 0 : %s.u[k] << n", "psrld": "n > 31 ? 0 : %s.u[k] >> n",
                "psrad": "(uint32_t)(%s.i[k] >> (n > 31 ? 31 : n))"}
# the mnemonics translated here only when the destination is an xmm register
XMM_DESTINATION_ONLY = {
    "punpckldq", "unpcklps", "unpckhps", "punpckhdq", "punpcklwd", "punpckhwd", "punpcklbw", "shufps", "pshufd",
    "blendps", "palignr", "psllq", "psrlq", "pslld", "psrld", "psrad", "pslldq", "psrldq", "pandn", "pxor", "pand",
    "por", "paddd", "psubd", "paddw", "pcmpeqd", "pcmpgtd", "pcmpgtw", "packssdw", "packuswb", "packusdw", "pinsrd",
    "pinsrw", "cvtdq2ps", "cvtps2dq",
}
# the float -> int32 conversion of cvtps2dq: out of range (and NaN) gives the "integer indefinite" INT32_MIN
ROUNDED_INT32 = "(f > -2147483649.0f && f < 2147483648.0f) ? (int32_t)lrintf(f) : INT32_MIN"


class SsePackedOps:
    def vector_source(self, op):
        """A whole xmm source: a register or 16 bytes of memory."""
        if op.type == X.X86_OP_REG:
            return self.xmm(op)
        return "rdx(%s)" % self.address(op)

    def sse_packed(self, instruction):
        mnemonic = instruction.mnemonic
        ops = instruction.operands
        if mnemonic in XMM_DESTINATION_ONLY and not self.is_xmm(ops[0]):
            return False
        for group in (self.packed_moves, self.packed_float, self.packed_integer, self.packed_shifts,
                      self.shuffles_and_unpacks, self.packs, self.inserts_and_extracts, self.packed_conversions):
            if group(mnemonic, ops):
                return True
        return False

    # ---------- moves ----------

    def packed_moves(self, mnemonic, ops):
        destination = ops[0] if ops else None
        if mnemonic in FULL_MOVES:
            source = ops[1]
            if destination.type == X.X86_OP_MEM:
                self.emit("wrx(%s, %s);" % (self.address(destination), self.xmm(source)))
            else:
                self.emit("%s = %s;" % (self.xmm(destination), self.vector_source(source)))
        elif mnemonic == "movd":
            source = ops[1]
            if destination.type == X.X86_OP_REG and self.reg_name(destination.reg).startswith("xmm"):
                self.emit("{ XMM x = {0}; x.u[0] = %s; %s = x; }" % (self.read(source, 4), self.xmm(destination)))
            else:
                self.emit(self.write(destination, "%s.u[0]" % self.xmm(source)))
        elif mnemonic == "movq" and (self.is_xmm(destination) or self.is_xmm(ops[1])):
            source = ops[1]
            if self.is_xmm(destination):
                if self.is_xmm(source):
                    low = "%s.q[0]" % self.xmm(source)
                else:
                    low = "rd64(%s)" % self.address(source)
                self.emit("{ XMM x = {0}; x.q[0] = %s; %s = x; }" % (low, self.xmm(destination)))
            else:
                self.emit("wr64(%s, %s.q[0]);" % (self.address(destination), self.xmm(source)))
        elif mnemonic in HALF_MOVES:
            half = 1 if "h" in mnemonic[3] else 0
            if destination.type == X.X86_OP_MEM:
                self.emit("wr64(%s, %s.q[%d]);" % (self.address(destination), self.xmm(ops[1]), half))
            else:
                self.emit("%s.q[%d] = rd64(%s);" % (self.xmm(destination), half, self.address(ops[1])))
        elif mnemonic == "movlhps":
            self.emit("%s.q[1] = %s.q[0];" % (self.xmm(destination), self.xmm(ops[1])))
        elif mnemonic == "movhlps":
            self.emit("%s.q[0] = %s.q[1];" % (self.xmm(destination), self.xmm(ops[1])))
        elif mnemonic == "movmskps":
            source = self.xmm(ops[1])
            self.emit(self.write(destination, "((%s.u[0] >> 31) | ((%s.u[1] >> 31) << 1) | ((%s.u[2] >> 31) << 2)"
                                              " | ((%s.u[3] >> 31) << 3))" % (source, source, source, source)))
        elif mnemonic == "stmxcsr":
            # MXCSR isn't kept: it reads as the default (all exceptions masked, round to nearest)
            self.emit("wr32(%s, 0x1F80u);" % self.address(destination))
        elif mnemonic == "ldmxcsr":
            self.emit("/* ldmxcsr ignored */")
        else:
            return False
        return True

    # ---------- float lanes and logic ----------

    def packed_float(self, mnemonic, ops):
        destination = ops[0] if ops else None
        arithmetic = PACKED_ARITHMETIC.match(mnemonic)
        compare = PACKED_COMPARE.match(mnemonic)
        if arithmetic and arithmetic.group(2) == "pd":
            operator = ARITHMETIC[arithmetic.group(1)]
            self.emit("{ XMM s = %s; %s.d[0] %s= s.d[0]; %s.d[1] %s= s.d[1]; }"
                      % (self.vector_source(ops[1]), self.xmm(destination), operator, self.xmm(destination), operator))
        elif arithmetic:
            self.emit("{ XMM s = %s; for (int k = 0; k < 4; k++) %s.f[k] %s= s.f[k]; }"
                      % (self.vector_source(ops[1]), self.xmm(destination), ARITHMETIC[arithmetic.group(1)]))
        elif compare:
            condition = COMPARE_PREDICATES[compare.group(1)]
            self.emit("{ XMM s = %s; for (int k = 0; k < 4; k++) { float a = %s.f[k], b = s.f[k];"
                      " %s.u[k] = (%s) ? 0xFFFFFFFFu : 0; } }"
                      % (self.vector_source(ops[1]), self.xmm(destination), self.xmm(destination), condition))
        elif mnemonic in ("minps", "maxps"):
            operator = "<" if mnemonic == "minps" else ">"
            self.emit("{ XMM s = %s; for (int k = 0; k < 4; k++) { float a = %s.f[k], b = s.f[k];"
                      " %s.f[k] = (a %s b) ? a : b; } }"
                      % (self.vector_source(ops[1]), self.xmm(destination), self.xmm(destination), operator))
        elif mnemonic in RECIPROCALS:
            self.emit("{ XMM s = %s; for (int k = 0; k < 4; k++) %s.f[k] = %s; }"
                      % (self.vector_source(ops[1]), self.xmm(destination), RECIPROCALS[mnemonic]))
        elif mnemonic == "haddpd":
            source = self.vector_source(ops[1])
            dest = self.xmm(destination)
            self.emit("{ XMM s = %s; double a = %s.d[0] + %s.d[1], b = s.d[0] + s.d[1]; %s.d[0] = a; %s.d[1] = b; }"
                      % (source, dest, dest, dest, dest))
        elif mnemonic == "pandn":
            self.emit("{ XMM s = %s; for (int k = 0; k < 2; k++) %s.q[k] = ~%s.q[k] & s.q[k]; }"
                      % (self.vector_source(ops[1]), self.xmm(destination), self.xmm(destination)))
        elif mnemonic in LOGIC:
            self.logic(mnemonic, destination, ops[1])
        else:
            return False
        return True

    def logic(self, mnemonic, destination, source):
        """The bitwise operations on both 64-bit halves; xor of a register with itself is the zeroing idiom."""
        if mnemonic in ZEROING_XORS and source.type == X.X86_OP_REG and source.reg == destination.reg:
            self.emit("memset(&%s, 0, 16);" % self.xmm(destination))
            return
        if "and" in mnemonic:
            operator = "&"
        elif "or" in mnemonic and "xor" not in mnemonic:
            operator = "|"
        else:
            operator = "^"
        invert = "~" if mnemonic in ("andnps", "andnpd") else ""
        self.emit("{ XMM s = %s; for (int k = 0; k < 2; k++) %s.q[k] = (%s%s.q[k]) %s s.q[k]; }"
                  % (self.vector_source(source), self.xmm(destination), invert, self.xmm(destination), operator))

    # ---------- integer lanes ----------

    def packed_integer(self, mnemonic, ops):
        destination = ops[0] if ops else None
        if mnemonic in ("paddd", "psubd"):
            operator = "+" if mnemonic == "paddd" else "-"
            self.emit("{ XMM s = %s; for (int k = 0; k < 4; k++) %s.u[k] %s= s.u[k]; }"
                      % (self.vector_source(ops[1]), self.xmm(destination), operator))
        elif mnemonic == "paddw":
            # eight 16-bit adds, two per 32-bit lane: add the low 15 bits, then put back the top bit of each half
            self.emit("{ XMM s = %s; for (int k = 0; k < 4; k++) { uint32_t a = %s.u[k], b = s.u[k];"
                      " %s.u[k] = ((a & 0x7fff7fffu) + (b & 0x7fff7fffu)) ^ ((a ^ b) & 0x80008000u); } }"
                      % (self.vector_source(ops[1]), self.xmm(destination), self.xmm(destination)))
        elif mnemonic == "pcmpeqd":
            self.emit("{ XMM s = %s; for (int k = 0; k < 4; k++) %s.u[k] = (%s.u[k] == s.u[k]) ? 0xFFFFFFFFu : 0; }"
                      % (self.vector_source(ops[1]), self.xmm(destination), self.xmm(destination)))
        elif mnemonic == "pcmpgtd":
            self.emit("{ XMM s = %s; for (int k = 0; k < 4; k++) %s.u[k] = (%s.i[k] > s.i[k]) ? 0xFFFFFFFFu : 0; }"
                      % (self.vector_source(ops[1]), self.xmm(destination), self.xmm(destination)))
        elif mnemonic == "pcmpgtw":
            self.emit("{ XMM s = %s, x; int16_t a[8], b[8], r[8]; memcpy(a, &%s, 16); memcpy(b, &s, 16);"
                      " for (int k = 0; k < 8; k++) r[k] = (a[k] > b[k]) ? -1 : 0; memcpy(&x, r, 16); %s = x; }"
                      % (self.vector_source(ops[1]), self.xmm(destination), self.xmm(destination)))
        else:
            return False
        return True

    # ---------- shifts ----------

    def packed_shifts(self, mnemonic, ops):
        destination = ops[0] if ops else None
        count = ops[1] if len(ops) > 1 else None
        if mnemonic in ("psllq", "psrlq"):
            if count.type != X.X86_OP_IMM:
                return False
            operator = "<<" if mnemonic == "psllq" else ">>"
            if count.imm > 63:
                shifted = "0"
            else:
                shifted = "%s.q[k] %s %d" % (self.xmm(destination), operator, count.imm)
            self.emit("for (int k = 0; k < 2; k++) %s.q[k] = %s;" % (self.xmm(destination), shifted))
        elif mnemonic in ("psrld", "psrad") and count.type == X.X86_OP_IMM:
            if mnemonic == "psrld":
                shifted = "%s.u[k] >> %d" % (self.xmm(destination), min(count.imm, 31))
            else:
                shifted = "(uint32_t)(%s.i[k] >> %d)" % (self.xmm(destination), min(count.imm, 31))
            if count.imm > 31 and mnemonic == "psrld":
                shifted = "0"
            self.emit("for (int k = 0; k < 4; k++) %s.u[k] = %s;" % (self.xmm(destination), shifted))
        elif mnemonic in DWORD_SHIFTS:
            # pslld with any count, psrld / psrad by a register: the count is the source's low 64 bits
            if count.type == X.X86_OP_IMM:
                amount = str(count.imm)
            else:
                amount = "%s.q[0]" % self.xmm(count)
            shifted = DWORD_SHIFTS[mnemonic] % self.xmm(destination)
            self.emit("{ uint64_t n = %s; for (int k = 0; k < 4; k++) %s.u[k] = %s; }"
                      % (amount, self.xmm(destination), shifted))
        elif mnemonic == "pslldq":
            byte_count = min(count.imm, 16)
            self.emit("{ uint8_t a[16], r[16] = {0}; memcpy(a, &%s, 16);"
                      " for (int k = %d; k < 16; k++) r[k] = a[k - %d]; memcpy(&%s, r, 16); }"
                      % (self.xmm(destination), byte_count, byte_count, self.xmm(destination)))
        elif mnemonic == "psrldq":
            byte_count = min(count.imm, 16)
            self.emit("{ uint8_t a[16], r[16] = {0}; memcpy(a, &%s, 16);"
                      " for (int k = 0; k + %d < 16; k++) r[k] = a[k + %d]; memcpy(&%s, r, 16); }"
                      % (self.xmm(destination), byte_count, byte_count, self.xmm(destination)))
        else:
            return False
        return True

    # ---------- shuffles, unpacks and blends ----------

    def shuffles_and_unpacks(self, mnemonic, ops):
        destination = ops[0] if ops else None
        if mnemonic == "shufps":
            selector = ops[2].imm
            source = self.vector_source(ops[1])
            dest = self.xmm(destination)
            self.emit("{ XMM s = %s, x; x.u[0] = %s.u[%d]; x.u[1] = %s.u[%d]; x.u[2] = s.u[%d]; x.u[3] = s.u[%d];"
                      " %s = x; }" % (source, dest, selector & 3, dest, (selector >> 2) & 3,
                                      (selector >> 4) & 3, (selector >> 6) & 3, dest))
        elif mnemonic == "pshufd":
            selector = ops[2].imm
            self.emit("{ XMM s = %s, x; x.u[0] = s.u[%d]; x.u[1] = s.u[%d]; x.u[2] = s.u[%d]; x.u[3] = s.u[%d];"
                      " %s = x; }" % (self.vector_source(ops[1]), selector & 3, (selector >> 2) & 3,
                                      (selector >> 4) & 3, (selector >> 6) & 3, self.xmm(destination)))
        elif mnemonic in ("unpcklps", "punpckldq"):
            self.emit("{ XMM s = %s, x; x.u[0] = %s.u[0]; x.u[1] = s.u[0]; x.u[2] = %s.u[1]; x.u[3] = s.u[1];"
                      " %s = x; }" % (self.vector_source(ops[1]), self.xmm(destination), self.xmm(destination),
                                      self.xmm(destination)))
        elif mnemonic in ("unpckhps", "punpckhdq"):
            self.emit("{ XMM s = %s, x; x.u[0] = %s.u[2]; x.u[1] = s.u[2]; x.u[2] = %s.u[3]; x.u[3] = s.u[3];"
                      " %s = x; }" % (self.vector_source(ops[1]), self.xmm(destination), self.xmm(destination),
                                      self.xmm(destination)))
        elif mnemonic in ("punpcklwd", "punpckhwd"):
            first = 4 if mnemonic == "punpckhwd" else 0
            self.emit("{ XMM s = %s, x; uint16_t a[8], b[8], r[8]; memcpy(a, &%s, 16); memcpy(b, &s, 16);"
                      " for (int k = 0; k < 4; k++) { r[2*k] = a[k+%d]; r[2*k+1] = b[k+%d]; } memcpy(&x, r, 16);"
                      " %s = x; }" % (self.vector_source(ops[1]), self.xmm(destination), first, first,
                                      self.xmm(destination)))
        elif mnemonic == "punpcklbw":
            self.emit("{ XMM s = %s, x; uint8_t a[16], b[16], r[16]; memcpy(a, &%s, 16); memcpy(b, &s, 16);"
                      " for (int k = 0; k < 8; k++) { r[2*k] = a[k]; r[2*k+1] = b[k]; } memcpy(&x, r, 16); %s = x; }"
                      % (self.vector_source(ops[1]), self.xmm(destination), self.xmm(destination)))
        elif mnemonic == "blendps":
            mask = ops[2].imm
            source = self.vector_source(ops[1])
            lanes = "".join(" %s.u[%d] = s.u[%d];" % (self.xmm(destination), k, k) for k in range(4) if (mask >> k) & 1)
            self.emit("{ XMM s = %s;%s }" % (source, lanes))
        elif mnemonic == "palignr":
            shift = ops[2].imm
            self.emit("{ XMM s = %s; uint8_t t[32], r[16]; memcpy(t, &s, 16); memcpy(t + 16, &%s, 16);"
                      " for (int k = 0; k < 16; k++) r[k] = (k + %d) < 32 ? t[k + %d] : 0; memcpy(&%s, r, 16); }"
                      % (self.vector_source(ops[1]), self.xmm(destination), shift, shift, self.xmm(destination)))
        else:
            return False
        return True

    # ---------- packs with saturation ----------

    def packs(self, mnemonic, ops):
        destination = ops[0] if ops else None
        if mnemonic == "packssdw":
            self.emit("{ XMM s = %s, x; int32_t v[8]; int16_t r[8]; memcpy(v, &%s, 16); memcpy(v + 4, &s, 16);"
                      " for (int k = 0; k < 8; k++) r[k] = v[k] > 32767 ? 32767 : v[k] < -32768 ? -32768 : v[k];"
                      " memcpy(&x, r, 16); %s = x; }"
                      % (self.vector_source(ops[1]), self.xmm(destination), self.xmm(destination)))
        elif mnemonic == "packuswb":
            self.emit("{ XMM s = %s, x; int16_t v[16]; uint8_t r[16]; memcpy(v, &%s, 16); memcpy(v + 8, &s, 16);"
                      " for (int k = 0; k < 16; k++) r[k] = v[k] < 0 ? 0 : v[k] > 255 ? 255 : (uint8_t)v[k];"
                      " memcpy(&x, r, 16); %s = x; }"
                      % (self.vector_source(ops[1]), self.xmm(destination), self.xmm(destination)))
        elif mnemonic == "packusdw":
            self.emit("{ XMM s = %s, x; int32_t v[8]; uint16_t r[8]; memcpy(v, &%s, 16); memcpy(v + 4, &s, 16);"
                      " for (int k = 0; k < 8; k++) r[k] = v[k] < 0 ? 0 : v[k] > 65535 ? 65535 : (uint16_t)v[k];"
                      " memcpy(&x, r, 16); %s = x; }"
                      % (self.vector_source(ops[1]), self.xmm(destination), self.xmm(destination)))
        else:
            return False
        return True

    # ---------- inserts and extracts ----------

    def inserts_and_extracts(self, mnemonic, ops):
        destination = ops[0] if ops else None
        if mnemonic == "insertps":
            self.insertps(ops)
        elif mnemonic in ("extractps", "pextrd"):
            self.emit(self.write(destination, "%s.u[%d]" % (self.xmm(ops[1]), ops[2].imm & 3)))
        elif mnemonic == "pextrb":
            self.emit(self.write(destination, "(uint32_t)(((uint8_t *)&%s)[%d])" % (self.xmm(ops[1]), ops[2].imm & 15)))
        elif mnemonic == "pextrw":
            if self.is_xmm(ops[1]):
                source = self.xmm(ops[1])
            else:
                source = self.mm_register(ops[1])
            self.emit(self.write(destination, "(uint32_t)((uint16_t *)&%s)[%d]" % (source, ops[2].imm & 7)))
        elif mnemonic == "pinsrd":
            self.emit("%s.u[%d] = %s;" % (self.xmm(destination), ops[2].imm & 3, self.read(ops[1], 4)))
        elif mnemonic == "pinsrw":
            if ops[1].type == X.X86_OP_REG:
                word = self.read(ops[1], 4)
            else:
                word = "rd16(%s)" % self.address(ops[1])
            self.emit("{ uint16_t w = (uint16_t)%s; memcpy((uint8_t *)&%s + %d, &w, 2); }"
                      % (word, self.xmm(destination), 2 * (ops[2].imm & 7)))
        else:
            return False
        return True

    def insertps(self, ops):
        """insertps: one float of the source (a register lane, or 4 bytes of memory) into a destination lane,
        then the lanes in the zero mask cleared."""
        destination, source, control = ops
        selector = control.imm
        if self.is_xmm(source):
            source_lane = (selector >> 6) & 3
            load = "XMM s = %s;" % self.vector_source(source)
        else:
            source_lane = 0
            load = "XMM s = {0}; s.u[0] = %s;" % self.read(source, 4)
        destination_lane = (selector >> 4) & 3
        zero_mask = selector & 15
        zeroes = "".join(" x.u[%d] = 0;" % k for k in range(4) if (zero_mask >> k) & 1)
        self.emit("{ %s XMM x = %s; x.u[%d] = s.u[%d];%s %s = x; }"
                  % (load, self.xmm(destination), destination_lane, source_lane, zeroes, self.xmm(destination)))

    # ---------- conversions ----------

    def packed_conversions(self, mnemonic, ops):
        destination = ops[0] if ops else None
        if mnemonic == "cvtdq2pd":
            self.emit("{ XMM s = %s; %s.d[0] = (double)s.i[0]; %s.d[1] = (double)s.i[1]; }"
                      % (self.vector_source(ops[1]), self.xmm(destination), self.xmm(destination)))
        elif mnemonic == "cvttpd2dq":
            self.emit("{ XMM s = %s; %s.i[0] = cvtt_i32(s.d[0]); %s.i[1] = cvtt_i32(s.d[1]); %s.q[1] = 0; }"
                      % (self.vector_source(ops[1]), self.xmm(destination), self.xmm(destination),
                         self.xmm(destination)))
        elif mnemonic == "cvtdq2ps":
            self.emit("{ XMM s = %s; for (int k = 0; k < 4; k++) %s.f[k] = (float)s.i[k]; }"
                      % (self.vector_source(ops[1]), self.xmm(destination)))
        elif mnemonic == "cvtps2dq":
            self.emit("{ XMM s = %s; for (int k = 0; k < 4; k++) { float f = s.f[k]; %s.i[k] = %s; } }"
                      % (self.vector_source(ops[1]), self.xmm(destination), ROUNDED_INT32))
        elif mnemonic == "cvttps2dq":
            self.emit("{ XMM s = %s; for (int k = 0; k < 4; k++) %s.u[k] = cvtt_i32(s.f[k]); }"
                      % (self.vector_source(ops[1]), self.xmm(destination)))
        else:
            return False
        return True
