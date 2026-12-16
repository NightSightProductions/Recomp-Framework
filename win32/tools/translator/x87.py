"""x87 floating point, in double precision.

The register stack is c->st with its top in c->top (cpu32.h): ST(i) is st(i), FPUSH and FPOP move the top. Compares
that 32-bit MSVC code reads through fnstsw ax / sahf / test ah set the condition bits of the status word (C.fsw);
fcomi and fucomi set the flags directly.
"""
import re

from capstone import x86 as X

from .registers import UNSIGNED, SIGNED, Unsupported

# memory operand size -> the C that loads it as a double, and that stores ST(0) in it
FLOAT_LOADS = {4: "(double)rdf(%s)", 8: "rdd(%s)", 10: "rd80(%s)"}
FLOAT_STORES = {4: "wrf(%s, (float)ST(0));", 8: "wrd(%s, ST(0));", 10: "wr80(%s, ST(0));"}
# C0 (0x100), C2 (0x400) and C3 (0x4000) of the status word after a compare of a with b
COMPARE_STATUS = ("C.fsw = (C.fsw & ~0x4500u)"
                  " | ((a != a || b != b) ? 0x4500u : a < b ? 0x0100u : a == b ? 0x4000u : 0);")
CONSTANTS = {"fld1": "1.0", "fldz": "0.0", "fldpi": "M_PI", "fldl2e": "M_LOG2E", "fldln2": "M_LN2",
             "fldlg2": "0.30102999566398119521", "fldl2t": "3.32192809488736234787"}
ARITHMETIC_FORM = re.compile(r"f(i?)(add|subr|sub|mul|divr|div)(p?)$")
ARITHMETIC = {"add": "a + b", "sub": "a - b", "subr": "b - a", "mul": "a * b", "div": "a / b", "divr": "b / a"}
UNARY = {"fchs": "-ST(0)", "fabs": "fabs(ST(0))", "fsqrt": "sqrt(ST(0))", "fsin": "sin(ST(0))", "fcos": "cos(ST(0))",
         "frndint": "fpu_round(c, ST(0))", "f2xm1": "exp2(ST(0)) - 1.0"}
FIXED = {
    "fnclex": "C.fsw &= 0x7F00u;", "fclex": "C.fsw &= 0x7F00u;",
    "fninit": "C.fcw = 0x37F; C.fsw = 0; c->top = 0;", "finit": "C.fcw = 0x37F; C.fsw = 0; c->top = 0;",
}
TRANSCENDENTAL = {
    "fpatan": "{ double v = atan2(ST(1), ST(0)); FPOP(c); ST(0) = v; }",
    "fptan": "ST(0) = tan(ST(0)); FPUSH(c, 1.0);",
    "fsincos": "{ double v = ST(0); ST(0) = sin(v); FPUSH(c, cos(v)); }",
    "fyl2x": "{ double v = ST(1) * log2(ST(0)); FPOP(c); ST(0) = v; }",
    "fyl2xp1": "{ double v = ST(1) * log2(ST(0) + 1.0); FPOP(c); ST(0) = v; }",
    "fscale": "ST(0) = ldexp(ST(0), (int)trunc(ST(1)));",
}
COMPARE_FORM = re.compile(r"f(i?)u?com(p{0,2})$")
FLAG_COMPARES = ("fucomip", "fcomip", "fucomi", "fcomi")
CONDITIONAL_MOVE_FORM = re.compile(r"fcmov(n?)(b|e|be|u)$")
CONDITIONAL_MOVE_CONDITION = {"b": "cf", "e": "zf", "be": "(cf||zf)", "u": "parity8(pr)"}
NO_EFFECT = ("ffree", "ffreep", "fnop", "fdisi8087_nop", "feni8087_nop", "fsetpm287_nop")


