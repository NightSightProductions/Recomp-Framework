"""Which registers a call or a return has to leave in the CPU struct.

Guest registers are locals of each C function (postpasses.py, cache_registers). Without this pass a function stores
every register it writes before each call and each return, and almost nothing reads most of them. This pass looks at
the whole image and finds, for every function:

  need      the registers it may read before it sets them: what its callers store before a direct call
  returned  the volatile registers a caller may read after it returns: what it stores before returning

It is the usual liveness analysis, carried across direct calls and tail jumps until nothing changes. It reads the
generated C rather than the x86 code, so it sees exactly the reads and writes that will run. Where the target of a
call isn't known (a pointer, an import), the Win64 calling convention says what is passed and returned.

The non-volatile registers (rbx, rbp, rsi, rdi, r12-r15, xmm6-15) keep one rule: a function returns with the CPU
struct's copies as it found them. A function that saves such a register in its prologue and never stores its own
value for a callee has nothing to do; the others store the restored value before returning. C++ exceptions depend on
that rule (runtime/cxxeh.c unwinds from those copies and from the guest stack), and so does a frame register, which a
function that has one always stores: the unwinder finds the frame with it.

Opt-in per game (recomp64.py --live-registers, RECOMP_LIVE_REGS=1 in the game's Makefile): it changes the generated C
of almost every function, and it trusts the code to keep to the calling convention at indirect calls.
"""
import collections
import re

from capstone import x86 as X

from .registers import GPR64, REG
from .postpasses import BARRIER, FULL_RELOAD, UNKNOWN_TARGET

# ---------------- register sets: one bit per register, the general ones first ----------------

BIT = {name: 1 << k for k, name in enumerate(GPR64)}
XMM_BIT = [1 << (16 + k) for k in range(16)]
ALL = (1 << 32) - 1
RSP = BIT["rsp"]


def register_set(gprs, xmms=()):
    bits = 0
    for name in gprs:
        bits |= BIT[name]
    for number in xmms:
        bits |= XMM_BIT[number]
    return bits


NONVOLATILE = register_set(["rbx", "rbp", "rsi", "rdi", "r12", "r13", "r14", "r15"], range(6, 16))
VOLATILE = ALL & ~NONVOLATILE
# what a call through a pointer or an import passes (rax: the target itself, for Control Flow Guard's dispatcher)
CONVENTION_ARGUMENTS = register_set(["rcx", "rdx", "r8", "r9", "rax", "rsp"], range(4))
CONVENTION_RESULTS = register_set(["rax"], [0])

# ---------------- reading the generated C ----------------

REGISTER = re.compile(r"\b(?:C\.|R_)(%s)\b|\b(?:C\.xmm\[|X_)(\d+)\b\]?" % "|".join(GPR64))
WHOLE_ASSIGNMENT = re.compile(r"\s*=(?!=)")
CONTROL_WORD = re.compile(r"\b(if|for|while|switch|else|do)\b")
GOTO = re.compile(r"\bgoto L_([0-9a-f]+);")
RETURN = re.compile(r"\breturn;")
TAIL = re.compile(r"(?:%s)?\s*return;" % re.escape(UNKNOWN_TARGET))
# the barriers that end the program or report broken code: nothing after them depends on the registers
REPORTS = ("bad_insn", "bad_jump")


def register_bit(match):
    if match.group(1):
        return BIT[match.group(1)]
    return XMM_BIT[int(match.group(2))]


def closing(text, start, opening, closer):
    """The index just after the bracket that closes the one at start."""
    depth = 0
    for k in range(start, len(text)):
        if text[k] == opening:
            depth += 1
        elif text[k] == closer:
            depth -= 1
            if depth == 0:
                return k + 1
    return len(text)


def without_conditional_code(text):
    """The C of one instruction with the statements that may not run (or may run many times) blanked out."""
    position = 0
    while True:
        match = CONTROL_WORD.search(text, position)
        if not match:
            return text
        end = match.end()
        while end < len(text) and text[end] == " ":
            end += 1
        if match.group(1) not in ("else", "do") and end < len(text) and text[end] == "(":
            end = closing(text, end, "(", ")")
        while end < len(text) and text[end] == " ":
            end += 1
        if end < len(text) and text[end] == "{":
            end = closing(text, end, "{", "}")
        elif CONTROL_WORD.match(text, end):
            position = end   # `else if`, `for (...) for (...)`: the inner one blanks its statement
            text = text[:match.start()] + " " * (end - match.start()) + text[end:]
            continue
        else:
            semicolon = text.find(";", end)
            end = len(text) if semicolon < 0 else semicolon + 1
        text = text[:match.start()] + " " * (end - match.start()) + text[end:]
        position = end


