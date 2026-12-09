"""SSE moves, scalar floating point (ss/sd), conversions, and the bitwise and packed float arithmetic forms.

An xmm register is the XMM union in the CPU struct (C.xmm[n]; cpu.h), with lane fields: f (float), d (double),
u (uint32_t), q (uint64_t), b (uint8_t)... and the vector types vf, vd, vq... of clang's vector extensions.
"""
import re

from .registers import SIGNED, Unsupported

FULL_MOVES = ("movaps", "movups", "movdqa", "movdqu", "movapd", "movupd", "movntps", "movntdq", "movntpd", "lddqu",
              "movntdqa")
HALF_MOVES = ("movlps", "movlpd", "movhps", "movhpd")
ARITHMETIC_OPERATOR = {"add": "+", "sub": "-", "mul": "*", "div": "/"}
SCALAR_ARITHMETIC = re.compile(r"(add|sub|mul|div|min|max|sqrt)(ss|sd)$")
PACKED_ARITHMETIC = re.compile(r"(add|sub|mul|div)(ps|pd)$")
BITWISE = ("andps", "andpd", "pand", "orps", "orpd", "por", "xorps", "xorpd", "pxor", "andnps", "andnpd", "pandn")
SCALAR_TO_INTEGER = re.compile(r"cvt(t?)(ss|sd)2si$")
SCALAR_COMPARE = re.compile(r"cmp(eq|lt|le|unord|neq|nlt|nle|ord)(ss|sd)$")
COMPARE_CONDITION = {"eq": "a == b", "lt": "a < b", "le": "a <= b", "unord": "a != a || b != b", "neq": "!(a == b)",
                     "nlt": "!(a < b)", "nle": "!(a <= b)", "ord": "a == a && b == b"}
ROUNDING_FUNCTION = {0: "nearbyint", 1: "floor", 2: "ceil", 3: "trunc"}
# The VEX compares on xmm registers: a compiler uses them in SSE code for the predicates SSE's cmpps cannot encode
# (greater-than, as _mm_cmp_ps(a, b, _CMP_GT_OS)). The other AVX instructions are not translated.
VEX_COMPARE = re.compile(
    r"vcmp(eq|lt|le|unord|neq|nlt|nle|ord|nge|ngt|false|ge|gt|true)(_o[qs]|_u[qs]|_s)?(ps|pd|ss|sd)$")
# lane masks: all ones where the predicate holds. "equ" is eq's unordered form and "neqo" neq's ordered form.
VEX_CONDITION = {
    "eq": "a == b", "lt": "a < b", "le": "a <= b", "unord": "(a != a) | (b != b)", "neq": "~(a == b)",
    "nlt": "~(a < b)", "nle": "~(a <= b)", "ord": "(a == a) & (b == b)", "equ": "(a == b) | (a != a) | (b != b)",
    "nge": "~(a >= b)", "ngt": "~(a > b)", "false": "(a == a) & (a != a)", "neqo": "(a < b) | (a > b)",
    "ge": "a >= b", "gt": "a > b", "true": "(a == a) | (a != a)",
}


