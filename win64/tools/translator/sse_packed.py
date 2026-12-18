"""Packed SSE/SSE2/SSE3/SSSE3/SSE4.1 instructions on xmm registers: lane arithmetic, compares, shifts, shuffles,
packing and unpacking, inserts and extracts, conversions.

Most become a block on copies of the operands (d_: the destination, s_: the source, r_: a result) that ends by
storing the result in the destination. The C templates use %(src)s and %(dst)s for those operands.
"""
import re

from capstone import x86 as X

from .registers import UNSIGNED, SIGNED, Unsupported

# lane by lane: mnemonic -> (lane field, lanes, expression of a (destination lane) and b (source lane)).
# MMX (mmx.py) uses the same table at half the lane count.
LANES = {
    "paddb": ("b", 16, "a + b"), "paddw": ("w", 8, "a + b"), "paddd": ("u", 4, "a + b"), "paddq": ("q", 2, "a + b"),
    "psubb": ("b", 16, "a - b"), "psubw": ("w", 8, "a - b"), "psubd": ("u", 4, "a - b"), "psubq": ("q", 2, "a - b"),
    "pmullw": ("h", 8, "(int16_t)(a * b)"), "pmulhw": ("h", 8, "(int16_t)(((int32_t)a * b) >> 16)"),
    "pmulhuw": ("w", 8, "(uint16_t)(((uint32_t)a * b) >> 16)"), "pmulld": ("i", 4, "(int32_t)((int64_t)a * b)"),
    "paddsw": ("h", 8, "(int16_t)(a + b > 32767 ? 32767 : a + b < -32768 ? -32768 : a + b)"),
    "psubsw": ("h", 8, "(int16_t)(a - b > 32767 ? 32767 : a - b < -32768 ? -32768 : a - b)"),
    "paddsb": ("c", 16, "(int8_t)(a + b > 127 ? 127 : a + b < -128 ? -128 : a + b)"),
    "psubsb": ("c", 16, "(int8_t)(a - b > 127 ? 127 : a - b < -128 ? -128 : a - b)"),
    "paddusb": ("b", 16, "(uint8_t)(a + b > 255 ? 255 : a + b)"),
    "paddusw": ("w", 8, "(uint16_t)(a + b > 65535 ? 65535 : a + b)"),
    "psubusb": ("b", 16, "(uint8_t)(a > b ? a - b : 0)"), "psubusw": ("w", 8, "(uint16_t)(a > b ? a - b : 0)"),
    "pcmpeqb": ("b", 16, "a == b ? 0xFF : 0"), "pcmpeqw": ("w", 8, "a == b ? 0xFFFF : 0"),
    "pcmpeqd": ("u", 4, "a == b ? 0xFFFFFFFFu : 0"), "pcmpeqq": ("q", 2, "a == b ? ~0ull : 0"),
    "pcmpgtb": ("c", 16, "a > b ? -1 : 0"), "pcmpgtw": ("h", 8, "a > b ? -1 : 0"),
    "pcmpgtd": ("i", 4, "a > b ? -1 : 0"), "pcmpgtq": ("l", 2, "a > b ? -1 : 0"),
    "pmaxsw": ("h", 8, "a > b ? a : b"), "pminsw": ("h", 8, "a < b ? a : b"), "pmaxub": ("b", 16, "a > b ? a : b"),
    "pminub": ("b", 16, "a < b ? a : b"), "pmaxsd": ("i", 4, "a > b ? a : b"), "pminsd": ("i", 4, "a < b ? a : b"),
    "pmaxud": ("u", 4, "a > b ? a : b"), "pminud": ("u", 4, "a < b ? a : b"),
    "pmaxsb": ("c", 16, "a > b ? a : b"), "pminsb": ("c", 16, "a < b ? a : b"),
    "pmaxuw": ("w", 8, "a > b ? a : b"), "pminuw": ("w", 8, "a < b ? a : b"),
    "psignb": ("c", 16, "(int8_t)(b < 0 ? -a : b == 0 ? 0 : a)"),
    "psignw": ("h", 8, "(int16_t)(b < 0 ? -a : b == 0 ? 0 : a)"),
    "psignd": ("i", 4, "(int32_t)(b < 0 ? 0u - (uint32_t)a : b == 0 ? 0 : a)"),
    "pmulhrsw": ("h", 8, "(int16_t)(((a * b >> 14) + 1) >> 1)"),
    "pavgb": ("b", 16, "(uint8_t)((a + b + 1) >> 1)"), "pavgw": ("w", 8, "(uint16_t)((a + b + 1) >> 1)"),
    "pabsd": ("i", 4, "b < 0 ? -b : b"), "pabsw": ("h", 8, "(int16_t)(b < 0 ? -b : b)"),
    "pabsb": ("c", 16, "(int8_t)(b < 0 ? -b : b)"),
    "minps": ("f", 4, "a < b ? a : b"), "maxps": ("f", 4, "a > b ? a : b"),
    "minpd": ("d", 2, "a < b ? a : b"), "maxpd": ("d", 2, "a > b ? a : b"),
    "sqrtps": ("f", 4, "sqrtf(b)"), "sqrtpd": ("d", 2, "sqrt(b)"),
    "rcpps": ("f", 4, "1.0f / b"), "rsqrtps": ("f", 4, "1.0f / sqrtf(b)"),
}

