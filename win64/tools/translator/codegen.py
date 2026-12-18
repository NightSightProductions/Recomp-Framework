"""Translation of one guest function into C.

FuncGen(translator, address).gen() returns the C function F_<address>. It finds the function's instructions
(function_body.py), writes each one as C on the CPU struct (the instruction families: integer.py, strings.py,
atomics.py, sse_scalar.py, sse_packed.py, avx.py, mmx.py, x87.py, and the moves, stack and branch instructions here), then
runs the passes in postpasses.py over the result.

The flags are locals of the function (cf, zf, sf, of, and pr: the low byte of the last result, for PF). Each
instruction computes the flags it sets; clang removes the ones nothing reads.
"""
import capstone as cs
from capstone import x86 as X

from .registers import REG, UNSIGNED, SIGNED, CONDITIONS, Unsupported, cname
from .postpasses import plain_stack_accesses, const_loads, plain_memory_accesses, cache_registers
from .function_body import FunctionBody
from .operands import Operands
from .control import Control
from .integer import IntegerOps
from .strings import StringOps
from .atomics import AtomicOps
from .sse_scalar import SseScalarOps
from .sse_packed import SsePackedOps
from .avx import AvxOps
from .mmx import MmxOps
from .x87 import X87Ops
from .ir_target import IrInstructions
from .carried_flags import reads_flags_on_entry, LOAD_FLAGS
from .live_registers import function_flow, mark_unknown_targets

PROBES = {}   # guest instruction address -> [C run before it] (from --probes FILE: "addr C code" lines; debugging)
PATCHES = {}  # guest instruction address -> C replacing its translation (from --patches FILE: "addr C code" lines)
PLAIN_MEMORY = set()   # functions whose accesses go without x86's memory order (from --plain-memory FILE)

# capstone does not put these in CS_GRP_JUMP, but their targets need labels too
COUNTER_JUMPS = ("loop", "loope", "loopne", "jrcxz", "jecxz")
IGNORED = ("nop", "pause", "lfence", "sfence", "mfence", "cld", "wait", "fwait", "endbr64", "clflush",
           # CET shadow stacks are off (as on most Windows systems): rdssp leaves its register unchanged
           "rdsspq", "rdsspd")
TRAPS = ("int3", "ud2", "hlt")
RETURN_FORMS = ("repz ret", "rep ret", "repz ret ", "bnd ret")

# x86 FLAGS bits as pushfq/lahf build them from the flag variables (bit 1 is always set, and pushfq's IF)
PUSHED_FLAGS = "0x202ull | (cf ? 1 : 0) | (parity8(pr) ? 4 : 0) | (zf ? 0x40 : 0) | (sf ? 0x80 : 0) | (of ? 0x800 : 0)"
AH_FLAGS = "2 | (cf ? 1 : 0) | (parity8(pr) ? 4 : 0) | (zf ? 0x40 : 0) | (sf ? 0x80 : 0)"


