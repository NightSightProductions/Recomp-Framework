"""Reading and writing instruction operands in the generated C.

Every method returns C text. Registers are fields of the CPU struct (C.eax, C.xmm[3]); the register-caching pass
(postpasses.py) later turns them into locals. Guest memory is a 4 GiB window (cpu32.h): an operand's address is a
uint32_t, read and written through the accessors there (rd32, wr64...), which add GUEST_BASE.
"""
from capstone import x86 as X

from .registers import REG, UNSIGNED, SIZE_MASK, SIZE_BITS, LOAD, STORE, ADDRESS_MASK, Unsupported


class Operands:
    """Operand access for FuncGen. Uses self.tr (the Translator) and self.lines (the function's C so far)."""

    def reg_name(self, reg):
        """Capstone's name of a register ("eax", "xmm3", "mm1")."""
        return self.tr.md.reg_name(reg)

    def address_register(self, reg, role):
        """A base or index register of an address: it must be a 32-bit general register."""
        register = REG.get(self.reg_name(reg))
        if not register or register[1] != 4:
            raise Unsupported(role + " " + self.reg_name(reg))
        return "C.%s" % register[0]

    def address(self, op):
        """The guest address of a memory operand, as a uint32_t expression (a plain constant when it is one)."""
        mem = op.mem
        terms = []
        if mem.base:
            terms.append(self.address_register(mem.base, "base"))
        if mem.index:
            index = self.address_register(mem.index, "index")
            if mem.scale != 1:
                index = "%s*%du" % (index, mem.scale)
            terms.append(index)
        if mem.disp or not terms:
            terms.append("0x%xu" % (mem.disp & ADDRESS_MASK))
        if mem.segment == X.X86_REG_FS:
            # fs: the thread's TEB
            terms.insert(0, "C.fsbase")
        elif mem.segment == X.X86_REG_GS:
            raise Unsupported("gs")
        if len(terms) == 1 and terms[0].startswith("0x"):
            return terms[0]
        return "(uint32_t)(%s)" % " + ".join(terms)

    def read(self, op, size=None):
        """The value of a register, immediate or memory operand, as an unsigned integer of `size` bytes (default:
        the operand's own size)."""
        size = size or op.size
        if op.type == X.X86_OP_REG:
            name = self.reg_name(op.reg)
            if name not in REG:
                raise Unsupported("reg " + name)
            full, reg_size, high_byte = REG[name]
            if high_byte:
                return "(uint8_t)(C.%s >> 8)" % full
            if reg_size == 4:
                return "C.%s" % full
            return "(%s)C.%s" % (UNSIGNED[reg_size], full)
        if op.type == X.X86_OP_IMM:
            if size >= 8:
                return "0x%xull" % (op.imm & 0xFFFFFFFFFFFFFFFF)
            return "(%s)0x%xu" % (UNSIGNED[size], op.imm & ((1 << (8 * size)) - 1))
        return "%s(%s)" % (LOAD[size], self.address(op))

    def write(self, op, value, size=None):
        """A C statement storing `value` in a register or memory operand. 8- and 16-bit register writes keep the
        rest of the register."""
        size = size or op.size
        if op.type == X.X86_OP_REG:
            name = self.reg_name(op.reg)
            if name not in REG:
                raise Unsupported("wreg " + name)
            return self.write_named(name, value)
        return "%s(%s, (%s)(%s));" % (STORE[size], self.address(op), UNSIGNED[size], value)

    def write_named(self, name, value):
        """Like write, for a register given by name ("eax", "ah") instead of an operand."""
        full, size, high_byte = REG[name]
        if high_byte:
            return "C.%s = (C.%s & ~0xFF00u) | ((uint32_t)(uint8_t)(%s) << 8);" % (full, full, value)
        if size == 4:
            return "C.%s = (uint32_t)(%s);" % (full, value)
        return "C.%s = (C.%s & ~%s) | (%s)(%s);" % (full, full, SIZE_MASK[size], UNSIGNED[size], value)

    def xmm_ref(self, op):
        """An xmm register operand: C.xmm[n]."""
        name = self.reg_name(op.reg)
        if not name.startswith("xmm"):
            raise Unsupported("not xmm " + name)
        return "C.xmm[%d]" % int(name[3:])

    def is_xmm(self, op):
        return op.type == X.X86_OP_REG and (self.reg_name(op.reg) or "").startswith("xmm")

    def emit(self, statement):
        """Add a statement to the function's C."""
        self.lines.append("    " + statement)

    def result_flags(self, result, size):
        """ZF, SF and the parity byte of an integer result (most arithmetic and logic instructions)."""
        return ("zf = ((%s) & %s) == 0; sf = ((%s) >> %d) & 1; pr = (uint8_t)(%s);"
                % (result, SIZE_MASK[size], result, SIZE_BITS[size] - 1, result))