# whole-vector forms (clang vector extensions; see XMM in cpu.h), used instead of LANES where they exist:
# mnemonic -> (vector field, expression of a (destination) and b (source))
VECTOR_LANES = {
    "paddb": ("vb", "a + b"), "paddw": ("vw", "a + b"), "paddd": ("vu", "a + b"), "paddq": ("vq", "a + b"),
    "psubb": ("vb", "a - b"), "psubw": ("vw", "a - b"), "psubd": ("vu", "a - b"), "psubq": ("vq", "a - b"),
    "pmullw": ("vw", "a * b"), "pmulld": ("vu", "a * b"),
    "pcmpeqb": ("vb", "(v16b)(a == b)"), "pcmpeqw": ("vw", "(v8w)(a == b)"), "pcmpeqd": ("vu", "(v4u)(a == b)"),
    "pcmpeqq": ("vq", "(v2q)(a == b)"),
    "pcmpgtb": ("vc", "(v16c)(a > b)"), "pcmpgtw": ("vh", "(v8h)(a > b)"), "pcmpgtd": ("vi", "(v4i)(a > b)"),
    "pcmpgtq": ("vl", "(v2l)(a > b)"),
    "pmaxsw": ("vh", "VSEL(a > b, a, b)"), "pminsw": ("vh", "VSEL(a < b, a, b)"), "pmaxub": ("vb", "VSEL(a > b, a, b)"),
    "pminub": ("vb", "VSEL(a < b, a, b)"), "pmaxsd": ("vi", "VSEL(a > b, a, b)"), "pminsd": ("vi", "VSEL(a < b, a, b)"),
    "pmaxud": ("vu", "VSEL(a > b, a, b)"), "pminud": ("vu", "VSEL(a < b, a, b)"),
    "pmaxsb": ("vc", "VSEL(a > b, a, b)"), "pminsb": ("vc", "VSEL(a < b, a, b)"),
    "pmaxuw": ("vw", "VSEL(a > b, a, b)"), "pminuw": ("vw", "VSEL(a < b, a, b)"),
    "minps": ("vf", "VSEL(a < b, a, b)"), "maxps": ("vf", "VSEL(a > b, a, b)"),   # NaN or equal: the source, like SSE
    "minpd": ("vd", "VSEL(a < b, a, b)"), "maxpd": ("vd", "VSEL(a > b, a, b)"),
}

PACKED_COMPARE = re.compile(r"cmp(eq|lt|le|unord|neq|nlt|nle|ord)(ps|pd)$")
# lane masks: all ones where the condition holds
VECTOR_CONDITION = {"eq": "a == b", "lt": "a < b", "le": "a <= b", "unord": "(a != a) | (b != b)", "neq": "~(a == b)",
                    "nlt": "~(a < b)", "nle": "~(a <= b)", "ord": "(a == a) & (b == b)"}
SHIFT_FORM = re.compile(r"ps(ll|rl|ra)(w|d|q)$")
SHIFT_LANES = {"w": ("w", 8, 16), "d": ("u", 4, 32), "q": ("q", 2, 64)}   # field, lanes, bits
UNSIGNED_VECTOR = {"w": "vw", "d": "vu", "q": "vq"}
SIGNED_VECTOR = {"w": "vh", "d": "vi", "q": "vl"}
SIGNED_LANE = {"w": "h", "d": "i", "q": "l"}
UNPACK_FORM = re.compile(r"p?unpck(l|h)(bw|wd|dq|qdq|ps|pd)$")
UNPACK_LANES = {"bw": ("b", 16), "wd": ("w", 8), "dq": ("u", 4), "qdq": ("q", 2), "ps": ("u", 4), "pd": ("q", 2)}
EXTRACTS = {"pextrd": ("u", 4), "extractps": ("u", 4), "pextrq": ("q", 2), "pextrb": ("b", 16)}
INSERTS = {"pinsrb": ("b", 16, 1), "pinsrd": ("u", 4, 4), "pinsrq": ("q", 2, 8)}   # field, lanes, size
BLENDS = {"blendps": ("u", 4), "blendpd": ("q", 2), "pblendw": ("w", 8)}
VARIABLE_BLENDS = {"blendvps": ("vi", 31), "blendvpd": ("vl", 63), "pblendvb": ("vc", 7)}   # field, sign bit
STRING_COMPARES = ("pcmpistri", "pcmpestri", "pcmpistrm", "pcmpestrm")   # SSE4.2
HORIZONTAL_PAIRS = re.compile(r"ph(add|sub)(w|d|sw)$")   # SSSE3: sw saturates
SATURATE_WORD = "(t > 32767 ? 32767 : t < -32768 ? -32768 : t)"
EXTENDS = ("pmovsxdq", "pmovzxdq", "pmovsxwd", "pmovzxwd", "pmovsxbd", "pmovzxbd", "pmovsxbw", "pmovzxbw",
           "pmovsxwq", "pmovzxwq", "pmovsxbq", "pmovzxbq")

