"""Load the original Win64 PE: sections, imports (IAT), relocations, functions from .pdata."""
import bisect
import hashlib
import struct
import lief

IMAGE_SCN_MEM_EXECUTE = 0x20000000
UNW_FLAG_EHANDLER_OR_UHANDLER = 3   # the unwind info names a handler (exception or termination)
UNW_FLAG_CHAININFO = 4              # the unwind info continues another function's (a funclet or cold part)


class PE:
    def __init__(self, path, base=None):
        """base: load (and translate) the image at this address instead of its preferred base. Every address
        is derived from self.base, and relocated slots in the image get the difference added (as the
        Windows loader would), so two DLLs with the same preferred base can coexist."""
        binary = self.bin = lief.parse(path)
        self.path = path
        self.preferred_base = binary.optional_header.imagebase
        self.base = base or self.preferred_base
        self.delta = self.base - self.preferred_base
        self.entry = self.base + binary.optional_header.addressof_entrypoint
        self.size = binary.optional_header.sizeof_image
        # sections: (name, va, vsize, file offset, raw size, characteristics)
        self.sections = [(section.name, self.base + section.virtual_address, section.virtual_size, section.offset,
                          section.size, section.characteristics)
                         for section in binary.sections]
        self.mem = {}
        raw = open(path, "rb").read()
        for name, address, virtual_size, file_offset, raw_size, characteristics in self.sections:
            data = bytearray(raw[file_offset:file_offset + min(raw_size, virtual_size)])
            data += b"\0" * (virtual_size - len(data))
            self.mem[address] = data
        # what the runtime's loader reads from the file (rt.c): the first page (the headers), then each section's
        # bytes; the runtime can check a file against this before running code translated from it
        loaded = hashlib.sha256(raw[:0x1000])
        for name, address, virtual_size, file_offset, raw_size, characteristics in self.sections:
            loaded.update(raw[file_offset:file_offset + min(raw_size, virtual_size)])
        self.loaded_sha256 = loaded.hexdigest()
        sections_by_name = {section.name: section for section in binary.sections}
        self.text = sections_by_name[".text"]
        # every executable section is code (some images link extra code sections, e.g. a math library in
        # "text" after .data); text_lo/text_hi span them all, code_ranges says which parts really are code
        self.code_ranges = []
        for name, address, virtual_size, file_offset, raw_size, characteristics in self.sections:
            if characteristics & IMAGE_SCN_MEM_EXECUTE:
                self.code_ranges.append((address, address + virtual_size))
        self.code_ranges.sort()
        self.text_lo = self.code_ranges[0][0]
        self.text_hi = self.code_ranges[-1][1]

        # imports: IAT slot address -> "dll!name" (or "dll!#ordinal")
        self.iat = {}
        for library in binary.imports:
            dll = library.name.lower()
            for entry in library.entries:
                if entry.is_ordinal:
                    name = "#%d" % entry.ordinal
                else:
                    name = entry.name
                self.iat[self.base + entry.iat_address] = "%s!%s" % (dll, name)

        # exports (DLLs): name -> address; exported functions are translation roots
        self.exports = {}
        self.export_ordinals = {}   # ordinal -> address, for every export: an importer may use the number
        if binary.has_exports:
            for entry in binary.get_export().entries:
                if entry.address and not entry.is_extern:
                    self.exports[entry.name or "#%d" % entry.ordinal] = self.base + entry.address
                    self.export_ordinals[entry.ordinal] = self.base + entry.address

        # base relocations (DIR64 slots): when the image is loaded away from its preferred base, each slot gets the
        # difference added
        self.relocs = []
        if binary.has_relocations:
            for block in binary.relocations:
                for entry in block.entries:
                    if str(entry.type).endswith("DIR64"):
                        self.relocs.append(self.base + entry.address)
        if self.delta:
            for slot in self.relocs:
                section_data, offset = self.seg(slot)
                if section_data is not None and offset + 8 <= len(section_data):
                    value = struct.unpack_from("<Q", section_data, offset)[0]
                    struct.pack_into("<Q", section_data, offset, (value + self.delta) & 0xFFFFFFFFFFFFFFFF)

        # functions: primary .pdata entries; chained entries (funclet/cold parts) belong to a parent
        pdata_section = sections_by_name[".pdata"]
        pdata_bytes = self.read(self.base + pdata_section.virtual_address, pdata_section.virtual_size)
        self.pdata = {}       # start -> (end, unwind rva)
        self.handler = {}     # function start -> (handler addr, handler data addr)
        self.chain_parent = {}  # chained range start -> primary function start
        for i in range(0, len(pdata_bytes) - 11, 12):
            start_rva, end_rva, unwind_rva = struct.unpack_from("<III", pdata_bytes, i)
            if not start_rva:
                continue
            self.pdata[self.base + start_rva] = (self.base + end_rva, unwind_rva)
        for start, (end, unwind_rva) in self.pdata.items():
            if unwind_rva & 1:   # indirect (shares another entry's unwind info)
                continue
            parent = self.unwind_root(unwind_rva)
            if parent is not None:
                self.chain_parent[start] = parent
                continue
            header = self.read(self.base + unwind_rva, 4)
            flags = header[0] >> 3
            unwind_code_count = header[2]
            if flags & UNW_FLAG_EHANDLER_OR_UHANDLER:
                handler_slot = self.base + unwind_rva + 4 + ((unwind_code_count + 1) & ~1) * 2
                handler_rva = struct.unpack("<I", self.read(handler_slot, 4))[0]
                self.handler[start] = (self.base + handler_rva, handler_slot + 4)
        self.func_starts = sorted(start for start in self.pdata if start not in self.chain_parent)

        # TLS directory
        self.tls = None
        if binary.has_tls:
            tls = binary.tls
            self.tls = dict(start=tls.addressof_raw_data[0] + self.delta, end=tls.addressof_raw_data[1] + self.delta,
                            index=tls.addressof_index + self.delta,
                            callbacks=[callback + self.delta for callback in tls.callbacks],
                            zero=tls.sizeof_zero_fill)

    def unwind_root(self, unwind_rva):
        """For a chained unwind info, the primary function it ultimately belongs to (None if primary)."""
        seen = 0
        root = None
        while seen < 32:
            header = self.read(self.base + unwind_rva, 4)
            flags = header[0] >> 3
            unwind_code_count = header[2]
            if not (flags & UNW_FLAG_CHAININFO):
                return root
            chained_entry = self.base + unwind_rva + 4 + ((unwind_code_count + 1) & ~1) * 2
            start_rva, end_rva, unwind_rva = struct.unpack("<III", self.read(chained_entry, 12))
            root = self.base + start_rva
            seen += 1
        return root

    def seg(self, addr):
        """The loaded section holding addr, and addr's offset in it ((None, 0) if no section does)."""
        for section_address, section_data in self.mem.items():
            if section_address <= addr < section_address + len(section_data):
                return section_data, addr - section_address
        return None, 0

    def read(self, addr, size):
        section_data, offset = self.seg(addr)
        if section_data is None:
            raise KeyError(hex(addr))
        data = bytes(section_data[offset:offset + size])
        return data + b"\0" * (size - len(data))

    def contains(self, addr):
        return self.seg(addr)[0] is not None

    def is_code(self, addr):
        return any(lo <= addr < hi for lo, hi in self.code_ranges)

    def code_end(self, addr):
        """End of the executable section containing addr (text_hi if none)."""
        for lo, hi in self.code_ranges:
            if lo <= addr < hi:
                return hi
        return self.text_hi

    def read_code(self):
        """Bytes of [text_lo, text_hi), with the code sections filled in and zeros between them."""
        buf = bytearray(self.text_hi - self.text_lo)
        for lo, hi in self.code_ranges:
            buf[lo - self.text_lo:hi - self.text_lo] = self.read(lo, hi - lo)
        return bytes(buf)

    def func_end(self, addr):
        """End of the function region starting at addr: the next known function start."""
        i = bisect.bisect_right(self.func_starts, addr)
        return self.func_starts[i] if i < len(self.func_starts) else self.text_hi
