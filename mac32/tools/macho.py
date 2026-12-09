"""Load the original i386 Mach-O: sections, function symbols, import stubs."""
import bisect
import os
import struct
import subprocess

import lief

INDIRECT_LOCAL = 0x80000000
INDIRECT_ABS = 0x40000000
# external relocations: r_length 2 (4 bytes), r_extern set
RELOCATION_LENGTH_4_BYTES = 2


class Image:
    def __init__(self, path):
        binary = self.bin = lief.parse(path)
        self.segments = [(segment.name, segment.virtual_address, segment.virtual_size, segment.file_offset,
                          segment.file_size)
                         for segment in binary.segments if segment.virtual_size and segment.name != "__PAGEZERO"
                         and segment.name != "__LINKEDIT"]
        self.raw = open(path, "rb").read()
        sections = {section.name: section for section in binary.sections}
        self.text = sections["__text"]
        dysymtab = binary.dynamic_symbol_command
        # raw indirect symbol indices (lief resolves names; locals have no symbol)
        indirect_count = dysymtab.nb_indirect_symbols
        indirect_symbols = struct.unpack_from("<%dI" % indirect_count, self.raw, dysymtab.indirect_symbol_offset)
        symbols = list(binary.symbols)

        def name_of(indirect_index):
            symbol_index = indirect_symbols[indirect_index]
            if symbol_index & (INDIRECT_LOCAL | INDIRECT_ABS):
                return None
            return symbols[symbol_index].name

        # classic external relocations: pointer slots dyld fills with symbol address + stored addend
        self.extrel = []
        for k in range(dysymtab.nb_external_relocations):
            address, info = struct.unpack_from("<iI", self.raw, dysymtab.external_relocation_offset + 8 * k)
            length = (info >> 25) & 3
            is_extern = (info >> 27) & 1
            if length == RELOCATION_LENGTH_4_BYTES and is_extern:
                self.extrel.append((address & 0xFFFFFFFF, symbols[info & 0xFFFFFF].name))
        self.stubs = {}     # stub addr -> import name
        stub_section = sections["__symbol_stub"]
        for k in range(stub_section.size // stub_section.reserved2):
            self.stubs[stub_section.virtual_address + k * stub_section.reserved2] = name_of(stub_section.reserved1 + k)
        self.ptrs = {}      # pointer-slot addr -> import name (None = local)
        for section_name in ("__nl_symbol_ptr", "__la_symbol_ptr"):
            pointer_section = sections[section_name]
            for k in range(pointer_section.size // 4):
                self.ptrs[pointer_section.virtual_address + 4 * k] = name_of(pointer_section.reserved1 + k)

        # functions: every text symbol in __text
        text_lo = self.text.virtual_address
        text_hi = self.text.virtual_address + self.text.size
        functions = {}
        nm_output = subprocess.run(["nm", "-n", path], capture_output=True, text=True,
                                   env={"LC_ALL": "C"}).stdout
        for line in nm_output.splitlines():
            fields = line.split(" ", 2)
            if len(fields) == 3 and fields[1] in ("T", "t"):
                address = int(fields[0], 16)
                if text_lo <= address < text_hi and address not in functions:
                    functions[address] = fields[2]
        extra = os.environ.get("RECOMP_EXTRA_STARTS")
        if extra:   # extra function starts (hex per line), e.g. direct call targets in stripped regions
            with open(extra) as extra_starts:
                for line in extra_starts:
                    if not line.strip():
                        continue
                    address = int(line.split()[0], 16)
                    if text_lo <= address < text_hi and address not in functions:
                        functions[address] = "sub_%x" % address
        self.func_addrs = sorted(functions)
        self.func_names = functions
        self.name_to_addr = {name: address for address, name in functions.items()}
        self.text_end = text_hi

    def read(self, addr, n):
        for name, address, size, file_offset, file_size in self.segments:
            if address <= addr < address + size:
                offset = addr - address
                if offset >= file_size:
                    return b"\0" * n
                return self.raw[file_offset + offset: file_offset + offset + n]
        raise KeyError(hex(addr))

    def func_end(self, addr):
        i = bisect.bisect_right(self.func_addrs, addr)
        return self.func_addrs[i] if i < len(self.func_addrs) else self.text_end

    def func_containing(self, addr):
        i = bisect.bisect_right(self.func_addrs, addr) - 1
        return self.func_addrs[i] if i >= 0 else None