# instructions with a register or memory source and a fixed translation
FIXED = {
    "pmuludq": "{ XMM s_ = %(src)s, d_ = %(dst)s, r_; r_.q[0] = (uint64_t)d_.u[0] * s_.u[0];"
               " r_.q[1] = (uint64_t)d_.u[2] * s_.u[2]; %(dst)s = r_; }",
    "pmuldq": "{ XMM s_ = %(src)s, d_ = %(dst)s, r_; r_.l[0] = (int64_t)d_.i[0] * s_.i[0];"
              " r_.l[1] = (int64_t)d_.i[2] * s_.i[2]; %(dst)s = r_; }",
    "pmaddubsw": "{ XMM s_ = %(src)s, d_ = %(dst)s, r_; for (int k = 0; k < 8; k++) {"
                 " int t = d_.b[2*k] * s_.c[2*k] + d_.b[2*k+1] * s_.c[2*k+1];"
                 " r_.h[k] = (int16_t)(t > 32767 ? 32767 : t < -32768 ? -32768 : t); } %(dst)s = r_; }",
    "pmaddwd": "{ XMM s_ = %(src)s, d_ = %(dst)s, r_; for (int k = 0; k < 4; k++)"
               " r_.i[k] = d_.h[2*k] * s_.h[2*k] + d_.h[2*k+1] * s_.h[2*k+1]; %(dst)s = r_; }",
    "psadbw": "{ XMM s_ = %(src)s, d_ = %(dst)s, r_ = {0}; for (int h = 0; h < 2; h++) { uint32_t t = 0;"
              " for (int k = 0; k < 8; k++) { int v = d_.b[h*8+k] - s_.b[h*8+k]; t += v < 0 ? -v : v; }"
              " r_.q[h] = t; } %(dst)s = r_; }",
    "pshufb": "{ XMM s_ = %(src)s, d_ = %(dst)s; d_.vb = rt_pshufb(d_.vb, s_.vb); %(dst)s = d_; }",
    "movshdup": "{ XMM s_ = %(src)s; s_.vu = __builtin_shufflevector(s_.vu, s_.vu, 1, 1, 3, 3); %(dst)s = s_; }",
    "movsldup": "{ XMM s_ = %(src)s; s_.vu = __builtin_shufflevector(s_.vu, s_.vu, 0, 0, 2, 2); %(dst)s = s_; }",
    "movddup": "{ XMM s_ = %(src)s; s_.vq = __builtin_shufflevector(s_.vq, s_.vq, 0, 0); %(dst)s = s_; }",
    "movlhps": "{ XMM s_ = %(src)s, d_ = %(dst)s; d_.vq = __builtin_shufflevector(d_.vq, s_.vq, 0, 2); %(dst)s = d_; }",
    "movhlps": "{ XMM s_ = %(src)s, d_ = %(dst)s; d_.vq = __builtin_shufflevector(d_.vq, s_.vq, 3, 1); %(dst)s = d_; }",
    "haddps": "{ XMM s_ = %(src)s, d_ = %(dst)s; d_.vf = __builtin_shufflevector(d_.vf, s_.vf, 0, 2, 4, 6)"
              " + __builtin_shufflevector(d_.vf, s_.vf, 1, 3, 5, 7); %(dst)s = d_; }",
    "hsubps": "{ XMM s_ = %(src)s, d_ = %(dst)s; d_.vf = __builtin_shufflevector(d_.vf, s_.vf, 0, 2, 4, 6)"
              " - __builtin_shufflevector(d_.vf, s_.vf, 1, 3, 5, 7); %(dst)s = d_; }",
    "haddpd": "{ XMM s_ = %(src)s, d_ = %(dst)s, r_; r_.d[0] = d_.d[0] + d_.d[1]; r_.d[1] = s_.d[0] + s_.d[1];"
              " %(dst)s = r_; }",
    "hsubpd": "{ XMM s_ = %(src)s, d_ = %(dst)s, r_; r_.d[0] = d_.d[0] - d_.d[1]; r_.d[1] = s_.d[0] - s_.d[1];"
              " %(dst)s = r_; }",
    "addsubps": "{ XMM s_ = %(src)s, d_ = %(dst)s, r_; r_.f[0] = d_.f[0] - s_.f[0]; r_.f[1] = d_.f[1] + s_.f[1];"
                " r_.f[2] = d_.f[2] - s_.f[2]; r_.f[3] = d_.f[3] + s_.f[3]; %(dst)s = r_; }",
    "addsubpd": "{ XMM s_ = %(src)s, d_ = %(dst)s, r_; r_.d[0] = d_.d[0] - s_.d[0]; r_.d[1] = d_.d[1] + s_.d[1];"
                " %(dst)s = r_; }",
    "ptest": "{ XMM s_ = %(src)s, d_ = %(dst)s; zf = ((d_.q[0] & s_.q[0]) | (d_.q[1] & s_.q[1])) == 0;"
             " cf = ((~d_.q[0] & s_.q[0]) | (~d_.q[1] & s_.q[1])) == 0; of = sf = 0; }",
    # SSE4.1: the smallest unsigned word and its index (the first, on a tie)
    "phminposuw": "{ XMM s_ = %(src)s, r_ = {0}; int k_ = 0;"
                  " for (int k = 1; k < 8; k++) if (s_.w[k] < s_.w[k_]) k_ = k;"
                  " r_.w[0] = s_.w[k_]; r_.w[1] = (uint16_t)k_; %(dst)s = r_; }",
}

