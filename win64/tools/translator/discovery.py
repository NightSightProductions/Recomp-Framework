"""Which functions a PE image has, and the address ranges of each.

The starts come from the .pdata (unwind) table, the entry point and exports, then from what the code refers to:
call and jump targets, rip-relative lea targets, code pointers in relocated data, the continuations of setjmp
calls and of C++ catch blocks. Leaf functions have no .pdata entry, so their code is scanned too, until no new
starts appear. Each function's region runs over its .pdata range (with any chained parts), or for a leaf function
up to the next known start.
"""
import bisect
import collections
import re
import struct

import capstone as cs

from pe import PE

from . import eh4
from .registers import REG

RIP_RELATIVE = re.compile(r"\[rip ([+-]) (0x[0-9a-f]+|\d+)\]")
SETJMP_IMPORTS = ("__intrinsic_setjmp", "_setjmp", "setjmp")
INT3 = 0xCC
RET = 0xC3
# MSVC C++ exception data (__CxxFrameHandler3): the FuncInfo magic numbers, and sanity limits on its counts
FUNC_INFO_MAGIC_FIRST = 0x19930520
FUNC_INFO_MAGIC_LAST = 0x19930522
MAX_TRY_BLOCKS = 100000
MAX_CATCHES = 1000
TRY_BLOCK_ENTRY_SIZE = 20
HANDLER_ENTRY_SIZE = 20
# mnemonics (prefixes) after which straight-line code doesn't continue
TERMINATORS = ("ret", "jmp", "int3", "ud2", "hlt", "bnd ")
# an MSVC jump-table load: mov r32, [B + idx*4 + rva]
JUMP_TABLE_LOAD = re.compile(r"\[\w+ \+ \w+\*4 \+ (0x[0-9a-f]+)\]")
# any table a function's dispatch code names: [base + index*4 + rva], or the byte table of a two-level switch,
# [base + index + rva]
ANY_TABLE_LOAD = re.compile(r"\[\w+ \+ \w+(?:\*[1248])? \+ (0x[0-9a-f]+)\]")


def lea_target(address, size, op_str):
    """The address a rip-relative operand refers to, else None."""
    match = RIP_RELATIVE.search(op_str)
    if not match:
        return None
    displacement = int(match.group(2), 0)
    if match.group(1) == "-":
        displacement = -displacement
    return address + size + displacement


def table_after(address, mnemonic, op_str, base, end):
    """The switch table an instruction of a function's dispatch code loads from, when it lies between the instruction
    and end, else None. MSVC puts a function's tables after its code."""
    if mnemonic not in ("mov", "movsxd", "movzx"):
        return None
    load = ANY_TABLE_LOAD.search(op_str)
    if not load:
        return None
    table = base + int(load.group(1), 16)
    return table if address < table < end else None


def direct_target(mnemonic, op_str):
    """The target of a call or jump to a constant address, else None."""
    if op_str.startswith("0x") and (mnemonic == "call" or mnemonic[0] == "j"):
        return int(op_str, 16)
    return None


class PdataRanges:
    """The address ranges .pdata covers (including chained parts): known code of functions with unwind data."""

    def __init__(self, pdata):
        self.ranges = sorted((start, end) for start, (end, _unwind) in pdata.items())
        self.starts = [start for start, _end in self.ranges]

    def contains(self, address):
        k = bisect.bisect_right(self.starts, address) - 1
        return k >= 0 and self.ranges[k][0] <= address < self.ranges[k][1]

    def next_start(self, address, default):
        """The first range start after address, or default."""
        k = bisect.bisect_right(self.starts, address)
        if k < len(self.starts):
            return self.starts[k]
        return default


