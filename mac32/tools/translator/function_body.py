"""Which instructions a function has, and where its switch jumps go.

A function is the symbol range [start, end) the image gives it. Its instructions are found by following the flow
from its start and from its C++ landing pads (which only the unwinder reaches). Two kinds of switch are followed:
  - jmp [index*4 + table], the table holding absolute addresses;
  - the PIC switch of Mach-O i386 code: mov R,[T + index*4 (+d)] ; add R,B ; jmp R, where B holds the address of
    a 'pop B' (the call/pop idiom) and the table holds offsets from B. Added for BioShock Infinite (the Wwise audio
    thread).
"""
import capstone as cs
from capstone import x86 as X

from .registers import ends_flow

MAX_INSTRUCTION_BYTES = 16
MAX_TABLE_ENTRIES = 4096
ADDRESS_MASK = 0xFFFFFFFF
# how far before a switch jump its parts are looked for, in bytes
ABSOLUTE_GUARD_WINDOW = 40
PIC_SWITCH_WINDOW = 64
PIC_TABLE_LEA_WINDOW = 48
# ... and in instructions
GUARD_LOOKBACK = 5
PIC_UNRELATED_BETWEEN = 4
PIC_BASE_RELOAD_LOOKBACK = 12
PIC_GUARD_LOOKBACK = 10
STACK_BASES = (X.X86_REG_EBP, X.X86_REG_ESP)


def writes_register(instruction, reg):
    operands = instruction.operands
    return bool(operands) and operands[0].type == X.X86_OP_REG and operands[0].reg == reg


def moves_into(instruction, reg):
    """A mov or lea that sets reg."""
    return writes_register(instruction, reg) and instruction.mnemonic in ("mov", "lea")


def offset_from(instruction, base):
    """d when the instruction is lea R,[base + d], else None."""
    source = instruction.operands[1]
    if instruction.mnemonic == "lea" and source.type == X.X86_OP_MEM and source.mem.base == base \
            and not source.mem.index:
        return source.mem.disp
    return None


def is_stack_slot(op):
    return op.type == X.X86_OP_MEM and not op.mem.index and op.mem.base in STACK_BASES


def stores_register_to(instruction, slot):
    """mov [slot], reg: a register stored to the same stack slot as the memory operand `slot`."""
    if instruction.mnemonic != "mov" or len(instruction.operands) != 2:
        return False
    destination, source = instruction.operands
    return destination.type == X.X86_OP_MEM and destination.mem.base == slot.mem.base \
        and destination.mem.disp == slot.mem.disp and not destination.mem.index and source.type == X.X86_OP_REG


def guard_limit(instructions, k, reg):
    """The number of table entries a 'cmp reg, N' among the few instructions before instructions[k] allows."""
    for j in range(k - 1, max(-1, k - 1 - GUARD_LOOKBACK), -1):
        previous = instructions[j]
        if previous.mnemonic == "cmp" and len(previous.operands) == 2 and previous.operands[1].type == X.X86_OP_IMM \
                and previous.operands[0].type == X.X86_OP_REG and previous.operands[0].reg == reg:
            return previous.operands[1].imm + 1
    return None


def by_address(instruction):
    return instruction.address


def decoded_between(seen, low, high):
    """The instructions decoded so far in [low, high), in address order."""
    return sorted((instruction for instruction in seen.values() if instruction and low <= instruction.address < high),
                  key=by_address)


