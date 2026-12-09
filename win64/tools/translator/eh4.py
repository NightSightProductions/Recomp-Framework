"""MSVC's compressed C++ exception tables (__CxxFrameHandler4, the default since Visual Studio 2019).

A function's handler data is the offset of its FuncInfo4: a header byte, then only the fields the header says are
there. Counts, states and small offsets are "compressed unsigned" numbers of 1 to 5 bytes; offsets from the image's
base are plain 32-bit ones. The translator reads the try blocks' catch clauses from it: each names the catch block
(a funclet) and the addresses where the function goes on after the catch. runtime/cxxeh.c reads the same tables when
the game throws.
"""
import struct

HAS_BBT = 0x04
HAS_UNWIND_MAP = 0x08
HAS_TRY_BLOCK_MAP = 0x10
RESERVED = 0x80
HANDLER_HAS_ADJECTIVES = 0x01
HANDLER_HAS_TYPE = 0x02
HANDLER_HAS_CATCH_OBJECT = 0x04
HANDLER_CONTINUATION_IS_RVA = 0x08
MAX_TRY_BLOCKS = 100000   # more than any real table has: what is read isn't a FuncInfo4
MAX_CATCHES = 1000
FIRST_SECTION = 0x1000    # below it are the image's headers: a FuncInfo4 is never there
# a compressed number's length, by the low 4 bits of its first byte
LENGTH_OF = (1, 2, 1, 3, 1, 2, 1, 4, 1, 2, 1, 3, 1, 2, 1, 5)


class NotTables(Exception):
    """What was read can't be a FuncInfo4: the function's handler keeps something else in its data."""


class Reader:
    def __init__(self, pe, address):
        self.pe = pe
        self.position = address

    def byte(self):
        value = self.pe.read(self.position, 1)[0]
        self.position += 1
        return value

    def unsigned(self):
        """A compressed unsigned number: the top bits of the 4 bytes that end where the number ends."""
        length = LENGTH_OF[self.pe.read(self.position, 1)[0] & 0xF]
        last_four_bytes = struct.unpack("<I", self.pe.read(self.position + length - 4, 4))[0]
        self.position += length
        return last_four_bytes if length == 5 else last_four_bytes >> (32 - 7 * length)

    def offset(self):
        value = struct.unpack("<I", self.pe.read(self.position, 4))[0]
        self.position += 4
        return value


def catch_clauses(pe, function, func_info):
    """The catch clauses of the function whose handler data points at func_info: [(funclet, [continuation, ...])],
    addresses all. Empty for a function without try blocks. Raises NotTables when func_info isn't a FuncInfo4."""
    try:
        return read_catch_clauses(pe, function, func_info)
    except (KeyError, IndexError, struct.error):
        raise NotTables()


def read_catch_clauses(pe, function, func_info):
    if not (pe.base + FIRST_SECTION <= func_info < pe.base + pe.size):
        raise NotTables()
    reader = Reader(pe, func_info)
    header = reader.byte()
    if header & RESERVED:
        raise NotTables()
    if header & HAS_BBT:
        reader.unsigned()
    if header & HAS_UNWIND_MAP:
        reader.offset()
    if not header & HAS_TRY_BLOCK_MAP:
        return []
    try_block_map = reader.offset()
    if not (FIRST_SECTION <= try_block_map < pe.size):
        raise NotTables()

    clauses = []
    tries = Reader(pe, pe.base + try_block_map)
    try_count = tries.unsigned()
    if try_count > MAX_TRY_BLOCKS:
        raise NotTables()
    for _ in range(try_count):
        tries.unsigned()   # the try block's lowest state,
        tries.unsigned()   # its highest,
        tries.unsigned()   # and the highest of its catch blocks
        handlers = Reader(pe, pe.base + tries.offset())
        handler_count = handlers.unsigned()
        if handler_count > MAX_CATCHES:
            raise NotTables()
        for _ in range(handler_count):
            clauses.append(read_handler(pe, function, handlers))
    return clauses


def read_handler(pe, function, handlers):
    header = handlers.byte()
    if header & HANDLER_HAS_ADJECTIVES:
        handlers.unsigned()
    if header & HANDLER_HAS_TYPE:
        handlers.offset()
    if header & HANDLER_HAS_CATCH_OBJECT:
        handlers.unsigned()
    funclet = pe.base + handlers.offset()
    continuations = []
    for _ in range((header >> 4) & 3):
        if header & HANDLER_CONTINUATION_IS_RVA:
            continuations.append(pe.base + handlers.offset())
        else:   # from the function's start
            continuations.append(function + handlers.unsigned())
    if not pe.is_code(funclet) or not all(pe.is_code(continuation) for continuation in continuations):
        raise NotTables()
    return funclet, continuations
