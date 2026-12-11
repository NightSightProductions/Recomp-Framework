"""The shared IR (tools/ir) on the win64 target, used with --ir.

Win64Target spells the guest state as operands.py does (C.rax, rd64((uint64_t)(C.rsp + 0x8ull)), the pr parity
byte), so the postpasses (plain stack accesses, constant loads, register caching) treat the IR's C like the rest.
cpu.h keeps no fs:, no x87 status word and no direction flag (it is always clear); the IR leaves what uses them to
the translator.
"""
from ir.c_target import CTarget, NoDirectionFlag, ParityByte, translate, translate_condition
from ir.emit_c import CEmitter
from ir.errors import NotLifted
from ir.lift_common import MACHINE_64

UNSIGNED = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t", 8: "uint64_t"}
# the bits of the 64-bit register an 8 or 16-bit part leaves alone
KEPT_BITS = {1: "~0xFFull", 2: "~0xFFFFull"}
# the parts of the x87 state cpu.h's CPU keeps
X87_STATE = {"control": "C.fcw", "top": "c->top"}


class Win64Target(ParityByte, NoDirectionFlag, CTarget):
    """cpu.h: 64-bit registers and addresses; gs: is the thread's TEB."""

    ADDRESS_TYPE = "uint64_t"
    DISPLACEMENT = "0x%xull"
    HOST_POINTER = "P8(%s)"   # guest memory is identity-mapped

    @staticmethod
    def register_value(register):
        if register.high_byte:
            return "(uint8_t)(C.%s >> 8)" % register.full
        if register.size == 8:
            return "C.%s" % register.full
        return "(%s)C.%s" % (UNSIGNED[register.size], register.full)

    @staticmethod
    def register_store(register, value):
        full = register.full
        if register.high_byte:
            return "C.%s = (C.%s & ~0xFF00ull) | ((uint64_t)(uint8_t)(%s) << 8);" % (full, full, value)
        if register.size == 8:
            return "C.%s = (uint64_t)(%s);" % (full, value)
        if register.size == 4:
            # like x86-64, a 32-bit write clears the upper half
            return "C.%s = (uint32_t)(%s);" % (full, value)
        return "C.%s = (C.%s & %s) | (%s)(%s);" % (full, full, KEPT_BITS[register.size], UNSIGNED[register.size],
                                                    value)

    @staticmethod
    def segment_base(segment):
        if segment == "gs":
            return "C.gsbase"   # the thread's TEB (teb.c)
        return CTarget.segment_base(segment)

    @staticmethod
    def mxcsr():
        return "C.mxcsr"

    @staticmethod
    def x87_state(part):
        if part not in X87_STATE:
            raise NotLifted("x87 " + part)
        return X87_STATE[part]

    @staticmethod
    def x87_push(value):
        return "FPUSH(c, %s);" % value

    @staticmethod
    def x87_pop():
        return "FPOP(c);"

    @staticmethod
    def float_to_int32(value, truncated):
        # cvt_i32 (cpu.h) gives x86's 0x80000000 out of range; sse_round rounds as MXCSR says
        if truncated:
            return "(uint32_t)cvt_i32((double)(%s))" % value
        return "(uint32_t)cvt_i32(sse_round(c, %s))" % value


EMITTER = CEmitter(Win64Target())


class IrInstructions:
    """FuncGen's use of the shared IR."""

    def ir_instruction(self, instruction, mnemonic):
        """With --ir, translate the instruction through the IR when it covers it. Returns whether it did."""
        # test translators (tests/insn_fuzz.py) may not have use_ir
        if not getattr(self.tr, "use_ir", False):
            return False
        code = translate(EMITTER, instruction, mnemonic, self.reg_name, MACHINE_64)
        if code is None:
            return False
        if code:   # fnop and the like do nothing
            self.emit(code)
        return True

    def ir_condition(self, suffix):
        """With --ir, the C of a jcc's condition (suffix: "ne", "be"...); otherwise None."""
        if not getattr(self.tr, "use_ir", False):
            return None
        return translate_condition(EMITTER, suffix)
