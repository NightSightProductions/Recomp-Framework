"""Parse i386 Mach-O __eh_frame / __gcc_except_tab (DWARF EH + Itanium LSDA). Added for BioShock Infinite.
parse(read, sections) -> (fdes, sites)
  fdes:  sorted list of (start, end)
  sites: dict func_start -> list of (lo, hi, lp, actions) where actions is a list of (filter, ti_addr, indirect);
         [] means cleanup-only. Only call sites that have a landing pad are returned."""
import struct

OMIT = 0xff   # DW_EH_PE_omit: the pointer isn't there

# DW_EH_PE value formats (the low 4 bits of a pointer encoding) -> size in bytes, for the type table's entries
FORMAT_SIZES = {0x00: 4, 0x03: 4, 0x0b: 4, 0x02: 2, 0x0a: 2, 0x04: 8, 0x0c: 8}
PCREL = 0x10      # DW_EH_PE_pcrel: relative to the pointer's own address
INDIRECT = 0x80   # DW_EH_PE_indirect: the value is the address of the real pointer
MAX_ACTIONS = 64  # longest action chain followed for one call site


class Reader:
    """Reads little-endian values from guest memory, advancing self.address."""

    def __init__(self, read, address):
        self.read = read
        self.address = address

    def unpack(self, fmt, size):
        value = struct.unpack(fmt, self.read(self.address, size))[0]
        self.address += size
        return value

    def u8(self):
        value = self.read(self.address, 1)[0]
        self.address += 1
        return value

    def u16(self):
        return self.unpack("<H", 2)

    def s16(self):
        return self.unpack("<h", 2)

    def u32(self):
        return self.unpack("<I", 4)

    def s32(self):
        return self.unpack("<i", 4)

    def uleb(self):
        result = 0
        shift = 0
        while True:
            byte = self.u8()
            result |= (byte & 0x7f) << shift
            shift += 7
            if not byte & 0x80:
                return result

    def sleb(self):
        result = 0
        shift = 0
        while True:
            byte = self.u8()
            result |= (byte & 0x7f) << shift
            shift += 7
            if not byte & 0x80:
                if byte & 0x40:
                    result -= 1 << shift
                return result

    def cstr(self):
        out = b""
        while True:
            byte = self.u8()
            if byte == 0:
                return out.decode("latin-1")
            out += bytes([byte])

    def ptr(self, encoding):
        """A pointer in this DW_EH_PE encoding: returns (value, indirect)."""
        if encoding == OMIT:
            return None, False
        pointer_address = self.address
        value_format = encoding & 0x0f
        if value_format == 0x00 or value_format == 0x03:
            value = self.u32()
        elif value_format == 0x0b:
            value = self.s32()
        elif value_format == 0x01:
            value = self.uleb()
        elif value_format == 0x09:
            value = self.sleb()
        elif value_format == 0x02:
            value = self.u16()
        elif value_format == 0x0a:
            value = self.s16()
        else:
            raise ValueError("ptr enc %#x" % encoding)
        application = encoding & 0x70
        if application == PCREL:
            value += pointer_address
        elif application != 0x00:
            raise ValueError("ptr app %#x" % encoding)
        return value & 0xffffffff, bool(encoding & INDIRECT)


def enc_size(encoding):
    return FORMAT_SIZES.get(encoding & 0x0f, 4)


def read_call_sites(reader, encoding, end):
    """The call-site table: (start, length, landing pad, first action) per entry, offsets from the LPStart."""
    call_sites = []
    while reader.address < end:
        start = reader.ptr(encoding & 0x0f)[0]
        length = reader.ptr(encoding & 0x0f)[0]
        landing_pad = reader.ptr(encoding & 0x0f)[0]
        action = reader.uleb()
        call_sites.append((start, length, landing_pad, action))
    return call_sites


def read_actions(read, action_address, type_table, type_encoding):
    """One call site's action chain: (filter, type info address, indirect) per catch clause."""
    actions = []
    for _ in range(MAX_ACTIONS):
        reader = Reader(read, action_address)
        type_filter = reader.sleb()
        displacement_address = reader.address
        displacement = reader.sleb()
        if type_filter > 0 and type_table is not None:
            type_reader = Reader(read, type_table - type_filter * enc_size(type_encoding))
            type_info, indirect = type_reader.ptr(type_encoding)
            actions.append((type_filter, type_info or 0, indirect))
        elif type_filter == 0:
            actions.append((0, 0, False))   # cleanup
        else:
            actions.append((type_filter, 0, False))   # exception specification
        if displacement == 0:
            break
        action_address = displacement_address + displacement
    return actions


def parse_lsda(read, lsda, function_start):
    reader = Reader(read, lsda)
    landing_pad_encoding = reader.u8()
    if landing_pad_encoding != OMIT:
        landing_pad_start = reader.ptr(landing_pad_encoding)[0]
    else:
        landing_pad_start = function_start
    type_encoding = reader.u8()
    type_table = None
    if type_encoding != OMIT:
        type_table_offset = reader.uleb()
        type_table = reader.address + type_table_offset
    call_site_encoding = reader.u8()
    call_site_table_length = reader.uleb()
    call_site_end = reader.address + call_site_table_length
    call_sites = read_call_sites(reader, call_site_encoding, call_site_end)
    action_table = call_site_end
    out = []
    for start, length, landing_pad, action in call_sites:
        if not landing_pad:
            continue
        actions = []
        if action:
            actions = read_actions(read, action_table + action - 1, type_table, type_encoding)
        out.append((landing_pad_start + start, landing_pad_start + start + length, landing_pad_start + landing_pad,
                    actions))
    return out


def read_cie(reader):
    """A CIE's augmentation string and its pointer encodings: {"fde": FDE pointers, "lsda": LSDA pointers}."""
    version = reader.u8()
    augmentation = reader.cstr()
    reader.uleb()   # code alignment
    reader.sleb()   # data alignment
    if version == 1:
        reader.u8()   # return address register
    else:
        reader.uleb()
    encodings = {"fde": 0, "lsda": OMIT}
    if augmentation.startswith("z"):
        reader.uleb()   # augmentation data length
        for letter in augmentation[1:]:
            if letter == "L":
                encodings["lsda"] = reader.u8()
            elif letter == "R":
                encodings["fde"] = reader.u8()
            elif letter == "P":
                personality_encoding = reader.u8()
                reader.ptr(personality_encoding & 0x7f)
    return augmentation, encodings


def parse(read, eh_addr, eh_size):
    fdes = []
    sites = {}
    cies = {}
    address = eh_addr
    end = eh_addr + eh_size
    while address < end:
        reader = Reader(read, address)
        length = reader.u32()
        if length == 0:
            break
        body = reader.address
        next_entry = body + length
        cie_offset = reader.u32()
        if cie_offset == 0:
            cies[address] = read_cie(reader)
        else:
            cie = body - cie_offset
            augmentation, encodings = cies.get(cie, ("", {"fde": 0, "lsda": OMIT}))
            start = reader.ptr(encodings["fde"])[0]
            size = reader.ptr(encodings["fde"] & 0x0f)[0]
            fdes.append((start, start + size))
            if augmentation.startswith("z"):
                reader.uleb()   # augmentation data length
                if encodings["lsda"] != OMIT and "L" in augmentation:
                    lsda = reader.ptr(encodings["lsda"])[0]
                    if lsda:
                        try:
                            call_sites = parse_lsda(read, lsda, start)
                            if call_sites:
                                sites[start] = call_sites
                        except Exception as error:
                            print("eh32: bad LSDA for %#x: %s" % (start, error))
        address = next_entry
    fdes.sort()
    return fdes, sites
