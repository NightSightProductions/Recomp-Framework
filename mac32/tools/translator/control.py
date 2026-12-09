"""Calls, jumps and tail calls.

A call pushes its return address and calls the target's C function; a translated function's ret pops it. An HLE
replacement (H_*) or an import shim (I_*) doesn't pop it, so the C.esp += 4 after it does what its ret would.
"""
from capstone import x86 as X

from .registers import CONDITIONS, CONDITION_ALIASES, Unsupported

SETJMP = "_setjmp"


class Control:
    def control(self, instruction):
        mnemonic = instruction.mnemonic
        if mnemonic == "call":
            self.call(instruction)
        elif mnemonic == "ret":
            operands = instruction.operands
            popped = operands[0].imm if operands else 0
            self.emit("C.esp += %d; return;" % (4 + popped))
        elif mnemonic == "jmp":
            self.jump(instruction)
        elif mnemonic.startswith("j"):
            self.conditional_jump(instruction)
        elif mnemonic.startswith("set"):
            destination = instruction.operands[0]
            self.emit(self.write(destination, "(%s) ? 1 : 0" % self.condition(mnemonic[3:])))
        elif mnemonic.startswith("cmov"):
            condition = self.condition(mnemonic[4:])
            destination, source = instruction.operands
            self.emit("if (%s) %s" % (condition, self.write(destination, self.read(source))))
        else:
            return False
        return True

    def condition(self, suffix):
        """The C of a condition-code suffix (jcc, setcc, cmovcc)."""
        ir_condition = self.ir_condition(suffix)
        if ir_condition is not None:
            return ir_condition
        suffix = CONDITION_ALIASES.get(suffix, suffix)
        if suffix not in CONDITIONS:
            raise Unsupported("cc " + suffix)
        return CONDITIONS[suffix]

    def defined_here(self, import_name):
        """The address of the function the game itself defines under an import's name, inside the translated
        range, or None. Added for BioShock Infinite, whose stubs also lead to its own functions."""
        address = self.img.name_to_addr.get(import_name)
        if address is not None and self.tr.lo <= address < self.tr.hi:
            return address
        return None

    def transfer(self, target, source):
        """The C that leaves this function for target (a tail call), from the instruction at source."""
        tr = self.tr
        if target in tr.hle:
            return "%s(c); C.esp += 4; return;" % tr.hle_name(target)
        if tr.lo <= target < tr.hi and target in self.img.func_names:
            return "F_%x(c); return;" % target
        if target in self.img.stubs:
            import_name = self.img.stubs[target]
            defined = self.defined_here(import_name)
            if defined is not None:
                return "F_%x(c); return;" % defined
            return "%s(c); C.esp += 4; return;" % tr.imp(import_name)
        return "missing_func(c, 0x%x, 0x%x); return;" % (target, source)

    def goto_or_transfer(self, target, source):
        if target in self.addresses:
            return "goto L_%x;" % target
        return self.transfer(target, source)

    def call(self, instruction):
        op = instruction.operands[0]
        return_address = instruction.address + instruction.size
        if op.type != X.X86_OP_IMM:
            self.emit("{ uint32_t t = %s; PUSH(0x%xu); call_ind(c, t); }" % (self.read(op, 4), return_address))
            return
        target = op.imm
        tr = self.tr
        if target in self.img.stubs:
            self.call_stub(self.img.stubs[target], return_address)
        elif target == return_address:   # the PIC idiom: call next; pop reg
            self.emit("PUSH(0x%xu);" % return_address)
        elif target in tr.hle:
            self.emit("PUSH(0x%xu); %s(c); C.esp += 4;" % (return_address, tr.hle_name(target)))
        elif tr.lo <= target < tr.hi and target in self.img.func_names:
            self.emit("PUSH(0x%xu); F_%x(c);" % (return_address, target))
        else:
            self.emit("PUSH(0x%xu); missing_func(c, 0x%x, 0x%x);" % (return_address, target, instruction.address))

    def call_stub(self, import_name, return_address):
        if import_name == SETJMP:
            # setjmp has to run in the caller's own C frame, so it is called inline: the guest jmp_buf's slot
            # keeps the host jmp_buf and the registers longjmp restores (rt.h GJmp)
            self.emit("{ GJmp *j = gjmp_slot(rd32(C.esp)); gjmp_save(c, j);"
                      " if (setjmp(j->host)) gjmp_restore(c, j); else C.eax = 0; }")
            return
        defined = self.defined_here(import_name)
        if defined is not None:
            self.emit("PUSH(0x%xu); F_%x(c);" % (return_address, defined))
        else:
            self.emit("PUSH(0x%xu); %s(c); C.esp += 4;" % (return_address, self.tr.imp(import_name)))

    def jump(self, instruction):
        op = instruction.operands[0]
        if op.type == X.X86_OP_IMM:
            self.emit(self.goto_or_transfer(op.imm, instruction.address))
            return
        table = self.jump_table(instruction)
        target = self.read(op, 4)
        if table:
            cases = " ".join("case 0x%x: goto L_%x;" % (case_target, case_target) for case_target in sorted(set(table)))
            self.emit("switch (%s) { %s default: bad_jump(c, %s, 0x%x); return; }"
                      % (target, cases, target, instruction.address))
        else:   # an indirect tail call
            self.emit("{ uint32_t t = %s; call_ind(c, t); return; }" % target)

    def conditional_jump(self, instruction):
        condition = self.condition(instruction.mnemonic[1:])
        target = instruction.operands[0].imm
        if target in self.addresses:
            self.emit("if (%s) goto L_%x;" % (condition, target))
        else:
            self.emit("if (%s) { %s }" % (condition, self.transfer(target, instruction.address)))

    def jump_table(self, instruction):
        """The targets of a switch jump that are instructions of this function."""
        table, _ = self.tables.get(instruction.address, ([], 0))
        return [target for target in table if target in self.addresses]
