"""Jumps, calls and returns.

A guest call becomes a C call of the target's F_<address>, with the return address pushed on the guest stack as x86
does (the callee's `ret` pops it). A jump inside the function is a goto to the label L_<address>; a jump to another
function is a tail call.
"""
from capstone import x86 as X

from .registers import cname
from .carried_flags import reads_flags_on_entry, STORE_FLAGS

SETJMP_IMPORTS = ("__intrinsic_setjmp", "_setjmp", "setjmp")
BLOCK_ENDS = ("ret", "jmp", "ud2", "hlt", "int3", "bnd jmp")
# how far before its `jmp` a V8 throw loads the handler's stack (Control.throws_to_handler)
THROW_SEQUENCE_LENGTH = 12


class Control:
    """Control transfer for FuncGen."""

    def in_v8_builtin(self):
        """Whether this function is (part of) one of V8's builtins (recomp64.py --v8-builtins)."""
        return self.tr.builtin_containing(self.addr) is not None

    def call_from_builtin(self, call, return_address):
        """A call made in a V8 builtin. V8 throws by moving the stack back to the handler's frame and jumping to the
        handler (see throws_to_handler), leaving the frames in between without returning to them. Here those frames
        are native calls: the throw returns from each with c->resume_at set, until it reaches the function whose
        frame holds the handler's stack (one entered at a slot above it: entry_slot, see FuncGen.gen), which runs
        the handler.

        A `ret` can also leave frames: the handler's code returns from its own frame, past the calls made in it. When
        the last `ret` popped a slot at or above this call's slot and didn't come back to this call, this function
        has been left in the guest and returns too. (Comparing the address matters: builtins drop their arguments by
        popping the return address, moving the stack and pushing it again before `ret`.)"""
        self.emit("{ PUSH(c, 0x%xull); uint64_t slot = C.rsp; c->ret_slot = 0; %s" % (return_address, call))
        self.emit("  while (c->resume_at) {"
                  " if (c->resume_rsp >= entry_slot) return;"
                  " uint64_t handler = c->resume_at; c->resume_at = 0; c->ret_slot = 0; C.rsp = c->resume_rsp;"
                  " call_ind(c, handler); }")
        self.emit("  if (c->ret_slot >= slot && c->ret_target != 0x%xull) return; }" % return_address)

    def throws_to_handler(self, instruction):
        """Whether this `jmp` is a V8 throw: CEntry loads rsp from the isolate (r13) with the handler's stack and
        jumps to the handler through a register. call_from_builtin runs the handler once the native frames between
        are gone."""
        if not self.in_v8_builtin() or instruction.operands[0].type != X.X86_OP_REG:
            return False
        index = self.instructions.index(instruction)
        for previous in reversed(self.instructions[max(0, index - THROW_SEQUENCE_LENGTH):index]):
            if self.ends_block(previous):
                return False
            if previous.mnemonic == "mov" and previous.op_str.startswith("rsp, qword ptr [r13"):
                return True
        return False

    def returns_through_register(self, instruction):
        """Whether this `jmp reg` is a V8 return: a builtin that drops its stack arguments can pop its return
        address into a register, move the stack past the arguments and jump to it (`pop rcx; add rsp, rbx;
        jmp rcx`), which comes back to its caller like a `ret`."""
        if not self.in_v8_builtin() or instruction.operands[0].type != X.X86_OP_REG:
            return False
        register = instruction.op_str
        index = self.instructions.index(instruction)
        for previous in reversed(self.instructions[max(0, index - THROW_SEQUENCE_LENGTH):index]):
            if self.ends_block(previous):
                return False
            if previous.mnemonic == "pop" and previous.op_str == register:
                return True
            if previous.op_str.split(",")[0] == register:
                return False   # the register was set to something else after the pop
        return False

    def tail_call(self, target, source):
        """Leave this function for `target` (a function start), from the instruction at `source`."""
        if target in self.tr.funcs:
            if reads_flags_on_entry(self.tr, target):
                return STORE_FLAGS + " F_%x(c); return;" % target
            return "F_%x(c); return;" % target
        return "missing_func(c, 0x%xull, 0x%xull); return;" % (target, source)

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

    def import_slot(self, instruction, op):
        """The import address table slot a `call/jmp [rip+disp]` goes through, or None."""
        if op.type == X.X86_OP_MEM and op.mem.base == X.X86_REG_RIP:
            return instruction.address + instruction.size + op.mem.disp
        return None

    def is_setjmp_call(self, instruction, op):
        if op.type == X.X86_OP_IMM:
            return op.imm in self.tr.setjmp_thunks
        slot = self.import_slot(instruction, op)
        if slot is None:
            return False
        return self.pe.iat.get(slot, "").split("!")[-1] in SETJMP_IMPORTS

    def call(self, instruction, op, return_address):
        if self.is_setjmp_call(instruction, op):
            # setjmp must run in this function's own native frame (it returns again when longjmp comes back), so the
            # call becomes an inline site (see funcs.h); the barrier around it reloads every register afterwards
            self.emit("PUSH(c, 0x%xull); rt_setjmp_site(c); C.rsp += 8;" % return_address)
            return
        if op.type == X.X86_OP_IMM:
            target = op.imm
            if target in self.tr.funcs and self.in_v8_builtin():
                self.call_from_builtin("F_%x(c);" % target, return_address)
            elif target in self.tr.funcs:
                self.emit("PUSH(c, 0x%xull); F_%x(c);" % (return_address, target))
            else:
                self.emit("PUSH(c, 0x%xull); missing_func(c, 0x%xull, 0x%xull);"
                          % (return_address, target, instruction.address))
            return
        slot = self.import_slot(instruction, op)
        if slot in self.pe.iat:
            # an import: the runtime's I_<dll>_<name> does the work and the `ret` (C.rsp += 8)
            name = self.pe.iat[slot]
            self.tr.imports_used.add(name)
            self.emit("PUSH(c, 0x%xull); I_%s(c); C.rsp += 8;" % (return_address, cname(name)))
            return
        # through a register or memory: call_ind looks the target up in the function table
        if self.in_v8_builtin():
            self.emit("{ uint64_t t = %s;" % self.read(op, 8))
            self.call_from_builtin("call_ind(c, t);", return_address)
            self.emit("}")
            return
        self.emit("{ uint64_t t = %s; PUSH(c, 0x%xull); call_ind(c, t); }" % (self.read(op, 8), return_address))

    def ends_block(self, instruction):
        """Whether execution can't continue at the next instruction."""
        mnemonic = instruction.mnemonic
        if mnemonic == "call":
            return self.noreturn_call(instruction)
        return mnemonic in BLOCK_ENDS or mnemonic.startswith("ret") or mnemonic.endswith(" ret")
