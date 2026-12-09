"""PE32 (i386) reader for the win32 translator: sections, imports (IAT slots), exports, TLS."""
import struct

CRT_DLLS = ("api-ms-win-crt-", "ucrtbase", "vcruntime", "msvcp", "msvcr")
IMAGE_SCN_MEM_EXECUTE = 0x20000000
IMAGE_SCN_MEM_WRITE = 0x80000000
IMPORT_BY_ORDINAL = 0x80000000
IMPORT_DESCRIPTOR_SIZE = 20
SECTION_HEADER_SIZE = 40


def dll_key(dll):
    """Short name used in shim symbols: kernel32.dll -> kernel32; every Universal CRT / VC runtime DLL -> crt."""
    lower = dll.lower()
    if lower.startswith(CRT_DLLS):
        return "crt"
    if lower.endswith(".dll"):
        return lower[:-4]
    return lower


class PE32:
    def __init__(self, path):
        self.path = path
        self.data = data = open(path, "rb").read()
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
        self.exports = {}
        self.tls = None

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
