"""x87: the instructions gcc emits for float returns and conversions. The stack is C.st[] with C.top; ST(i), FPUSH and
FPOP are in rt.h. Values are kept as doubles."""
import re

from capstone import x86 as X

from .registers import SIGNED, Unsupported

ARITHMETIC = re.compile(r"f(add|sub|subr|mul|div|divr)(p?)$")
# of x = the destination and y = the source
EXPRESSIONS = {"add": "x + y", "sub": "x - y", "subr": "y - x", "mul": "x * y", "div": "x / y", "divr": "y / x"}
LOADS = {4: "rdf", 8: "rdd", 10: "rd80"}
STORES = {4: "wrf", 8: "wrd", 10: "wr80"}
ARITHMETIC_LOADS = {4: "rdf", 8: "rdd"}
CONSTANTS = {"fldz": "FPUSH(0.0);", "fld1": "FPUSH(1.0);"}
SIGN = {"fchs": "ST(0) = -ST(0);", "fabs": "ST(0) = fabs(ST(0));"}


class X87Ops:
    def stack_index(self, op):
        """i of an st(i) operand, or None for a name without one."""
        name = self.reg_name(op.reg) or ""
        if "(" not in name:
            return None
        return int(name[3:-1])

    def x87(self, instruction):
        mnemonic = instruction.mnemonic
        ops = instruction.operands
        arithmetic = ARITHMETIC.match(mnemonic)
        if mnemonic in CONSTANTS:
            self.emit(CONSTANTS[mnemonic])
        elif mnemonic in ("fld", "fstp", "fst"):
            self.load_store(mnemonic, ops[0])
        elif mnemonic == "fnstcw":
            self.emit("wr16(%s, C.fcw);" % self.address(ops[0]))
        elif mnemonic == "fldcw":
            self.emit("C.fcw = rd16(%s);" % self.address(ops[0]))
        elif mnemonic == "fxch":
            index = self.stack_index(ops[0]) if ops else None
            if index is None:
                index = 1
            self.emit("{ double t = ST(0); ST(0) = ST(%d); ST(%d) = t; }" % (index, index))
        elif mnemonic in SIGN:
            self.emit(SIGN[mnemonic])
        elif arithmetic:
            self.arithmetic(arithmetic.group(1), arithmetic.group(2), ops)
        elif mnemonic == "fild" and ops[0].type == X.X86_OP_MEM:
            self.emit("FPUSH((double)(%s)%s);" % (SIGNED[ops[0].size], self.read(ops[0])))
        elif mnemonic == "fisttp" and ops[0].type == X.X86_OP_MEM:
            # truncating
            self.emit("%s FPOP();" % self.write(ops[0], "(%s)ST(0)" % SIGNED[ops[0].size]))
        elif mnemonic == "fistp" and ops[0].type == X.X86_OP_MEM:
            # in the rounding mode of the control word
            self.emit("%s FPOP();" % self.write(ops[0], "(%s)fpu_round(c, ST(0))" % SIGNED[ops[0].size]))
        else:
            return False
        return True

    def load_store(self, mnemonic, op):
        pop = " FPOP();" if mnemonic == "fstp" else ""
        if op.type == X.X86_OP_MEM:
            address = self.address(op)
            load = LOADS.get(op.size)
            if not load:
                raise Unsupported("x87 m%d" % (8 * op.size))
            if mnemonic == "fld":
                self.emit("FPUSH(%s(%s));" % (load, address))
            else:
                c_type = "float" if op.size == 4 else "double"
                self.emit("%s(%s, (%s)ST(0));%s" % (STORES[op.size], address, c_type, pop))
            return
        index = self.stack_index(op) or 0
        if mnemonic == "fld":
            self.emit("FPUSH(ST(%d));" % index)
        else:
            self.emit("ST(%d) = ST(0);%s" % (index, pop))

    def arithmetic(self, operation, pop, ops):
        """fadd / fsub / fsubr / fmul / fdiv / fdivr and their popping forms: with a memory operand on st(0),
        else st(dst) = st(dst) op st(src) (no operands: st(1), st(0))."""
        expression = EXPRESSIONS[operation]
        if len(ops) == 1 and ops[0].type == X.X86_OP_MEM:
            load = ARITHMETIC_LOADS[ops[0].size]
            self.emit("{ double x = ST(0), y = %s(%s); ST(0) = %s; }" % (load, self.address(ops[0]), expression))
            return
        registers = [self.stack_index(op) or 0 for op in ops] or [1, 0]
        if len(registers) == 1:
            registers = [0, registers[0]]
        destination, source = registers
        self.emit("{ double x = ST(%d), y = ST(%d); ST(%d) = %s;%s }"
                  % (destination, source, destination, expression, " FPOP();" if pop else ""))
