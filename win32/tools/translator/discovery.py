"""Which functions an i386 PE image has.

There is no .pdata and (MSVC /FIXED) no relocations, so the starts come from the entry point, code pointers in the
data sections (vtables, callback tables), and then, following each function's flow, its direct call targets and
the code addresses in its immediates. A code pointer counts when it sits on a function boundary: 16-byte aligned after
int3/ret padding, MSVC's function alignment, which data never mimics by chance, or right after a ret or jmp in packed
CRT code. That last kind is weaker evidence: such a "weak" start gets a function, but never ends another function's
body (it might be mid-instruction there).
"""
import bisect
import collections
import re
import struct

import capstone as cs

from pe32 import PE32

from . import options
from .registers import NORETURN_IMPORTS

INT3 = 0xCC
RET = 0xC3
RET_IMM16 = 0xC2
NOP = 0x90
JMP_REL32 = 0xE9
FUNCTION_ALIGNMENT = 16
IMAGE_SCN_MEM_EXECUTE = 0x20000000
NOT_DATA_SECTIONS = (".rsrc", ".reloc", ".bind")
MAX_INSTRUCTION_BYTES = 16
# a jump table's entries are followed while they look like code near the jump
MAX_TABLE_ENTRIES = 1024
MAX_TABLE_DISTANCE = 0x40000
JUMP_TABLE = re.compile(r"\*\s*4\s*\+\s*0x([0-9a-f]+)\]")
# a code address in an instruction's operands
IMMEDIATE = re.compile(r"0x([0-9a-f]{6,8})\b")
FLOW_ENDS = ("ret", "retf", "jmp", "int3", "ud2", "hlt")
# --discover2: a ret imm16 pops a small multiple of 4 bytes (stdcall arguments)
MAX_RET_IMM16 = 0x100
# --discover2: the multi-byte no-ops MSVC (and hand-written assembly such as Bink's) pad function ends with up to the
# next 16-byte boundary: lea esp,[esp+0] (7 and 4 bytes), lea ebx,[ebx+0], lea ecx,[ecx+0], lea esi,[esi+0],
# lea eax,[eax+0], mov edi,edi, nop
PADDING = (b"\x8d\xa4\x24\x00\x00\x00\x00", b"\x8d\x9b\x00\x00\x00\x00", b"\x8d\x64\x24\x00", b"\x8d\x49\x00",
           b"\x8d\x76\x00", b"\x8d\x40\x00", b"\x8b\xff", b"\x90")
# --cxx-eh: MSVC's FuncInfo magic numbers, and sanity limits on its counts
FUNC_INFO_MAGIC = range(0x19930520, 0x19930523)
MAX_EH_STATES = 4096
MAX_TRY_BLOCKS = 512
MAX_CATCHES = 64
MAX_CATCH_HANDLER_BYTES = 2048
MOV_EAX_IMM32 = 0xB8
# the EH handler stub "mov eax, offset FuncInfo; jmp __CxxFrameHandler" can start up to this many bytes before its mov
# (cookie checks)
MAX_EH_STUB_PREFIX = 32