class Translator:
    def __init__(self, path, base=None, v8_builtins=None):
        self.pe = PE(path, base)
        self.md = cs.Cs(cs.CS_ARCH_X86, cs.CS_MODE_64)
        self.md.detail = True
        self.unsupported = collections.Counter()
        self.imports_used = set()
        self.noreturn = set()
        # V8's builtins (machine code V8 generated, kept in the image): start -> end of each
        self.builtins = {}
        self.builtin_starts = []
        self.builtin_entries = set()   # where code outside a builtin branches into its middle
        self.carry_flags = False   # --carry-flags (carried_flags.py)
        self.find_live_registers = False   # --live-registers (live_registers.py)
        self.flag_reading_entries = {}   # function start -> whether it reads flags a jump carries (carried_flags.py)
        if v8_builtins:
            self.use_v8_builtins(v8_builtins)
        self.discover()

    def use_v8_builtins(self, path):
        """Reads the builtins' ranges (v8_builtins.py writes them: "rva length" lines, hex) and makes each one
        function. V8's .pdata for them doesn't follow MSVC's: a builtin is several ranges, with code between them
        that no range covers, and some ranges begin on the padding before it. So their .pdata entries are replaced
        by one range for each builtin."""
        pe = self.pe
        for line in open(path):
            fields = line.split("#")[0].split()
            if fields:
                start = pe.base + int(fields[0], 16)
                self.builtins[start] = start + int(fields[1], 16)
        self.builtin_starts = sorted(self.builtins)
        replaced = [start for start, (end, _unwind) in pe.pdata.items() if self.builtin_overlapping(start, end)]
        for start in replaced:
            del pe.pdata[start]
            pe.handler.pop(start, None)
            pe.chain_parent.pop(start, None)
        for start, end in self.builtins.items():
            pe.pdata[start] = (end, 0)
        pe.func_starts = sorted(start for start in pe.pdata if start not in pe.chain_parent)
        print("V8 builtins: %d, in place of %d .pdata ranges" % (len(self.builtins), len(replaced)))

    def unreachable_builtin_blocks(self, code, sweep):
        """Code in a builtin that no branch in it reaches. V8 jumps there from elsewhere at run time: to an exception
        handler (JSEntry's) or a case of a jump table. Each becomes an entry."""
        pe = self.pe
        entries = set()
        for start, end in self.builtins.items():
            body = code[start - pe.text_lo:end - pe.text_lo]
            instructions = list(sweep.disasm_lite(body, start))
            targets = {direct_target(mnemonic, op_str) for _address, _size, mnemonic, op_str in instructions}
            for (_address, _size, mnemonic, _op_str), (following, _following_size, following_mnemonic, _following_op) \
                    in zip(instructions, instructions[1:]):
                ends_block = mnemonic == "jmp" or mnemonic.startswith("ret")
                if ends_block and following not in targets and following_mnemonic not in ("int3", "nop"):
                    entries.add(following)
        print("V8 builtin code no branch reaches: %d blocks" % len(entries))
        return entries

    def builtin_overlapping(self, start, end):
        """Whether [start, end) shares code with a builtin."""
        k = bisect.bisect_right(self.builtin_starts, end - 1) - 1
        return k >= 0 and self.builtins[self.builtin_starts[k]] > start

    def builtin_containing(self, address):
        """The start of the builtin whose code holds address, or None."""
        k = bisect.bisect_right(self.builtin_starts, address) - 1
        if k >= 0 and address < self.builtins[self.builtin_starts[k]]:
            return self.builtin_starts[k]
        return None

    def discover(self):
        """Sets self.funcs (the sorted function starts), self.funcs_set and self.regions (start -> [(low, high)])."""
        pe = self.pe
        code = pe.read_code()
        sweep = cs.Cs(cs.CS_ARCH_X86, cs.CS_MODE_64)   # without operand details: fast linear sweeps
        covered = PdataRanges(pe.pdata)
        starts = set(pe.func_starts) | {pe.entry} | {address for address in pe.exports.values() if pe.is_code(address)}
        for target in self.pdata_targets(code, sweep):
            if self.can_start(target, covered):
                starts.add(target)
            elif self.builtin_containing(target) not in (None, target) and pe.is_code(target):
                self.builtin_entries.add(target)
        self.builtin_entries |= self.unreachable_builtin_blocks(code, sweep)
        starts |= self.builtin_entries
        self.setjmp_conts = set()
        self.setjmp_thunks = set()
        self.find_setjmp_continuations(code, starts)
        if self.setjmp_conts:
            print("setjmp continuations: %d" % len(self.setjmp_conts))
        self.eh_sites = set()
        self.eh_conts = set()
        self.find_catch_continuations(code, sweep, starts)
        if self.eh_sites:
            print("catching functions: %d, catch continuations: %d" % (len(self.eh_sites), len(self.eh_conts)))
        for slot in pe.relocs:
            try:
                pointer = struct.unpack("<Q", pe.read(slot, 8))[0]
            except KeyError:
                continue
            if self.can_start(pointer, covered):
                starts.add(pointer)
        self.scan_leaf_functions(code, sweep, covered, starts)
        starts = {start for start in starts if start not in pe.chain_parent}
        starts = self.drop_mid_instruction_starts(sweep, starts)
        self.funcs = sorted(starts)
        functions = set(self.funcs)
        chained_parts = collections.defaultdict(list)
        for part, parent in pe.chain_parent.items():
            chained_parts[parent].append((part, pe.pdata[part][0]))
        self.regions = self.function_regions(covered, chained_parts)
        self.widen_continuation_regions(chained_parts)
        self.funcs_set = functions
        extra = len(self.funcs) - len(set(pe.func_starts) & functions)
        print("functions: %d (pdata %d, extra %d)" % (len(self.funcs), len(pe.func_starts), extra))

    def can_start(self, address, covered):
        """Whether a referenced address can be a function start: code, and not inside a .pdata function unless it
        starts one."""
        return self.pe.is_code(address) and (address in self.pe.pdata or not covered.contains(address))

    def pdata_targets(self, code, sweep):
        """What the .pdata functions refer to outside themselves: lea targets, calls, and tail jumps."""
        pe = self.pe
        targets = set()
        for start, (end, _unwind) in pe.pdata.items():
            body = code[start - pe.text_lo:end - pe.text_lo]
            # A function's range includes its switch tables (MSVC puts them after the code, inside the .pdata range).
            # Swept as code, table bytes decode to branches with arbitrary targets, and one that happens to land on an
            # instruction boundary of a neighbouring leaf function would become a start that cuts that function in
            # two. So the sweep stops at the first table the function's own dispatch code names.
            code_end = end
            for address, size, mnemonic, op_str in sweep.disasm_lite(body, start):
                if address >= code_end:
                    break
                code_end = table_after(address, mnemonic, op_str, pe.base, code_end) or code_end
                if mnemonic == "lea":
                    target = lea_target(address, size, op_str)
                    if target is not None and not (start <= target < end):
                        targets.add(target)
                    continue
                target = direct_target(mnemonic, op_str)
                if target is not None and (mnemonic == "call" or not (start <= target < end)):
                    targets.add(target)
        return targets

    def find_setjmp_continuations(self, code, starts):
        """longjmp (runtime) re-enters the guest at the instruction after `call setjmp`, so each such return address
        becomes a function of its own (the containing function also keeps that code inline).

        A byte scan: the import thunks (jmp [slot]) have no .pdata, so a per-function sweep would not see them."""
        pe = self.pe
        slots = {slot for slot, name in pe.iat.items() if name.split("!")[-1] in SETJMP_IMPORTS}
        for i in range(len(code) - 6):
            if code[i] == 0xFF and code[i + 1] == 0x25:   # jmp qword ptr [rip + disp32]
                slot = pe.text_lo + i + 6 + struct.unpack_from("<i", code, i + 2)[0]
                if slot in slots:
                    self.setjmp_thunks.add(pe.text_lo + i)
        for i in range(len(code) - 5):
            if code[i] == 0xE8:   # call rel32
                return_address = pe.text_lo + i + 5
                target = return_address + struct.unpack_from("<i", code, i + 1)[0]
                if target in self.setjmp_thunks:
                    starts.add(return_address)
                    self.setjmp_conts.add(return_address)
            elif code[i] == 0xFF and code[i + 1] == 0x15:   # call qword ptr [rip + disp32]
                return_address = pe.text_lo + i + 6
                slot = return_address + struct.unpack_from("<i", code, i + 2)[0]
                if slot in slots:
                    starts.add(return_address)
                    self.setjmp_conts.add(return_address)

    def find_catch_continuations(self, code, sweep, starts):
        """C++ catch: a function with a __CxxFrameHandler3 try block keeps a host jmp_buf for its frame (rt_eh_site),
        and the address each catch block (a funclet) returns, where the function goes on after the catch, becomes a
        function of its own that the runtime enters there (runtime/cxxeh.c).

        A catch funclet returns that address in rax: lea rax, [rip + continuation]."""
        pe = self.pe

        def read(layout, address):
            return struct.unpack(layout, pe.read(address, struct.calcsize(layout)))

        for function, (_handler, handler_data) in pe.handler.items():
            try:
                func_info = pe.base + read("<I", handler_data)[0]
                magic, _max_state, _unwind_map, try_blocks, try_block_map = read("<IiIII", func_info)
            except KeyError:
                continue
            if not (FUNC_INFO_MAGIC_FIRST <= magic <= FUNC_INFO_MAGIC_LAST):
                self.find_compressed_catch_continuations(function, func_info, starts)
                continue
            if not (0 < try_blocks < MAX_TRY_BLOCKS):
                continue
            self.eh_sites.add(function)
            for t in range(try_blocks):
                entry = pe.base + try_block_map + TRY_BLOCK_ENTRY_SIZE * t
                _try_low, _try_high, _catch_high, catches, handler_array = read("<iiiII", entry)
                for k in range(min(catches, MAX_CATCHES)):
                    handler_entry = pe.base + handler_array + HANDLER_ENTRY_SIZE * k
                    _adjectives, _type, _catch_object, handler_address, _frame = read("<IIiII", handler_entry)
                    funclet = pe.base + handler_address
                    if funclet not in pe.pdata:
                        continue
                    funclet_end = pe.pdata[funclet][0]
                    body = code[funclet - pe.text_lo:funclet_end - pe.text_lo]
                    for address, size, mnemonic, op_str in sweep.disasm_lite(body, funclet):
                        if mnemonic == "lea" and op_str.startswith("rax,"):
                            continuation = lea_target(address, size, op_str)
                            if continuation is not None and pe.is_code(continuation) \
                                    and not (funclet <= continuation < funclet_end):
                                starts.add(continuation)
                                self.eh_conts.add(continuation)

    def find_compressed_catch_continuations(self, function, func_info, starts):
        """The same for a function with __CxxFrameHandler4's tables (eh4.py), where each catch clause lists the
        addresses the function goes on at; its catch block returns the index of one."""
        try:
            clauses = eh4.catch_clauses(self.pe, function, func_info)
        except eh4.NotTables:
            return   # the function's handler isn't the C++ one
        if not clauses:
            return
        self.eh_sites.add(function)
        for _funclet, continuations in clauses:
            for continuation in continuations:
                starts.add(continuation)
                self.eh_conts.add(continuation)

    def scan_leaf_functions(self, code, sweep, covered, starts):
        """Leaf functions (no .pdata) are scanned for what they refer to too, until no new starts appear.

        A leaf is scanned again when a start found later cuts its region shorter: branches that were inside it may
        now leave it (a shared "add rax, 0x40; ret" tail found from elsewhere splits a function whose jne still
        targets its own end)."""
        pe = self.pe
        scanned = {}   # start: the end it was scanned up to
        while True:
            ordered = sorted(starts)
            new = set()
            for k, start in enumerate(ordered):
                if start in pe.pdata or not pe.is_code(start):
                    continue
                if k + 1 < len(ordered):
                    next_start = ordered[k + 1]
                else:
                    next_start = pe.text_hi
                end = min(next_start, covered.next_start(start, pe.text_hi), pe.code_end(start))
                if scanned.get(start) == end:
                    continue
                scanned[start] = end
                new |= self.leaf_targets(code, sweep, covered, starts, start, end)
            if not new:
                break
            starts |= new

    def leaf_targets(self, code, sweep, covered, starts, start, end):
        """The new starts a leaf function at start (up to end, the next known start) refers to."""
        pe = self.pe
        targets = set()
        padding = end   # where the int3 padding after the function starts
        jumps = []
        body = code[start - pe.text_lo:end - pe.text_lo]
        # Like the .pdata functions' sweep (pdata_targets), this one stops at the function's own switch table: swept as
        # code, a table whose entries end in 0x70..0x7f reads as conditional jumps, and a "start" made up from one can
        # run across the next function's real start, which drop_mid_instruction_starts then drops.
        code_end = end
        for address, size, mnemonic, op_str in sweep.disasm_lite(body, start):
            if address >= code_end:
                break
            code_end = table_after(address, mnemonic, op_str, pe.base, code_end) or code_end
            if mnemonic == "lea":
                target = lea_target(address, size, op_str)
                if target is None:
                    continue
                # end is only the next *known* start, so a target inside [start, end) may still be another
                # function: take it when it sits on a boundary (after int3 padding or a ret)
                on_boundary = start < target < end and code[target - pe.text_lo - 1] in (INT3, RET)
                if (not (start <= target < end) or on_boundary) and self.new_start(target, starts, covered):
                    targets.add(target)
                continue
            target = direct_target(mnemonic, op_str)
            if target is not None:
                leaves = not (start <= target < end)
                if (mnemonic == "call" or leaves) and self.new_start(target, starts, covered):
                    targets.add(target)
                elif mnemonic[0] == "j" and leaves and self.inside_another_function(target, starts, covered):
                    # a jump into the middle of another function (hand-written code sharing blocks, Oodle): entered
                    # there, with the containing function's whole range, like a catch continuation
                    targets.add(target)
                    self.eh_conts.add(target)
                elif mnemonic == "jmp":
                    jumps.append(target)
            if mnemonic == "int3":
                padding = address
                break
        # a jump past the int3 padding that ends this function is a tail call into the next one (thunks that adjust
        # an argument and jump to a neighbour), not a branch inside it
        for target in jumps:
            if padding <= target < end and pe.is_code(target) and target not in starts \
                    and not covered.contains(target):
                targets.add(target)
        return targets

    def new_start(self, address, starts, covered):
        return address not in starts and self.can_start(address, covered)

    def inside_another_function(self, address, starts, covered):
        """Whether the address is code in the middle of a .pdata function, and not a start already."""
        pe = self.pe
        return pe.is_code(address) and address not in starts and covered.contains(address) \
            and address not in pe.pdata

    def drop_mid_instruction_starts(self, sweep, starts):
        """Scanning junk (padding, embedded data) can yield "starts" in the middle of a real instruction. Such a start
        would cut the previous function's region short (even to nothing), so drop any non-.pdata start that the
        straight-line code of the last start kept runs across."""
        while True:
            ordered = sorted(starts)
            drop = set()
            # Each start is judged against the last start kept, not the one just before it: that one may be junk
            # itself, and decoding from it would land across a real instruction boundary (1416f88d8 dropped
            # 1416f88dd, a real target, and was dropped only later itself).
            kept = ordered[0] if ordered else 0
            for start in ordered[1:]:
                if start in self.pe.pdata:
                    kept = start
                    continue
                if self.runs_across(sweep, kept, start):
                    drop.add(start)
                else:
                    kept = start
            if not drop:
                break
            dropped = " ".join("%x" % start for start in sorted(drop))
            print("dropped %d mid-instruction starts: %s" % (len(drop), dropped))
            starts -= drop
        return starts

    def runs_across(self, sweep, start, next_start):
        """Whether the straight-line code from start has an instruction that spans next_start."""
        end_of_last = start
        in_cases = False
        table = None
        for address, size, mnemonic, op_str in sweep.disasm_lite(self.pe.read(start, next_start - start + 16), start):
            if address >= next_start:
                break
            if in_cases and (mnemonic == "nop" or (table is not None and address >= table)):
                return False   # padding, or the jump table (data) after the case blocks
            end_of_last = address + size
            if mnemonic in ("mov", "movsxd"):
                table_load = JUMP_TABLE_LOAD.search(op_str)
                if table_load:
                    table = self.pe.base + int(table_load.group(1), 16)
            if mnemonic.startswith(TERMINATORS):
                # an MSVC switch dispatch (mov r32,[B+idx*4+rva]; add r,B; jmp r) is followed by its case blocks,
                # which often end in tail jumps or rets themselves: keep sweeping them, up to the table
                if mnemonic == "jmp" and op_str in REG and table is not None and table > address:
                    in_cases = True
                    continue
                if in_cases and mnemonic in ("jmp", "ret"):
                    continue
                return False
        return end_of_last > next_start

    def function_regions(self, covered, chained_parts):
        """.pdata functions use their exact range (and chained parts); others run to the next start."""
        pe = self.pe
        regions = {}
        for k, start in enumerate(self.funcs):
            if k + 1 < len(self.funcs):
                next_start = self.funcs[k + 1]
            else:
                next_start = pe.text_hi
            next_start = min(next_start, pe.code_end(start))
            if start in pe.pdata:
                pdata_end = pe.pdata[start][0]
                if pdata_end > start:
                    end = min(pdata_end, next_start)
                else:
                    end = next_start
                regions[start] = [(start, end)] + chained_parts.get(start, [])
            else:
                # leaf function without unwind data: until the next known start or covered range
                cap = min(covered.next_start(start, pe.text_hi), pe.code_end(start))
                regions[start] = [(start, min(next_start, cap))]
        return regions

    def widen_continuation_regions(self, chained_parts):
        """A setjmp or catch continuation (or an entry into a V8 builtin's middle) is entered mid-function and
        branches anywhere in it (loops back to before itself): give it the whole range of the function that contains
        it. (The continuation's own start must not cut the containing function's region short either.)"""
        pe = self.pe
        continuations = self.setjmp_conts | self.eh_conts | self.builtin_entries
        if not continuations:
            return
        pdata_starts = sorted(pe.pdata)
        for continuation in continuations:
            k = bisect.bisect_right(pdata_starts, continuation) - 1
            if k < 0 or not (pdata_starts[k] <= continuation < pe.pdata[pdata_starts[k]][0]):
                continue
            # a catch continuation may sit in a cold (chained) part
            function = pe.chain_parent.get(pdata_starts[k], pdata_starts[k])
            if function == continuation:
                continue
            whole = [(function, pe.pdata[function][0])] + chained_parts.get(function, [])
            self.regions[function] = whole
            self.regions[continuation] = list(whole)
