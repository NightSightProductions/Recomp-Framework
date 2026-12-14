"""Translation of one guest function into C.

FuncGen(translator, address).gen() returns the C function F_<address>. It finds the function's instructions
(function_body.py), writes each one as C on the CPU struct (the instruction families: integer.py, strings.py,
atomics.py, sse_scalar.py, sse_packed.py, mmx.py, x87.py, and the moves, stack and branch instructions here), then
runs the passes in postpasses.py over the result.

The flags are locals of the function (cf, zf, sf, of, pr: the low byte of the last result, for PF, and df, the
direction flag that std/cld set for the string instructions). Each instruction computes the flags it sets; clang
removes the ones nothing reads.
"""
from capstone import x86 as X

from . import options
from .registers import REG, UNSIGNED, SIGNED, CONDITIONS, ADDRESS_MASK, Unsupported
from .postpasses import plain_stack_accesses, const_loads, cache_registers
from .function_body import FunctionBody, direct_branch_target
from .operands import Operands
from .control import Control
from .integer import IntegerOps
from .strings import StringOps
from .atomics import AtomicOps
from .sse_scalar import SseScalarOps
from .sse_packed import SsePackedOps
from .mmx import MmxOps
from .x87 import X87Ops
from .ir_target import IrInstructions

PROBES = {}   # guest instruction address -> [C run before it] (from --probes FILE: "addr C code" lines; debugging)
PATCHES = {}  # guest instruction address -> C replacing its translation (from --patches FILE: "addr C code" lines)
EH_PROLOGUE_BYTES = 24   # where a function with catch blocks pushes its EH handler stub
CALL_PATCH = "@call "   # a patch "@call N_name": the instruction becomes a call of the host native N_name

IGNORED = ("nop", "pause", "lfence", "sfence", "mfence", "wait", "fwait", "endbr32", "clflush")
TRAPS = ("int3", "ud2", "hlt")
RETURN_FORMS = ("repz ret", "rep ret", "bnd ret")

# x86 FLAGS bits as pushfd/lahf build them from the flag variables (bit 1 is always set, and pushfd's IF)
PUSHED_FLAGS = ("0x202u | (cf ? 1 : 0) | (parity8(pr) ? 4 : 0) | (zf ? 0x40 : 0) | (sf ? 0x80 : 0) | (df ? 0x400 : 0)"
                " | (of ? 0x800 : 0)")
AH_FLAGS = "2 | (cf ? 1 : 0) | (parity8(pr) ? 4 : 0) | (zf ? 0x40 : 0) | (sf ? 0x80 : 0)"
SIGN_EXTENSIONS = {
    # eax from its lower half
    "cwde": "C.eax = (uint32_t)(int32_t)(int16_t)C.eax;",
    "cbw": "C.eax = (C.eax & ~0xFFFFu) | (uint16_t)(int16_t)(int8_t)C.eax;",
    # edx: the sign of eax
    "cdq": "C.edx = (uint32_t)((int32_t)C.eax >> 31);",
    "cwd": "C.edx = (C.edx & ~0xFFFFu) | (uint16_t)((int16_t)C.eax >> 15);",
}
# --eflags-id: pushfd and popfd also carry EFLAGS' AC (18) and ID (21) bits, kept in the CPU state
KEPT_FLAGS = "0x240000u"
FLAGS_WITH_ID = {
    "pushfd": "PUSH(c, %s | C.pushed_flags);" % PUSHED_FLAGS,
    "popfd": "{ uint32_t v = POP(c); cf = v & 1; zf = (v >> 6) & 1; sf = (v >> 7) & 1; df = (v >> 10) & 1;"
             " of = (v >> 11) & 1; pr = (v & 4) ? 0 : 1; C.pushed_flags = v & %s; }" % KEPT_FLAGS,
}
FLAG_FIXED = {
    "cld": "df = 0;", "std": "df = 1;",
    "clc": "cf = 0;", "stc": "cf = 1;", "cmc": "cf = !cf;",
    "leave": "C.esp = C.ebp; C.ebp = POP(c);",
    "pushal": "{ uint32_t s_ = C.esp; PUSH(c, C.eax); PUSH(c, C.ecx); PUSH(c, C.edx); PUSH(c, C.ebx); PUSH(c, s_);"
              " PUSH(c, C.ebp); PUSH(c, C.esi); PUSH(c, C.edi); }",
    "popal": "{ C.edi = POP(c); C.esi = POP(c); C.ebp = POP(c); (void)POP(c); C.ebx = POP(c); C.edx = POP(c);"
             " C.ecx = POP(c); C.eax = POP(c); }",
    "pushfd": "PUSH(c, %s);" % PUSHED_FLAGS,
    "popfd": "{ uint32_t v = POP(c); cf = v & 1; zf = (v >> 6) & 1; sf = (v >> 7) & 1; df = (v >> 10) & 1;"
             " of = (v >> 11) & 1; pr = (v & 4) ? 0 : 1; }",
    "lahf": "C.eax = (C.eax & ~0xFF00u) | ((uint32_t)(%s) << 8);" % AH_FLAGS,
    "sahf": "{ uint32_t v = C.eax >> 8; cf = v & 1; zf = (v >> 6) & 1; sf = (v >> 7) & 1; pr = (v & 4) ? 0 : 1; }",
}
COUNTER_LOOPS = {"loop": "C.ecx != 0", "loope": "C.ecx != 0 && zf", "loopne": "C.ecx != 0 && !zf"}
SYSTEM = {
    "xlatb": "C.eax = (C.eax & ~0xFFu) | rd8((uint32_t)(C.ebx + (uint8_t)C.eax));",
    "cpuid": "cpu_cpuid(c);",
    "xgetbv": "C.eax = 7; C.edx = 0;",
    "rdtsc": "{ uint64_t t = __builtin_readcyclecounter(); C.eax = (uint32_t)t; C.edx = (uint32_t)(t >> 32); }",
}


