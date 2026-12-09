"""What the targets (win32's cpu32.h, mac32's rt.h, win64's cpu.h) spell alike, and the translators' entry to the IR.

CTarget spells the guest state as the runtimes name it: the registers are fields of the CPU state C (C.eax,
C.xmm[3]), memory is read and written through rd32/wr32, rdf/wrf, rdx/wrx and rd80/wr80 on guest addresses (uint32_t;
win64's are uint64_t: ADDRESS_TYPE), the x87 registers are ST(i) and the flags are the function's local variables.
A target subclasses it for what its runtime does differently (see emit_c.py for the whole interface); ParityByte and
NoDirectionFlag are two ways of keeping the flags that several runtimes share.

A target method raises NotLifted for guest state its runtime doesn't keep (mac32 has no MXCSR, say): translate()
then returns None, and the translator translates the instruction itself.
"""
from .errors import NotLifted
from .lift import lift, condition_code
from .lift_common import MACHINE_32

UNSIGNED = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t", 8: "uint64_t"}
LOAD = {1: "rd8", 2: "rd16", 4: "rd32", 8: "rd64"}
STORE = {1: "wr8", 2: "wr16", 4: "wr32", 8: "wr64"}
# the bits of the 32-bit register an 8 or 16-bit part leaves alone
KEPT_BITS = {1: "~0xFFu", 2: "~0xFFFFu"}
# the accessors of floats, doubles and 16 bytes, by kind
FLOAT_LOAD = {"f": "rdf", "d": "rdd", "x": "rdx"}
FLOAT_STORE = {"f": "wrf", "d": "wrd", "x": "wrx"}
# an x87 80-bit float in memory (a Memory of size 10), as a double
EXTENDED_LOAD, EXTENDED_STORE = "rd80", "wr80"


