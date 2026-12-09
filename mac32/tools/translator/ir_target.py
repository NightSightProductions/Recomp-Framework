"""The shared IR (tools/ir) on the mac32 target, used with --ir.

Mac32Target spells the guest state as operands.py does (C.eax, rd32((uint32_t)(C.esp + 0x4u))), so the postpass
(plain stack accesses) treats the IR's C like the rest. What rt.h doesn't keep, the IR leaves to the translator: there
is no fs:, no MXCSR and no x87 status word, and the direction flag is always clear.
"""
from ir.c_target import CTarget, NoDirectionFlag, translate, translate_condition
from ir.emit_c import CEmitter
from ir.errors import NotLifted

# the parts of the x87 state rt.h's CPU keeps
X87_STATE = {"control": "C.fcw", "top": "c->top"}


class Mac32Target(NoDirectionFlag, CTarget):
    @staticmethod
    def mxcsr():
        raise NotLifted("MXCSR")

    @staticmethod
    def x87_state(part):
        if part not in X87_STATE:
            raise NotLifted("x87 " + part)
        return X87_STATE[part]

    @staticmethod
    def x87_push(value):
        return "FPUSH(%s);" % value

    @staticmethod
    def x87_pop():
        return "FPOP();"

    @staticmethod
    def float_to_int32(value, truncated):
        # cvtt_i32 (rt.c) gives x86's 0x80000000 out of range; without an MXCSR, rounding is to nearest (its default)
        if truncated:
            return "(uint32_t)cvtt_i32((double)(%s))" % value
        return "(uint32_t)cvtt_i32(nearbyint((double)(%s)))" % value


EMITTER = CEmitter(Mac32Target())


class IrInstructions:
    """FuncGen's use of the shared IR."""

    def ir_instruction(self, instruction):
        """With --ir, translate the instruction through the IR when it covers it. Returns whether it did."""
        if not getattr(self.tr, "use_ir", False):
            return False
        c = translate(EMITTER, instruction, instruction.mnemonic, self.reg_name)
        if c is None:
            return False
        if c:   # fnop and the like do nothing
            self.emit(c)
        return True

    def ir_condition(self, suffix):
        """With --ir, the C of a condition-code suffix ("ne", "be"...); otherwise None."""
        if not getattr(self.tr, "use_ir", False):
            return None
        return translate_condition(EMITTER, suffix)