class X87Ops:
    """x87 instructions for FuncGen."""

    def st_ref(self, op):
        """An x87 register operand st(i): ST(i)."""
        return "ST(%d)" % int(self.reg_name(op.reg)[2:].strip("()") or 0)

    def float_memory(self, op):
        """A float, double or 80-bit memory operand, as a double."""
        template = FLOAT_LOADS[op.size]
        return template % self.address(op)

    def integer_memory(self, op):
        """An integer memory operand, as a double."""
        signed_type = SIGNED[op.size]
        return "(double)(%s)%s" % (signed_type, self.read(op))

    def x87(self, instruction, mnemonic, ops):
        if not mnemonic.startswith("f"):
            return False
        groups = (self.x87_loads_and_stores, self.x87_control, self.x87_arithmetic, self.x87_other,
                  self.x87_compares, self.x87_stack)
        for group in groups:
            handled, mnemonic = group(mnemonic, ops)
            if handled:
                return True
        raise Unsupported(mnemonic)

    # Each group returns (whether it handled the instruction, the mnemonic): x87_compares respells two mnemonics,
    # and the later groups see the new spelling.

    def x87_loads_and_stores(self, mnemonic, ops):
        if mnemonic in ("fld", "fild") and ops and ops[0].type == X.X86_OP_MEM:
            if mnemonic == "fild":
                self.emit("FPUSH(c, %s);" % self.integer_memory(ops[0]))
            else:
                self.emit("FPUSH(c, %s);" % self.float_memory(ops[0]))
            return True, mnemonic
        if mnemonic == "fld" and ops:
            self.emit("{ double v = %s; FPUSH(c, v); }" % self.st_ref(ops[0]))
            return True, mnemonic
        if mnemonic in ("fst", "fstp") and ops:
            pop = " FPOP(c);" if mnemonic == "fstp" else ""
            op = ops[0]
            if op.type == X.X86_OP_MEM:
                template = FLOAT_STORES[op.size]
                self.emit(template % self.address(op) + pop)
            else:
                self.emit("%s = ST(0);%s" % (self.st_ref(op), pop))
            return True, mnemonic
        if mnemonic in ("fistp", "fist", "fisttp") and ops:
            size = ops[0].size
            # fisttp truncates; fist/fistp round as the control word says
            value = "trunc(ST(0))" if mnemonic == "fisttp" else "fpu_round(c, ST(0))"
            if size == 8:
                converted = "cvt_i64(%s)" % value
            elif size == 4:
                converted = "cvt_i32(%s)" % value
            else:
                converted = "(int16_t)cvt_i32(%s)" % value
            converted = "(%s)%s" % (UNSIGNED[size], converted)
            pop = "" if mnemonic == "fist" else " FPOP(c);"
            self.emit(self.write(ops[0], converted) + pop)
            return True, mnemonic
        return False, mnemonic

    def x87_control(self, mnemonic, ops):
        if mnemonic in ("fnstcw", "fstcw"):
            self.emit(self.write(ops[0], "C.fcw", 2))
            return True, mnemonic
        if mnemonic == "fldcw":
            self.emit("C.fcw = %s;" % self.read(ops[0], 2))
            return True, mnemonic
        if mnemonic in ("fnstsw", "fstsw"):
            # the status word, with the stack top in bits 11-13
            status = "(uint16_t)((C.fsw & ~0x3800u) | ((c->top & 7) << 11))"
            if ops and ops[0].type == X.X86_OP_REG:   # fnstsw ax
                self.emit("C.eax = (C.eax & ~0xFFFFu) | %s;" % status)
            else:
                self.emit(self.write(ops[0], status, 2))
            return True, mnemonic
        if mnemonic in FIXED:
            self.emit(FIXED[mnemonic])
            return True, mnemonic
        if mnemonic in CONSTANTS:
            self.emit("FPUSH(c, %s);" % CONSTANTS[mnemonic])
            return True, mnemonic
        return False, mnemonic

    def x87_arithmetic(self, mnemonic, ops):
        form = ARITHMETIC_FORM.match(mnemonic)
        if form and self.x87_binary(form.group(1), ARITHMETIC[form.group(2)], form.group(3), ops):
            return True, mnemonic
        if mnemonic in UNARY:
            self.emit("ST(0) = %s;" % UNARY[mnemonic])
            return True, mnemonic
        return False, mnemonic

    def x87_binary(self, integer, expression, pop, ops):
        """fadd, fsub, fsubr, fmul, fdiv, fdivr and their fi.../...p forms. Returns False for a form it doesn't know
        (the later groups then see the instruction)."""
        if ops and ops[0].type == X.X86_OP_MEM:   # st(0) op memory
            if integer:
                value = self.integer_memory(ops[0])
            else:
                value = self.float_memory(ops[0])
            self.emit("{ double a = ST(0), b = %s; ST(0) = %s; }" % (value, expression))
            return True
        if len(ops) == 2:
            destination, source = self.st_ref(ops[0]), self.st_ref(ops[1])
            self.emit("{ double a = %s, b = %s; %s = %s;%s }"
                      % (destination, source, destination, expression, " FPOP(c);" if pop else ""))
            return True
        if len(ops) == 1:
            # capstone prints both register forms with one operand: the popping ones (DE: faddp st(i)) are
            # st(i) = st(i) op st(0), pop; the plain ones (D8: fadd st(i)) are st(0) = st(0) op st(i)
            register = self.st_ref(ops[0])
            if pop:
                self.emit("{ double a = %s, b = ST(0); %s = %s; FPOP(c); }" % (register, register, expression))
            else:
                self.emit("{ double a = ST(0), b = %s; ST(0) = %s; }" % (register, expression))
            return True
        if not ops and pop:
            self.emit("{ double a = ST(1), b = ST(0); ST(1) = %s; FPOP(c); }" % expression)
            return True
        return False

    def x87_other(self, mnemonic, ops):
        if mnemonic == "fxch":
            # capstone may list the implicit st(0) first: the register exchanged is the last operand
            other = self.st_ref(ops[-1]) if ops else "ST(1)"
            if other == "ST(0)" and len(ops) < 2:
                other = "ST(1)"
            self.emit("{ double t = ST(0); ST(0) = %s; %s = t; }" % (other, other))
            return True, mnemonic
        if mnemonic in TRANSCENDENTAL:
            self.emit(TRANSCENDENTAL[mnemonic])
            return True, mnemonic
        if mnemonic in ("fprem", "fprem1"):
            # C2 clear: the reduction is complete
            function = "fmod" if mnemonic == "fprem" else "remainder"
            self.emit("{ double r = %s(ST(0), ST(1)); ST(0) = r; C.fsw &= ~0x0400u; }" % function)
            return True, mnemonic
        if mnemonic == "fxtract":
            self.emit("{ int ex; double mnt = frexp(ST(0), &ex); ST(0) = (double)(ex - 1); FPUSH(c, mnt * 2.0); }")
            return True, mnemonic
        return False, mnemonic

    def x87_compares(self, mnemonic, ops):
        if mnemonic in ("fucompi", "fcompi"):
            mnemonic = mnemonic[:-2] + "ip"   # capstone's spelling of fcomip / fucomip
        if mnemonic in FLAG_COMPARES:
            # like comisd: unordered sets ZF, PF and CF
            # capstone always names the register: st(0) compares the top with itself (the test for a NaN)
            other = self.st_ref(ops[-1]) if ops else "ST(1)"
            self.emit("{ double a = ST(0), b = %s; if (a != a || b != b) { zf = cf = 1; pr = 0; } else { zf = a == b;"
                      " cf = a < b; pr = 1; } of = sf = 0;%s }"
                      % (other, " FPOP(c);" if mnemonic.endswith("p") else ""))
            return True, mnemonic
        form = COMPARE_FORM.match(mnemonic)
        if form:
            integer, pops = form.groups()
            if ops and ops[0].type == X.X86_OP_MEM:
                other = self.integer_memory(ops[0]) if integer else self.float_memory(ops[0])
            elif ops:
                other = self.st_ref(ops[-1])
            else:
                other = "ST(1)"
            self.emit("{ double a = ST(0), b = %s; %s%s }" % (other, COMPARE_STATUS, " FPOP(c);" * len(pops)))
            return True, mnemonic
        if mnemonic == "ftst":
            self.emit("{ double a = ST(0), b = 0.0; %s }" % COMPARE_STATUS)
            return True, mnemonic
        if mnemonic == "fxam":
            # C1: the sign; C3, C2, C0: NaN, infinity, zero or normal
            self.emit("{ double v = ST(0); uint32_t s_ = signbit(v) ? 0x200u : 0; C.fsw = (C.fsw & ~0x4700u) | s_ |"
                      " (v != v ? 0x100u : isinf(v) ? 0x500u : v == 0 ? 0x4000u : 0x400u); }")
            return True, mnemonic
        conditional_move = CONDITIONAL_MOVE_FORM.match(mnemonic)
        if conditional_move:
            negate, condition = conditional_move.groups()
            source = self.st_ref(ops[1]) if len(ops) > 1 else self.st_ref(ops[0])
            self.emit("if (%s(%s)) ST(0) = %s;"
                      % ("!" if negate else "", CONDITIONAL_MOVE_CONDITION[condition], source))
            return True, mnemonic
        return False, mnemonic

    def x87_stack(self, mnemonic, ops):
        if mnemonic == "fstp" and not ops:
            self.emit("FPOP(c);")
            return True, mnemonic
        if mnemonic == "fincstp":
            self.emit("c->top = (c->top + 1) & 7;")
            return True, mnemonic
        if mnemonic == "fdecstp":
            self.emit("c->top = (c->top - 1) & 7;")
            return True, mnemonic
        if mnemonic in NO_EFFECT:
            if mnemonic == "ffreep":
                self.emit("FPOP(c);")
            return True, mnemonic
        return False, mnemonic