def reads_and_writes(text):
    """(registers the C may read, registers it certainly sets) of one instruction."""
    if "C." not in text and "R_" not in text and "X_" not in text:
        return 0, 0
    reads = 0
    for match in REGISTER.finditer(text):
        if not WHOLE_ASSIGNMENT.match(text, match.end()):
            reads |= register_bit(match)
    writes = 0
    certain = without_conditional_code(text)
    for match in REGISTER.finditer(certain):
        if not WHOLE_ASSIGNMENT.match(certain, match.end()):
            continue
        before = certain[:match.start()].rstrip()
        if not before or before[-1] in ";{}":
            writes |= register_bit(match)
    return reads, writes


# ---------------- prologue saves (.pdata unwind codes) ----------------

UWOP_PUSH_NONVOL, UWOP_ALLOC_LARGE, UWOP_ALLOC_SMALL, UWOP_SET_FPREG = 0, 1, 2, 3
UWOP_SAVE_NONVOL, UWOP_SAVE_NONVOL_FAR = 4, 5
UWOP_SAVE_XMM128, UWOP_SAVE_XMM128_FAR = 8, 9
# how many 16-bit slots each code takes (ALLOC_LARGE: one more when its info field is 1)
UWOP_SLOTS = {UWOP_PUSH_NONVOL: 1, UWOP_ALLOC_LARGE: 2, UWOP_ALLOC_SMALL: 1, UWOP_SET_FPREG: 1, UWOP_SAVE_NONVOL: 2,
              UWOP_SAVE_NONVOL_FAR: 3, 6: 2, 7: 3, UWOP_SAVE_XMM128: 2, UWOP_SAVE_XMM128_FAR: 3, 10: 1}
# the registers MSVC addresses its stack frame through when it saves others there
FRAME_BASES = ("rsp", "rbp", "rax", "r11")
VECTOR_STORES = ("movaps", "movups", "movdqa", "movdqu", "vmovaps", "vmovups", "vmovdqa", "vmovdqu")


def unwind_saves(pe, ranges):
    """(registers the function saves in its prologues, its frame register), from the unwind codes of its parts."""
    saved = frame = 0
    for start, _end in ranges:
        if start not in pe.pdata or not pe.pdata[start][1] or pe.pdata[start][1] & 1:
            continue   # none, or (odd) another entry's: what it saves then counts as stored by the function itself
        info = pe.base + pe.pdata[start][1]
        try:
            header = pe.read(info, 4)
            codes = pe.read(info + 4, 2 * header[2])
        except KeyError:
            continue
        if header[3] & 15:
            frame |= 1 << (header[3] & 15)
        k = 0
        while k < header[2]:
            operation, register = codes[2 * k + 1] & 15, codes[2 * k + 1] >> 4
            if operation in (UWOP_PUSH_NONVOL, UWOP_SAVE_NONVOL, UWOP_SAVE_NONVOL_FAR):
                saved |= 1 << register
            elif operation in (UWOP_SAVE_XMM128, UWOP_SAVE_XMM128_FAR):
                saved |= XMM_BIT[register]
            k += UWOP_SLOTS.get(operation, 1)
            if operation == UWOP_ALLOC_LARGE and register == 1:
                k += 1
    return saved & NONVOLATILE, frame


def saved_by(function, instruction):
    """The non-volatile register this instruction saves on the stack for the function's epilogue, as a set."""
    ops = instruction.operands
    if not ops or ops[-1].type != X.X86_OP_REG:
        return 0
    name = function.reg_name(ops[-1].reg)
    if instruction.mnemonic == "push":
        pass
    elif instruction.mnemonic == "mov" or instruction.mnemonic in VECTOR_STORES:
        if ops[0].type != X.X86_OP_MEM or function.reg_name(ops[0].mem.base) not in FRAME_BASES or ops[0].mem.index:
            return 0
    else:
        return 0
    if name in REG:
        register, size, _high = REG[name]
        return BIT[register] & function.saved if size == 8 else 0
    if name.startswith("xmm"):
        return XMM_BIT[int(name[3:])] & function.saved
    return 0


# ---------------- instructions that name a register without using its value ----------------

