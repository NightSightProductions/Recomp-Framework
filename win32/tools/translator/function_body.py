"""Which instructions belong to a function: decoding from its start along every path, and its jump tables.

A function is every instruction reachable from its start that isn't another function's (strong) start: control that
reaches another start (jump or fall-through) becomes a tail call. Shared code is translated in each function that
reaches it, which is always correct for code that doesn't modify itself. An indirect jump is a switch when it reads
a jump table of absolute addresses; the table's entries become more paths to follow. self.tables maps each such jump
to its targets.
"""
import capstone as cs
from capstone import x86 as X

from . import options
from .registers import REG, ADDRESS_MASK, NORETURN_IMPORTS, Unsupported

MAX_INSTRUCTION_BYTES = 16
LOOPS = ("loop", "loope", "loopne", "jecxz", "jcxz")
# how far before an indirect jump to look for the code that loads it from a table
JUMP_TABLE_SEARCH_BYTES = 96
# how many instructions before the table load to look for its bound check
NEARBY_INSTRUCTIONS = 11
# --table-memory-bounds: how far before the index's load to look for the bound check on the same memory
MEMORY_BOUND_INSTRUCTIONS = 24
# the entry limit of a table without a bound check found
DEFAULT_TABLE_ENTRIES = 4096
# a table read backwards from its end (--discover2): at most this many entries, all near the jump
MAX_NEGATIVE_ENTRIES = 16
MAX_NEGATIVE_DISTANCE = 0x1000
INDEX_COPIES = ("mov", "movzx", "movsx")
# arithmetic on the index before its bound check (case values rebased): the bound still counts entries
INDEX_REBASES = ("add", "sub", "dec", "inc")


def direct_branch_target(instruction):
    """The target of a jump, loop or jecxz to a constant address, else None."""
    ops = instruction.operands
    is_branch = instruction.group(cs.CS_GRP_JUMP) or instruction.mnemonic in LOOPS
    if is_branch and ops and ops[0].type == X.X86_OP_IMM:
        return ops[0].imm & ADDRESS_MASK
    return None


def register_operand(op):
    return op.type == X.X86_OP_REG


def nearby_before(k):
    """Indices of the instructions shortly before the one at index k, nearest first."""
    return range(k - 1, max(-1, k - 1 - NEARBY_INSTRUCTIONS), -1)


def same_memory(a, b):
    """Whether two memory operands address the same place: segment, base, index, scale and displacement."""
    return (a.segment, a.base, a.index, a.scale, a.disp) == (b.segment, b.base, b.index, b.scale, b.disp)


def by_address(instructions):
    return sorted(instructions, key=lambda instruction: instruction.address)


def table_memory(op):
    """Whether a memory operand reads a dword table: [index*4 + table], with no base register."""
    mem = op.mem
    return not mem.base and mem.index and mem.scale == 4


