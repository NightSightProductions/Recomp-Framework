"""SSE moves and scalar instructions on xmm registers: moves of all widths, scalar float/double arithmetic, the packed
four-operation arithmetic and bitwise logic, compares, conversions, rounding and MXCSR.

The order in which each method reads its operands is the original translator's: an operand the translator can't
handle raises Unsupported, and the first one raised names the reason in the generated C.
"""
import re

FULL_MOVES = ("movaps", "movups", "movdqa", "movdqu", "movapd", "movupd", "movntps", "movntdq", "movntpd", "lddqu",
              "movntdqa")
HALF_MOVES = ("movlps", "movlpd", "movhps", "movhpd")
ARITHMETIC = {"add": "+", "sub": "-", "mul": "*", "div": "/"}
SCALAR_OPERATION = re.compile(r"(add|sub|mul|div|min|max|sqrt)(ss|sd)$")
PACKED_ARITHMETIC = re.compile(r"(add|sub|mul|div)(ps|pd)$")
BITWISE = ("andps", "andpd", "pand", "orps", "orpd", "por", "xorps", "xorpd", "pxor", "andnps", "andnpd", "pandn")
COMPARES = ("comiss", "ucomiss", "comisd", "ucomisd")
TO_INTEGER = re.compile(r"cvt(t?)(ss|sd)2si$")
SCALAR_COMPARE = re.compile(r"cmp(eq|lt|le|unord|neq|nlt|nle|ord)(ss|sd)$")
# cmpss/cmpsd/cmpps/cmppd imm8 -> the predicate of the named forms (cmpltss...)
PREDICATES = ["eq", "lt", "le", "unord", "neq", "nlt", "nle", "ord"]
SCALAR_CONDITION = {"eq": "a == b", "lt": "a < b", "le": "a <= b", "unord": "a != a || b != b", "neq": "!(a == b)",
                    "nlt": "!(a < b)", "nle": "!(a <= b)", "ord": "a == a && b == b"}
# roundss/sd/ps/pd imm8 bits 0-1 (bit 2 set: the MXCSR mode, taken as nearest)
ROUNDING = {0: "nearbyint", 1: "floor", 2: "ceil", 3: "trunc"}