CLEARS = ("xor", "sub", "pxor", "xorps", "xorpd", "vpxor", "vxorps", "vxorpd",
          "pcmpeqb", "pcmpeqw", "pcmpeqd", "vpcmpeqb", "vpcmpeqw", "vpcmpeqd")   # (the compares set every bit)


def register_of(function, op):
    """The register an operand names, whole, as a set (xmm n for ymm n too); 0 for any other operand."""
    if op.type != X.X86_OP_REG:
        return 0
    name = function.reg_name(op.reg)
    if name in REG:
        register, size, _high = REG[name]
        return BIT[register] if size >= 4 else 0
    if name.startswith(("xmm", "ymm")) and int(name[3:]) < 16:
        return XMM_BIT[int(name[3:])]
    return 0


def cleared_by(function, instruction):
    """The register an instruction clears by combining a register with itself (xor eax, eax), as a set: what was in
    it doesn't matter."""
    ops = instruction.operands
    if instruction.mnemonic not in CLEARS or len(ops) < 2:
        return 0
    sources = [register_of(function, op) for op in ops[-2:]]
    if not sources[0] or sources[0] != sources[1]:
        return 0
    return sources[0]


def stack_slot(function, instruction, register_position):
    """(register, displacement) of a 64-bit `mov` between a register and [rsp + displacement], else None."""
    ops = instruction.operands
    if instruction.mnemonic != "mov" or len(ops) != 2:
        return None
    register, memory = ops[register_position], ops[1 - register_position]
    if register.type != X.X86_OP_REG or register.size != 8 or memory.type != X.X86_OP_MEM:
        return None
    if function.reg_name(memory.mem.base) != "rsp" or memory.mem.index:
        return None
    return register_of(function, register), memory.mem.disp


def preserved_volatiles(function):
    """The volatile registers the function puts back as it found them, and the instructions that save them: __chkstk
    keeps r10 and r11 on the stack while it uses them. Only a function written by hand does that, so this looks for
    just its shape: no calls, saves at the start, one return with the restores right before it."""
    instructions = function.instructions
    returns = [k for k, instruction in enumerate(instructions) if instruction.mnemonic == "ret"]
    if len(returns) != 1 or any(instruction.mnemonic == "call" for instruction in instructions):
        return 0, ()
    saves, first = {}, 0
    while first < len(instructions) and instructions[first].mnemonic in ("sub", "mov"):
        slot = stack_slot(function, instructions[first], 1)
        if slot:
            saves[slot] = instructions[first].address
        elif instructions[first].mnemonic == "mov":
            break
        first += 1
    preserved, addresses = 0, []
    k = returns[0] - 1
    while k >= first and instructions[k].mnemonic in ("add", "mov"):
        slot = stack_slot(function, instructions[k], 0)
        if slot in saves:
            preserved |= slot[0]
            addresses.append(saves[slot])
        k -= 1
    return preserved & VOLATILE, addresses


# ---------------- one function's flow ----------------

# what a block ends with
RUNS_ON, CALL, CALL_POINTER, CALL_IMPORT, HELPER = range(5)
# Flow.exits
EXIT_RETURN, EXIT_POINTER, EXIT_UNKNOWN = 1, 2, 4

# A block: the registers it reads before setting them, those it sets, how it ends (and the function it calls), the
# blocks that may follow, the functions it may jump to and how else it may leave.
Block = collections.namedtuple("Block", "reads writes end target next tails exits")
# what the analysis needs to know of a function: its blocks, the volatile registers it puts back as it found them,
# whether it keeps storing everything, and whether what it reads is unknown
Flow = collections.namedtuple("Flow", "blocks preserved conservative opaque")


NO_FLOW = Flow([], 0, True, True)   # a function the translator can't translate, or with C the analysis doesn't see


def jumps_anywhere(instruction):
    """An indirect jump that isn't a method call through a pointer in memory: a switch the translator didn't
    recognize may land inside another function's code, with any register in use."""
    op = instruction.operands[0]
    return op.type == X.X86_OP_REG or bool(op.mem.index)


def mark_unknown_targets(instruction, text):
    """The C of an indirect jump, with a note for cache_registers where its target could be anywhere."""
    if instruction.mnemonic.endswith("jmp") and "call_ind(c, t); return;" in text and jumps_anywhere(instruction):
        return text.replace("call_ind(c, t); return;", "call_ind(c, t);" + UNKNOWN_TARGET + " return;")
    return text