class FuncGen(FunctionBody, Operands, Control, IntegerOps, StringOps, AtomicOps, SseScalarOps, SsePackedOps, AvxOps,
              MmxOps, X87Ops, IrInstructions):
    """The C translation of one guest function: FuncGen(translator, address).gen()."""

    def __init__(self, tr, addr):
        self.tr = tr
        self.pe = tr.pe
        self.addr = addr
        self.ranges = tr.regions[addr]   # [(lo, hi)] primary + chained parts
        self.lines = []
        self.instructions = self.descend()
        self.instruction_addresses = {i.address for i in self.instructions}
        self.labels = set()

    # ---------------- the function ----------------

    def find_labels(self):
        """The instructions that need a label: jump and jump-table targets, and the start of a block that the
        block before it (elsewhere in the code) falls through into."""
        for instruction in self.instructions:
            ops = instruction.operands
            is_jump = instruction.group(cs.CS_GRP_JUMP) or instruction.mnemonic in COUNTER_JUMPS
            if is_jump and ops and ops[0].type == X.X86_OP_IMM:
                if ops[0].imm in self.instruction_addresses:
                    self.labels.add(ops[0].imm)
            for target in self.tables.get(instruction.address, []):
                if target in self.instruction_addresses:
                    self.labels.add(target)
        for k, instruction in enumerate(self.instructions):
            next_address = instruction.address + instruction.size
            next_is_adjacent = k + 1 < len(self.instructions) and self.instructions[k + 1].address == next_address
            if not self.ends_block(instruction) and not next_is_adjacent and next_address in self.instruction_addresses:
                self.labels.add(next_address)

    def translate_with_overrides(self, instruction):
        """An instruction's C: its probes (debugging), then its patch from --patches or its translation."""
        for probe in PROBES.get(instruction.address, ()):
            self.emit("{ void rt_log(const char *, ...); " + probe + " }   /* probe */")
        if instruction.address in PATCHES:
            self.emit(PATCHES[instruction.address] + "   /* patched: %s %s */" % (instruction.mnemonic, instruction.op_str))
        else:
            self.translate_instruction(instruction)

    def gen(self, stores=None):
        """The finished C. stores: the registers it has to store (live_registers.py), or None for all it writes."""
        text = "\n".join(self.body() + ["}"])
        text = plain_stack_accesses(text)
        text = const_loads(self.tr.pe, text)
        if self.addr in PLAIN_MEMORY:
            text = plain_memory_accesses(text)
        return cache_registers(text, stores)

    def flow(self):
        """What live_registers.py needs to know of the function."""
        self.body()
        return function_flow(self, self.instruction_texts, PATCHES)

    def body(self):
        """The C lines before the passes, without the closing brace; sets self.instruction_texts."""
        self.instruction_texts = []
        self.find_labels()
        self.lines.append("void F_%x(CPU *c) {" % self.addr)
        self.lines.append("    uint64_t cf = 0, zf = 0, sf = 0, of = 0, pr = 0;"
                          " (void)cf; (void)zf; (void)sf; (void)of; (void)pr;")
        self.lines.append("    c->fn = 0x%xull;" % self.addr)
        if reads_flags_on_entry(self.tr, self.addr):
            self.lines.append("    " + LOAD_FLAGS + "   /* the flags the jump here carries (carried_flags.py) */")
        if self.in_v8_builtin():
            # where the stack was when this function was entered: a throw whose handler's stack is below it is
            # handled in this function (Control.call_from_builtin)
            self.lines.append("    uint64_t entry_slot = c->rsp;")
        if self.addr in getattr(self.tr, "eh_sites", ()):
            self.lines.append("    rt_eh_site(c);")
        previous = None
        for instruction in self.instructions:
            if previous is not None and not self.ends_block(previous):
                fall_through = previous.address + previous.size
                if instruction.address != fall_through:
                    # the previous block continues somewhere else in the function (or in another one)
                    self.emit(self.goto(fall_through, previous.address))
            self.current = instruction
            if instruction.address in self.labels:
                self.lines.append("L_%x:;" % instruction.address)
            first_line = len(self.lines)
            try:
                self.translate_with_overrides(instruction)
            except Unsupported as reason:
                self.emit('bad_insn(c, 0x%xull, "%s %s"); return; /* %s */'
                          % (instruction.address, instruction.mnemonic, instruction.op_str, reason))
                self.tr.unsupported[instruction.mnemonic] += 1
            if self.tr.find_live_registers:
                self.lines[first_line:] = [mark_unknown_targets(instruction, line) for line in self.lines[first_line:]]
                self.instruction_texts.append("\n".join(self.lines[first_line:]))
            previous = instruction
        if previous is not None and not self.ends_block(previous):
            # the last instruction runs into the next function
            self.emit(self.tail_call(previous.address + previous.size, previous.address))
        return self.lines

    # ---------------- instructions ----------------

    def translate_instruction(self, instruction):
        """Emit the C of one instruction, or raise Unsupported. Each family's method returns whether it knew the
        instruction; they are tried in this order."""
        mnemonic = instruction.mnemonic
        ops = instruction.operands
        if mnemonic.startswith("bnd "):
            mnemonic = mnemonic[4:]
        if mnemonic in RETURN_FORMS:
            mnemonic = "ret"
        if mnemonic == "movnti":
            mnemonic = "mov"   # non-temporal hint only
        if self.ir_instruction(instruction, mnemonic):
            return
        if self.mmx(instruction, mnemonic, ops):
            return
        if mnemonic in IGNORED or mnemonic.startswith(("prefetch", "nop")):
            return
        if mnemonic in TRAPS:
            self.emit('bad_insn(c, 0x%xull, "%s"); return;' % (instruction.address, mnemonic))
            return
        families = [self.avx, self.moves, self.stack_and_flags, self.branches, self.alu, self.strop, self.atomic, self.system,
                    self.sse, self.vec, self.x87]
        for family in families:
            if family(instruction, mnemonic, ops):
                return
        raise Unsupported(mnemonic)

    def moves(self, instruction, mnemonic, ops):
        if mnemonic in ("mov", "movabs"):
            destination, source = ops
            if destination.type == X.X86_OP_REG and self.reg_name(destination.reg) not in REG:
                raise Unsupported("mov special " + self.reg_name(destination.reg))
            self.emit(self.write(destination, self.read(source, destination.size)))
            return True
        if mnemonic == "lea":
            destination, source = ops
            self.emit(self.write(destination, self.address(source)))
            return True
        if mnemonic == "movzx":
            destination, source = ops
            self.emit(self.write(destination, "(%s)%s" % (UNSIGNED[destination.size], self.read(source))))
            return True
        if mnemonic in ("movsx", "movsxd"):
            destination, source = ops
            extended = "(%s)(%s)(%s)%s" % (UNSIGNED[destination.size], SIGNED[destination.size], SIGNED[source.size],
                                           self.read(source))
            self.emit(self.write(destination, extended))
            return True
        sign_extensions = {
            # rax from its lower half
            "cdqe": "C.rax = (uint64_t)(int64_t)(int32_t)C.rax;",
            "cwde": "C.rax = (uint32_t)(int32_t)(int16_t)C.rax;",
            "cbw": "C.rax = (C.rax & ~0xFFFFull) | (uint16_t)(int16_t)(int8_t)C.rax;",
            # rdx: the sign of rax
            "cdq": "C.rdx = (uint32_t)((int32_t)C.rax >> 31);",
            "cqo": "C.rdx = (uint64_t)((int64_t)C.rax >> 63);",
            "cwd": "C.rdx = (C.rdx & ~0xFFFFull) | (uint16_t)((int16_t)C.rax >> 15);",
        }
        if mnemonic in sign_extensions:
            self.emit(sign_extensions[mnemonic])
            return True
        return False

    def stack_and_flags(self, instruction, mnemonic, ops):
        if mnemonic == "push":
            if ops[0].type == X.X86_OP_IMM:
                value = "(uint64_t)(int64_t)(int32_t)%s" % self.read(ops[0], 4)   # the immediate is sign-extended
            else:
                value = self.read(ops[0], 8)
            self.emit("PUSH(c, %s);" % value)
            return True
        if mnemonic == "pop":
            self.emit("{ uint64_t v = POP(c); %s }" % self.write(ops[0], "v", 8))
            return True
        if mnemonic == "pushfq":
            self.emit("PUSH(c, %s);" % PUSHED_FLAGS)
            return True
        if mnemonic == "popfq":
            self.emit("{ uint64_t v = POP(c); cf = v & 1; zf = (v >> 6) & 1; sf = (v >> 7) & 1; of = (v >> 11) & 1;"
                      " pr = (v & 4) ? 0 : 1; }")
            return True
        if mnemonic == "lahf":
            self.emit("C.rax = (C.rax & ~0xFF00ull) | ((uint64_t)(%s) << 8);" % AH_FLAGS)
            return True
        if mnemonic == "sahf":
            self.emit("{ uint64_t v = C.rax >> 8; cf = v & 1; zf = (v >> 6) & 1; sf = (v >> 7) & 1;"
                      " pr = (v & 4) ? 0 : 1; }")
            return True
        carry_flag = {"clc": "cf = 0;", "stc": "cf = 1;", "cmc": "cf = !cf;"}
        if mnemonic in carry_flag:
            self.emit(carry_flag[mnemonic])
            return True
        if mnemonic == "leave":
            self.emit("C.rsp = C.rbp; C.rbp = POP(c);")
            return True
        return False

    def branches(self, instruction, mnemonic, ops):
        if mnemonic == "ret":
            popped = ops[0].imm if ops else 0   # ret N: the callee pops N bytes of arguments too
            if self.in_v8_builtin():
                # for the calls made in builtins (Control.call_from_builtin)
                self.emit("c->ret_slot = C.rsp; c->ret_target = rds64(C.rsp);")
            self.emit("C.rsp += %d; return;" % (8 + popped))
            return True
        if mnemonic == "call":
            self.call(instruction, ops[0], instruction.address + instruction.size)
            return True
        if mnemonic == "jmp":
            self.jump(instruction, ops[0])
            return True
        if mnemonic in ("jrcxz", "jecxz"):
            counter = "C.rcx" if mnemonic == "jrcxz" else "(uint32_t)C.rcx"
            self.emit("if (%s == 0) %s" % (counter, self.goto_block(ops[0].imm, instruction.address)))
            return True
        if mnemonic in ("loop", "loope", "loopne"):
            condition = {"loop": "C.rcx != 0", "loope": "C.rcx != 0 && zf", "loopne": "C.rcx != 0 && !zf"}[mnemonic]
            self.emit("C.rcx--; if (%s) %s" % (condition, self.goto_block(ops[0].imm, instruction.address)))
            return True
        if mnemonic.startswith("j"):
            condition = self.ir_condition(mnemonic[1:]) or CONDITIONS.get(mnemonic[1:])
            if condition is None:
                raise Unsupported(mnemonic)
            self.emit("if (%s) %s" % (condition, self.goto_block(ops[0].imm, instruction.address)))
            return True
        if mnemonic.startswith("set"):
            self.emit(self.write(ops[0], "(%s) ? 1 : 0" % CONDITIONS[mnemonic[3:]]))
            return True
        if mnemonic.startswith("cmov"):
            destination = ops[0]
            condition = CONDITIONS[mnemonic[4:]]
            value = self.read(ops[1], destination.size)
            if destination.size == 4:
                # a 32-bit cmov zero-extends the destination even when the condition is false
                full = REG[self.reg_name(destination.reg)][0]
                self.emit("C.%s = (uint32_t)((%s) ? %s : (uint32_t)C.%s);" % (full, condition, value, full))
            else:
                self.emit("if (%s) %s" % (condition, self.write(destination, value)))
            return True
        return False

    def jump(self, instruction, op):
        if op.type == X.X86_OP_IMM:
            self.emit(self.goto(op.imm, instruction.address))
            return
        table = self.tables.get(instruction.address)
        if table:
            # a switch through a jump table (function_body.py found its entries): an entry is a label here, or a
            # tail call when it leaves the function
            cases = " ".join("case 0x%xull: %s" % (target, self.goto(target, instruction.address))
                             for target in sorted(set(table)))
            self.emit("{ uint64_t t = %s; switch (t) { %s default: bad_jump(c, t, 0x%xull); return; } }"
                      % (self.read(op, 8), cases, instruction.address))
            return
        slot = self.import_slot(instruction, op)
        if slot in self.pe.iat:
            # a tail call of an import
            name = self.pe.iat[slot]
            self.tr.imports_used.add(name)
            self.emit("I_%s(c); C.rsp += 8; return;" % cname(name))
            return
        if self.returns_through_register(instruction):
            # the slot the return address was popped from is at or below rsp - 8 (Control.call_from_builtin)
            self.emit("c->ret_slot = C.rsp - 8; c->ret_target = %s; return;" % self.read(op, 8))
            return
        if self.throws_to_handler(instruction):
            self.emit("c->resume_at = %s; c->resume_rsp = C.rsp; return;" % self.read(op, 8))
            return
        self.emit("{ uint64_t t = %s; call_ind(c, t); return; }" % self.read(op, 8))

    def system(self, instruction, mnemonic, ops):
        if mnemonic == "cpuid":
            self.emit("cpu_cpuid(c);")
            return True
        if mnemonic == "xgetbv":
            self.emit("C.rax = 7; C.rdx = 0;")   # XCR0: x87, SSE and AVX state enabled
            return True
        if mnemonic == "rdtsc":
            self.emit("{ uint64_t t = __builtin_readcyclecounter(); C.rax = (uint32_t)t; C.rdx = t >> 32; }")
            return True
        if mnemonic in ("syscall", "int"):
            self.emit("cpu_syscall_trap(c, 0x%xull); return;" % instruction.address)
            return True
        return False
