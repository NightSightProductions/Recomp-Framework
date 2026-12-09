"""Which instructions belong to a function: decoding from its start along every path, and its jump tables.

A function's code is its address ranges (self.ranges: the primary range and any chained parts). Decoding follows
fall-through and direct jumps inside those ranges and stops at returns, unconditional jumps and calls that don't
return. An indirect jump (jmp reg) is a switch when the code before it loads the target from a jump table; the
table's entries become more paths to follow. self.tables maps each such jump to its targets.
"""
import struct

import capstone as cs
from capstone import x86 as X

from .registers import REG

ADDRESS_MASK = 0xFFFFFFFFFFFFFFFF
MAX_INSTRUCTION_BYTES = 16
NO_RETURN_IMPORTS = ("ExitProcess", "TerminateProcess", "FatalExit")
# how far before an indirect jump to look for the code that loads it from a table
JUMP_TABLE_SEARCH_BYTES = 64
# how many instructions before the table load to look for its base address or its bound check
NEARBY_INSTRUCTIONS = 11
# the entry limit of a table without a bound check found
DEFAULT_TABLE_ENTRIES = 2048
# instructions that name a register as their first operand without writing it, or (pop) only on a returning path
NOT_A_BASE_WRITE = ("cmp", "test", "push", "pop")
INDEX_COPIES = ("mov", "movzx", "movsxd")


def ends_path(mnemonic):
    """Whether execution never falls through to the next instruction."""
    if mnemonic in ("ret", "jmp", "ud2", "hlt", "int3", "bnd jmp"):
        return True
    return mnemonic.startswith("ret") or mnemonic.endswith(" ret")


def register_operand(op):
    return op.type == X.X86_OP_REG


def rip_relative(op):
    """A memory operand [rip + disp] with no index."""
    return op.type == X.X86_OP_MEM and op.mem.base == X.X86_REG_RIP and not op.mem.index


def lea_rip_target(instruction):
    """The address of `lea reg, [rip + disp]`, else None."""
    ops = instruction.operands
    if instruction.mnemonic != "lea" or len(ops) != 2:
        return None
    if not register_operand(ops[0]) or not rip_relative(ops[1]):
        return None
    return instruction.address + instruction.size + ops[1].mem.disp


def nearby_before(k):
    """Indices of the instructions shortly before the one at index k, nearest first."""
    return range(k - 1, max(-1, k - 1 - NEARBY_INSTRUCTIONS), -1)


def by_address(instructions):
    return sorted(instructions, key=lambda instruction: instruction.address)