def instruction_flow(function, instruction, text, patched):
    """One instruction as a Block whose `next` holds addresses. patched: its C comes from --patches."""
    reads, writes = reads_and_writes(text)
    reads &= ~saved_by(function, instruction)
    if not patched:
        cleared = cleared_by(function, instruction)
        reads &= ~cleared
    end, target, tails, exits = RUNS_ON, None, [], 0
    rest = text
    for match in BARRIER.finditer(text):
        name = match.group(1)
        leaves = TAIL.match(text, match.end())
        if leaves:
            rest = rest.replace(match.group(0) + leaves.group(0), "", 1)
        if name in REPORTS:
            continue
        if name.startswith("F_"):
            if leaves:
                tails.append(int(name[2:], 16))
            else:
                end, target = CALL, int(name[2:], 16)
        elif name in FULL_RELOAD:
            end = HELPER
        elif leaves and name == "missing_func":
            exits |= EXIT_UNKNOWN
        elif leaves and name == "call_ind":
            exits |= EXIT_UNKNOWN if jumps_anywhere(instruction) else EXIT_POINTER
        elif name == "call_ind" or name == "missing_func":
            end = CALL_POINTER
        else:
            end = CALL_IMPORT
    if RETURN.search(rest):
        exits |= EXIT_RETURN
    following = [int(address, 16) for address in GOTO.findall(text)]
    if patched or not function.ends_block(instruction):
        following.append(instruction.address + instruction.size)
    if end != RUNS_ON:
        # the call may be the last thing the instruction does: what it sets itself is not set before the call
        writes = 0
    return Block(reads, writes, end, target, following, tails, exits)


def hides_registers(patch):
    """Whether a patch's C passes the CPU struct on: what it reads there can't be seen."""
    return re.search(r"\bc\b", patch) is not None


def function_flow(function, texts, patches):
    """The function's Flow. texts: the generated C of each instruction, before cache_registers."""
    function.saved, _frame = unwind_saves(function.pe, function.ranges)
    conservative = any(name in text for text in texts for name in ("rt_eh_site",) + FULL_RELOAD)
    conservative = conservative or function.addr in getattr(function.tr, "eh_sites", ())
    if any(hides_registers(patches.get(address, "")) for address in function.instruction_addresses):
        return NO_FLOW
    if not function.instructions:
        return NO_FLOW   # data that was taken for code, or an address with nothing decoded at it
    preserved, saves = preserved_volatiles(function)
    steps = {}
    targets = set()
    for instruction, text in zip(function.instructions, texts):
        step = instruction_flow(function, instruction, text, instruction.address in patches)
        if instruction.address in saves:
            step = step._replace(reads=step.reads & ~preserved)
        steps[instruction.address] = step
        follows = instruction.address + instruction.size
        targets.update(address for address in step.next if address != follows)
    for instruction, following in zip(function.instructions, function.instructions[1:]):
        follows = instruction.address + instruction.size
        if follows != following.address:
            targets.add(follows)   # a block that runs on somewhere else in the code
    return Flow(merge_steps(function, steps, targets), preserved, conservative, False)


def merge_steps(function, steps, targets):
    """Basic blocks out of the instructions' steps; `next` becomes block numbers."""
    groups, group = [], []
    for instruction in function.instructions:
        address = instruction.address
        if group and (address in targets or address not in steps[group[-1]].next):
            groups.append(group)
            group = []
        group.append(address)
        step = steps[address]
        if step.end != RUNS_ON or len(step.next) != 1 or step.tails or step.exits:
            groups.append(group)
            group = []
    if group:
        groups.append(group)
    number = {group[0]: k for k, group in enumerate(groups)}
    blocks = []
    for group in groups:
        reads = writes = 0
        for address in group:
            reads |= steps[address].reads & ~writes
            writes |= steps[address].writes
        last = steps[group[-1]]
        following, tails = [], list(last.tails)
        for address in last.next:
            if address in number:
                following.append(number[address])
            elif address in function.tr.funcs:
                tails.append(address)   # the code runs on into another function (FuncGen.gen's fall-through)
        blocks.append(Block(reads, writes, last.end, last.target, following, tails, last.exits))
    return blocks


# ---------------- the whole image ----------------

