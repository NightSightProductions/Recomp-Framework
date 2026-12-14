"""The shared IR (tools/ir) on the win32 target, used with --ir.

Win32Target spells the guest state as operands.py does (C.eax, rd32((uint32_t)(C.esp + 0x4u)), the pr parity byte),
so the postpasses (register caching, plain stack accesses, constant loads) treat the IR's C like the rest.
"""
from ir.c_target import CTarget, ParityByte, translate, translate_condition
from ir.emit_c import CEmitter

from . import options

# the parts of the x87 state (cpu32.h's CPU)
X87_STATE = {"control": "C.fcw", "status": "C.fsw", "top": "c->top"}


class Win32Target(ParityByte, CTarget):
    """cpu32.h: fs: is the thread's TEB; MXCSR and the whole x87 state are kept; PF is computed from the pr byte
    when it is read."""

    @staticmethod
    def segment_base(segment):
        if segment == "fs":
            return "C.fsbase"   # the thread's TEB
        return CTarget.segment_base(segment)

    @staticmethod
    def mxcsr():
        return "C.mxcsr"

    @staticmethod
    def x87_state(part):
        return X87_STATE[part]

    @staticmethod
    def x87_push(value):
        return "FPUSH(c, %s);" % value

    @staticmethod
    def x87_pop():
        return "FPOP(c);"

    @staticmethod
    def float_to_int32(value, truncated):
        # cvt_i32 (cpu32.h) gives x86's 0x80000000 out of range; sse_round rounds as MXCSR says
        if truncated:
            return "(uint32_t)cvt_i32((double)(%s))" % value
        return "(uint32_t)cvt_i32(sse_round(c, %s))" % value


EMITTER = CEmitter(Win32Target())


class IrInstructions:
    """FuncGen's use of the shared IR."""

    def ir_instruction(self, instruction, mnemonic):
        """With --ir, translate the instruction through the IR when it covers it. Returns whether it did."""
        # test translators (tests/w32_fuzz.py) may not have use_ir
        if not getattr(self.tr, "use_ir", False):
            return False
        if options.EFLAGS_ID and mnemonic in ("pushfd", "popfd"):
            return False   # codegen.py's FLAGS_WITH_ID carries the ID and AC bits; the IR doesn't
        code = translate(EMITTER, instruction, mnemonic, self.reg_name)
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