class FuncGen(FunctionBody, Operands, Control, IntegerOps, StringOps, AtomicOps, SseScalarOps, SsePackedOps, MmxOps,
              X87Ops, IrInstructions):
    """The C translation of one guest function: FuncGen(translator, address).gen()."""

    def __init__(self, translator, addr):
        self.tr = translator
        self.pe = translator.pe
        self.addr = addr
        self.lines = []
        self.instructions = self.descend()
        self.instruction_addresses = {i.address for i in self.instructions}
        self.labels = set()

    # ---------------- the function ----------------

    def find_labels(self):
        """The instructions that need a label: jump and jump-table targets, and the start of a block that the
        block before it (elsewhere in the code) falls through into."""
        for instruction in self.instructions:
            target = direct_branch_target(instruction)
            if target is not None and target in self.instruction_addresses:
                self.labels.add(target)
            for target in self.tables.get(instruction.address, []):
                self.labels.add(target)
        for k, instruction in enumerate(self.instructions):
            next_address = instruction.address + instruction.size
            next_is_adjacent = k + 1 < len(self.instructions) and self.instructions[k + 1].address == next_address
            if not self.ends_block(instruction) and not next_is_adjacent and next_address in self.instruction_addresses:
                self.labels.add(next_address)

    def translate_with_overrides(self, instruction):
        """An instruction's C: its probes (debugging), then its patch from --patches or its translation, each line
        tagged with the guest address (a debugger's file:line -> the guest instruction)."""
        for probe in PROBES.get(instruction.address, ()):
            self.emit("{ void rt_log(const char *, ...); " + probe + " }   /* probe */")
        first_line = len(self.lines)
        patch = PATCHES.get(instruction.address)
        if patch is not None and patch.startswith(CALL_PATCH):
            # the instruction becomes a call to a host native N_* that sees the guest stack the original callee
            # would (arguments already pushed; it pops them itself, like an import shim)
            native = patch.split()[1]
            self.emit("PUSH(c, 0x%xu); %s(c); C.esp += 4;   /* patched: %s %s */"
                      % (instruction.address + instruction.size, native, instruction.mnemonic, instruction.op_str))
        elif patch is not None:
            self.emit(patch + "   /* patched: %s %s */" % (instruction.mnemonic, instruction.op_str))
        else:
            self.translate_instruction(instruction)
        for k in range(first_line, len(self.lines)):
            self.lines[k] += " /*@%x*/" % instruction.address

    def gen(self):
        self.find_labels()
        has_catch_blocks = self.has_catch_blocks()
        if has_catch_blocks:
            self.lines.append("static void B_%x(CPU *c) {" % self.addr)
        else:
            self.lines.append("void F_%x(CPU *c) {" % self.addr)
        self.lines.append("    uint32_t cf = 0, zf = 0, sf = 0, of = 0, pr = 0, df = 0;"
                          " (void)cf; (void)zf; (void)sf; (void)of; (void)pr; (void)df;")
        self.lines.append("    c->fn = 0x%xu;" % self.addr)
        # code is emitted in address order; a function that reaches code below its entry (a backward tail jump into
        # shared code) must still start executing at its entry
        if self.instructions and self.instructions[0].address != self.addr:
            self.labels.add(self.addr)
            self.lines.append("    goto L_%x;" % self.addr)
        previous = None
        for instruction in self.instructions:
            if previous is not None and not self.ends_block(previous):
                fall_through = previous.address + previous.size
                if instruction.address != fall_through:
                    # the previous block continues somewhere else in the function (or in another one)
                    self.emit(self.goto(fall_through, previous.address))
            if instruction.address in self.labels:
                self.lines.append("L_%x:;" % instruction.address)
            try:
                self.translate_with_overrides(instruction)
            except Unsupported as reason:
                self.emit('bad_insn(c, 0x%xu, "%s %s"); return; /* %s */'
                          % (instruction.address, instruction.mnemonic, instruction.op_str, reason))
                self.tr.unsupported[instruction.mnemonic] += 1
            previous = instruction
        if previous is not None and not self.ends_block(previous):
            # the last instruction runs into the next function
            self.emit(self.tail_call(previous.address + previous.size, previous.address))
        self.lines.append("}")
        text = "\n".join(self.lines)
        text = plain_stack_accesses(text)
        text = const_loads(self.pe, text)
        text = cache_registers(text)
        if has_catch_blocks:
            text += self.catch_frame()
        return text

    def has_catch_blocks(self):
        """--cxx-eh: whether the function's prologue pushes the EH handler stub of a function with catch blocks."""
        prologue_end = self.addr + EH_PROLOGUE_BYTES
        for instruction in self.instructions:
            if not self.addr <= instruction.address < prologue_end or instruction.mnemonic != "push":
                continue
            op = instruction.operands[0]
            if op.type == X.X86_OP_IMM and (op.imm & ADDRESS_MASK) in self.tr.eh_stubs:
                return True
        return False

    def catch_frame(self):
        """F_<address> for a function with catch blocks: the body B_<address> runs under a setjmp frame. When the
        runtime catches an exception for it (crt.c _CxxThrowException), it longjmps here with the guest registers set
        for the continuation after the catch block, a function of its own that runs to this function's ret."""
        return ("\nvoid F_%x(CPU *c) { RtEh f; f.prev = rt_eh_top; f.esp = c->esp; rt_eh_top = &f;"
                " if (_setjmp(f.jb)) call_ind(c, f.cont); else B_%x(c); rt_eh_top = f.prev; }" % (self.addr, self.addr))

    # ---------------- instructions ----------------

    def translate_instruction(self, instruction):
        """Emit the C of one instruction, or raise Unsupported. Each family's method returns whether it knew the
        instruction; they are tried in this order."""
        mnemonic = instruction.mnemonic
        ops = instruction.operands
        if mnemonic in RETURN_FORMS:
            mnemonic = "ret"
        if mnemonic.startswith("bnd "):
            mnemonic = mnemonic[4:]
        if mnemonic == "movnti":
            mnemonic = "mov"   # non-temporal hint only
        if self.ir_instruction(instruction, mnemonic):
            return
        if self.mmx(instruction, mnemonic, ops):
            return
        if mnemonic in IGNORED or mnemonic.startswith(("prefetch", "nop")):
            return
        families = [self.traps, self.moves, self.stack_and_flags, self.branches, self.alu, self.strop, self.atomic,
                    self.system, self.sse, self.vec, self.x87]
        for family in families:
            if family(instruction, mnemonic, ops):
                return
        raise Unsupported(mnemonic)

    def traps(self, instruction, mnemonic, ops):
        if mnemonic in TRAPS:
            self.emit('bad_insn(c, 0x%xu, "%s"); return;' % (instruction.address, mnemonic))
            return True
        if mnemonic == "int":
            # the runtime handles the interrupt (int 0x29 __fastfail, int 0x2c assertion...)
            self.emit("cpu_int(c, 0x%xu, %d); return;" % (instruction.address, ops[0].imm))
            return True
        return False

    def check_general_register(self, op, what):
        """A register operand of mov/push/pop must be a general register (not a segment, control or debug one)."""
        if op.type == X.X86_OP_REG and self.reg_name(op.reg) not in REG:
            raise Unsupported(what + " " + self.reg_name(op.reg))

    def moves(self, instruction, mnemonic, ops):
        if mnemonic == "mov":
            destination, source = ops
            self.check_general_register(destination, "mov special")
            self.check_general_register(source, "mov special")
            self.emit(self.write(destination, self.read(source, destination.size)))
            return True
        if mnemonic == "lea":
            destination, source = ops
            # lea of an fs: operand is its offset in the TEB
            self.emit(self.write(destination, self.address(source).replace("C.fsbase + ", "")))
            return True
        if mnemonic == "movzx":
            destination, source = ops
            self.emit(self.write(destination, "(%s)%s" % (UNSIGNED[destination.size], self.read(source))))
            return True
        if mnemonic == "movsx":
            destination, source = ops
            extended = "(%s)(%s)(%s)%s" % (UNSIGNED[destination.size], SIGNED[destination.size], SIGNED[source.size],
                                           self.read(source))
            self.emit(self.write(destination, extended))
            return True
        if mnemonic in SIGN_EXTENSIONS:
            self.emit(SIGN_EXTENSIONS[mnemonic])
            return True
        return False

    def stack_and_flags(self, instruction, mnemonic, ops):
        if mnemonic == "push":
            op = ops[0]
            self.check_general_register(op, "push")
            if op.type == X.X86_OP_IMM:
                self.emit("PUSH(c, 0x%xu);" % (op.imm & ADDRESS_MASK))
            elif op.size == 2:
                self.emit("C.esp -= 2; wrs16(C.esp, %s);" % self.read(op))
            else:
                self.emit("PUSH(c, %s);" % self.read(op, 4))
            return True
        if mnemonic == "pop":
            op = ops[0]
            self.check_general_register(op, "pop")
            if op.size == 2:
                self.emit("{ uint16_t v = rds16(C.esp); C.esp += 2; %s }" % self.write(op, "v"))
            else:
                self.emit("{ uint32_t v = POP(c); %s }" % self.write(op, "v"))
            return True
        if options.EFLAGS_ID and mnemonic in FLAGS_WITH_ID:
            self.emit(FLAGS_WITH_ID[mnemonic])
            return True
        if mnemonic in FLAG_FIXED:
            self.emit(FLAG_FIXED[mnemonic])
            return True
        if mnemonic == "enter":
            frame_size, nesting_level = ops[0].imm, ops[1].imm
            if nesting_level:
                raise Unsupported("enter level")
            self.emit("PUSH(c, C.ebp); C.ebp = C.esp; C.esp -= %du;" % frame_size)
            return True
        return False

    def branches(self, instruction, mnemonic, ops):
        if mnemonic == "ret":
            popped = ops[0].imm if ops else 0   # ret N: stdcall's callee pops N bytes of arguments
            self.emit("C.esp += %d; return;" % (4 + popped))
            return True
        if mnemonic == "call":
            self.call(instruction, ops[0], instruction.address + instruction.size)
            return True
        if mnemonic == "jmp":
            self.jump(instruction, ops[0])
            return True
        if mnemonic in ("jecxz", "jcxz"):
            counter = "C.ecx" if mnemonic == "jecxz" else "(uint16_t)C.ecx"
            self.emit("if (%s == 0) %s" % (counter, self.goto_block(ops[0].imm & ADDRESS_MASK, instruction.address)))
            return True
        if mnemonic in COUNTER_LOOPS:
            self.emit("C.ecx--; if (%s) %s" % (COUNTER_LOOPS[mnemonic],
                                               self.goto_block(ops[0].imm & ADDRESS_MASK, instruction.address)))
            return True
        if mnemonic.startswith("j"):
            condition = self.ir_condition(mnemonic[1:]) or CONDITIONS.get(mnemonic[1:])
            if condition is None:
                raise Unsupported(mnemonic)
            self.emit("if (%s) %s" % (condition, self.goto_block(ops[0].imm & ADDRESS_MASK, instruction.address)))
            return True
        if mnemonic.startswith("set") and mnemonic[3:] in CONDITIONS:
            self.emit(self.write(ops[0], "(%s) ? 1 : 0" % CONDITIONS[mnemonic[3:]]))
            return True
        if mnemonic.startswith("cmov") and mnemonic[4:] in CONDITIONS:
            destination = ops[0]
            value = self.read(ops[1], destination.size)
            self.emit("if (%s) %s" % (CONDITIONS[mnemonic[4:]], self.write(destination, value)))
            return True
        return False

    def jump(self, instruction, op):
        if op.type == X.X86_OP_IMM:
            self.emit(self.goto(op.imm & ADDRESS_MASK, instruction.address))
            return
        table = self.tables.get(instruction.address)
        if table:
            # a switch: each case is a label here; anything else (a corrupted index) leaves through call_ind
            cases = " ".join("case 0x%xu: goto L_%x;" % (target, target) for target in sorted(set(table)))
            self.emit("{ uint32_t t = %s; switch (t) { %s default: call_ind(c, t); return; } }"
                      % (self.read(op, 4), cases))
            return
        slot = self.shim_import_slot(op)
        if slot is not None:
            # a tail call to an import: the shim's return is this function's
            self.emit("I_%s(c); C.esp += 4; return;" % self.use_import(slot))
            return
        self.emit("{ uint32_t t = %s; call_ind(c, t); return; }" % self.read(op, 4))

    def system(self, instruction, mnemonic, ops):
        if mnemonic in SYSTEM:
            self.emit(SYSTEM[mnemonic])
            return True
        return False