class FunctionBody:
    """Finds the instructions of the function at self.addr (part of FuncGen)."""

    # -- decoding --

    def in_region(self, address):
        return any(low <= address < high for low, high in self.ranges)

    def decode(self, address):
        """The instruction at address, or None outside the function or where it doesn't decode."""
        if not self.in_region(address):
            return None
        region_end = next(high for low, high in self.ranges if low <= address < high)
        code = self.pe.read(address, min(MAX_INSTRUCTION_BYTES, region_end - address))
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
                    work.extend(target for target in targets if target not in decoded and self.in_region(target))
        return by_address(instruction for instruction in decoded.values() if instruction)

    def follow_path(self, address, decoded, work, indirect_jumps):
        """Decode from address until the path ends or reaches decoded code. Jump targets go on work, indirect
        jumps on indirect_jumps."""
        while address not in decoded and self.in_region(address):
            instruction = self.decode(address)
            decoded[address] = instruction
            if instruction is None:
                return
            mnemonic = instruction.mnemonic
            ops = instruction.operands
            if instruction.group(cs.CS_GRP_JUMP) and ops and ops[0].type == X.X86_OP_IMM:
                if self.in_region(ops[0].imm):
                    work.append(ops[0].imm)
            if mnemonic == "jmp" and ops and register_operand(ops[0]):
                indirect_jumps.append(instruction)
            if ends_path(mnemonic):
                return
            if mnemonic == "call" and self.noreturn_call(instruction):
                return
            address = instruction.address + instruction.size

    def noreturn_call(self, instruction):
        op = instruction.operands[0]
        if op.type == X.X86_OP_MEM and op.mem.base == X.X86_REG_RIP:
            slot = instruction.address + instruction.size + op.mem.disp
            name = self.pe.iat.get(slot, "")
            return name.split("!")[-1] in NO_RETURN_IMPORTS
        if op.type == X.X86_OP_IMM:
            return op.imm in self.tr.noreturn
        return False

    # -- jump tables --

    def jump_table(self, decoded, jump):
        """The targets of an indirect jump that reads a jump table, else None. Two compiler patterns:

        MSVC:      mov r32, [B + I*4 + rva] ; add r, B ; jmp r     B = image base; the entries are RVAs
        GCC/MinGW: lea rB, [rip + T] ; movsxd rX, [rB + rI*4] ; add rX, rB ; jmp rX
                   the entries are signed offsets from T
        """
        jump_register = jump.operands[0].reg
        search_start = jump.address - JUMP_TABLE_SEARCH_BYTES
        before = by_address(instruction for instruction in decoded.values()
                            if instruction and search_start <= instruction.address < jump.address)
        for k in range(len(before) - 1, -1, -1):
            load = before[k]
            ops = load.operands
            loads_register_from_memory = len(ops) == 2 and register_operand(ops[0]) and ops[1].type == X.X86_OP_MEM
            if load.mnemonic == "movsxd" and loads_register_from_memory:
                table = self.relative_table_base(decoded, before, k)
                if table is not None:
                    return self.relative_table(table, self.table_limit(before, k, ops[1].mem.index))
            if load.mnemonic in ("mov", "movsxd") and loads_register_from_memory:
                memory = ops[1].mem
                if memory.index and memory.scale == 4 and memory.base and memory.base != X.X86_REG_RIP \
                        and 0 < memory.disp < self.pe.size:
                    return self.rva_table(self.pe.base + memory.disp, self.table_limit(before, k, memory.index))
            # the jump register is computed some other way: not a table
            if ops and register_operand(ops[0]) and self.same_gpr(ops[0].reg, jump_register) \
                    and load.mnemonic not in ("add", "mov", "movsxd"):
                return None
        return None

    def relative_table_base(self, decoded, before, k):
        """For the GCC pattern's movsxd rX, [rB + rI*4] at before[k]: the table address T loaded into rB, else None."""
        memory = before[k].operands[1].mem
        if not (memory.index and memory.scale == 4 and memory.base and memory.base != X.X86_REG_RIP
                and memory.disp == 0):
            return None
        base = memory.base
        # usually the last write to the base register shortly before
        table = self.nearby_base_write(before, k, base)
        if table is not None:
            return table
        # the base hoisted out of a loop: the last write to it earlier in the function
        table = self.last_base_write(decoded, before[k].address, base)
        if table is not None:
            return table
        # address order is not path order: any rip-relative lea into the base register whose table looks valid
        return self.only_valid_table(decoded, before, k, base)

    def nearby_base_write(self, before, k, base):
        """The table address when the last write to base shortly before before[k] is a rip-relative lea, else None."""
        for j in nearby_before(k):
            if self.writes_register(before[j], base):
                return lea_rip_target(before[j])
        return None

    def last_base_write(self, decoded, address, base):
        earlier = [instruction for instruction in decoded.values() if instruction and instruction.address < address]
        for instruction in reversed(by_address(earlier)):
            if not self.writes_register(instruction, base) or instruction.mnemonic in NOT_A_BASE_WRITE:
                continue
            return lea_rip_target(instruction)
        return None

    def only_valid_table(self, decoded, before, k, base):
        """The one rip-relative lea into base whose first entry points at an instruction start in this function, when
        the table has a bound check too; else None."""
        candidates = set()
        for instruction in decoded.values():
            if instruction and self.writes_register(instruction, base):
                table = lea_rip_target(instruction)
                if table is not None:
                    candidates.add(table)
        has_bound = self.table_limit(before, k, before[k].operands[1].mem.index)
        valid = []
        for table in candidates:
            try:
                offset = struct.unpack("<i", self.pe.read(table, 4))[0]
            except KeyError:
                continue
            target = (table + offset) & ADDRESS_MASK
            if self.in_region(target) and target in self.linear_starts() and self.is_code_addr(target) \
                    and not self.pe.is_code(table):
                valid.append(table)
        if len(valid) == 1 and has_bound:
            return valid[0]
        return None

    def relative_table(self, table, bound):
        """GCC: signed 32-bit entries relative to the table."""
        starts = self.linear_starts()
        targets = []
        for n in range(bound or DEFAULT_TABLE_ENTRIES):
            try:
                offset = struct.unpack("<i", self.pe.read(table + 4 * n, 4))[0]
            except KeyError:
                break
            target = (table + offset) & ADDRESS_MASK
            if not self.in_region(target) or target not in starts:
                # With a known bound, an entry can point at the shared "default" block outside this function (GCC
                # does that); it is simply not a case. Without one, this is where the table ends (the next word is
                # data).
                if bound:
                    continue
                break
            targets.append(target)
        return targets or None

    def rva_table(self, table, bound):
        """MSVC: unsigned 32-bit entries relative to the image base."""
        targets = []
        while len(targets) < (bound or DEFAULT_TABLE_ENTRIES):
            try:
                rva = struct.unpack("<I", self.pe.read(table + 4 * len(targets), 4))[0]
            except KeyError:
                break
            target = self.pe.base + rva
            # With a known bound, an entry can leave this function: a case block split off as a function of its own
            # (the switch's out-of-range return, shared with the guarding ja). It becomes a tail call and the table
            # goes on. Without a bound, this is where the table ends.
            leaves_to_code = bound and self.is_code_addr(target)
            if not self.in_region(target) and not leaves_to_code:
                break
            targets.append(target)
        return targets or None

    def table_limit(self, before, k, index):
        """The entry count from the bound check on the index register before before[k] (cmp index, N; ja default:
        N + 1 entries), else None. Follows the index through register copies, a load from memory and a byte index
        table."""
        for j in nearby_before(k):
            instruction = before[j]
            ops = instruction.operands
            sets_index = len(ops) == 2 and register_operand(ops[0]) and self.same_gpr(ops[0].reg, index)
            if instruction.mnemonic in INDEX_COPIES and sets_index and register_operand(ops[1]):
                # index copied from another register (movzx eax, dx): follow it to its bound check
                index = ops[1].reg
                continue
            if instruction.mnemonic in INDEX_COPIES and sets_index and ops[1].type == X.X86_OP_MEM \
                    and not ops[1].mem.index:
                return self.memory_bound(before, j, ops[1].mem)
            if instruction.mnemonic == "cmp" and sets_index and ops[1].type == X.X86_OP_IMM:
                return ops[1].imm + 1
            if instruction.mnemonic == "movzx" and register_operand(ops[0]) and self.same_gpr(ops[0].reg, index) \
                    and ops[1].type == X.X86_OP_MEM:
                return self.byte_table_bound(before, j, ops[1].mem)
        return None

    def memory_bound(self, before, j, memory):
        """Index loaded from memory (mov eax, [rsi+4]): GCC compares the memory operand itself (cmp dword ptr [rsi+4],
        N) in one of the 6 instructions before."""
        for instruction in reversed(before[max(0, j - 6):j]):
            ops = instruction.operands
            if instruction.mnemonic == "cmp" and len(ops) == 2 and ops[0].type == X.X86_OP_MEM \
                    and ops[1].type == X.X86_OP_IMM:
                compared = ops[0].mem
                if compared.base == memory.base and compared.disp == memory.disp and not compared.index:
                    return ops[1].imm + 1
        return None

    def byte_table_bound(self, before, j, memory):
        """Two-level table (movzx index, byte [I + rva]): the dword table has max(byte table) + 1 entries."""
        if memory.index:
            byte_entries = self.table_limit(before, j, memory.index)
        else:
            byte_entries = None
        if byte_entries and 0 < memory.disp < self.pe.size:
            return max(self.pe.read(self.pe.base + memory.disp, byte_entries)) + 1
        return None

    # -- helpers --

    def writes_register(self, instruction, register):
        """Whether the instruction's first operand is the same general register as register (any width)."""
        ops = instruction.operands
        return ops and register_operand(ops[0]) and self.same_gpr(ops[0].reg, register)

    def is_code_addr(self, address):
        return self.pe.text_lo <= address < self.pe.text_hi

    def linear_starts(self):
        """Instruction starts of this function's ranges by linear sweep (GCC code keeps no data inside functions)."""
        if getattr(self, "_linear_starts", None) is None:
            starts = set()
            for low, high in self.ranges:
                try:
                    code = self.pe.read(low, high - low)
                except KeyError:
                    continue
                starts.update(address for address, _, _, _ in self.tr.md.disasm_lite(code, low))
            self._linear_starts = starts
        return self._linear_starts

    def same_gpr(self, a, b):
        name_a = REG.get(self.tr.md.reg_name(a))
        name_b = REG.get(self.tr.md.reg_name(b))
        return name_a and name_b and name_a[0] == name_b[0]