class Boundaries:
    """Whether an address can start a function, from the bytes before it. Records the weak starts in self.weak."""

    def __init__(self, pe, sweep):
        self.pe = pe
        self.sweep = sweep
        self.code = {address: pe.read(address, size) for _, address, size, _, _, _ in pe.code}
        self.weak = set()

    def byte_at(self, address):
        for start, data in self.code.items():
            if start <= address < start + len(data):
                return data[address - start]
        return None

    def after_flow_end(self, address):
        """Whether the instruction that ends exactly at address is a ret, a jmp (any form) or int3."""
        for length in range(2, 8):
            try:
                data = self.pe.read(address - length, length)
            except (KeyError, StopIteration):
                continue
            instruction = next(self.sweep.disasm_lite(data, address - length, 1), None)
            if instruction is None or instruction[1] != length:
                continue
            mnemonic = instruction[2]
            if mnemonic.startswith("ret") or mnemonic == "jmp" or mnemonic == "int3":
                if options.DISCOVER2 and length == 3 and mnemonic.startswith("ret") and not self.after_ret_imm16(address):
                    continue
                return True
        return False

    def after_ret_imm16(self, address):
        """Whether the 3 bytes before address are a believable ret imm16: C2 and a small multiple of 4. A lone 0xC2
        there is usually a ModRM byte (83 C2 28 4B is add edx, 0x28; dec ebx, not "ret 0x4b28")."""
        if self.byte_at(address - 3) != RET_IMM16:
            return False
        popped = self.byte_at(address - 2) | self.byte_at(address - 1) << 8
        return popped % 4 == 0 and popped <= MAX_RET_IMM16

    def ret_imm16_before(self, address):
        """A ret imm16 ends right before address: any C2 byte there, or with --discover2 a believable one."""
        if options.DISCOVER2:
            return self.after_ret_imm16(address)
        return self.byte_at(address - 3) == RET_IMM16

    def after_padding(self, address):
        """--discover2: whether address follows a run of multi-byte no-op padding that itself follows a flow end."""
        padding_start = address
        padding_bytes = 0
        while padding_bytes < FUNCTION_ALIGNMENT:
            for pad in PADDING:
                try:
                    data = self.pe.read(padding_start - len(pad), len(pad))
                except (KeyError, StopIteration):
                    data = b""
                if data == pad:
                    padding_start -= len(pad)
                    padding_bytes += len(pad)
                    break
            else:
                break
        return padding_bytes > 0 and self.after_flow_end(padding_start)

    def is_start(self, address):
        pe = self.pe
        if not pe.is_code(address):
            return False
        if address in self.code:
            return True   # the start of a code section
        previous = self.byte_at(address - 1)
        aligned = address % FUNCTION_ALIGNMENT == 0
        if aligned and previous in (INT3, RET, NOP):
            return True   # after padding or a ret
        if previous == INT3 and self.byte_at(address - 2) == INT3:
            return True   # after int3 padding, unaligned
        if aligned and self.ret_imm16_before(address):
            return True   # right after ret imm16 (no padding needed)
        if options.DISCOVER2 and aligned and previous in (0x00, 0xFF, NOP) and self.after_padding(address):
            return True   # after multi-byte no-op padding
        if aligned and pe.is_code(address - 4):
            # right after the previous function's inline switch table
            try:
                if pe.is_code(pe.u32(address - 4)):
                    if options.DISCOVER2:
                        # weak: the 4 bytes can as well be an instruction's immediate (cmp [x], offset function)
                        self.weak.add(address)
                    return True
            except (KeyError, StopIteration):
                pass
        # packed CRT code (no padding): right after a ret / ret imm16 / jmp rel32; with --discover2 also a single
        # int3 (MSVC pads one 0xCC after a call that never returns, e.g. before a CRT initializer)
        single_int3 = options.DISCOVER2 and previous == INT3
        if previous == RET or single_int3 or self.ret_imm16_before(address) or self.byte_at(address - 5) == JMP_REL32 \
                or self.after_flow_end(address):
            self.weak.add(address)
            return True
        return False