class CTarget:
    # the C type of a guest address, how a displacement is written, and the host pointer of a guest address
    ADDRESS_TYPE = "uint32_t"
    DISPLACEMENT = "0x%xu"
    HOST_POINTER = "G2H(%s)"

    @staticmethod
    def register_value(register):
        if register.high_byte:
            return "(uint8_t)(C.%s >> 8)" % register.full
        if register.size == 4:
            return "C.%s" % register.full
        return "(%s)C.%s" % (UNSIGNED[register.size], register.full)

    @staticmethod
    def register_store(register, value):
        full = register.full
        if register.high_byte:
            return "C.%s = (C.%s & ~0xFF00u) | ((uint32_t)(uint8_t)(%s) << 8);" % (full, full, value)
        if register.size == 4:
            return "C.%s = (uint32_t)(%s);" % (full, value)
        return "C.%s = (C.%s & %s) | (%s)(%s);" % (full, full, KEPT_BITS[register.size], UNSIGNED[register.size],
                                                    value)

    def address(self, address, with_segment):
        terms = []
        if address.base:
            terms.append("C." + address.base)
        if address.index:
            index = "C." + address.index
            if address.scale != 1:
                index = "%s*%du" % (index, address.scale)
            terms.append(index)
        if address.displacement or not terms:
            terms.append(self.DISPLACEMENT % address.displacement)
        if with_segment and address.segment:
            terms.insert(0, self.segment_base(address.segment))
        if len(terms) == 1 and terms[0].startswith("0x"):
            return terms[0]
        return "(%s)(%s)" % (self.ADDRESS_TYPE, " + ".join(terms))

    @staticmethod
    def segment_base(segment):
        """The C of a segment's base address ("fs")."""
        raise NotLifted("segment " + segment)

    @staticmethod
    def memory_load(memory, address):
        if memory.size == 10:
            return "%s(%s)" % (EXTENDED_LOAD, address)
        if memory.kind in FLOAT_LOAD:
            return "%s(%s)" % (FLOAT_LOAD[memory.kind], address)
        return "%s(%s)" % (LOAD[memory.size], address)

    @staticmethod
    def memory_store(memory, address, value):
        if memory.size == 10:
            return "%s(%s, %s);" % (EXTENDED_STORE, address, value)
        if memory.kind in FLOAT_STORE:
            return "%s(%s, %s);" % (FLOAT_STORE[memory.kind], address, value)
        return "%s(%s, (%s)(%s));" % (STORE[memory.size], address, UNSIGNED[memory.size], value)

    @staticmethod
    def xmm(number):
        return "C.xmm[%d]" % number

    @staticmethod
    def mm(number):
        return "C.mm[%d]" % number

    @staticmethod
    def x87_register(index):
        return "ST(%d)" % index

    @staticmethod
    def x87_round(value):
        return "fpu_round(c, %s)" % value

    @staticmethod
    def vector_select(mask, a, b):
        return "VSEL(%s, %s, %s)" % (mask, a, b)

    @staticmethod
    def vector_float_to_int32_truncated(value):
        # out of range or NaN -> 0x80000000 like SSE; only in-range lanes are converted (others would be poison)
        return ("({ v4f v_ = %s; v4i bad_ = (v_ != v_) | (v_ >= 2147483648.0f) | (v_ < -2147483648.0f);"
                " VSEL(bad_, V4I_MIN, __builtin_convertvector(VSEL(bad_, (v4f){0}, v_), v4i)); })" % value)

    @staticmethod
    def float_to_int64_truncated(value):
        return "(uint64_t)cvt_i64((double)(%s))" % value

    # The flags are variables named after them (cf, zf...). PF and DF go through these hooks, which ParityByte and
    # NoDirectionFlag change.

    def flag_value(self, name):
        if name == "pf":
            return self.parity_flag_value()
        if name == "df":
            return self.direction_flag_value()
        return name

    def flag_store(self, name, value):
        if name == "df":
            return self.direction_flag_store(value)
        return "%s = %s;" % (name, value)

    @staticmethod
    def parity_flag_value():
        return "pf"

    @staticmethod
    def parity_store(result):
        # the compiler drops the store where nothing reads pf
        return "pf = !__builtin_parity((uint8_t)(%s));" % result

    @staticmethod
    def direction_flag_value():
        return "df"

    @staticmethod
    def constant_flag(name):
        """A flag the runtime fixes, as 0 or 1 (the emitter then leaves out the branches that can't run), or None."""
        return None

    @staticmethod
    def direction_flag_store(value):
        return "df = %s;" % value

    def atomic_pointer(self, memory, address):
        return "(%s *)%s" % (UNSIGNED[memory.size], self.HOST_POINTER % address)

    def copy(self, destination, source, count, size):
        # where the destination starts inside the source, element by element (MSVC fills arrays that way; memmove
        # wouldn't repeat the values); otherwise memmove
        names = dict(destination=destination, source=source, count=count, size=size, address=self.ADDRESS_TYPE,
                     load=LOAD[size], store=STORE[size], to=self.HOST_POINTER % "d_",
                     source_pointer=self.HOST_POINTER % "s_")
        return ("{ %(address)s k = %(count)s, s_ = %(source)s, d_ = %(destination)s;"
                " if (d_ > s_ && d_ < s_ + k * %(size)d) {"
                " for (%(address)s j = 0; j < k; j++) %(store)s(d_ + j * %(size)d, %(load)s(s_ + j * %(size)d)); }"
                " else memmove(%(to)s, %(source_pointer)s, (size_t)k * %(size)d); }" % names)

    def fill(self, destination, value, count):
        return "memset(%s, (uint8_t)(%s), %s);" % (self.HOST_POINTER % destination, value, count)


class ParityByte:
    """PF kept as the byte pr whose parity it is: computed (parity8) only when something reads it."""

    @staticmethod
    def parity_flag_value():
        return "parity8(pr)"

    @staticmethod
    def parity_store(result):
        return "pr = (uint8_t)(%s);" % result


class NoDirectionFlag:
    """No DF variable: the direction flag is always clear (cld does nothing, std isn't translated)."""

    @staticmethod
    def direction_flag_value():
        return "0"

    @staticmethod
    def direction_flag_store(value):
        raise NotLifted("the direction flag")

    @staticmethod
    def constant_flag(name):
        return 0 if name == "df" else None


def translate(emitter, instruction, mnemonic, reg_name, machine=MACHINE_32):
    """The C of an instruction through the IR: a block, "" for an instruction that does nothing (fnop), or None when
    the IR or the target doesn't cover it. mnemonic is the translator's; reg_name gives capstone's name of a register
    id; machine is lift_common's MACHINE_32 or MACHINE_64."""
    statements = lift(instruction, mnemonic, reg_name, machine)
    if statements is None:
        return None
    if not statements:
        return ""
    try:
        return emitter.block(statements)
    except NotLifted:
        return None


def translate_condition(emitter, suffix):
    """The C of a condition-code suffix ("ne", "be"...) through the IR, or None."""
    condition = condition_code(suffix)
    if condition is None:
        return None
    try:
        return emitter.expression(condition)
    except NotLifted:
        return None