class FunctionBody:
    """Finds the instructions of the function at self.addr (part of FuncGen)."""

    MAX_INSTRUCTIONS = 400000

    # -- decoding --

    def in_region(self, address):
        if not self.pe.text_lo <= address < self.pe.text_hi:
            return False
        if address != self.addr and address in self.tr.strong:
            return False
        return self.pe.is_code(address)

    def decode(self, address):
        """The instruction at address, or None outside the function or where it doesn't decode."""
        if not self.in_region(address):
            return None
        code = self.pe.read(address, min(MAX_INSTRUCTION_BYTES, self.pe.code_end(address) - address))
        for instruction in self.tr.md.disasm(code, address, 1):
            return instruction
        return None

    def descend(self):
        """The function's instructions in address order; sets self.tables."""
        decoded = {}   # address -> instruction, or None where decoding failed
        self.tables = {}
        work = [self.addr]
        while work:
            indirect_jumps = []
            while work:
                self.follow_path(work.pop(), decoded, work, indirect_jumps)
            for jump in indirect_jumps:
                if jump.address in self.tables:
                    continue
                targets = self.jump_table(decoded, jump)
                if targets:
                    self.tables[jump.address] = targets
                    work.extend(target for target in targets if target not in decoded)
        return by_address(instruction for instruction in decoded.values() if instruction)

    def follow_path(self, address, decoded, work, indirect_jumps):
        """Decode from address until the path ends or reaches decoded code. Jump targets go on work, indirect
        jumps on indirect_jumps."""
        while address not in decoded and self.in_region(address):
            instruction = self.decode(address)
            decoded[address] = instruction
            if instruction is None:
                return
            if len(decoded) > self.MAX_INSTRUCTIONS:
                raise Unsupported("function too large")
            ops = instruction.operands
            target = direct_branch_target(instruction)
            if target is not None and self.in_region(target):
                work.append(target)
            if instruction.mnemonic == "jmp" and ops and ops[0].type in (X.X86_OP_REG, X.X86_OP_MEM):
                indirect_jumps.append(instruction)
            if self.ends_block(instruction):
                return
            address = instruction.address + instruction.size

    def noreturn_call(self, instruction):
        op = instruction.operands[0]
        slot = self.import_slot(op)
        if slot is not None:
            return self.pe.iat[slot].split("!")[-1] in NORETURN_IMPORTS
        if op.type == X.X86_OP_IMM:
            return (op.imm & ADDRESS_MASK) in self.tr.noreturn
        return False

    # -- jump tables --

    def jump_table(self, decoded, jump):
        """The targets of an indirect jump that reads a jump table of absolute addresses, else None. MSVC x86:

        jmp dword ptr [index*4 + table]
        mov r, [index*4 + table] ; jmp r
        """
        op = jump.operands[0]
        search_start = jump.address - JUMP_TABLE_SEARCH_BYTES
        before = by_address(instruction for instruction in decoded.values()
                            if instruction and search_start <= instruction.address < jump.address)
        if op.type == X.X86_OP_MEM:
            if not table_memory(op) or self.import_slot(op) is not None:
                return None
            bound = self.table_limit(before, len(before), op.mem.index)
            table = op.mem.disp & ADDRESS_MASK
            targets = self.read_table(table, bound)
            if options.DISCOVER2:
                targets = self.table_fallbacks(jump, table, bound, targets)
            return targets or None
        jump_register = op.reg
        for k in range(len(before) - 1, -1, -1):
            load = before[k]
            ops = load.operands
            if load.mnemonic == "mov" and len(ops) == 2 and self.writes_register(load, jump_register) \
                    and ops[1].type == X.X86_OP_MEM:
                if not table_memory(ops[1]):
                    return None
                bound = self.table_limit(before, k, ops[1].mem.index)
                return self.read_table(ops[1].mem.disp & ADDRESS_MASK, bound) or None
            # the jump register is computed some other way: not a table
            if self.writes_register(load, jump_register):
                return None
        return None

    def table_fallbacks(self, jump, table, bound, targets):
        """--discover2: two MSVC CRT forms of jump table that read_table misses, added to the targets it found.

        Index 0 never used (the code handles that case before the jump, e.g. memcpy's [eax*4 + table] with
        eax = dst & 3, 0 excluded): the slot holds unrelated bytes and the entries follow it.
        Negative indices (memmove's backward copies, [ecx*4 + table_end] with ecx -7..0): entries below table, looked
        for whenever the table has no bound or no entries.
        """
        found_forward = bool(targets)
        if not targets:
            targets = self.read_table(table + 4, bound, (bound - 1) if bound else DEFAULT_TABLE_ENTRIES)
        if not bound or not targets:
            for k in range(1, MAX_NEGATIVE_ENTRIES + 1):
                try:
                    target = self.pe.u32(table - 4 * k)
                except (KeyError, StopIteration):
                    break
                if not self.pe.is_code(target) or not self.in_region(target) \
                        or abs(target - jump.address) > MAX_NEGATIVE_DISTANCE:
                    break
                if target not in targets:
                    targets.append(target)
        if targets and not found_forward and options.TRACE_TABLES:
            print("table-fallback: jmp at 0x%x table 0x%x -> %s"
                  % (jump.address, table, " ".join("%x" % target for target in targets)), flush=True)
        return targets

    def read_table(self, table, bound, limit=None):
        """The entries of a table of absolute addresses, up to limit (by default bound, or a default limit): it
        ends at the first entry that isn't code."""
        if limit is None:
            limit = bound or DEFAULT_TABLE_ENTRIES
        targets = []
        for entry in range(limit):
            try:
                target = self.pe.u32(table + 4 * entry)
            except (KeyError, StopIteration):
                break
            if not self.pe.is_code(target):
                break
            if not self.in_region(target):
                if bound:
                    continue   # a case that leaves the function (tail call): not a label
                break
            targets.append(target)
        return targets

    def table_limit(self, before, k, index):
        """The entry count from the bound check on the index register before before[k] (cmp index, N; ja default:
        N + 1 entries), else None. Follows the index through register copies, rebasing arithmetic, lea, and a byte
        index table."""
        for j in nearby_before(k):
            instruction = before[j]
            mnemonic = instruction.mnemonic
            ops = instruction.operands
            sets_index = self.writes_register(instruction, index)
            if mnemonic in INDEX_COPIES and len(ops) == 2 and sets_index and register_operand(ops[1]):
                # index copied from another register: follow it to its bound check
                index = ops[1].reg
                continue
            if mnemonic == "cmp" and len(ops) == 2 and ops[1].type == X.X86_OP_IMM and sets_index:
                return (ops[1].imm & ADDRESS_MASK) + 1
            if mnemonic in INDEX_REBASES and sets_index:
                continue
            if mnemonic == "lea" and len(ops) == 2 and sets_index and ops[1].mem.base and not ops[1].mem.index:
                index = ops[1].mem.base
                continue
            if mnemonic == "movzx" and sets_index and ops[1].type == X.X86_OP_MEM:
                return self.byte_table_bound(before, j, ops[1].mem)
            if options.TABLE_MEMORY_BOUNDS and mnemonic == "mov" and sets_index and len(ops) == 2 \
                    and ops[1].type == X.X86_OP_MEM:
                return self.memory_bound(before, j, ops[1].mem)
            if sets_index and mnemonic not in ("test", "cmp"):
                return None
        return None

    def memory_bound(self, before, j, memory):
        """The index was loaded from memory at before[j]: the entry count from a cmp of that same memory with an
        immediate shortly before it (N + 1), provided nothing in between changes the registers that address it."""
        address_registers = [register for register in (memory.base, memory.index) if register]
        for i in range(j - 1, max(-1, j - 1 - MEMORY_BOUND_INSTRUCTIONS), -1):
            instruction = before[i]
            ops = instruction.operands
            if instruction.mnemonic == "cmp" and len(ops) == 2 and ops[0].type == X.X86_OP_MEM \
                    and ops[1].type == X.X86_OP_IMM and same_memory(ops[0].mem, memory):
                return (ops[1].imm & ADDRESS_MASK) + 1
            if any(self.writes_register(instruction, register) for register in address_registers):
                return None
            if instruction.mnemonic in ("call", "ret", "jmp"):
                return None
        return None

    def byte_table_bound(self, before, j, memory):
        """Two-level table (movzx index, byte [I + table]): the dword table has max(byte table) + 1 entries."""
        byte_index = memory.index or memory.base
        if byte_index:
            byte_entries = self.table_limit(before, j, byte_index)
        else:
            byte_entries = None
        byte_table = memory.disp & ADDRESS_MASK
        if not byte_entries or not byte_table:
            return None
        try:
            return max(self.pe.read(byte_table, byte_entries)) + 1
        except (KeyError, StopIteration):
            return None

    # -- helpers --

    def writes_register(self, instruction, register):
        """Whether the instruction's first operand is the same general register as register (any width)."""
        ops = instruction.operands
        return bool(ops) and register_operand(ops[0]) and self.same_gpr(ops[0].reg, register)

    def same_gpr(self, register_a, register_b):
        name_a = REG.get(self.tr.md.reg_name(register_a))
        name_b = REG.get(self.tr.md.reg_name(register_b))
        return name_a and name_b and name_a[0] == name_b[0]