# packed conversions: the statements from s_ to r_
CONVERSIONS = {
    "cvtps2pd": "r_.d[0] = s_.f[0]; r_.d[1] = s_.f[1];",
    "cvtpd2ps": "r_.q[1] = 0; r_.f[0] = (float)s_.d[0]; r_.f[1] = (float)s_.d[1];",
    "cvtdq2ps": "r_.vf = __builtin_convertvector(s_.vi, v4f);",
    "cvtdq2pd": "r_.d[0] = s_.i[0]; r_.d[1] = s_.i[1];",
    "cvtps2dq": "for (int k = 0; k < 4; k++) r_.i[k] = cvt_i32(sse_round(c, s_.f[k]));",
    # out of range or NaN -> 0x80000000 like SSE (convert only in-range lanes: out-of-range is poison)
    "cvttps2dq": "v4i bad_ = (s_.vf != s_.vf) | (s_.vf >= 2147483648.0f) | (s_.vf < -2147483648.0f); "
                 "r_.vi = VSEL(bad_, V4I_MIN, __builtin_convertvector(VSEL(bad_, (v4f){0}, s_.vf), v4i));",
    "cvtpd2dq": "r_.q[1] = 0; r_.i[0] = cvt_i32(sse_round(c, s_.d[0])); r_.i[1] = cvt_i32(sse_round(c, s_.d[1]));",
    "cvttpd2dq": "r_.q[1] = 0; r_.i[0] = cvt_i32(s_.d[0]); r_.i[1] = cvt_i32(s_.d[1]);",
}


def shuffle_indices(indices):
    return ", ".join(str(index) for index in indices)