class FunctionBody:
    def decode(self, address):
        if not (self.addr <= address < self.end):
            return None
        offset = address - self.addr
        return next(self.tr.md.disasm(self.code[offset:offset + MAX_INSTRUCTION_BYTES], address, 1), None)

    def in_function(self, address):
        return self.addr <= address < self.end

    def descend(self):
        """The function's instructions in address order. Sets self.tables (switch jump address -> (targets, index
        register, None for a PIC switch)) and self.bad_decode (addresses the flow reached that don't decode)."""
        seen = {}   # address -> instruction, None where it doesn't decode
        work = [self.addr] + list(self.landing_pads)
        self.tables = {}
        while work:
            address = work.pop()
            while address not in seen:
                instruction = self.decode(address)
                if instruction is None:
                    seen[address] = None
                    break
                seen[address] = instruction
                work.extend(self.branch_targets(instruction, seen))
                if ends_flow(instruction.mnemonic):
                    break
                address = instruction.address + instruction.size
        instructions = sorted((instruction for instruction in seen.values() if instruction), key=by_address)
        self.trim_absolute_tables(instructions)
        self.bad_decode = [address for address, instruction in seen.items() if instruction is None]
        return instructions

    def branch_targets(self, instruction, seen):
        """Where the flow can go from a branch, inside this function. Records switch tables in self.tables."""
        targets = []
        operands = instruction.operands
        if instruction.group(cs.CS_GRP_JUMP) and operands and operands[0].type == X.X86_OP_IMM:
            if self.in_function(operands[0].imm):
                targets.append(operands[0].imm)
        if instruction.mnemonic == "jmp" and operands and operands[0].type == X.X86_OP_MEM:
            mem = operands[0].mem
            if not mem.base and mem.index and mem.scale == 4:
                table = self.absolute_table(instruction, seen)
                self.tables[instruction.address] = (table, mem.index)
                targets.extend(table)
        if instruction.mnemonic == "jmp" and operands and operands[0].type == X.X86_OP_REG:
            table = self.pic_table(instruction, seen)
            if table:
                self.tables[instruction.address] = (table, None)
                targets.extend(table)
        return targets

    def absolute_table(self, jump, seen):
        """jmp [index*4 + table]: the entries, while they point into this function, up to what a guarding cmp
        allows."""
        mem = jump.operands[0].mem
        before = decoded_between(seen, jump.address - ABSOLUTE_GUARD_WINDOW, jump.address)
        limit = guard_limit(before, len(before), mem.index) or MAX_TABLE_ENTRIES
        table = []
        entry = mem.disp
        while len(table) < limit:
            target = int.from_bytes(self.img.read(entry, 4), "little")
            if not self.in_function(target):
                break
            table.append(target)
            entry += 4
        return table

    def trim_absolute_tables(self, instructions):
        """Cut each absolute table to its guarding cmp, found again now that the instructions are in address order
        (a PIC table has no index register to look for)."""
        for k, instruction in enumerate(instructions):
            if instruction.address not in self.tables:
                continue
            table, index_register = self.tables[instruction.address]
            limit = guard_limit(instructions, k, index_register)
            if limit:
                self.tables[instruction.address] = (table[:limit], index_register)

    # ---------- PIC switches ----------

    def pic_table(self, jump, seen):
        """jmp R after mov R,[T + X*4 (+d)] ; add R,B: the table entries plus the PIC base, while they point into
        this function, or None. Each pop of B (or of a register B was reloaded from) is a candidate base, and so
        is the function's start (some functions compute it as their PIC base); the longest valid table wins."""
        parts = self.pic_switch_parts(jump, seen)
        if parts is None:
            return None
        load, base_register, before = parts
        table_index = load.operands[1].mem
        registers = self.pic_base_registers(base_register, before, seen)
        bases = {self.addr}
        for instruction in seen.values():
            if instruction and instruction.mnemonic == "pop" and instruction.operands \
                    and instruction.operands[0].type == X.X86_OP_REG and instruction.operands[0].reg in registers:
                bases.add(instruction.address)
        bases = sorted(bases)
        limit = self.pic_guard_limit(before)
        if table_index.base != base_register:
            offsets = self.pic_table_offsets(load, seen, base_register)
        else:
            offsets = []
        best = []
        for base in bases:
            for table_address in self.pic_table_candidates(base, table_index, base_register, offsets, seen):
                table = self.read_pic_table(base, table_address, limit)
                if limit is not None and len(table) < limit:
                    continue   # a guarded switch: the whole table must be valid
                if len(table) > len(best):
                    best = table
        return best or None

    def pic_switch_parts(self, jump, seen):
        """(the load, the base register B, the instructions before the jump up to the add) of
        mov R,[T + X*4 (+d)] ; add R,B ; jmp R, or None."""
        target_register = jump.operands[0].reg
        before = decoded_between(seen, jump.address - PIC_SWITCH_WINDOW, jump.address)
        if len(before) < 2:
            return None
        # skip unrelated instructions between "add R,B" and "jmp R" (e.g. an SSE load)
        k = len(before) - 1
        while k > 0 and len(before) - k <= PIC_UNRELATED_BETWEEN and not writes_register(before[k], target_register):
            k -= 1
        if k < 1:
            return None
        add, load = before[k], before[k - 1]
        if not (add.mnemonic == "add" and len(add.operands) == 2 and add.operands[0].type == X.X86_OP_REG
                and add.operands[0].reg == target_register and add.operands[1].type == X.X86_OP_REG):
            return None
        if not (load.mnemonic == "mov" and len(load.operands) == 2 and load.operands[0].type == X.X86_OP_REG
                and load.operands[0].reg == target_register and load.operands[1].type == X.X86_OP_MEM
                and load.operands[1].mem.scale == 4 and load.operands[1].mem.index):
            return None
        return load, add.operands[1].reg, before[:k + 1]

    @staticmethod
    def pic_base_registers(base_register, before, seen):
        """B, plus the registers stored to the stack slot B was reloaded from (mov B,[ebp-k]) just before the
        load."""
        registers = {base_register}
        for previous in reversed(before[:-2][-PIC_BASE_RELOAD_LOOKBACK:]):
            if previous.mnemonic == "mov" and len(previous.operands) == 2 \
                    and previous.operands[0].type == X.X86_OP_REG \
                    and previous.operands[0].reg == base_register:
                source = previous.operands[1]
                if is_stack_slot(source):
                    for store in seen.values():
                        if store and stores_register_to(store, source):
                            registers.add(store.operands[1].reg)
                break
        return registers

    @staticmethod
    def pic_guard_limit(before):
        """The number of entries a cmp just before the switch allows, or None (also for an implausible one)."""
        for previous in reversed(before[-PIC_GUARD_LOOKBACK:]):
            if previous.mnemonic == "cmp" and len(previous.operands) == 2 and previous.operands[1].type == X.X86_OP_IMM:
                limit = (previous.operands[1].imm & ADDRESS_MASK) + 1
                if limit > MAX_TABLE_ENTRIES:
                    return None
                return limit
        return None

    @staticmethod
    def pic_table_candidates(base, table_index, base_register, offsets, seen):
        """The addresses the table may start at, for one PIC base. Offsets found from this jump's own data flow
        pin the table down; without them, every lea R,[B + d] in the function proposes one."""
        candidates = set()
        if table_index.base == base_register:
            candidates.add((base + table_index.disp) & ADDRESS_MASK)
        if offsets:
            return set((base + offset + table_index.disp) & ADDRESS_MASK for offset in offsets)
        for instruction in seen.values():
            if instruction and instruction.mnemonic == "lea" and len(instruction.operands) == 2 \
                    and instruction.operands[1].type == X.X86_OP_MEM \
                    and instruction.operands[1].mem.base == base_register and not instruction.operands[1].mem.index:
                candidates.add((base + instruction.operands[1].mem.disp + table_index.disp) & ADDRESS_MASK)
        return candidates

    def read_pic_table(self, base, table_address, limit):
        table = []
        for entry in range(limit or MAX_TABLE_ENTRIES):
            try:
                offset = int.from_bytes(self.img.read(table_address + 4 * entry, 4), "little")
            except Exception:
                break
            target = (base + offset) & ADDRESS_MASK
            if not self.in_function(target):
                break
            table.append(target)
        return table

    def pic_table_offsets(self, load, seen, base_register):
        """Follow the table register T of mov R,[T + X*4] back to the lea T,[B + d] that set it, directly or
        through a stack slot. The d values found; empty if the data flow isn't recognised."""
        table_register = load.operands[1].mem.base
        if not table_register:
            return []
        decoded = sorted((instruction for instruction in seen.values() if instruction), key=by_address)
        for previous in reversed(self.within_lea_window(decoded, load.address)):
            if not moves_into(previous, table_register):
                continue
            if previous.mnemonic == "lea":
                offset = offset_from(previous, base_register)
                return [offset] if offset is not None else []
            source = previous.operands[1]
            if not is_stack_slot(source):
                return []
            offsets = []
            for store in decoded:   # every store to that same stack slot
                if stores_register_to(store, source):
                    offset = self.lea_offset(decoded, store.operands[1].reg, store.address, base_register)
                    if offset is not None:
                        offsets.append(offset)
            return offsets
        return []

    def lea_offset(self, decoded, reg, address, base_register):
        """d of the lea reg,[B + d] that last set reg before address (close before it), or None."""
        for previous in reversed(self.within_lea_window(decoded, address)):
            if moves_into(previous, reg):
                return offset_from(previous, base_register)
        return None

    @staticmethod
    def within_lea_window(decoded, address):
        window_start = address - PIC_TABLE_LEA_WINDOW
        return [instruction for instruction in decoded if window_start <= instruction.address < address]