class SseScalarOps:
    """SSE moves and scalar instructions for FuncGen."""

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
        """float_source for ss forms, double_source for sd ones."""
        if kind == "ss":
            return self.float_source(op)
        return self.double_source(op)

    def sse(self, instruction, mnemonic, ops):
        for family in (self.sse_moves, self.sse_arithmetic, self.sse_compare_and_convert, self.sse_rounding_and_mxcsr):
            if family(instruction, mnemonic, ops):
                return True
        return False

    # ---------------- moves ----------------

    def sse_moves(self, instruction, mnemonic, ops):
        if mnemonic in FULL_MOVES:
            destination, source = ops
            if self.is_xmm(destination):
                self.emit("%s = %s;" % (self.xmm_ref(destination), self.vector_source(source)))
            else:
                self.emit("wrx(%s, %s);" % (self.address(destination), self.xmm_ref(source)))
            return True
        if mnemonic in ("movss", "movsd") and len(ops) == 2 and (self.is_xmm(ops[0]) or self.is_xmm(ops[1])):
            self.scalar_move(mnemonic, ops[0], ops[1])
            return True
        if mnemonic in ("movd", "movq") and (self.is_xmm(ops[0]) or self.is_xmm(ops[1])):
            self.integer_move(ops[0], ops[1])
            return True
        if mnemonic in HALF_MOVES:
            # the low (movl*) or high (movh*) quadword, to or from memory
            destination, source = ops
            half = 0 if mnemonic.startswith("movl") else 1
            if self.is_xmm(destination):
                self.emit("%s.q[%d] = rd64(%s);" % (self.xmm_ref(destination), half, self.address(source)))
            else:
                self.emit("wr64(%s, %s.q[%d]);" % (self.address(destination), self.xmm_ref(source), half))
            return True
        if mnemonic in ("movmskps", "movmskpd"):
            # the lanes' sign bits, as an integer
            destination, source = ops
            vector = self.xmm_ref(source)
            if mnemonic == "movmskps":
                mask = ("(%s.u[0] >> 31) | ((%s.u[1] >> 31) << 1) | ((%s.u[2] >> 31) << 2) | ((%s.u[3] >> 31) << 3)"
                        % (vector, vector, vector, vector))
            else:
                mask = "(uint32_t)((%s.q[0] >> 63) | ((%s.q[1] >> 63) << 1))" % (vector, vector)
            self.emit(self.write(destination, mask, 4))
            return True
        if mnemonic == "pmovmskb" and self.is_xmm(ops[1]):
            destination, source = ops
            vector = self.xmm_ref(source)
            self.emit("{ uint32_t r = 0; for (int k = 0; k < 16; k++) r |= (uint32_t)(%s.b[k] >> 7) << k; %s }"
                      % (vector, self.write(destination, "r", 4)))
            return True
        return False

    def scalar_move(self, mnemonic, destination, source):
        """movss/movsd: register to register keeps the destination's upper lanes; a load clears them."""
        field = "f" if mnemonic == "movss" else "d"
        if self.is_xmm(destination) and self.is_xmm(source):
            self.emit("%s.%s[0] = %s.%s[0];" % (self.xmm_ref(destination), field, self.xmm_ref(source), field))
        elif self.is_xmm(destination):
            loader = "rdf" if mnemonic == "movss" else "rdd"
            self.emit("{ XMM x = {0}; x.%s[0] = %s(%s); %s = x; }"
                      % (field, loader, self.address(source), self.xmm_ref(destination)))
        else:
            storer = "wrf" if mnemonic == "movss" else "wrd"
            self.emit("%s(%s, %s.%s[0]);" % (storer, self.address(destination), self.xmm_ref(source), field))

    def integer_move(self, destination, source):
        """movd/movq between an xmm register and a general register or memory: a load clears the upper lanes."""
        if self.is_xmm(destination) and self.is_xmm(source):
            self.emit("{ XMM x = {0}; x.q[0] = %s.q[0]; %s = x; }" % (self.xmm_ref(source), self.xmm_ref(destination)))
        elif self.is_xmm(destination):
            self.emit("{ XMM x = {0}; x.q[0] = (uint64_t)%s; %s = x; }"
                      % (self.read(source), self.xmm_ref(destination)))
        else:
            field = "q" if destination.size == 8 else "u"
            self.emit(self.write(destination, "%s.%s[0]" % (self.xmm_ref(source), field)))

    # ---------------- arithmetic and logic ----------------

    def sse_arithmetic(self, instruction, mnemonic, ops):
        scalar = SCALAR_OPERATION.match(mnemonic)
        if scalar:
            self.scalar_arithmetic(scalar.group(1), scalar.group(2), ops[0], ops[1])
            return True
        packed = PACKED_ARITHMETIC.match(mnemonic)
        if packed:
            operation, kind = packed.groups()
            destination, source = ops
            field = "vf" if kind == "ps" else "vd"
            self.emit("{ XMM b = %s, a = %s; a.%s = a.%s %s b.%s; %s = a; }"
                      % (self.vector_source(source), self.xmm_ref(destination), field, field, ARITHMETIC[operation],
                         field, self.xmm_ref(destination)))
            return True
        if mnemonic in BITWISE:
            return self.bitwise(mnemonic, ops)
        return False

    def scalar_arithmetic(self, operation, kind, destination, source):
        """The low lane only (the rest of the destination is kept)."""
        value = self.scalar_source(source, kind)
        field = "f" if kind == "ss" else "d"
        lane = "%s.%s[0]" % (self.xmm_ref(destination), field)
        if operation in ARITHMETIC:
            self.emit("%s = %s %s %s;" % (lane, lane, ARITHMETIC[operation], value))
        elif operation == "min":
            # NaN or equal: the source, like SSE
            self.emit("{ __typeof__(%s) b = %s; %s = %s < b ? %s : b; }" % (lane, value, lane, lane, lane))
        elif operation == "max":
            self.emit("{ __typeof__(%s) b = %s; %s = %s > b ? %s : b; }" % (lane, value, lane, lane, lane))
        else:
            self.emit("%s = %s(%s);" % (lane, "sqrtf" if kind == "ss" else "sqrt", value))

    def bitwise(self, mnemonic, ops):
        destination, source = ops
        if not self.is_xmm(destination):
            return False   # the MMX form: mmx()
        if mnemonic in ("xorps", "xorpd", "pxor") and self.is_xmm(source) and source.reg == destination.reg:
            # the zeroing idiom
            self.emit("%s = (XMM){0};" % self.xmm_ref(destination))
            return True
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
        return True

    # ---------------- compares and conversions ----------------

    def sse_compare_and_convert(self, instruction, mnemonic, ops):
        if mnemonic in COMPARES:
            # flags like an unsigned compare; unordered (NaN): ZF, PF and CF set
            kind = "ss" if mnemonic.endswith("ss") else "sd"
            left = "%s.%s[0]" % (self.xmm_ref(ops[0]), "f" if kind == "ss" else "d")
            right = self.scalar_source(ops[1], kind)
            self.emit("{ double a = %s, b = %s; if (a != a || b != b) { zf = cf = 1; pr = 0; } else { zf = a == b;"
                      " cf = a < b; pr = 1; } of = 0; sf = 0; }" % (left, right))
            return True
        if mnemonic == "cvtss2sd":
            self.emit("%s.d[0] = (double)%s;" % (self.xmm_ref(ops[0]), self.float_source(ops[1])))
            return True
        if mnemonic == "cvtsd2ss":
            self.emit("%s.f[0] = (float)%s;" % (self.xmm_ref(ops[0]), self.double_source(ops[1])))
            return True
        if mnemonic in ("cvtsi2ss", "cvtsi2sd"):
            destination, source = ops
            field, c_type = ("f", "float") if mnemonic == "cvtsi2ss" else ("d", "double")
            self.emit("%s.%s[0] = (%s)(int32_t)%s;" % (self.xmm_ref(destination), field, c_type, self.read(source, 4)))
            return True
        to_integer = TO_INTEGER.match(mnemonic)
        if to_integer:
            # cvtt*: truncate; cvt*: round as MXCSR says
            truncate, kind = to_integer.groups()
            destination, source = ops
            value = self.scalar_source(source, kind)
            if truncate:
                value = "(double)(%s)" % value
            else:
                value = "sse_round(c, %s)" % value
            self.emit(self.write(destination, "(uint32_t)cvt_i32(%s)" % value))
            return True
        compare = SCALAR_COMPARE.match(mnemonic)
        if compare:
            # the low lane becomes all ones where the condition holds, else zero
            condition, kind = compare.groups()
            destination, source = ops
            names = dict(condition=SCALAR_CONDITION[condition])
            if kind == "ss":
                names["a"] = self.xmm_ref(destination)
                names["b"] = self.float_source(source)
                self.emit("{ float a = %(a)s.f[0], b = %(b)s; %(a)s.u[0] = (%(condition)s) ? 0xFFFFFFFFu : 0; }"
                          % names)
            else:
                names["a"] = self.xmm_ref(destination)
                names["b"] = self.double_source(source)
                self.emit("{ double a = %(a)s.d[0], b = %(b)s; %(a)s.q[0] = (%(condition)s) ? ~0ull : 0; }" % names)
            return True
        if mnemonic in ("cmpss", "cmpsd", "cmpps", "cmppd") and len(ops) == 3 and self.is_xmm(ops[0]):
            # the immediate form: translated as the named predicate (cmpltss...)
            named = "cmp" + PREDICATES[ops[2].imm & 7] + mnemonic[3:]
            return self.sse(instruction, named, ops[:2]) or self.vec(instruction, named, ops[:2])
        if mnemonic in ("rsqrtss", "rcpss"):
            value = self.float_source(ops[1])
            if mnemonic == "rsqrtss":
                result = "1.0f / sqrtf(%s)" % value
            else:
                result = "1.0f / (%s)" % value
            self.emit("%s.f[0] = %s;" % (self.xmm_ref(ops[0]), result))
            return True
        return False

    # ---------------- rounding and MXCSR ----------------

    def sse_rounding_and_mxcsr(self, instruction, mnemonic, ops):
        if mnemonic in ("roundss", "roundsd", "roundps", "roundpd"):
            destination, source, immediate = ops
            if immediate.imm & 4:
                function = "nearbyint"
            else:
                function = ROUNDING[immediate.imm & 3]
            if mnemonic == "roundss":
                self.emit("%s.f[0] = (float)%s(%s);" % (self.xmm_ref(destination), function, self.float_source(source)))
            elif mnemonic == "roundsd":
                self.emit("%s.d[0] = %s(%s);" % (self.xmm_ref(destination), function, self.double_source(source)))
            elif mnemonic == "roundps":
                self.emit("{ XMM b = %s; for (int k = 0; k < 4; k++) b.f[k] = (float)%s(b.f[k]); %s = b; }"
                          % (self.vector_source(source), function, self.xmm_ref(destination)))
            else:
                self.emit("{ XMM b = %s; for (int k = 0; k < 2; k++) b.d[k] = %s(b.d[k]); %s = b; }"
                          % (self.vector_source(source), function, self.xmm_ref(destination)))
            return True
        if mnemonic == "stmxcsr":
            self.emit(self.write(ops[0], "C.mxcsr", 4))
            return True
        if mnemonic == "ldmxcsr":
            self.emit("C.mxcsr = %s;" % self.read(ops[0], 4))
            return True
        return False