class SsePackedOps:
    """Packed SSE instructions for FuncGen."""

    def packed_source(self, op, mnemonic):
        """The source as an XMM value: a register, 16 bytes of memory, or 8 bytes of memory in the low half."""
        if self.is_xmm(op):
            return self.xmm_ref(op)
        if op.type == X.X86_OP_MEM:
            if op.size == 16:
                return "rdx(%s)" % self.address(op)
            return "({ XMM t_ = {0}; t_.q[0] = %s; t_; })" % self.read(op)
        raise Unsupported("src " + mnemonic)

    def vec(self, instruction, mnemonic, ops):
        if not ops or not self.is_xmm(ops[0]):
            return self.packed_to_general(mnemonic, ops)
        destination = self.xmm_ref(ops[0])
        immediate = ops[-1].imm if ops[-1].type == X.X86_OP_IMM else None
        source = None
        if len(ops) > 1 and (self.is_xmm(ops[1]) or ops[1].type == X.X86_OP_MEM):
            source = self.packed_source(ops[1], mnemonic)
        names = dict(src=source, dst=destination)
        for family in (self.lane_operations, self.shifts, self.pack_and_unpack, self.fixed):
            if family(mnemonic, names, immediate):
                return True
        return self.shuffles_and_inserts(mnemonic, ops, names, immediate)

    def packed_to_general(self, mnemonic, ops):
        """The packed instructions whose destination isn't an xmm register: extracts."""
        if mnemonic == "pextrw" and len(ops) == 3 and self.is_xmm(ops[1]):
            word = "(uint32_t)%s.w[%d]" % (self.xmm_ref(ops[1]), ops[2].imm & 7)
            self.emit(self.write(ops[0], word, 4))
            return True
        if mnemonic in EXTRACTS and len(ops) == 3 and self.is_xmm(ops[1]):
            field, lanes = EXTRACTS[mnemonic]
            self.emit(self.write(ops[0], "%s.%s[%d]" % (self.xmm_ref(ops[1]), field, ops[2].imm % lanes)))
            return True
        if mnemonic in ("movss", "movsd", "movaps", "movups"):
            return False
        if mnemonic[0] == "p" or mnemonic in ("movq2dq",):
            raise Unsupported("mmx " + mnemonic)
        return False

    def lane_operations(self, mnemonic, names, immediate):
        if mnemonic in VECTOR_LANES and names["src"]:
            field, expression = VECTOR_LANES[mnemonic]
            names = dict(names, field=field, expression=expression)
            self.emit("{ XMM s_ = %(src)s, d_ = %(dst)s; __typeof__(d_.%(field)s) a = d_.%(field)s, b = s_.%(field)s;"
                      " d_.%(field)s = %(expression)s; %(dst)s = d_; }" % names)
            return True
        if mnemonic in LANES and names["src"]:
            field, lanes, expression = LANES[mnemonic]
            self.emit("{ XMM s_ = %(src)s, d_ = %(dst)s, r_; for (int k = 0; k < %(lanes)d; k++) {"
                      " __typeof__(d_.%(field)s[0]) a = d_.%(field)s[k], b = s_.%(field)s[k]; (void)a;"
                      " r_.%(field)s[k] = (%(expression)s); } %(dst)s = r_; }"
                      % dict(names, field=field, lanes=lanes, expression=expression))
            return True
        compare = PACKED_COMPARE.match(mnemonic)
        if compare and names["src"]:
            condition = VECTOR_CONDITION[compare.group(1)]
            if compare.group(2) == "ps":
                self.emit("{ XMM s_ = %(src)s, d_ = %(dst)s; v4f a = d_.vf, b = s_.vf; d_.vi = (v4i)(%(condition)s);"
                          " %(dst)s = d_; }" % dict(names, condition=condition))
            else:
                self.emit("{ XMM s_ = %(src)s, d_ = %(dst)s; v2d a = d_.vd, b = s_.vd; d_.vl = (v2l)(%(condition)s);"
                          " %(dst)s = d_; }" % dict(names, condition=condition))
            return True
        return False

    def shifts(self, mnemonic, names, immediate):
        destination = names["dst"]
        shift = SHIFT_FORM.match(mnemonic)
        if shift:
            kind, width = shift.groups()
            field, lanes, bits = SHIFT_LANES[width]
            if immediate is not None:
                # by a constant: one whole-vector shift
                if kind == "ra":
                    vector = SIGNED_VECTOR[width]
                    count = min(immediate, bits - 1)
                    self.emit("%s.%s = %s.%s >> %d;" % (destination, vector, destination, vector, count))
                elif immediate >= bits:
                    self.emit("%s = (XMM){0};" % destination)
                else:
                    vector = UNSIGNED_VECTOR[width]
                    operator = "<<" if kind == "ll" else ">>"
                    self.emit("%s.%s = %s.%s %s %d;" % (destination, vector, destination, vector, operator, immediate))
                return True
            # by the low quadword of a register or memory: counts past the lane width clear it (or fill with the sign)
            count = "(%s).q[0]" % names["src"]
            if kind == "ll":
                expression = "c_ >= %d ? 0 : d_.%s[k] << c_" % (bits, field)
            elif kind == "rl":
                expression = "c_ >= %d ? 0 : d_.%s[k] >> c_" % (bits, field)
            else:
                expression = "(d_.%s[k] >> (c_ >= %d ? %d : c_))" % (SIGNED_LANE[width], bits, bits - 1)
            self.emit("{ XMM d_ = %(dst)s; uint64_t c_ = %(count)s; for (int k = 0; k < %(lanes)d; k++)"
                      " d_.%(field)s[k] = %(expression)s; %(dst)s = d_; }"
                      % dict(names, count=count, lanes=lanes, field=field, expression=expression))
            return True
        if mnemonic in ("pslldq", "psrldq") and immediate is not None:
            # whole register, by bytes
            shift_bytes = min(immediate, 16)
            names = dict(names, bytes=shift_bytes)
            if mnemonic == "pslldq":
                self.emit("{ XMM d_ = %(dst)s, r_ = {0};"
                          " for (int k = %(bytes)d; k < 16; k++) r_.b[k] = d_.b[k - %(bytes)d];"
                          " %(dst)s = r_; }" % names)
            else:
                self.emit("{ XMM d_ = %(dst)s, r_ = {0};"
                          " for (int k = 0; k + %(bytes)d < 16; k++) r_.b[k] = d_.b[k + %(bytes)d];"
                          " %(dst)s = r_; }" % names)
            return True
        return False

    def pack_and_unpack(self, mnemonic, names, immediate):
        unpack = UNPACK_FORM.match(mnemonic)
        if unpack and names["src"]:
            # interleave the low (or high) halves of the destination and the source
            half, width = unpack.groups()
            field, lanes = UNPACK_LANES[width]
            first = 0 if half == "l" else lanes // 2
            indices = ", ".join("%d, %d" % (first + k, lanes + first + k) for k in range(lanes // 2))
            self.emit("{ XMM s_ = %(src)s, d_ = %(dst)s; d_.v%(field)s = __builtin_shufflevector(d_.v%(field)s,"
                      " s_.v%(field)s, %(indices)s); %(dst)s = d_; }" % dict(names, field=field, indices=indices))
            return True
        if mnemonic in ("packsswb", "packuswb", "packssdw", "packusdw") and names["src"]:
            # narrow both operands' lanes with saturation: the destination's in the low half, the source's in the high
            if mnemonic in ("packssdw", "packusdw"):
                low, high = ("-32768", "32767") if mnemonic == "packssdw" else ("0", "65535")
                self.emit("{ XMM s_ = %(src)s, d_ = %(dst)s, r_; for (int k = 0; k < 4; k++) {"
                          " int32_t a = d_.i[k], b = s_.i[k];"
                          " r_.w[k] = (uint16_t)(a > %(high)s ? %(high)s : a < %(low)s ? %(low)s : a);"
                          " r_.w[k + 4] = (uint16_t)(b > %(high)s ? %(high)s : b < %(low)s ? %(low)s : b); }"
                          " %(dst)s = r_; }" % dict(names, low=low, high=high))
            else:
                low, high = ("-128", "127") if mnemonic == "packsswb" else ("0", "255")
                self.emit("{ XMM s_ = %(src)s, d_ = %(dst)s, r_; for (int k = 0; k < 8; k++) {"
                          " int a = d_.h[k], b = s_.h[k];"
                          " r_.b[k] = (uint8_t)(a > %(high)s ? %(high)s : a < %(low)s ? %(low)s : a);"
                          " r_.b[k + 8] = (uint8_t)(b > %(high)s ? %(high)s : b < %(low)s ? %(low)s : b); }"
                          " %(dst)s = r_; }" % dict(names, low=low, high=high))
            return True
        return False

    def fixed(self, mnemonic, names, immediate):
        if mnemonic in FIXED and names["src"]:
            self.emit(FIXED[mnemonic] % names)
            return True
        horizontal = HORIZONTAL_PAIRS.match(mnemonic)
        if horizontal and names["src"]:
            self.horizontal_pairs(horizontal.group(1), horizontal.group(2), names)
            return True
        if mnemonic == "mpsadbw" and names["src"] and immediate is not None:
            # eight sums of absolute differences of four bytes; the immediate picks the four source bytes (bits 0-1)
            # and where the eight windows of the destination start (bit 2)
            window = dict(names, dst_first=((immediate >> 2) & 1) * 4, src_first=(immediate & 3) * 4)
            self.emit("{ XMM s_ = %(src)s, d_ = %(dst)s, r_; for (int k = 0; k < 8; k++) { int t = 0;"
                      " for (int j = 0; j < 4; j++) { int v = d_.b[%(dst_first)d+k+j] - s_.b[%(src_first)d+j];"
                      " t += v < 0 ? -v : v; } r_.w[k] = (uint16_t)t; } %(dst)s = r_; }" % window)
            return True
        return False

    def horizontal_pairs(self, operation, width, names):
        """phadd/phsub: each lane is a pair of neighbours added or subtracted, the low half from the destination's
        pairs and the high half from the source's."""
        pairs = dict(names, op="+" if operation == "add" else "-")
        if width == "d":
            self.emit("{ XMM s_ = %(src)s, d_ = %(dst)s, r_; for (int k = 0; k < 2; k++) {"
                      " r_.u[k] = d_.u[2*k] %(op)s d_.u[2*k+1]; r_.u[2+k] = s_.u[2*k] %(op)s s_.u[2*k+1]; }"
                      " %(dst)s = r_; }" % pairs)
            return
        pairs["value"] = SATURATE_WORD if width == "sw" else "t"
        self.emit("{ XMM s_ = %(src)s, d_ = %(dst)s, r_; for (int k = 0; k < 4; k++) {"
                  " int t = d_.h[2*k] %(op)s d_.h[2*k+1]; r_.h[k] = (int16_t)%(value)s;"
                  " t = s_.h[2*k] %(op)s s_.h[2*k+1]; r_.h[4+k] = (int16_t)%(value)s; }"
                  " %(dst)s = r_; }" % pairs)

    def shuffles_and_inserts(self, mnemonic, ops, names, immediate):
        destination = names["dst"]
        if mnemonic == "shufps" and immediate is not None:
            indices = [immediate & 3, (immediate >> 2) & 3, 4 + ((immediate >> 4) & 3), 4 + ((immediate >> 6) & 3)]
            self.emit("{ XMM s_ = %s, d_ = %s; d_.vu = __builtin_shufflevector(d_.vu, s_.vu, %s); %s = d_; }"
                      % (self.packed_source(ops[1], mnemonic), destination, shuffle_indices(indices), destination))
            return True
        if mnemonic == "shufpd" and immediate is not None:
            indices = [immediate & 1, 2 + ((immediate >> 1) & 1)]
            self.emit("{ XMM s_ = %s, d_ = %s; d_.vq = __builtin_shufflevector(d_.vq, s_.vq, %s); %s = d_; }"
                      % (self.packed_source(ops[1], mnemonic), destination, shuffle_indices(indices), destination))
            return True
        if mnemonic == "pshufd" and immediate is not None:
            indices = [immediate & 3, (immediate >> 2) & 3, (immediate >> 4) & 3, (immediate >> 6) & 3]
            self.emit("{ XMM s_ = %s; s_.vu = __builtin_shufflevector(s_.vu, s_.vu, %s); %s = s_; }"
                      % (self.packed_source(ops[1], mnemonic), shuffle_indices(indices), destination))
            return True
        if mnemonic in ("pshuflw", "pshufhw") and immediate is not None:
            # shuffle four words of the low (or high) half, keep the other half
            first = 0 if mnemonic == "pshuflw" else 4
            indices = list(range(8))
            indices[first:first + 4] = [first + ((immediate >> (2 * k)) & 3) for k in range(4)]
            self.emit("{ XMM s_ = %s; s_.vw = __builtin_shufflevector(s_.vw, s_.vw, %s); %s = s_; }"
                      % (self.packed_source(ops[1], mnemonic), shuffle_indices(indices), destination))
            return True
        if mnemonic == "pinsrw" and immediate is not None:
            if ops[1].type == X.X86_OP_MEM:
                value = self.read(ops[1], 2)
            else:
                value = "(uint16_t)" + self.read(ops[1])
            self.emit("%s.w[%d] = %s;" % (destination, immediate & 7, value))
            return True
        if mnemonic in INSERTS and immediate is not None:
            field, lanes, size = INSERTS[mnemonic]
            if ops[1].type == X.X86_OP_MEM:
                value = self.read(ops[1], size)
            else:
                value = "(%s)%s" % (UNSIGNED[size], self.read(ops[1]))
            self.emit("%s.%s[%d] = %s;" % (destination, field, immediate % lanes, value))
            return True
        if mnemonic == "insertps" and immediate is not None:
            # bits 6-7: the source lane, 4-5: the destination lane, 0-3: lanes to clear
            if self.is_xmm(ops[1]):
                value = "%s.f[%d]" % (self.xmm_ref(ops[1]), (immediate >> 6) & 3)
            else:
                value = "rdf(%s)" % self.address(ops[1])
            self.emit("{ XMM d_ = %s; d_.f[%d] = %s; for (int k = 0; k < 4; k++) if (%d >> k & 1) d_.u[k] = 0;"
                      " %s = d_; }" % (destination, (immediate >> 4) & 3, value, immediate & 15, destination))
            return True
        if mnemonic in BLENDS and immediate is not None:
            # bit k of the immediate: lane k from the source
            field, lanes = BLENDS[mnemonic]
            indices = [lanes + k if immediate >> k & 1 else k for k in range(lanes)]
            self.emit("{ XMM s_ = %s, d_ = %s; d_.v%s = __builtin_shufflevector(d_.v%s, s_.v%s, %s); %s = d_; }"
                      % (self.packed_source(ops[1], mnemonic), destination, field, field, field,
                         shuffle_indices(indices), destination))
            return True
        if mnemonic in EXTENDS and names["src"]:
            self.extend(mnemonic, names)
            return True
        if mnemonic == "dpps" and immediate is not None:
            # dot product of the lanes in bits 4-7, stored in the lanes in bits 0-3
            self.emit("{ XMM s_ = %s, d_ = %s, r_ = {0}; float t = 0; for (int k = 0; k < 4; k++)"
                      " if (%d >> (4 + k) & 1) t += d_.f[k] * s_.f[k];"
                      " for (int k = 0; k < 4; k++) if (%d >> k & 1) r_.f[k] = t; %s = r_; }"
                      % (self.packed_source(ops[1], mnemonic), destination, immediate, immediate, destination))
            return True
        if mnemonic == "dppd" and immediate is not None:
            # the products of the doubles in bits 4-5, each rounded, then added (not fused into a multiply-add);
            # the sum goes in the lanes in bits 0-1
            products = " ".join("double p%d_ = %s;" % (k, "d_.d[%d] * s_.d[%d]" % (k, k) if immediate >> (4 + k) & 1
                                                       else "0") for k in range(2))
            stores = " ".join("r_.d[%d] = t_;" % k for k in range(2) if immediate >> k & 1)
            self.emit("{ XMM s_ = %s, d_ = %s, r_ = {0}; %s double t_ = p0_ + p1_; %s %s = r_; }"
                      % (self.packed_source(ops[1], mnemonic), destination, products, stores, destination))
            return True
        if mnemonic in CONVERSIONS and names["src"]:
            self.emit("{ XMM s_ = %s, r_; %s %s = r_; }" % (names["src"], CONVERSIONS[mnemonic], destination))
            return True
        if mnemonic in VARIABLE_BLENDS and names["src"]:
            # SSE4.1: the mask is xmm0 (each lane's sign bit)
            field, sign_bit = VARIABLE_BLENDS[mnemonic]
            self.emit("{ XMM s_ = %(src)s, d_ = %(dst)s, m_ = C.xmm[0]; d_.%(field)s = VSEL(m_.%(field)s >> %(sign)d,"
                      " s_.%(field)s, d_.%(field)s); %(dst)s = d_; }" % dict(names, field=field, sign=sign_bit))
            return True
        if mnemonic in STRING_COMPARES and names["src"] and immediate is not None:
            self.string_compare(mnemonic, names, immediate)
            return True
        if mnemonic == "palignr" and immediate is not None:
            # the 32 bytes of destination:source, shifted right by the immediate
            self.emit("{ XMM s_ = %s, d_ = %s, r_ = {0}; uint8_t t[32]; memcpy(t, &s_, 16); memcpy(t + 16, &d_, 16);"
                      " for (int k = 0; k < 16; k++) r_.b[k] = k + %d < 32 ? t[k + %d] : 0; %s = r_; }"
                      % (self.packed_source(ops[1], mnemonic), destination, immediate, immediate, destination))
            return True
        return False

    def string_compare(self, mnemonic, names, immediate):
        """pcmp[i|e]str[i|m]: the strings end at a zero (i), or have the lengths in eax and edx (e); the result is
        an index in rcx (i) or a mask in xmm0 (m). The runtime's rt_pcmpstr does the comparing (cpu.h)."""
        if mnemonic[4] == "i":
            lengths = "1, 0, 0"
        else:
            lengths = "0, (int64_t)(int32_t)C.rax, (int64_t)(int32_t)C.rdx"
        if mnemonic.endswith("i"):
            result = "C.rcx = rt_pcmpstr_index(r_, %du);" % immediate
        else:
            result = "C.xmm[0] = rt_pcmpstr_mask(r_, %du);" % immediate
        # AF = PF = 0 (pr = 1: odd parity)
        self.emit("{ uint32_t f_; uint32_t r_ = rt_pcmpstr(%s, %s, %s, %du, &f_); %s cf = f_ & 1; zf = (f_ >> 1) & 1;"
                  " sf = (f_ >> 2) & 1; of = (f_ >> 3) & 1; pr = 1; }"
                  % (names["dst"], names["src"], lengths, immediate, result))

    def extend(self, mnemonic, names):
        """pmovsx/pmovzx: widen the source's low lanes (pmov[s|z]x<from><to>)."""
        signed = mnemonic[4] == "s"
        from_width, to_width = mnemonic[6], mnemonic[7]
        from_size = {"b": 1, "w": 2, "d": 4}[from_width]
        to_size = {"w": 2, "d": 4, "q": 8}[to_width]
        if signed:
            from_field = {1: "c", 2: "h", 4: "i"}[from_size]
            cast = "%s)(%s" % (UNSIGNED[to_size], SIGNED[to_size])
        else:
            from_field = {1: "b", 2: "w", 4: "u"}[from_size]
            cast = UNSIGNED[to_size]
        to_field = {2: "w", 4: "u", 8: "q"}[to_size]
        self.emit("{ XMM s_ = %(src)s, r_; for (int k = 0; k < %(lanes)d; k++) r_.%(to)s[k] = (%(cast)s)s_.%(from)s[k];"
                  " %(dst)s = r_; }" % {"src": names["src"], "dst": names["dst"], "lanes": 16 // to_size,
                                        "to": to_field, "cast": cast, "from": from_field})
