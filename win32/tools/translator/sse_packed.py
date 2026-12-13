"""Packed SSE/SSE2/SSE3/SSSE3 instructions on xmm registers: lane operations, compares, shifts, shuffles, packing and
unpacking, inserts and extracts, conversions.

Most become a block on copies of the operands (d_: the destination, s_: the source, r_: a result) that ends by
storing the result in the destination. The C templates use %(src)s and %(dst)s for those operands.
"""
import re

from capstone import x86 as X

from .registers import Unsupported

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
    "pcmpeqd": ("u", 4, "a == b ? 0xFFFFFFFFu : 0"),
    "pcmpgtb": ("c", 16, "a > b ? -1 : 0"), "pcmpgtw": ("h", 8, "a > b ? -1 : 0"),
    "pcmpgtd": ("i", 4, "a > b ? -1 : 0"),
    "pmaxsw": ("h", 8, "a > b ? a : b"), "pminsw": ("h", 8, "a < b ? a : b"), "pmaxub": ("b", 16, "a > b ? a : b"),
    "pminub": ("b", 16, "a < b ? a : b"),
    "pavgb": ("b", 16, "(uint8_t)((a + b + 1) >> 1)"), "pavgw": ("w", 8, "(uint16_t)((a + b + 1) >> 1)"),
    "minps": ("f", 4, "a < b ? a : b"), "maxps": ("f", 4, "a > b ? a : b"),
    "minpd": ("d", 2, "a < b ? a : b"), "maxpd": ("d", 2, "a > b ? a : b"),
    "sqrtps": ("f", 4, "sqrtf(b)"), "sqrtpd": ("d", 2, "sqrt(b)"),
    "rcpps": ("f", 4, "1.0f / b"), "rsqrtps": ("f", 4, "1.0f / sqrtf(b)"),
}

