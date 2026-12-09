"""Operands as C expressions: the guest registers are fields of the CPU state C, memory is read and written through
rd*/wr* (mac32/runtime/rt.h), and the flags are the local variables cf, zf, sf, of and pf of each function."""
from capstone import x86 as X

from .registers import GPRS, WORD_REGISTERS, LOW_BYTE_REGISTERS, HIGH_BYTE_REGISTERS, UNSIGNED, SIZE_MASK
from .registers import Unsupported

# segments that address flat memory; fs: and gs: are not supported
FLAT_SEGMENTS = (0, X.X86_REG_ES, X.X86_REG_DS)


class Operands:
    def reg_name(self, reg):
        return self.tr.md.reg_name(reg)

    def emit(self, statement):
        self.out.append("    " + statement)

    def address(self, op):
        """The guest address of a memory operand."""
        mem = op.mem
        if mem.segment not in FLAT_SEGMENTS:
            raise Unsupported("segment " + self.reg_name(mem.segment))
        parts = []
        if mem.base:
            parts.append("C." + self.reg_name(mem.base))
        if mem.index:
            parts.append("C.%s*%du" % (self.reg_name(mem.index), mem.scale))
        if mem.disp or not parts:
            parts.append("0x%Xu" % (mem.disp & 0xFFFFFFFF))
        return "(uint32_t)(%s)" % " + ".join(parts)

    def read(self, op, size=None):
        """The value of an operand; an immediate or memory operand is read as `size` bytes (default: its own)."""
        size = size or op.size
        if op.type == X.X86_OP_REG:
            return self.read_register(self.reg_name(op.reg))
        if op.type == X.X86_OP_IMM:
            return "(%s)0x%Xu" % (UNSIGNED[size], op.imm & ((1 << (8 * size)) - 1))
        if op.type == X.X86_OP_MEM:
            return "rd%d(%s)" % (8 * size, self.address(op))
        raise Unsupported("op")

    @staticmethod
    def read_register(name):
        if name in GPRS:
            return "C." + name
        if name in WORD_REGISTERS:
            return "(uint16_t)C." + WORD_REGISTERS[name]
        if name in LOW_BYTE_REGISTERS:
            return "(uint8_t)C." + LOW_BYTE_REGISTERS[name]
        if name in HIGH_BYTE_REGISTERS:
            return "(uint8_t)(C.%s>>8)" % HIGH_BYTE_REGISTERS[name]
        raise Unsupported("reg " + name)

    def write(self, op, value):
        """The statement that stores value in an operand. A 16-bit or 8-bit register keeps the other bits of its
        32-bit register."""
        if op.type == X.X86_OP_REG:
            return self.write_register(self.reg_name(op.reg), value)
        if op.type == X.X86_OP_MEM:
            return "wr%d(%s, (%s)(%s));" % (8 * op.size, self.address(op), UNSIGNED[op.size], value)
        raise Unsupported("wop")

    @staticmethod
    def write_register(name, value):
        if name in GPRS:
            return "C.%s = (uint32_t)(%s);" % (name, value)
        if name in WORD_REGISTERS:
            return "C.{0} = (C.{0} & 0xFFFF0000u) | (uint16_t)({1});".format(WORD_REGISTERS[name], value)
        if name in LOW_BYTE_REGISTERS:
            return "C.{0} = (C.{0} & 0xFFFFFF00u) | (uint8_t)({1});".format(LOW_BYTE_REGISTERS[name], value)
        if name in HIGH_BYTE_REGISTERS:
            return "C.{0} = (C.{0} & 0xFFFF00FFu) | ((uint32_t)(uint8_t)({1}) << 8);".format(
                HIGH_BYTE_REGISTERS[name], value)
        raise Unsupported("wreg " + name)

    def xmm(self, op):
        """An xmm register operand, C.xmm[n]."""
        name = self.reg_name(op.reg)
        if not name.startswith("xmm"):
            raise Unsupported(name)
        return "C.xmm[%s]" % name[3:]

    def is_xmm(self, op):
        return op.type == X.X86_OP_REG and (self.reg_name(op.reg) or "").startswith("xmm")

    def is_mm(self, op):
        return op.type == X.X86_OP_REG and (self.reg_name(op.reg) or "").startswith("mm")

    def mm_register(self, op):
        """An mm register operand, C.mm[n] (a uint64_t)."""
        return "C.mm[%s]" % self.reg_name(op.reg)[2:]

    @staticmethod
    def result_flags(result, size):
        """zf and sf from a result of `size` bytes."""
        return "zf = ((%s) & %s) == 0; sf = ((%s) >> %d) & 1;" % (result, SIZE_MASK[size], result, 8 * size - 1)