class SseScalarOps:
    """SSE moves and scalar instructions for FuncGen."""

    # ---------------- operands ----------------

    def float_source(self, op):
        """The low float of an xmm register, or a float in memory."""
        if self.is_xmm(op):
            return "%s.f[0]" % self.xmm_ref(op)
        return "rdf(%s)" % self.address(op)

    def double_source(self, op):
        """The low double of an xmm register, or a double in memory."""
        if self.is_xmm(op):
            return "%s.d[0]" % self.xmm_ref(op)
        return "rdd(%s)" % self.address(op)

    def vector_source(self, op):
        """A whole xmm register, or 16 bytes of memory."""
        if self.is_xmm(op):
            return self.xmm_ref(op)
        return "rdx(%s)" % self.address(op)

    def scalar_source(self, op, kind):
        """kind "ss": float_source; "sd": double_source."""
        if kind == "ss":
            return self.float_source(op)
        return self.double_source(op)

    # ---------------- the instructions ----------------

    def sse(self, instruction, mnemonic, ops):
        if self.vex_compare(mnemonic, ops):
            return True
        for family in (self.sse_moves, self.sse_arithmetic, self.sse_compare_and_convert, self.sse_rounding_and_mxcsr):
            if family(mnemonic, ops):
                return True
        return False

    def vex_compare(self, mnemonic, ops):
        """vcmp<predicate>ps/pd/ss/sd xmm, xmm, xmm/memory: the first source compared with the second."""
        compare = VEX_COMPARE.match(mnemonic)
        if not (compare and len(ops) == 3 and self.is_xmm(ops[0]) and self.is_xmm(ops[1])):
            return False
        predicate, ordering, kind = compare.groups()
        if predicate == "eq" and ordering in ("_uq", "_us"):
            predicate = "equ"
        if predicate == "neq" and ordering in ("_oq", "_os"):
            predicate = "neqo"
        condition = VEX_CONDITION[predicate]
        destination = self.xmm_ref(ops[0])
        first = self.xmm_ref(ops[1])
        if kind in ("ps", "pd"):
            if not (self.is_xmm(ops[2]) or ops[2].size == 16):
                raise Unsupported("src " + mnemonic)
            if kind == "ps":
                vector_type, field, mask_type, mask_field = "v4f", "vf", "v4i", "vi"
            else:
                vector_type, field, mask_type, mask_field = "v2d", "vd", "v2l", "vl"
            self.emit("{ XMM s1_ = %s, s2_ = %s, d_; %s a = s1_.%s, b = s2_.%s; d_.%s = (%s)(%s); %s = d_; }"
                      % (first, self.vector_source(ops[2]), vector_type, field, field, mask_field, mask_type,
                         condition, destination))
            return True
        # ss/sd: the low lane is compared; the rest of the result is the first source's
        if kind == "ss":
            vector_type, field, mask_type, mask_field = "v4f", "vf", "v4i", "u"
        else:
            vector_type, field, mask_type, mask_field = "v2d", "vd", "v2l", "q"
        self.emit("{ XMM s1_ = %s, d_ = s1_; %s a = s1_.%s, b = a; b[0] = %s; d_.%s[0] = ((%s)(%s))[0]; %s = d_; }"
                  % (first, vector_type, field, self.scalar_source(ops[2], kind), mask_field, mask_type, condition,
                     destination))
        return True

    def sse_moves(self, mnemonic, ops):
        if mnemonic in FULL_MOVES:
            destination, source = ops
            if self.is_xmm(destination):
                self.emit("%s = %s;" % (self.xmm_ref(destination), self.vector_source(source)))
            else:
                self.emit("wrx(%s, %s);" % (self.address(destination), self.xmm_ref(source)))
            return True
        if mnemonic in ("movss", "movsd") and len(ops) == 2:
            self.scalar_move(mnemonic, ops[0], ops[1])
            return True
        if mnemonic in ("movd", "movq"):
            self.integer_move(mnemonic, ops[0], ops[1])
            return True
        if mnemonic in HALF_MOVES:
            destination, source = ops
            half = 0 if mnemonic.startswith("movl") else 1
            if self.is_xmm(destination):
                self.emit("%s.q[%d] = rd64(%s);" % (self.xmm_ref(destination), half, self.address(source)))
            else:
                self.emit("wr64(%s, %s.q[%d]);" % (self.address(destination), self.xmm_ref(source), half))
            return True
        if mnemonic in ("movmskps", "movmskpd"):
            # the sign bit of each lane
            destination, source = ops
            vector = self.xmm_ref(source)
            if mnemonic == "movmskps":
                mask = ("(%s.u[0] >> 31) | ((%s.u[1] >> 31) << 1) | ((%s.u[2] >> 31) << 2) | ((%s.u[3] >> 31) << 3)"
                        % (vector, vector, vector, vector))
            else:
                mask = "(%s.q[0] >> 63) | ((%s.q[1] >> 63) << 1)" % (vector, vector)
            self.emit(self.write(destination, mask, 4))
            return True
        if mnemonic == "pmovmskb":
            destination, source = ops
            vector = self.xmm_ref(source)
            self.emit("{ uint32_t r = 0; for (int k = 0; k < 16; k++) r |= (uint32_t)(%s.b[k] >> 7) << k; %s }"
                      % (vector, self.write(destination, "r", 4)))
            return True
        return False

    def scalar_move(self, mnemonic, destination, source):
        field = "f" if mnemonic == "movss" else "d"
        if self.is_xmm(destination) and self.is_xmm(source):
            # register to register: only the low lane changes
            self.emit("%s.%s[0] = %s.%s[0];" % (self.xmm_ref(destination), field, self.xmm_ref(source), field))
        elif self.is_xmm(destination):
            # from memory: the rest of the register is cleared
            loader = "rdf" if mnemonic == "movss" else "rdd"
            self.emit("{ XMM x = {0}; x.%s[0] = %s(%s); %s = x; }"
                      % (field, loader, self.address(source), self.xmm_ref(destination)))
        else:
            storer = "wrf" if mnemonic == "movss" else "wrd"
            self.emit("%s(%s, %s.%s[0]);" % (storer, self.address(destination), self.xmm_ref(source), field))

    def integer_move(self, mnemonic, destination, source):
        """movd/movq between an xmm register and a general register, memory or another xmm register."""
        if self.is_xmm(destination) and self.is_xmm(source):
            self.emit("{ XMM x = {0}; x.q[0] = %s.q[0]; %s = x; }" % (self.xmm_ref(source), self.xmm_ref(destination)))
            return
        if self.is_xmm(destination):
            value = self.read(source)
            value_type = "uint64_t" if source.size == 8 else "uint32_t"
            self.emit("{ XMM x = {0}; x.q[0] = (%s)%s; %s = x; }" % (value_type, value, self.xmm_ref(destination)))
            return
        if self.is_xmm(source):
            lane = "q" if destination.size == 8 else "u"
            self.emit(self.write(destination, "%s.%s[0]" % (self.xmm_ref(source), lane)))
            return
        raise Unsupported("mmx " + mnemonic)

    def sse_arithmetic(self, mnemonic, ops):
        scalar = SCALAR_ARITHMETIC.match(mnemonic)
        if scalar:
            operation, kind = scalar.groups()
            self.scalar_arithmetic(operation, kind, ops[0], ops[1])
            return True
        packed = PACKED_ARITHMETIC.match(mnemonic)
        if packed:
            operation, kind = packed.groups()
            destination, source = ops
            vector_field = "vf" if kind == "ps" else "vd"
            names = dict(src=self.vector_source(source), dst=self.xmm_ref(destination), field=vector_field,
                         operator=ARITHMETIC_OPERATOR[operation])
            self.emit("{ XMM b = %(src)s, a = %(dst)s; a.%(field)s = a.%(field)s %(operator)s b.%(field)s;"
                      " %(dst)s = a; }" % names)
            return True
        if mnemonic in BITWISE:
            self.bitwise(mnemonic, ops[0], ops[1])
            return True
        return False

    def scalar_arithmetic(self, operation, kind, destination, source):
        field = "f" if kind == "ss" else "d"
        value = self.scalar_source(source, kind)
        lane = "%s.%s[0]" % (self.xmm_ref(destination), field)
        if operation in ARITHMETIC_OPERATOR:
            self.emit("%s = %s %s %s;" % (lane, lane, ARITHMETIC_OPERATOR[operation], value))
        elif operation == "min":
            # NaN or equal: the source, like SSE
            self.emit("{ __typeof__(%s) b = %s; %s = %s < b ? %s : b; }" % (lane, value, lane, lane, lane))
        elif operation == "max":
            self.emit("{ __typeof__(%s) b = %s; %s = %s > b ? %s : b; }" % (lane, value, lane, lane, lane))
        else:
            self.emit("%s = %s(%s);" % (lane, "sqrtf" if kind == "ss" else "sqrt", value))

    def bitwise(self, mnemonic, destination, source):
        if not self.is_xmm(destination):
            raise Unsupported("mmx " + mnemonic)
        if mnemonic in ("xorps", "xorpd", "pxor") and self.is_xmm(source) and source.reg == destination.reg:
            # the zeroing idiom
            self.emit("%s = (XMM){0};" % self.xmm_ref(destination))
            return
        # test "xor" before "or": "pxor"/"xorps"/"xorpd" contain "or"
        if "andn" in mnemonic:
            expression = "~a.vq & b.vq"
        elif "xor" in mnemonic:
            expression = "a.vq ^ b.vq"
        elif "and" in mnemonic:
            expression = "a.vq & b.vq"
        else:
            expression = "a.vq | b.vq"
        self.emit("{ XMM b = %s, a = %s; a.vq = %s; %s = a; }"
                  % (self.vector_source(source), self.xmm_ref(destination), expression, self.xmm_ref(destination)))

    def sse_compare_and_convert(self, mnemonic, ops):
        if mnemonic in ("comiss", "ucomiss", "comisd", "ucomisd"):
            # ZF, PF, CF as x86 sets them: unordered (a NaN) sets all three
            kind = "ss" if mnemonic.endswith("ss") else "sd"
            first = "%s.%s[0]" % (self.xmm_ref(ops[0]), "f" if kind == "ss" else "d")
            second = self.scalar_source(ops[1], kind)
            self.emit("{ double a = %s, b = %s; if (a != a || b != b) { zf = cf = 1; pr = 0; }"
                      " else { zf = a == b; cf = a < b; pr = 1; } of = 0; sf = 0; }" % (first, second))
            return True
        if mnemonic == "cvtss2sd":
            self.emit("%s.d[0] = (double)%s;" % (self.xmm_ref(ops[0]), self.float_source(ops[1])))
            return True
        if mnemonic == "cvtsd2ss":
            self.emit("%s.f[0] = (float)%s;" % (self.xmm_ref(ops[0]), self.double_source(ops[1])))
            return True
        if mnemonic in ("cvtsi2ss", "cvtsi2sd"):
            destination, source = ops
            if mnemonic == "cvtsi2ss":
                field, float_type = "f", "float"
            else:
                field, float_type = "d", "double"
            self.emit("%s.%s[0] = (%s)(%s)%s;"
                      % (self.xmm_ref(destination), field, float_type, SIGNED[source.size], self.read(source)))
            return True
        to_integer = SCALAR_TO_INTEGER.match(mnemonic)
        if to_integer:
            truncate, kind = to_integer.groups()
            destination, source = ops
            value = self.scalar_source(source, kind)
            if truncate:
                value = "(double)(%s)" % value
            else:
                value = "sse_round(c, %s)" % value   # rounded the way MXCSR says
            converter = "cvt_i64" if destination.size == 8 else "(uint32_t)cvt_i32"
            self.emit(self.write(destination, "(uint64_t)%s(%s)" % (converter, value)))
            return True
        compare = SCALAR_COMPARE.match(mnemonic)
        if compare:
            condition, kind = compare.groups()
            destination, source = ops
            condition = COMPARE_CONDITION[condition]
            if kind == "ss":
                self.emit("{ float a = %s.f[0], b = %s; %s.u[0] = (%s) ? 0xFFFFFFFFu : 0; }"
                          % (self.xmm_ref(destination), self.float_source(source), self.xmm_ref(destination),
                             condition))
            else:
                self.emit("{ double a = %s.d[0], b = %s; %s.q[0] = (%s) ? ~0ull : 0; }"
                          % (self.xmm_ref(destination), self.double_source(source), self.xmm_ref(destination),
                             condition))
            return True
        if mnemonic in ("rsqrtss", "rcpss"):
            value = self.float_source(ops[1])
            if mnemonic == "rsqrtss":
                expression = "1.0f / sqrtf(%s)" % value
            else:
                expression = "1.0f / (%s)" % value
            self.emit("%s.f[0] = %s;" % (self.xmm_ref(ops[0]), expression))
            return True
        return False

    def sse_rounding_and_mxcsr(self, mnemonic, ops):
        if mnemonic in ("roundss", "roundsd", "roundps", "roundpd"):
            destination, source, mode = ops
            if mode.imm & 4:
                function = "nearbyint"   # bit 2: round the way MXCSR says
            else:
                function = ROUNDING_FUNCTION[mode.imm & 3]
            if mnemonic == "roundss":
                self.emit("%s.f[0] = (float)%s(%s);"
                          % (self.xmm_ref(destination), function, self.float_source(source)))
            elif mnemonic == "roundsd":
                self.emit("%s.d[0] = %s(%s);" % (self.xmm_ref(destination), function, self.double_source(source)))
            elif mnemonic == "roundps":
                self.emit("{ XMM b = %s; for (int k = 0; k < 4; k++) b.f[k] = (float)%s(b.f[k]); %s = b; }"
                          % (self.vector_source(source), function, self.xmm_ref(destination)))
            else:
                self.emit("{ XMM b = %s; for (int k = 0; k < 2; k++) b.d[k] = %s(b.d[k]); %s = b; }"
                          % (self.vector_source(source), function, self.xmm_ref(destination)))
            return True
        if mnemonic in ("stmxcsr", "vstmxcsr"):
            self.emit(self.write(ops[0], "C.mxcsr", 4))
            return True
        if mnemonic in ("ldmxcsr", "vldmxcsr"):
            self.emit("C.mxcsr = %s;" % self.read(ops[0], 4))
            return True
        return False