# whole-vector forms (clang vector extensions; see XMM in cpu32.h), used instead of LANES where they exist:
# mnemonic -> (vector field, expression of a (destination) and b (source))
VECTOR_LANES = {
    "paddb": ("vb", "a + b"), "paddw": ("vw", "a + b"), "paddd": ("vu", "a + b"), "paddq": ("vq", "a + b"),
    "psubb": ("vb", "a - b"), "psubw": ("vw", "a - b"), "psubd": ("vu", "a - b"), "psubq": ("vq", "a - b"),
    "pmullw": ("vw", "a * b"), "pmulld": ("vu", "a * b"),
    "pcmpeqb": ("vb", "(v16b)(a == b)"), "pcmpeqw": ("vw", "(v8w)(a == b)"), "pcmpeqd": ("vu", "(v4u)(a == b)"),
    "pcmpgtb": ("vc", "(v16c)(a > b)"), "pcmpgtw": ("vh", "(v8h)(a > b)"), "pcmpgtd": ("vi", "(v4i)(a > b)"),
    "pmaxsw": ("vh", "VSEL(a > b, a, b)"), "pminsw": ("vh", "VSEL(a < b, a, b)"), "pmaxub": ("vb", "VSEL(a > b, a, b)"),
    "pminub": ("vb", "VSEL(a < b, a, b)"),
    "minps": ("vf", "VSEL(a < b, a, b)"), "maxps": ("vf", "VSEL(a > b, a, b)"),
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
EXTRACTS = {"pextrd": ("u", 4), "extractps": ("u", 4), "pextrb": ("b", 16)}

# instructions with a register or memory source and a fixed translation
FIXED = {
    "pmuludq": "{ XMM s_ = %(src)s, d_ = %(dst)s, r_; r_.q[0] = (uint64_t)d_.u[0] * s_.u[0];"
               " r_.q[1] = (uint64_t)d_.u[2] * s_.u[2]; %(dst)s = r_; }",
    "pmaddwd": "{ XMM s_ = %(src)s, d_ = %(dst)s, r_; for (int k = 0; k < 4; k++)"
               " r_.i[k] = d_.h[2*k] * s_.h[2*k] + d_.h[2*k+1] * s_.h[2*k+1]; %(dst)s = r_; }",
    "psadbw": "{ XMM s_ = %(src)s, d_ = %(dst)s, r_ = {0}; for (int h = 0; h < 2; h++) { uint32_t t = 0;"
              " for (int k = 0; k < 8; k++) { int v = d_.b[h*8+k] - s_.b[h*8+k]; t += v < 0 ? -v : v; }"
              " r_.q[h] = t; } %(dst)s = r_; }",
    "pshufb": "{ XMM s_ = %(src)s, d_ = %(dst)s, r_; for (int k = 0; k < 16; k++)"
              " r_.b[k] = (s_.b[k] & 0x80) ? 0 : d_.b[s_.b[k] & 15]; %(dst)s = r_; }",
    "movlhps": "{ XMM s_ = %(src)s, d_ = %(dst)s; d_.vq = __builtin_shufflevector(d_.vq, s_.vq, 0, 2); %(dst)s = d_; }",
    "movhlps": "{ XMM s_ = %(src)s, d_ = %(dst)s; d_.vq = __builtin_shufflevector(d_.vq, s_.vq, 3, 1); %(dst)s = d_; }",
    "movshdup": "{ XMM s_ = %(src)s; s_.vu = __builtin_shufflevector(s_.vu, s_.vu, 1, 1, 3, 3); %(dst)s = s_; }",
    "movsldup": "{ XMM s_ = %(src)s; s_.vu = __builtin_shufflevector(s_.vu, s_.vu, 0, 0, 2, 2); %(dst)s = s_; }",
    "movddup": "{ XMM s_ = %(src)s; s_.vq = __builtin_shufflevector(s_.vq, s_.vq, 0, 0); %(dst)s = s_; }",
    "haddps": "{ XMM s_ = %(src)s, d_ = %(dst)s; d_.vf = __builtin_shufflevector(d_.vf, s_.vf, 0, 2, 4, 6)"
              " + __builtin_shufflevector(d_.vf, s_.vf, 1, 3, 5, 7); %(dst)s = d_; }",
    "hsubps": "{ XMM s_ = %(src)s, d_ = %(dst)s; d_.vf = __builtin_shufflevector(d_.vf, s_.vf, 0, 2, 4, 6)"
              " - __builtin_shufflevector(d_.vf, s_.vf, 1, 3, 5, 7); %(dst)s = d_; }",
    # SSE3: subtract in the even lanes, add in the odd ones
    "addsubps": "{ XMM s_ = %(src)s, d_ = %(dst)s; d_.f[0] -= s_.f[0]; d_.f[1] += s_.f[1]; d_.f[2] -= s_.f[2];"
                " d_.f[3] += s_.f[3]; %(dst)s = d_; }",
    "addsubpd": "{ XMM s_ = %(src)s, d_ = %(dst)s; d_.d[0] -= s_.d[0]; d_.d[1] += s_.d[1]; %(dst)s = d_; }",
    # SSSE3: unsigned bytes of the destination times signed bytes of the source, adjacent pairs added with signed
    # saturation into words
    "pmaddubsw": "{ XMM s_ = %(src)s, d_ = %(dst)s, r_; for (int k = 0; k < 8; k++) {"
                 " int t = d_.b[2*k] * s_.c[2*k] + d_.b[2*k+1] * s_.c[2*k+1];"
                 " r_.h[k] = (int16_t)(t > 32767 ? 32767 : t < -32768 ? -32768 : t); } %(dst)s = r_; }",
    # SSE4.1 unsigned maxima, and zero-extending the low four bytes to dwords
    "pmaxud": "{ XMM s_ = %(src)s, d_ = %(dst)s; for (int k = 0; k < 4; k++)"
              " if (s_.u[k] > d_.u[k]) d_.u[k] = s_.u[k]; %(dst)s = d_; }",
    "pmaxuw": "{ XMM s_ = %(src)s, d_ = %(dst)s; for (int k = 0; k < 8; k++)"
              " if (s_.w[k] > d_.w[k]) d_.w[k] = s_.w[k]; %(dst)s = d_; }",
    "pmovzxbd": "{ XMM s_ = %(src)s, r_; for (int k = 0; k < 4; k++) r_.u[k] = s_.b[k]; %(dst)s = r_; }",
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
        """The source as an XMM value: a register, 16 bytes of memory, or a smaller memory operand in the low lane."""
        if self.is_xmm(op):
            return self.xmm_ref(op)
        if op.type == X.X86_OP_MEM:
            if op.size == 16:
                return "rdx(%s)" % self.address(op)
            return "({ XMM t_ = {0}; t_.q[0] = (uint64_t)%s; t_; })" % self.read(op)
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
        return self.shuffles_and_conversions(mnemonic, ops, names, immediate)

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
            names = dict(names, bytes=min(immediate, 16))
            if mnemonic == "pslldq":
                self.emit("{ XMM d_ = %(dst)s, r_ = {0};"
                          " for (int k = %(bytes)d; k < 16; k++) r_.b[k] = d_.b[k - %(bytes)d]; %(dst)s = r_; }"
                          % names)
            else:
                self.emit("{ XMM d_ = %(dst)s, r_ = {0};"
                          " for (int k = 0; k + %(bytes)d < 16; k++) r_.b[k] = d_.b[k + %(bytes)d]; %(dst)s = r_; }"
                          % names)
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
        if mnemonic in ("packsswb", "packuswb", "packssdw") and names["src"]:
            # narrow both operands' lanes with saturation: the destination's in the low half, the source's in the high
            if mnemonic == "packssdw":
                self.emit("{ XMM s_ = %(src)s, d_ = %(dst)s, r_; for (int k = 0; k < 4; k++) {"
                          " int32_t a = d_.i[k], b = s_.i[k];"
                          " r_.w[k] = (uint16_t)(a > 32767 ? 32767 : a < -32768 ? -32768 : a);"
                          " r_.w[k + 4] = (uint16_t)(b > 32767 ? 32767 : b < -32768 ? -32768 : b); }"
                          " %(dst)s = r_; }" % names)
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
        return False

    def shuffles_and_conversions(self, mnemonic, ops, names, immediate):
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
        if mnemonic in CONVERSIONS and names["src"]:
            self.emit("{ XMM s_ = %s, r_; %s %s = r_; }" % (names["src"], CONVERSIONS[mnemonic], destination))
            return True
        if mnemonic == "cvtpi2ps":
            # two int32 of an mm register (or memory) to the low two floats
            if self.is_mmx(ops[1]):
                value = self.mmx_ref(ops[1])
            else:
                value = self.read(ops[1], 8)
            self.emit("{ MM64 s_ = {.q = {%s}}; %s.f[0] = (float)s_.i[0]; %s.f[1] = (float)s_.i[1]; }"
                      % (value, destination, destination))
            return True
        return False
