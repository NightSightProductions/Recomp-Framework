"""Bit instructions (as capstone decodes them) -> IR: bit tests, bit scans and counts, and bswap.

The Lifter (lift.py) uses BitLifter's methods. Not lifted yet: a bit test of memory with a register offset (a bit
string: the offset can reach outside the operand), which needs a computed address.
"""
from capstone import x86 as X

from .errors import NotLifted
from .lift_common import truncate, widen
from .nodes import Const, Flag, If, Op, Parity, Read, Temp, Write, FLAG_SIZE

BIT_TESTS = ("bt", "bts", "btr", "btc")
# the operand after a bit test, from its value v and the tested bit b (None: unchanged)
BIT_TEST_UPDATE = {"bt": None, "bts": "|", "btr": "andn", "btc": "^"}
BIT_SCANS = ("bsf", "bsr", "tzcnt", "lzcnt", "popcnt")


class BitLifter:
    """The bit-instruction part of the Lifter."""

    def bits(self, mnemonic, ops):
        """The statements of a bit instruction, or None when it isn't one."""
        if mnemonic in BIT_TESTS and len(ops) == 2:
            return self.bit_test(mnemonic, *ops)
        if mnemonic in BIT_SCANS and len(ops) == 2:
            return self.bit_scan(mnemonic, *ops)
        if mnemonic == "bswap" and len(ops) == 1:
            destination = self.location(ops[0])
            if destination.size not in (4, 8):
                raise NotLifted("16-bit bswap")
            return [Write(destination, Op("bswap", (Read(destination),), destination.size))]
        return None

    def bit_test(self, mnemonic, destination_op, offset_op):
        """bt, bts, btr and btc: CF is the bit, which bts sets, btr clears and btc flips."""
        if destination_op.type == X.X86_OP_MEM and offset_op.type == X.X86_OP_REG:
            raise NotLifted("bit string")
        destination = self.location(destination_op)
        size = destination.size
        v, b = Temp("v", size), Temp("b", size)
        number = Op("&", (self.value(offset_op, size), Const(8 * size - 1, size)), size)
        statements = [Write(v, Read(destination)),
                      Write(b, Op("<<", (Const(1, size), number), size)),
                      Write(Flag("cf"), Op("!=", (Op("&", (Read(v), Read(b)), size), Const(0, size)), FLAG_SIZE))]
        update = BIT_TEST_UPDATE[mnemonic]
        if update == "andn":
            updated = Op("&", (Read(v), Op("~", (Read(b),), size)), size)
        elif update:
            updated = Op(update, (Read(v), Read(b)), size)
        else:
            return statements
        return statements + [Write(destination, updated)]

    def bit_scan(self, mnemonic, destination_op, source_op):
        """bsf and bsr (the destination is kept when the source is 0), tzcnt, lzcnt and popcnt. Counted in 32 bits,
        or 64 for a 64-bit operand."""
        destination = self.location(destination_op)
        size = destination.size
        bits = 8 * size
        work = max(size, 4)
        v = Temp("v", work)
        statements = [Write(v, widen(self.value(source_op), work))]
        source_is_zero = Op("==", (Read(v), Const(0, work)), FLAG_SIZE)
        source_is_set = Op("!=", (Read(v), Const(0, work)), FLAG_SIZE)
        if mnemonic in ("bsf", "bsr"):
            if mnemonic == "bsf":
                index = Op("ctz", (Read(v),), 4)
            else:
                index = Op("-", (Const(8 * work - 1, 4), Op("clz", (Read(v),), 4)), 4)
            return statements + [Write(Flag("zf"), source_is_zero),
                                 If(source_is_set, (Write(destination, truncate(index, size)),))]
        if mnemonic == "popcnt":
            # clears OF, SF, CF and PF (PF: an odd parity, from the byte 1)
            return statements + [Write(destination, truncate(Op("popcount", (Read(v),), 4), size)),
                                 Write(Flag("zf"), source_is_zero), Write(Flag("cf"), Const(0, FLAG_SIZE)),
                                 Write(Flag("of"), Const(0, FLAG_SIZE)), Write(Flag("sf"), Const(0, FLAG_SIZE)),
                                 Write(Flag("pf"), Parity(Const(1, 1)))]
        # tzcnt and lzcnt: the operand's width for a source of 0; lzcnt counts in 32 bits, less the bits above
        # the operand
        r = Temp("r", 4)
        if mnemonic == "tzcnt":
            count = Op("ctz", (Read(v),), 4)
        else:
            count = Op("-", (Op("clz", (Read(v),), 4), Const(8 * work - bits, 4)), 4)
        return statements + [Write(r, Op("select", (source_is_set, count, Const(bits, 4)), 4)),
                             Write(Flag("cf"), source_is_zero),
                             Write(Flag("zf"), Op("==", (Read(r), Const(0, 4)), FLAG_SIZE)),
                             Write(destination, truncate(Read(r), size))]

