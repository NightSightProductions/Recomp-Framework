"""Reading and writing instruction operands in the generated C.

Every method returns C text. Registers are fields of the CPU struct (C.rax, C.xmm[3]); the register-caching pass
(postpasses.py) later turns them into locals. Guest memory is identity-mapped: an operand's address is a plain
uint64_t, read and written through the accessors in cpu.h (rd32, wr64...).
"""
from capstone import x86 as X

from .registers import REG, UNSIGNED, SIZE_MASK, SIZE_BITS, LOAD, STORE, Unsupported

ADDRESS_MASK = 0xFFFFFFFFFFFFFFFF


class VirtualXmm:
    """An XMM value of the generated C (a local, or the upper half of a ymm register: C.ymmh[n]) used in place of an
    xmm register operand, so that the SSE translators can be reused for the VEX forms (avx.py)."""
    type = X.X86_OP_REG
    size = 16

    def __init__(self, ref):
        self.ref = ref
        # compared with another operand's reg (the xor zeroing idiom): equal only for the same C value
        self.reg = ref


class HalfMemory:
    """The 16 bytes at `offset` in a 32-byte memory operand: one 128-bit half of a 256-bit access (avx.py)."""
    type = X.X86_OP_MEM

    def __init__(self, op, offset, size=16):
        self.op = op
        self.offset = offset
        self.size = size
        self.mem = op.mem


class Operands:
    """Operand access for FuncGen. Uses self.tr (the Translator), self.current (the instruction being translated)
    and self.lines (the function's C so far)."""

    def reg_name(self, reg):
        """Capstone's name of a register ("eax", "xmm3", "mm1")."""
        return self.tr.md.reg_name(reg)

    def register_term(self, reg):
        """A base or index register in an address: 64-bit as it is, 32-bit zero-extended."""
        full, size, high_byte = REG[self.reg_name(reg)]
        if size == 8:
            return "C.%s" % full
        return "(uint32_t)C.%s" % full

    def address(self, op):
        """The address of a memory operand, as a uint64_t expression."""
        if isinstance(op, HalfMemory):
            if not op.offset:
                return self.address(op.op)
            return "(uint64_t)(%s + %d)" % (self.address(op.op), op.offset)
        mem = op.mem
        if mem.base == X.X86_REG_RIP:
            # rip-relative: a fixed address, from the end of this instruction
            return "0x%xull" % ((self.current.address + self.current.size + mem.disp) & ADDRESS_MASK)
        terms = []
        if mem.base:
            if self.reg_name(mem.base) not in REG:
                raise Unsupported("base " + self.reg_name(mem.base))
            terms.append(self.register_term(mem.base))
        if mem.index:
            if self.reg_name(mem.index) not in REG:
                raise Unsupported("index " + self.reg_name(mem.index))
            index = self.register_term(mem.index)
            if mem.scale != 1:
                index = "%s*%du" % (index, mem.scale)
            terms.append(index)
        if mem.disp or not terms:
            terms.append("0x%xull" % (mem.disp & ADDRESS_MASK))
        expression = " + ".join(terms)
        if mem.segment == X.X86_REG_GS:
            # gs: the thread's TEB (teb.c)
            expression = "C.gsbase + " + expression
        elif mem.segment == X.X86_REG_FS:
            raise Unsupported("fs")
        return "(uint64_t)(%s)" % expression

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
            if reg_size == 8:
                return "C.%s" % full
            return "(%s)C.%s" % (UNSIGNED[reg_size], full)
        if op.type == X.X86_OP_IMM:
            return "(%s)0x%xull" % (UNSIGNED[size], op.imm & ((1 << (8 * size)) - 1))
        return "%s(%s)" % (LOAD[size], self.address(op))

    def write(self, op, value, size=None):
        """A C statement storing `value` in a register or memory operand. Like x86, a 32-bit register write clears
        the upper half; 8- and 16-bit writes keep the rest of the register."""
        size = size or op.size
        if op.type == X.X86_OP_REG:
            name = self.reg_name(op.reg)
            if name not in REG:
                raise Unsupported("wreg " + name)
            full, reg_size, high_byte = REG[name]
            if high_byte:
                return "C.%s = (C.%s & ~0xFF00ull) | ((uint64_t)(uint8_t)(%s) << 8);" % (full, full, value)
            if reg_size == 8:
                return "C.%s = (uint64_t)(%s);" % (full, value)
            return self.write_part(full, reg_size, value)
        return "%s(%s, (%s)(%s));" % (STORE[size], self.address(op), UNSIGNED[size], value)

    def write_named(self, name, value):
        """Like write, for a register given by name ("eax") instead of an operand."""
        full, size, high_byte = REG[name]
        if size == 8:
            return "C.%s = %s;" % (full, value)
        return self.write_part(full, size, value)

    def write_part(self, full, size, value):
        """A write to the low 4, 2 or 1 bytes of a 64-bit register."""
        if size == 4:
            return "C.%s = (uint32_t)(%s);" % (full, value)
        mask = SIZE_MASK[size].rstrip("u")
        return "C.%s = (C.%s & ~%sull) | (%s)(%s);" % (full, full, mask, UNSIGNED[size], value)

    def xmm_ref(self, op):
        """An xmm register operand: C.xmm[n]."""
        if isinstance(op, VirtualXmm):
            return op.ref
        name = self.reg_name(op.reg)
        if not name.startswith("xmm"):
            raise Unsupported("not xmm " + name)
        return "C.xmm[%d]" % int(name[3:])

    def is_xmm(self, op):
        if isinstance(op, VirtualXmm):
            return True
        return op.type == X.X86_OP_REG and (self.reg_name(op.reg) or "").startswith("xmm")

    def emit(self, statement):
        """Add a statement to the function's C."""
        self.lines.append("    " + statement)

    def result_flags(self, result, size):
        """ZF, SF and the parity byte of an integer result (most arithmetic and logic instructions)."""
        return ("zf = ((%s) & %s) == 0; sf = ((%s) >> %d) & 1; pr = (uint8_t)(%s);"
                % (result, SIZE_MASK[size], result, SIZE_BITS[size] - 1, result))
