"""Scalar SSE: one float (ss) or double (sd) in the low lane of an xmm register (an XMM union in rt.h, with f[],
d[], u[], i[] and q[] views)."""
import re

from capstone import x86 as X

ARITHMETIC = {"add": "+", "sub": "-", "mul": "*", "div": "/"}
SCALAR_ARITHMETIC = re.compile(r"(add|sub|mul|div)(ss|sd)$")
SCALAR_COMPARE = re.compile(r"cmp(eq|lt|le|unord|neq|nlt|nle|ord)(ss|sd)$")
# the cmpXXss / cmpXXps predicates, as C of the operands a and b (unord: either is a NaN)
COMPARE_PREDICATES = {"eq": "a == b", "lt": "a < b", "le": "a <= b", "unord": "a != a || b != b",
                      "neq": "!(a == b)", "nlt": "!(a < b)", "nle": "!(a <= b)", "ord": "a == a && b == b"}
# roundss / roundsd immediate: bit 2 set = the current rounding mode (taken to be round-to-nearest)
ROUNDING_FUNCTIONS = {0: "rint", 1: "floor", 2: "ceil", 3: "trunc"}


class SseScalarOps:
    def float_source(self, op):
        if op.type == X.X86_OP_REG:
            return "%s.f[0]" % self.xmm(op)
        return "rdf(%s)" % self.address(op)

    def double_source(self, op):
        if op.type == X.X86_OP_REG:
            return "%s.d[0]" % self.xmm(op)
        return "rdd(%s)" % self.address(op)

    def scalar_source(self, op, is_double):
        if is_double:
            return self.double_source(op)
        return self.float_source(op)

    def sse_scalar(self, instruction):
        mnemonic = instruction.mnemonic
        ops = instruction.operands
        if mnemonic in ("movss", "movsd"):
            self.scalar_move(mnemonic == "movsd", ops)
        elif SCALAR_COMPARE.match(mnemonic):
            self.scalar_compare(SCALAR_COMPARE.match(mnemonic).groups(), ops)
        elif SCALAR_ARITHMETIC.match(mnemonic):
            operation, kind = SCALAR_ARITHMETIC.match(mnemonic).groups()
            self.scalar_arithmetic(ARITHMETIC[operation], kind == "sd", ops)
        elif mnemonic in ("minss", "maxss", "minsd", "maxsd"):
            self.scalar_min_max(mnemonic, ops)
        elif mnemonic in ("ucomiss", "comiss", "ucomisd", "comisd"):
            self.scalar_ordered_compare(mnemonic.endswith("sd"), ops)
        elif mnemonic in ("roundss", "roundsd"):
            self.scalar_round(mnemonic == "roundsd", ops)
        elif self.scalar_function(mnemonic, ops):
            pass
        elif self.scalar_conversion(mnemonic, ops):
            pass
        else:
            return False
        return True

    def scalar_move(self, is_double, ops):
        """movss / movsd: a load clears the other lanes, a register move keeps them."""
        destination, source = ops
        lane = "d" if is_double else "f"
        if destination.type == X.X86_OP_MEM:
            store = "wrd" if is_double else "wrf"
            self.emit("%s(%s, %s.%s[0]);" % (store, self.address(destination), self.xmm(source), lane))
        elif source.type == X.X86_OP_MEM:
            self.emit("{ XMM x = {0}; x.%s[0] = %s; %s = x; }"
                      % (lane, self.scalar_source(source, is_double), self.xmm(destination)))
        else:
            self.emit("%s.%s[0] = %s.%s[0];" % (self.xmm(destination), lane, self.xmm(source), lane))

    def scalar_compare(self, groups, ops):
        """cmpXXss / cmpXXsd: the low lane becomes all ones when the predicate holds, else zero."""
        predicate, kind = groups
        destination = ops[0]
        if kind == "ss":
            a, b = "%s.f[0]" % self.xmm(destination), self.float_source(ops[1])
        else:
            a, b = "%s.d[0]" % self.xmm(destination), self.double_source(ops[1])
        condition = COMPARE_PREDICATES[predicate]
        if kind == "ss":
            self.emit("{ float a = %s, b = %s; %s.u[0] = (%s) ? 0xFFFFFFFFu : 0; }"
                      % (a, b, self.xmm(destination), condition))
        else:
            self.emit("{ double a = %s, b = %s; %s.q[0] = (%s) ? ~0ull : 0; }"
                      % (a, b, self.xmm(destination), condition))

    def scalar_arithmetic(self, operator, is_double, ops):
        destination = self.xmm(ops[0])
        lane = "d" if is_double else "f"
        self.emit("%s.%s[0] = %s.%s[0] %s %s;"
                  % (destination, lane, destination, lane, operator, self.scalar_source(ops[1], is_double)))

    def scalar_min_max(self, mnemonic, ops):
        """minss / maxss / minsd / maxsd: like the CPU, the second operand when the compare fails (a NaN)."""
        is_double = mnemonic.endswith("sd")
        operator = "<" if mnemonic.startswith("min") else ">"
        destination = self.xmm(ops[0])
        if is_double:
            self.emit("{ double a = %s.d[0], b = %s; %s.d[0] = (a %s b) ? a : b; }"
                      % (destination, self.double_source(ops[1]), self.xmm(ops[0]), operator))
        else:
            self.emit("{ float a = %s.f[0], b = %s; %s.f[0] = (a %s b) ? a : b; }"
                      % (destination, self.float_source(ops[1]), self.xmm(ops[0]), operator))

    def scalar_ordered_compare(self, is_double, ops):
        """ucomiss / comiss / ucomisd / comisd: zf, pf and cf as the CPU sets them; all three for unordered."""
        lane = "d" if is_double else "f"
        a = "%s.%s[0]" % (self.xmm(ops[0]), lane)
        b = self.scalar_source(ops[1], is_double)
        self.emit("{ double a = %s, b = %s; if (a != a || b != b) { zf = pf = cf = 1; } else { zf = a == b; pf = 0;"
                  " cf = a < b; } of = sf = 0; }" % (a, b))

    def scalar_round(self, is_double, ops):
        immediate = ops[2].imm
        mode = 0 if immediate & 4 else immediate & 3
        function = ROUNDING_FUNCTIONS[mode] + ("" if is_double else "f")
        lane = "d" if is_double else "f"
        self.emit("%s.%s[0] = %s(%s);" % (self.xmm(ops[0]), lane, function, self.scalar_source(ops[1], is_double)))

    def scalar_function(self, mnemonic, ops):
        """sqrt and the reciprocal approximations (computed exactly)."""
        if mnemonic == "sqrtsd":
            self.emit("%s.d[0] = sqrt(%s);" % (self.xmm(ops[0]), self.double_source(ops[1])))
        elif mnemonic == "sqrtss":
            self.emit("%s.f[0] = sqrtf(%s);" % (self.xmm(ops[0]), self.float_source(ops[1])))
        elif mnemonic == "rsqrtss":
            self.emit("%s.f[0] = 1.0f / sqrtf(%s);" % (self.xmm(ops[0]), self.float_source(ops[1])))
        elif mnemonic == "rcpss":
            self.emit("%s.f[0] = 1.0f / %s;" % (self.xmm(ops[0]), self.float_source(ops[1])))
        else:
            return False
        return True

    def scalar_conversion(self, mnemonic, ops):
        destination = ops[0] if ops else None
        if mnemonic == "cvtss2sd":
            self.emit("%s.d[0] = (double)%s;" % (self.xmm(destination), self.float_source(ops[1])))
        elif mnemonic == "cvtsd2ss":
            self.emit("%s.f[0] = (float)%s;" % (self.xmm(destination), self.double_source(ops[1])))
        elif mnemonic in ("cvtsi2ss", "cvtsi2sd"):
            if mnemonic.endswith("ss"):
                lane, c_type = "f", "float"
            else:
                lane, c_type = "d", "double"
            self.emit("%s.%s[0] = (%s)(int32_t)%s;" % (self.xmm(destination), lane, c_type, self.read(ops[1], 4)))
        elif mnemonic == "cvtsd2si":
            # rounded in the current rounding mode (lrint)
            self.emit(self.write(destination, "(uint32_t)(int32_t)lrint(%s)" % self.double_source(ops[1])))
        elif mnemonic == "cvtss2si":
            self.emit(self.write(destination, "(uint32_t)(int32_t)lrintf(%s)" % self.float_source(ops[1])))
        elif mnemonic == "cvttss2si":
            self.emit(self.write(destination, "cvtt_i32((double)%s)" % self.float_source(ops[1])))
        elif mnemonic == "cvttsd2si":
            self.emit(self.write(destination, "cvtt_i32((double)%s)" % self.double_source(ops[1])))
        else:
            return False
        return True
