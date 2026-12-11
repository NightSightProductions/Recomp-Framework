"""Flag instructions (as capstone decodes them) -> IR: clc, stc, cmc, cld, std, lahf, sahf, pushfd and popfd.

The FLAGS image these build and read has CF (bit 0), PF (2), ZF (6), SF (7), DF (10) and OF (11); bit 1 is always set,
and pushfd also sets IF (9). The translators don't keep AF, TF or the system flags.

The Lifter (lift.py) uses FlagLifter's methods.
"""
from .lift_common import ESP, MACHINE_32, STACK_TOP, bit, push_value, truncate
from .nodes import Const, Flag, Memory, Op, Parity, Read, Temp, Write, FLAG_SIZE

# flag -> its bit in FLAGS
FLAG_BITS = {"cf": 0, "pf": 2, "zf": 6, "sf": 7, "df": 10, "of": 11}
# the flags lahf and sahf move to and from ah
AH_FLAGS = ("cf", "pf", "zf", "sf")
PUSHFD_FLAGS = ("cf", "pf", "zf", "sf", "df", "of")
ALWAYS_SET = 0x2
INTERRUPTS_ENABLED = 0x200
FIXED = {"clc": ("cf", 0), "stc": ("cf", 1), "cld": ("df", 0), "std": ("df", 1)}


def flags_image(flags, fixed_bits):
    """The FLAGS bits of `flags` and `fixed_bits`, as a 32-bit value."""
    image = Const(fixed_bits, 4)
    for name in flags:
        value = Read(Flag(name))
        if FLAG_BITS[name]:
            value = Op("<<", (value, Const(FLAG_BITS[name], 4)), 4)
        image = Op("|", (image, value), 4)
    return image


def load_flags(image, flags):
    """The flags set from the bits of a FLAGS image (a Read of a temp)."""
    statements = []
    for name in flags:
        bit_value = bit(image, FLAG_BITS[name])
        if name == "pf":
            # PF is kept as a byte whose parity gives it: 0 (even) sets it, 1 clears it
            statements.append(Write(Flag("pf"), Parity(Op("select", (bit_value, Const(0, 1), Const(1, 1)), 1))))
        else:
            statements.append(Write(Flag(name), bit_value))
    return statements


class FlagLifter:
    """The flag-instruction part of the Lifter."""

    def flag_instruction(self, mnemonic, ops):
        """The statements of a flag instruction, or None when it isn't one."""
        if ops:
            return None
        if mnemonic in FIXED:
            name, value = FIXED[mnemonic]
            return [Write(Flag(name), Const(value, FLAG_SIZE))]
        if mnemonic == "cmc":
            return [Write(Flag("cf"), Op("!", (Read(Flag("cf")),), FLAG_SIZE))]
        ah = self.machine.registers["ah"]
        if mnemonic == "lahf":
            return [Write(ah, truncate(flags_image(AH_FLAGS, ALWAYS_SET), 1))]
        if mnemonic == "sahf":
            v = Temp("v", 1)
            return [Write(v, Read(ah))] + load_flags(Read(v), AH_FLAGS)
        if self.machine != MACHINE_32:
            return None   # pushfd and popfd: 32-bit code (pushfq and popfq aren't lifted yet)
        if mnemonic == "pushfd":
            return push_value(MACHINE_32, flags_image(PUSHFD_FLAGS, ALWAYS_SET | INTERRUPTS_ENABLED))
        if mnemonic == "popfd":
            v = Temp("f", 4)
            return ([Write(v, Read(Memory(STACK_TOP, 4))), Write(ESP, Op("+", (Read(ESP), Const(4, 4)), 4))]
                    + load_flags(Read(v), PUSHFD_FLAGS))
        return None
