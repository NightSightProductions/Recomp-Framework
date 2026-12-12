"""Jumps, calls and returns.

A guest call becomes a C call of the target's F_<address>, with the return address pushed on the guest stack as x86
does (the callee's `ret` pops it). A jump inside the function is a goto to the label L_<address>; a jump to another
function is a tail call. Imports go through the runtime's stdcall shims I_<dll>_<name>, which pop their own arguments
(win32/runtime/rt32.h).
"""
from capstone import x86 as X

from . import options
from .registers import ADDRESS_MASK, import_symbol

BLOCK_ENDS = ("ret", "retf", "jmp", "ud2", "hlt", "int3", "iretd", "ljmp")
FAST_FAIL = 0x29   # int 0x29: __fastfail, never returns


class Control:
    """Control transfer for FuncGen."""

    def tail_call(self, target, source):
        """Leave this function for `target` (a function start), from the instruction at `source`."""
        if target in self.tr.funcs:
            return "F_%x(c); return;" % target
        if options.OUTSIDE_IND and self.outside_image(target):
            return "call_ind(c, 0x%xu); return;" % target
        return "missing_func(c, 0x%xu, 0x%xu); return;" % (target, source)

    def outside_image(self, target):
        """Whether target is outside the image: code another module patched in (a proxy DLL's hook)."""
        try:
            self.pe.off(target)
        except KeyError:
            return True
        return False

    def goto(self, target, source):
        if target in self.instruction_addresses:
            return "goto L_%x;" % target
        return self.tail_call(target, source)

    def goto_block(self, target, source):
        """goto, as one statement after an `if`."""
        jump = self.goto(target, source)
        if jump.startswith("goto"):
            return jump
        return "{ %s }" % jump

    def shim_import_slot(self, op):
        """import_slot, except for an import from a DLL recompiled as a module: that call goes through call_ind
        on the address in the slot, like any call through memory."""
        slot = self.import_slot(op)
        if slot is None or options.via_iat(self.pe.iat[slot]):
            return None
        return slot

    def import_slot(self, op):
        """The import address table slot a `call/jmp dword ptr [slot]` goes through, or None."""
        if op.type != X.X86_OP_MEM or op.mem.base or op.mem.index or op.mem.segment not in (0, X.X86_REG_DS):
            return None
        slot = op.mem.disp & ADDRESS_MASK
        if slot in self.pe.iat:
            return slot
        return None

    def use_import(self, slot):
        """The C name of the import in `slot`, recorded as used."""
        name = self.pe.iat[slot]
        self.tr.imports_used.add(name)
        return import_symbol(name)

    def call(self, instruction, op, return_address):
        if op.type == X.X86_OP_IMM:
            target = op.imm & ADDRESS_MASK
            if target == return_address:
                # call $+5 ; pop reg: reads EIP, calls nothing
                self.emit("PUSH(c, 0x%xu);" % return_address)
            elif target in self.tr.funcs:
                self.emit("PUSH(c, 0x%xu); F_%x(c);" % (return_address, target))
            elif options.OUTSIDE_IND and self.outside_image(target):
                self.emit("PUSH(c, 0x%xu); call_ind(c, 0x%xu);" % (return_address, target))
            else:
                self.emit("PUSH(c, 0x%xu); missing_func(c, 0x%xu, 0x%xu);"
                          % (return_address, target, instruction.address))
            return
        slot = self.shim_import_slot(op)
        if slot is not None:
            # the shim pops the arguments; the C.esp += 4 is the `ret`
            self.emit("PUSH(c, 0x%xu); I_%s(c); C.esp += 4;" % (return_address, self.use_import(slot)))
            return
        # through a register or memory: call_ind looks the target up in the function table
        self.emit("{ uint32_t t = %s; PUSH(c, 0x%xu); call_ind(c, t); }" % (self.read(op, 4), return_address))

    def ends_block(self, instruction):
        """Whether execution can't continue at the next instruction."""
        mnemonic = instruction.mnemonic
        if mnemonic == "call":
            return self.noreturn_call(instruction)
        if mnemonic in BLOCK_ENDS or mnemonic.startswith("ret"):
            return True
        return mnemonic == "int" and bool(instruction.operands) and instruction.operands[0].imm == FAST_FAIL
