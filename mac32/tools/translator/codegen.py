"""FuncGen: the C of one guest function.

Each instruction becomes C on the CPU state C (registers), guest memory and the flag variables cf, zf, sf, of and pf.
An instruction the translator doesn't know becomes a bad_insn call, so the rest of the function still translates.
"""
from capstone import CS_GRP_JUMP
from capstone import x86 as X

from .atomics import AtomicOps
from .control import Control
from .function_body import FunctionBody
from .integer import IntegerOps
from .ir_target import IrInstructions
from .mmx import MmxOps
from .operands import Operands
from .registers import Unsupported, ends_flow
from .sse_packed import SsePackedOps
from .sse_scalar import SseScalarOps
from .strings import StringOps
from .x87 import X87Ops

# instructions translated to nothing: cld (the direction flag is always taken to be clear), emms and the x87
# waits, the fences (memory ordering is up to the accessors, see RT_TSO in rt.h) and pause
IGNORED = ("nop", "cld", "emms", "wait", "fwait", "lfence", "mfence", "sfence", "pause")
FLAG_VARIABLES = ("    uint32_t cf = 0, zf = 0, sf = 0, of = 0, pf = 0;"
                  " (void)cf; (void)zf; (void)sf; (void)of; (void)pf;")


class FuncGen(FunctionBody, Operands, Control, IntegerOps, StringOps, AtomicOps, SseScalarOps, SsePackedOps, MmxOps,
              X87Ops, IrInstructions):
    def __init__(self, tr, addr):
        self.tr = tr
        self.img = tr.img
        self.addr = addr
        self.end = self.img.func_end(addr)
        self.code = self.img.read(addr, self.end - addr)
        # C++ landing pads (catch / cleanup blocks) are only reached by the unwinder: they are entry points too
        call_sites = tr.eh_sites.get(addr, [])
        self.landing_pads = sorted(set(pad for _, _, pad, _ in call_sites if addr <= pad < self.end))
        tr.eh_lost += sum(1 for _, _, pad, _ in call_sites if not (addr <= pad < self.end))
        self.instructions = self.descend()
        self.addresses = {instruction.address for instruction in self.instructions}
        self.labels = set()
        self.out = []

    def gen(self):
        """F_<address>. A function with landing pads becomes a body B_<address> that can be entered at one, and an
        F_ wrapper that registers the function with the unwinder (rt.h eh_enter) and, when the unwinder longjmps
        back, enters the body at the landing pad."""
        self.find_labels()
        landing_pads = [pad for pad in self.landing_pads if pad in self.addresses]
        self.labels.update(landing_pads)
        name = self.img.func_names[self.addr]
        if landing_pads:
            self.out.append("static __attribute__((noinline)) void B_%x(CPU *c, uint32_t eh_lp) {"
                            " /* %s (body; C++ landing pads) */" % (self.addr, name))
            self.out.append(FLAG_VARIABLES)
            cases = " ".join("case 0x%x: goto L_%x;" % (pad, pad) for pad in landing_pads)
            self.out.append("    switch (eh_lp) { %s default: break; }" % cases)
            self.tr.eh_funcs += 1
        else:
            self.out.append("void F_%x(CPU *c) { /* %s */" % (self.addr, name))
            self.out.append(FLAG_VARIABLES)
        self.out.append("    TRACE_FN(0x%x);" % self.addr)
        self.label_fall_throughs()
        self.translate_body()
        self.out.append("}")
        if landing_pads:
            self.out.append("void F_%x(CPU *c) { EHReg eh_r; eh_enter(c, &eh_r, 0x%xu); volatile uint32_t eh_lp = 0;"
                            " if (_setjmp(eh_r.jb)) eh_lp = eh_r.lp; B_%x(c, eh_lp); eh_leave(&eh_r); }"
                            % (self.addr, self.addr, self.addr))
        return "\n".join(self.out)

    def find_labels(self):
        """The jump targets inside the function get labels."""
        for instruction in self.instructions:
            operands = instruction.operands
            if instruction.group(CS_GRP_JUMP) and operands and operands[0].type == X.X86_OP_IMM:
                if operands[0].imm in self.addresses:
                    self.labels.add(operands[0].imm)
            if instruction.mnemonic == "jmp" and operands[0].type != X.X86_OP_IMM:
                self.labels.update(self.jump_table(instruction))

    def label_fall_throughs(self):
        """An instruction that falls through to one that isn't next in address order (decoded instructions can have
        gaps) needs a goto to it."""
        for k, instruction in enumerate(self.instructions):
            fall_through = instruction.address + instruction.size
            if k + 1 < len(self.instructions):
                next_address = self.instructions[k + 1].address
            else:
                next_address = None
            if not ends_flow(instruction.mnemonic) and next_address != fall_through \
                    and fall_through in self.addresses:
                self.labels.add(fall_through)

    def translate_body(self):
        last = None
        for instruction in self.instructions:
            if last is not None and not ends_flow(last.mnemonic) and instruction.address != last.address + last.size:
                self.emit(self.goto_or_transfer(last.address + last.size, last.address))
            if instruction.address in self.labels:
                self.out.append("L_%x:;" % instruction.address)
            try:
                self.translate_instruction(instruction)
            except Exception as error:
                self.emit("bad_insn(c, 0x%x); /* %s %s : %s */"
                          % (instruction.address, instruction.mnemonic, instruction.op_str, error))
                self.count_unsupported(instruction.mnemonic)
            last = instruction
        if last is not None and not ends_flow(last.mnemonic):
            # the last instruction runs off the end of the function: into the next one
            self.emit(self.transfer(last.address + last.size, last.address))
        for _ in self.bad_decode:
            self.count_unsupported("<undecodable>")

    def count_unsupported(self, what):
        self.tr.unsupported[what] = self.tr.unsupported.get(what, 0) + 1

    def translate_instruction(self, instruction):
        mnemonic = instruction.mnemonic
        if mnemonic in IGNORED or mnemonic.startswith("nop"):
            return
        if self.ir_instruction(instruction):
            return
        # the string instructions come before SSE: both have a movsd and a cmpsd
        for family in (self.integer, self.control, self.strings, self.atomics, self.system, self.sse_scalar,
                       self.sse_packed, self.mmx, self.x87):
            if family(instruction):
                return
        raise Unsupported(mnemonic)

    def system(self, instruction):
        mnemonic = instruction.mnemonic
        if mnemonic == "ud2":
            self.emit("bad_insn(c, 0x%x); return;" % instruction.address)
        elif mnemonic == "rdtsc":
            self.emit("{ uint64_t t = __builtin_readcyclecounter(); C.eax = (uint32_t)t;"
                      " C.edx = (uint32_t)(t >> 32); }")
        elif mnemonic == "cpuid":
            self.emit("cpu_cpuid(c);")
        elif mnemonic == "prefetcht0":
            self.emit("/* prefetch */")
        else:
            return False
        return True
