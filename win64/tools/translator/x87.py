"""x87 floating-point instructions (rare in x86-64 code: CRT math).

The register stack is kept as doubles in the CPU struct: ST(i) reads and writes stack slot i, FPUSH/FPOP move the
top (cpu.h). 80-bit memory operands go through rd80/wr80.
"""
import re

from capstone import x86 as X

from .registers import UNSIGNED, SIGNED, Unsupported

LOAD_FLOAT = {4: "rdf(%s)", 8: "rdd(%s)", 10: "rd80(%s)"}
STORE_FLOAT = {4: "wrf(%s, (float)ST(0));", 8: "wrd(%s, ST(0));", 10: "wr80(%s, ST(0));"}
ARITHMETIC = {"add": "a + b", "sub": "a - b", "subr": "b - a", "mul": "a * b", "div": "a / b", "divr": "b / a"}
ARITHMETIC_FORM = re.compile(r"f(i?)(add|subr|sub|mul|divr|div)(p?)$")
ON_TOP = {"fchs": "-ST(0)", "fabs": "fabs(ST(0))", "fsqrt": "sqrt(ST(0))", "fsin": "sin(ST(0))", "fcos": "cos(ST(0))",
          "frndint": "fpu_round(c, ST(0))"}
POP = " FPOP(c);"


class X87Ops:
    """x87 instructions for FuncGen."""

    def stack_register(self, op):
        """st(3) -> ST(3); capstone names the top "st(0)" or "st"."""
        return "ST(%d)" % int(self.reg_name(op.reg)[2:].strip("()") or 0)

    def x87(self, instruction, mnemonic, ops):
        if not mnemonic.startswith("f"):
            return False
        for family in (self.x87_loads_and_stores, self.x87_control, self.x87_arithmetic, self.x87_other):
            if family(mnemonic, ops):
                return True
        raise Unsupported(mnemonic)

    def x87_loads_and_stores(self, mnemonic, ops):
        if mnemonic in ("fld", "fild") and ops and ops[0].type == X.X86_OP_MEM:
            op = ops[0]
            if mnemonic == "fild":
                self.emit("FPUSH(c, (double)(%s)%s);" % (SIGNED[op.size], self.read(op)))
            else:
                self.emit("FPUSH(c, %s);" % LOAD_FLOAT[op.size] % self.address(op))
            return True
        if mnemonic == "fld" and ops:
            self.emit("{ double v = %s; FPUSH(c, v); }" % self.stack_register(ops[0]))
            return True
        if mnemonic in ("fst", "fstp") and ops:
            op = ops[0]
            pop = POP if mnemonic == "fstp" else ""
            if op.type == X.X86_OP_MEM:
                self.emit(STORE_FLOAT[op.size] % self.address(op) + pop)
            else:
                self.emit("%s = ST(0);%s" % (self.stack_register(op), pop))
            return True
        if mnemonic in ("fistp", "fist", "fisttp") and ops:
            op = ops[0]
            if mnemonic == "fisttp":
                value = "trunc(ST(0))"
            else:
                value = "fpu_round(c, ST(0))"   # rounded the way the control word says
            pop = "" if mnemonic == "fist" else POP
            self.emit(self.write(op, "(%s)(%s)%s" % (UNSIGNED[op.size], SIGNED[op.size], value)) + pop)
            return True
        if mnemonic == "fld1":
            self.emit("FPUSH(c, 1.0);")
            return True
        if mnemonic == "fldz":
            self.emit("FPUSH(c, 0.0);")
            return True
        return False

    def x87_control(self, mnemonic, ops):
        if mnemonic in ("fnstcw", "fstcw"):
            self.emit(self.write(ops[0], "C.fcw", 2))
            return True
        if mnemonic == "fldcw":
            self.emit("C.fcw = %s;" % self.read(ops[0], 2))
            return True
        if mnemonic in ("fnstsw", "fstsw"):
            self.emit(self.write(ops[0], "C.fsw", 2))
            return True
        if mnemonic in ("fnclex", "fninit"):
            return True
        return False

    def x87_arithmetic(self, mnemonic, ops):
        form = ARITHMETIC_FORM.match(mnemonic)
        if not form:
            return False
        integer_operand, operation, pop = form.groups()
        expression = ARITHMETIC[operation]
        if ops and ops[0].type == X.X86_OP_MEM:
            # ST(0) op memory
            op = ops[0]
            if integer_operand:
                operand = "(double)(%s)%s" % (SIGNED[op.size], self.read(op))
            elif op.size == 4:
                operand = "rdf(%s)" % self.address(op)
            else:
                operand = "rdd(%s)" % self.address(op)
            self.emit("{ double a = ST(0), b = %s; ST(0) = %s; }" % (operand, expression))
            return True
        if len(ops) == 2:
            destination = self.stack_register(ops[0])
            source = self.stack_register(ops[1])
            self.emit("{ double a = %s, b = %s; %s = %s;%s }"
                      % (destination, source, destination, expression, POP if pop else ""))
            return True
        if not ops and pop:
            # faddp with no operands: ST(1) op ST(0), then pop
            self.emit("{ double a = ST(1), b = ST(0); ST(1) = %s; FPOP(c); }" % expression)
            return True
        return False

    def x87_partial_remainder(self):
        """fprem: ST(0) = the remainder of ST(0) / ST(1), the quotient truncated (C's fmod). In doubles fmod is
        always complete, so C2 ("call again", which V8's Float64Mod loops on) is clear. C0, C3 and C1 are the
        quotient's low three bits, as the instruction leaves them."""
        self.emit("{ double a = ST(0), b = ST(1), r = fmod(a, b);"
                  " double q = fabs(trunc((a - r) / b));"
                  " uint32_t low = isfinite(q) ? (uint32_t)fmod(q, 8.0) : 0;"
                  " ST(0) = r;"
                  " C.fsw = (uint16_t)((C.fsw & ~0x4700) | (low & 4 ? 0x100 : 0) | (low & 1 ? 0x4000 : 0)"
                  " | (low & 2 ? 0x200 : 0)); }")

    def x87_other(self, mnemonic, ops):
        if mnemonic in ON_TOP:
            self.emit("ST(0) = %s;" % ON_TOP[mnemonic])
            return True
        if mnemonic == "fxch":
            other = self.stack_register(ops[0]) if ops else "ST(1)"
            self.emit("{ double t = ST(0); ST(0) = %s; %s = t; }" % (other, other))
            return True
        if mnemonic == "fprem":
            self.x87_partial_remainder()
            return True
        if mnemonic == "fpatan":
            self.emit("{ double v = atan2(ST(1), ST(0)); FPOP(c); ST(0) = v; }")
            return True
        if mnemonic in ("fucomip", "fcomip", "fucomi", "fcomi"):
            # compare into ZF/PF/CF like comisd: unordered sets all three
            other = self.stack_register(ops[1]) if len(ops) > 1 else "ST(1)"
            pop = POP if mnemonic.endswith("p") else ""
            self.emit("{ double a = ST(0), b = %s; if (a != a || b != b) { zf = cf = 1; pr = 0; }"
                      " else { zf = a == b; cf = a < b; pr = 1; } of = sf = 0;%s }" % (other, pop))
            return True
        if mnemonic == "fstp" and not ops:
            self.emit("FPOP(c);")
            return True
        return False
