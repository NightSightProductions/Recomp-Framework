"""PE32 (i386) reader for the win32 translator: sections, imports (IAT slots), exports, TLS."""
import struct

CRT_DLLS = ("api-ms-win-crt-", "ucrtbase", "vcruntime", "msvcp", "msvcr")
IMAGE_SCN_MEM_EXECUTE = 0x20000000
IMAGE_SCN_MEM_WRITE = 0x80000000
IMPORT_BY_ORDINAL = 0x80000000
IMPORT_DESCRIPTOR_SIZE = 20
SECTION_HEADER_SIZE = 40
EXPORT_DIRECTORY = 0
RELOCATION_DIRECTORY = 5
IMAGE_REL_BASED_ABSOLUTE = 0
IMAGE_REL_BASED_HIGHLOW = 3


def dll_key(dll):
    """Short name used in shim symbols: kernel32.dll -> kernel32; every Universal CRT / VC runtime DLL -> crt."""
    lower = dll.lower()
    if lower.startswith(CRT_DLLS):
        return "crt"
    if lower.endswith(".dll"):
        return lower[:-4]
    return lower


class PE32:
    def __init__(self, path, base=None):
        """base: load the image there instead of its preferred base (a DLL recompiled as a module): the base
        relocations are applied to the file bytes, so every absolute address the code and data hold is the new one."""
        self.path = path
        self.data = data = open(path, "rb").read()
        self.reloc_vas = []   # where the base relocations were applied (a rebased module only)
        if base is not None:
            self.data = data = self.rebase(data, base)
        pe_header = struct.unpack_from("<I", data, 0x3C)[0]
        if data[pe_header:pe_header + 4] != b"PE\0\0":
            raise ValueError("not a PE file")
        section_count, = struct.unpack_from("<H", data, pe_header + 6)
        optional_header_size, = struct.unpack_from("<H", data, pe_header + 20)
        optional_header = pe_header + 24
        if struct.unpack_from("<H", data, optional_header)[0] != 0x10B:
            raise ValueError("not a PE32 (i386) image")
        self.entry_rva, = struct.unpack_from("<I", data, optional_header + 16)
        self.base, = struct.unpack_from("<I", data, optional_header + 28)
        self.size, = struct.unpack_from("<I", data, optional_header + 56)
        self.entry = self.base + self.entry_rva
        directory_count, = struct.unpack_from("<I", data, optional_header + 92)
        self.dirs = [struct.unpack_from("<II", data, optional_header + 96 + 8 * k) for k in range(directory_count)]
        self.sections = []   # (name, va, vsize, file offset, file size, characteristics)
        section_table = optional_header + optional_header_size
        for k in range(section_count):
            header = section_table + SECTION_HEADER_SIZE * k
            name = data[header:header + 8].rstrip(b"\0").decode("latin-1")
            virtual_size, rva, file_size, file_offset = struct.unpack_from("<IIII", data, header + 8)
            characteristics, = struct.unpack_from("<I", data, header + 36)
            self.sections.append((name, self.base + rva, virtual_size, file_offset, file_size, characteristics))
        # the executable sections, except .bind: the DRM stub
        self.code = [section for section in self.sections
                     if section[5] & IMAGE_SCN_MEM_EXECUTE and section[0] != ".bind"]
        self.text_lo = min(section[1] for section in self.code)
        self.text_hi = max(section[1] + section[2] for section in self.code)
        self.iat = {}        # slot VA -> "dll!name" or "dll!#ord"
        self.imports = []    # (dll, name, slot)
        self.read_imports()
        self.exports = {}    # ordinal -> (name or None, VA): code and data exports (forwarders skipped)
        try:
            self.read_exports()
        except (KeyError, StopIteration, struct.error):
            self.exports = {}   # an odd export directory: none
        self.tls = None

    def rebase(self, data, new_base):
        """The file bytes with every base relocation applied for new_base, and ImageBase set to it. Records the
        relocated addresses in self.reloc_vas."""
        pe_header = struct.unpack_from("<I", data, 0x3C)[0]
        optional_header = pe_header + 24
        old_base, = struct.unpack_from("<I", data, optional_header + 28)
        delta = (new_base - old_base) & 0xFFFFFFFF
        if not delta:
            return data
        section_count, = struct.unpack_from("<H", data, pe_header + 6)
        optional_header_size, = struct.unpack_from("<H", data, pe_header + 20)
        sections = []   # (rva, size in memory, file offset, file size)
        for k in range(section_count):
            header = optional_header + optional_header_size + SECTION_HEADER_SIZE * k
            virtual_size, rva, file_size, file_offset = struct.unpack_from("<IIII", data, header + 8)
            sections.append((rva, max(virtual_size, file_size), file_offset, file_size))

        def file_offset_of(rva):
            for section_rva, size, file_offset, file_size in sections:
                if section_rva <= rva < section_rva + size:
                    if rva - section_rva >= file_size:
                        return None
                    return file_offset + rva - section_rva
            return None

        rebased = bytearray(data)
        struct.pack_into("<I", rebased, optional_header + 28, new_base)
        relocations_rva, relocations_size = struct.unpack_from("<II", data, optional_header + 96 + 8 * RELOCATION_DIRECTORY)
        block = file_offset_of(relocations_rva)
        if block is None:
            raise ValueError("no relocations: the image cannot be moved")
        end = block + relocations_size
        while block + 8 <= end:
            page_rva, block_size = struct.unpack_from("<II", data, block)
            if block_size < 8:
                break
            for k in range((block_size - 8) // 2):
                entry, = struct.unpack_from("<H", data, block + 8 + 2 * k)
                relocation_type = entry >> 12
                if relocation_type == IMAGE_REL_BASED_ABSOLUTE:
                    continue   # padding
                if relocation_type != IMAGE_REL_BASED_HIGHLOW:
                    raise ValueError("relocation type %d not supported" % relocation_type)
                target = file_offset_of(page_rva + (entry & 0xFFF))
                if target is None:
                    continue
                value, = struct.unpack_from("<I", rebased, target)
                struct.pack_into("<I", rebased, target, (value + delta) & 0xFFFFFFFF)
                self.reloc_vas.append(new_base + page_rva + (entry & 0xFFF))
            block += block_size
        return bytes(rebased)

    def read_exports(self):
        """self.exports: ordinal -> (name or None, VA), skipping unused slots and forwarders."""
        rva, size = self.dirs[EXPORT_DIRECTORY] if self.dirs else (0, 0)
        if not rva:
            return
        directory = struct.unpack("<IIHHIIIIIII", self.read(self.base + rva, 40))
        ordinal_base, function_count, name_count, functions, names, ordinals = directory[5:11]
        names_by_index = {}
        for k in range(name_count):
            index = struct.unpack("<H", self.read(self.base + ordinals + 2 * k, 2))[0]
            names_by_index[index] = self.cstr(self.base + self.u32(self.base + names + 4 * k))
        for k in range(function_count):
            function_rva = self.u32(self.base + functions + 4 * k)
            if not function_rva or rva <= function_rva < rva + size:
                continue   # an unused slot, or a forwarder (its RVA points at a "dll.name" string)
            self.exports[ordinal_base + k] = (names_by_index.get(k), self.base + function_rva)

    def is_code(self, address):
        return any(va <= address < va + vsize for _, va, vsize, _, _, _ in self.code)

    def code_end(self, address):
        for _, va, vsize, _, _, _ in self.code:
            if va <= address < va + vsize:
                return va + vsize
        return address

    def off(self, address):
        """The file offset of a virtual address; None in a section's zero-filled tail."""
        for _, va, vsize, file_offset, file_size, _ in self.sections:
            if va <= address < va + max(vsize, file_size):
                if address - va >= file_size:
                    return None
                return file_offset + address - va
        raise KeyError(address)

    def read(self, address, length):
        out = bytearray()
        while length > 0:
            offset = self.off(address)
            section = next(section for section in self.sections
                           if section[1] <= address < section[1] + max(section[2], section[4]))
            _, va, vsize, _, file_size, _ = section
            chunk = min(length, va + max(vsize, file_size) - address)
            if offset is None:
                out += bytes(chunk)
            else:
                in_file = max(0, min(chunk, va + file_size - address))
                out += self.data[offset:offset + in_file] + bytes(chunk - in_file)
            address += chunk
            length -= chunk
        return bytes(out)

    def u32(self, address):
        return struct.unpack("<I", self.read(address, 4))[0]

    def cstr(self, address):
        start = self.off(address)
        end = self.data.index(b"\0", start)
        return self.data[start:end].decode("latin-1")

    def read_imports(self):
        rva, size = self.dirs[1]
        if not rva:
            return
        descriptor = self.base + rva
        while True:
            lookup_table, _, _, name_rva, iat = struct.unpack("<IIIII", self.read(descriptor, IMPORT_DESCRIPTOR_SIZE))
            if not name_rva:
                break
            dll = self.cstr(self.base + name_rva)
            k = 0
            names_table = lookup_table or iat
            while True:
                entry = self.u32(self.base + names_table + 4 * k)
                if not entry:
                    break
                slot = self.base + iat + 4 * k
                if entry & IMPORT_BY_ORDINAL:
                    name = "#%d" % (entry & 0xFFFF)
                else:
                    name = self.cstr(self.base + entry + 2)   # skip the hint
                self.iat[slot] = "%s!%s" % (dll, name)
                self.imports.append((dll, name, slot))
                k += 1
            descriptor += IMPORT_DESCRIPTOR_SIZE

    def writable(self, address):
        for _, va, vsize, _, file_size, characteristics in self.sections:
            if va <= address < va + max(vsize, file_size):
                return bool(characteristics & IMAGE_SCN_MEM_WRITE)
        return True