class Translator:
    def __init__(self, path, base=None, code_patch=None, module=None):
        """base: load the image there (a DLL recompiled as a module); code_patch: a file of "address hex-bytes"
        lines written over the image first (code a DLL rewrites at run time); module: the DLL's name."""
        self.pe = PE32(path, base)
        self.module = module
        if code_patch:
            self.apply_code_patch(code_patch)
        self.md = cs.Cs(cs.CS_ARCH_X86, cs.CS_MODE_32)
        self.md.detail = True
        self.unsupported = collections.Counter()
        self.imports_used = set()
        self.noreturn = set()
        self.discover()

    def apply_code_patch(self, path):
        patched = bytearray(self.pe.data)
        count = 0
        for line in open(path):
            fields = line.split("#")[0].split()
            if len(fields) != 2:
                continue
            address, data = int(fields[0], 16), bytes.fromhex(fields[1])
            for k, byte in enumerate(data):
                offset = self.pe.off(address + k)
                if offset is not None:
                    patched[offset] = byte
                    count += 1
        self.pe.data = bytes(patched)
        print("code patch: %d bytes from %s" % (count, path))

    def discover(self):
        """Sets self.funcs (the sorted function starts), self.strong (the starts that aren't weak) and self.eh_stubs
        (--cxx-eh: the EH handler stubs of functions with catch blocks, which FuncGen wraps in a setjmp frame)."""
        pe = self.pe
        sweep = cs.Cs(cs.CS_ARCH_X86, cs.CS_MODE_32)   # without operand details: fast
        boundaries = Boundaries(pe, sweep)
        starts = {pe.entry}
        if options.DISCOVER2 or self.module:
            # a DLL's exported functions
            starts |= {va for _, va in pe.exports.values() if pe.is_code(va)}
        starts |= {va for va in options.KNOWN if pe.is_code(va)}
        words = self.data_pointers(boundaries, starts)
        self.eh_stubs = set()
        if options.CXX_EH:
            self.exception_handlers(boundaries, starts)
        self.table_runs(boundaries, starts, words)
        from_data = len(starts)
        self.follow_code(sweep, boundaries, starts, words)
        if options.KNOWN:
            self.demote_starts_inside_known(boundaries, starts)
        self.funcs = sorted(starts)
        self.strong = starts - boundaries.weak
        if options.TRACE_START:
            if options.TRACE_START not in starts:
                state = "not a start"
            elif options.TRACE_START in boundaries.weak:
                state = "weak"
            else:
                state = "strong"
            print("trace: 0x%x is %s" % (options.TRACE_START, state))
        print("weak starts (boundary only by a preceding ret/jmp): %d" % len(boundaries.weak))
        print("functions: %d (from data pointers %d, entry/calls/immediates %d)"
              % (len(self.funcs), from_data, len(self.funcs) - from_data))

    def data_pointers(self, boundaries, starts):
        """The code pointers in the data sections that sit on a function boundary."""
        pe = self.pe
        aligned = []   # 16-byte aligned code pointers that failed the boundary test: (word index, value)
        words = []
        for name, address, virtual_size, file_offset, file_size, characteristics in pe.sections:
            if characteristics & IMAGE_SCN_MEM_EXECUTE or name in NOT_DATA_SECTIONS:
                continue
            data = pe.read(address, min(virtual_size, file_size) if file_size else 0)
            for offset in range(0, len(data) - 3, 4):
                value = struct.unpack_from("<I", data, offset)[0]
                words.append(value)
                if not pe.text_lo <= value < pe.text_hi:
                    continue
                if boundaries.is_start(value):
                    starts.add(value)
                elif value % FUNCTION_ALIGNMENT == 0 and pe.is_code(value):
                    aligned.append((len(words) - 1, value))
        self.relocated_pointers(boundaries, starts)
        # an aligned code pointer next to known function pointers in the same table is a vtable entry too, even when
        # no padding precedes the function (it can follow the previous function's inline switch table). With
        # --discover2 a weak start: numeric tables hold such values by coincidence (Blacklight's 0x17acd2c: 0xfe2aa0
        # sits between a dec and its jne), and a strong start there would cut the real function in two.
        for index, value in aligned:
            before_is_start = index > 0 and words[index - 1] in starts
            after_is_start = index + 1 < len(words) and words[index + 1] in starts
            if before_is_start or after_is_start:
                starts.add(value)
                if options.DISCOVER2:
                    boundaries.weak.add(value)
        return words

    def relocated_pointers(self, boundaries, starts):
        """Pointers the base relocations name inside executable sections (a rebased module): Microsoft's own DLLs
        (msvcp90) merge .rdata into .text, so their initializer tables (_initterm) and vtables sit there and
        data_pointers skips them."""
        pe = self.pe
        for site in pe.reloc_vas:
            if not pe.is_code(site):
                continue
            try:
                value = pe.u32(site)
            except (KeyError, StopIteration):
                continue
            if pe.text_lo <= value < pe.text_hi and value not in starts and boundaries.is_start(value):
                starts.add(value)

    def exception_handlers(self, boundaries, starts):
        """--cxx-eh, MSVC C++ exception handling: each function with try blocks or destructors has a handler stub
        "mov eax, offset FuncInfo; jmp __CxxFrameHandler" in .text. The unwind funclets and catch handlers its
        FuncInfo lists are functions the runtime calls (crt.c _CxxThrowException); a catch handler returns the
        address where the function continues ("mov eax, imm32; ret"), which must be enterable too. All weak starts.
        The stubs of functions with catch blocks go in self.eh_stubs."""
        pe = self.pe
        func_infos = 0
        for code_address, code in boundaries.code.items():
            mov = code.find(bytes([MOV_EAX_IMM32]))
            while mov >= 0:
                if mov + 10 <= len(code) and code[mov + 5] == JMP_REL32:
                    func_info = struct.unpack_from("<I", code, mov + 1)[0]
                    if self.read_func_info(boundaries, starts, func_info, code_address + mov):
                        func_infos += 1
                mov = code.find(bytes([MOV_EAX_IMM32]), mov + 1)
        print("C++ EH: %d FuncInfo tables" % func_infos)

    def read_func_info(self, boundaries, starts, func_info, mov_address):
        """Adds the starts a FuncInfo names; whether func_info is one."""
        pe = self.pe
        magic = self.u32_or_none(func_info)
        if magic is None or magic not in FUNC_INFO_MAGIC or pe.is_code(func_info):
            return False
        state_count = self.u32_or_none(func_info + 4)
        unwind_map = self.u32_or_none(func_info + 8)
        try_count = self.u32_or_none(func_info + 12)
        try_map = self.u32_or_none(func_info + 16)
        if state_count is None or state_count >= MAX_EH_STATES or try_count is None or try_count >= MAX_TRY_BLOCKS:
            return False
        for k in range(state_count if unwind_map else 0):
            self.add_weak_start(boundaries, starts, self.u32_or_none(unwind_map + 8 * k + 4))
        for k in range(try_count if try_map else 0):
            catch_count = self.u32_or_none(try_map + 20 * k + 12)
            handlers = self.u32_or_none(try_map + 20 * k + 16)
            for j in range(catch_count if handlers and catch_count and catch_count < MAX_CATCHES else 0):
                handler = self.u32_or_none(handlers + 16 * j + 12)
                if handler and pe.is_code(handler):
                    self.add_weak_start(boundaries, starts, handler)
                    self.catch_continuations(boundaries, starts, handler)
        if try_count:
            for back in range(0, MAX_EH_STUB_PREFIX + 1):
                self.eh_stubs.add(mov_address - back)
        return True

    def catch_continuations(self, boundaries, starts, handler):
        """The "mov eax, continuation; ret" addresses in a catch handler's first bytes."""
        try:
            body = self.pe.read(handler, min(MAX_CATCH_HANDLER_BYTES, self.pe.code_end(handler) - handler))
        except (KeyError, StopIteration):
            body = b""
        mov = body.find(bytes([MOV_EAX_IMM32]))
        while mov >= 0 and mov + 6 <= len(body):
            if body[mov + 5] == RET:
                self.add_weak_start(boundaries, starts, struct.unpack_from("<I", body, mov + 1)[0])
            mov = body.find(bytes([MOV_EAX_IMM32]), mov + 1)

    def u32_or_none(self, address):
        try:
            return self.pe.u32(address)
        except (KeyError, StopIteration):
            return None

    def add_weak_start(self, boundaries, starts, address):
        if address and self.pe.is_code(address) and address not in starts:
            starts.add(address)
            boundaries.weak.add(address)

    def table_runs(self, boundaries, starts, words):
        """--discover2: a run of consecutive code pointers in the data that holds a strong start is a table of
        functions (a vtable, a CRT initializer table): the rest of the run are functions too, even unaligned ones
        packed after a previous function's switch table. Weak starts: a wrong guess never ends another function's
        body. Returns the starts added."""
        added = []
        if not options.DISCOVER2:
            return added
        pe = self.pe
        k = 0
        while k < len(words):
            if not pe.text_lo <= words[k] < pe.text_hi:
                k += 1
                continue
            end = k
            while end < len(words) and pe.text_lo <= words[end] < pe.text_hi:
                end += 1
            run = words[k:end]
            if end - k >= 2 and any(value in starts and value not in boundaries.weak for value in run):
                for value in run:
                    if value not in starts and pe.is_code(value):
                        starts.add(value)
                        boundaries.weak.add(value)
                        added.append(value)
            k = end
        return added

    def demote_starts_inside_known(self, boundaries, starts):
        """--funcs: a guessed start inside a known function is only an extra entry: it never ends that function."""
        known = sorted(options.KNOWN)
        demoted = 0
        for value in starts - boundaries.weak - options.KNOWN.keys():
            k = bisect.bisect_right(known, value) - 1
            if k >= 0 and known[k] < value < known[k] + options.KNOWN[known[k]]:
                boundaries.weak.add(value)
                demoted += 1
        print("--funcs: %d known starts, %d guessed starts inside them demoted to weak" % (len(options.KNOWN), demoted))

    def follow_code(self, sweep, boundaries, starts, words):
        """Follow each function's flow from its start, adding the functions it calls and the code addresses it
        stores, until no new starts appear. With --discover2, the tables of functions are looked for again after
        each pass, since the pass finds more of their members."""
        pe = self.pe
        noreturn_slots = {slot for slot, name in pe.iat.items() if name.split("!")[-1] in NORETURN_IMPORTS}
        scanned = set()
        work = list(starts)
        while work:
            while work:
                start = work.pop()
                if start in scanned or not pe.is_code(start):
                    continue
                scanned.add(start)
                seen = set()
                paths = [start]
                while paths:
                    self.follow_path(sweep, boundaries, starts, work, noreturn_slots, start, paths, seen)
            work.extend(self.table_runs(boundaries, starts, words))

    def follow_path(self, sweep, boundaries, starts, work, noreturn_slots, start, paths, seen):
        """Decode one path of the function at start until it ends or reaches another (strong) start."""
        pe = self.pe
        address = paths.pop()
        while address not in seen and pe.is_code(address) \
                and (address == start or address not in starts or address in boundaries.weak):
            seen.add(address)
            data = pe.read(address, min(MAX_INSTRUCTION_BYTES, pe.code_end(address) - address))
            instruction = next(sweep.disasm_lite(data, address, 1), None)
            if instruction is None:
                return
            instruction_address, size, mnemonic, op_str = instruction
            next_address = instruction_address + size
            is_branch = mnemonic[0] == "j" or mnemonic.startswith("loop")
            target = None
            if op_str.startswith("0x") and (mnemonic == "call" or is_branch):
                target = int(op_str, 16)
            if mnemonic == "call":
                if target is not None and pe.is_code(target) and target != next_address:
                    if target == options.TRACE_START and target in boundaries.weak:
                        print("trace: 0x%x made a strong start by the call at 0x%x (scanning from 0x%x)"
                              % (target, instruction_address, start))
                    boundaries.weak.discard(target)   # a call target is a real start
                    if target not in starts:
                        starts.add(target)
                        work.append(target)
                if "dword ptr [0x" in op_str:
                    slot = int(op_str.split("[")[1].rstrip("]"), 16)
                    if slot in noreturn_slots:
                        return
            elif is_branch:
                if target is not None and pe.is_code(target) \
                        and (target == start or target not in starts or target in boundaries.weak):
                    paths.append(target)
                if mnemonic == "jmp" and op_str.startswith("dword ptr [") and "*4" in op_str:
                    self.follow_jump_table(op_str, instruction_address, paths)
            else:
                self.stored_code_addresses(boundaries, starts, work, mnemonic, op_str)
            if mnemonic in FLOW_ENDS or (mnemonic == "int" and op_str == "0x29"):
                return
            address = next_address

    def follow_jump_table(self, op_str, jump_address, paths):
        """jmp dword ptr [index*4 + table]: follow the entries while they look like code near the jump."""
        table = JUMP_TABLE.search(op_str)
        if not table:
            return
        table_address = int(table.group(1), 16)
        for k in range(MAX_TABLE_ENTRIES):
            try:
                target = self.pe.u32(table_address + 4 * k)
            except (KeyError, StopIteration):
                break
            if not self.pe.is_code(target) or abs(target - jump_address) > MAX_TABLE_DISTANCE:
                break
            paths.append(target)

    def stored_code_addresses(self, boundaries, starts, work, mnemonic, op_str):
        """Code addresses that push, mov or lea store: function pointers (a vtable set up in a constructor)."""
        pe = self.pe
        for match in IMMEDIATE.finditer(op_str):
            value = int(match.group(1), 16)
            if mnemonic not in ("push", "mov", "lea") or not pe.text_lo <= value < pe.text_hi or value in starts:
                continue
            # a plain immediate (not inside a memory operand) that is 16-byte aligned code is a function pointer even
            # when no padding precedes it (it can follow the previous function's inline switch table)
            before = op_str[:match.start()]
            plain = "[" not in before or "]" in before
            if boundaries.is_start(value) or (plain and value % FUNCTION_ALIGNMENT == 0 and pe.is_code(value)):
                starts.add(value)
                work.append(value)