class LiveRegisters:
    """need and returned of every function, from their Flows."""

    def __init__(self, flows, natives):
        self.flows = flows
        self.need = {}
        self.returned = {}
        for address, flow in flows.items():
            self.need[address] = ALL if flow.opaque else RSP
            if address in natives:
                # the native replacement takes its arguments as an import does
                self.need[address] |= CONVENTION_ARGUMENTS
            self.returned[address] = RSP
        self.solve()

    def solve(self):
        callers = collections.defaultdict(set)
        for address, flow in self.flows.items():
            for block in flow.blocks:
                for target in [block.target] + block.tails:
                    if target is not None:
                        callers[target].add(address)
        work = collections.deque(self.flows)
        queued = set(work)
        while work:
            address = work.popleft()
            queued.discard(address)
            if self.flows[address].opaque:
                continue
            need, results = self.function_liveness(address)
            if need & ~self.need[address]:
                self.need[address] |= need
                for caller in callers[address]:
                    if caller not in queued:
                        queued.add(caller)
                        work.append(caller)
            for target, returned in results:
                if target in self.returned and returned & ~self.returned[target]:
                    self.returned[target] |= returned
                    if target not in queued:
                        queued.add(target)
                        work.append(target)

    def results_of(self, address):
        """The volatile registers the function's callers may read: any function may be called through a pointer."""
        if self.flows[address].opaque:
            return ALL
        return self.returned[address] | CONVENTION_RESULTS

    def function_liveness(self, address):
        """The registers live at the function's start, and [(called function, volatile registers read after it)]."""
        blocks = self.flows[address].blocks
        returned = self.results_of(address)
        live = [0] * len(blocks)
        changed = True
        while changed:
            changed = False
            for k in range(len(blocks) - 1, -1, -1):
                block = blocks[k]
                after = 0
                for following in block.next:
                    after |= live[following]
                before = self.live_before_end(block, after, returned)
                before = block.reads | (before & ~block.writes)
                if before != live[k]:
                    live[k] = before
                    changed = True
        results = []
        for block in blocks:
            if block.end == CALL:
                after = 0
                for following in block.next:
                    after |= live[following]
                results.append((block.target, after & VOLATILE))
            for target in block.tails:
                results.append((target, returned & VOLATILE))
        # what the function puts back matters to it only if it does to a caller
        need = (live[0] if live else 0) | (self.flows[address].preserved & returned)
        return need, results

    def live_before_end(self, block, after, returned):
        """The registers live just before the block's last call, jump or return."""
        live = after
        if block.exits & EXIT_RETURN:
            live |= returned
        if block.end == CALL:
            live = self.need.get(block.target, ALL) | (live & NONVOLATILE)
        elif block.end in (CALL_POINTER, CALL_IMPORT):
            live = CONVENTION_ARGUMENTS | (live & NONVOLATILE)
        elif block.end == HELPER:
            live |= CONVENTION_ARGUMENTS
        for target in block.tails:
            live |= self.need.get(target, ALL)
        if block.exits & (EXIT_POINTER | EXIT_UNKNOWN):
            # (a jump into the middle of other code may use any register, but those this function was given are the
            # convention's; Stores.passed stores all that it set itself)
            live |= CONVENTION_ARGUMENTS
        return live

    def stores(self, function, native):
        """What cache_registers asks about the function it is writing: its Stores."""
        saved, frame = unwind_saves(function.pe, function.ranges)
        flow = self.flows[function.addr]
        return Stores(self, flow.conservative or native, saved, frame, self.results_of(function.addr))


class Stores:
    """The registers one function has to store, at each of its barriers and before it returns."""

    def __init__(self, live, conservative, saved, frame, returned):
        self.live = live
        self.conservative = conservative   # catches exceptions, or holds C the analysis doesn't see: store everything
        self.saved = saved
        self.frame = frame
        self.returned = returned

    def passed(self, name, unknown_target):
        """The registers the code behind a barrier may read."""
        if self.conservative or name in FULL_RELOAD or name == "missing_func" or unknown_target:
            return ALL
        if name in REPORTS:
            return ALL   # (for the report)
        if name.startswith("F_"):
            return self.live.need.get(int(name[2:], 16), ALL) | self.frame | RSP
        return CONVENTION_ARGUMENTS | self.frame

    def changed(self, written, barriers):
        """The non-volatile registers whose copy in the CPU struct this function changes, so that it has to put the
        restored value back before it leaves. barriers: (name, unknown_target) of each."""
        if self.conservative:
            return written & NONVOLATILE
        stored = ~self.saved
        for name, unknown_target in barriers:
            if name not in REPORTS:
                stored |= self.passed(name, unknown_target)
        return written & stored & NONVOLATILE

    def before_return(self, changed):
        if self.conservative:
            return ALL
        return self.returned | changed | RSP
