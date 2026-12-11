"""Lifting of the atomic instructions: the lock-prefixed read-modify-writes, xadd, cmpxchg, and xchg with memory (atomic
on x86 even without lock). Other threads may use the same memory (spinlocks, reference counts, Interlocked*
functions), so the memory access stays one host atomic; the flags are those of the plain instruction."""
from capstone import x86 as X

from .errors import NotLifted
from .lift_common import add_or_subtract, condition, negation, result_flags, top_bit
from .nodes import AtomicCompareExchange, AtomicUpdate, Const, Flag, If, Op, Read, Temp, Write, FLAG_SIZE

# lock <operation> [memory], value -> the operator applied to memory (inc and dec by 1)
LOCKED_UPDATES = {"add": "+", "sub": "-", "inc": "+", "dec": "-", "and": "&", "or": "|", "xor": "^"}
# the accumulator cmpxchg compares with, by operand size
ACCUMULATOR = {1: "al", 2: "ax", 4: "eax", 8: "rax"}


class AtomicLifter:
    def atomic(self, mnemonic, ops):
        """The statements of an atomic instruction, or None when the instruction isn't one."""
        locked = mnemonic.startswith("lock ")
        operation = mnemonic[len("lock "):] if locked else mnemonic
        if operation == "xchg" and len(ops) == 2 and X.X86_OP_MEM in (ops[0].type, ops[1].type):
            return self.atomic_exchange(*ops)
        if operation == "xadd" and len(ops) == 2:
            return self.exchange_add(*ops)
        if operation == "cmpxchg" and len(ops) == 2:
            return self.compare_exchange(*ops)
        if not locked:
            return None
        if operation in LOCKED_UPDATES and ops and ops[0].type == X.X86_OP_MEM:
            return self.locked_update(operation, ops)
        raise NotLifted(mnemonic)

    def atomic_exchange(self, first_op, second_op):
        """xchg of a register and memory."""
        if first_op.type == X.X86_OP_MEM:
            first_op, second_op = second_op, first_op
        register, memory = self.location(first_op), self.location(second_op)
        old = Temp("old", memory.size)
        return [AtomicUpdate(old, memory, "exchange", Read(register)), Write(register, Read(old))]

    def exchange_add(self, destination_op, source_op):
        """xadd: the destination becomes the sum, the source the destination's old value; the flags of add."""
        destination, source = self.location(destination_op), self.location(source_op)
        size = destination.size
        a, b = Temp("a", size), Temp("b", size)
        if destination_op.type == X.X86_OP_MEM:
            statements = [Write(b, Read(source)), AtomicUpdate(a, destination, "+", Read(b))]
        else:
            statements = [Write(a, Read(destination)), Write(b, Read(source))]
        statements += add_or_subtract("+", a, b)
        statements.append(Write(source, Read(a)))
        if destination_op.type != X.X86_OP_MEM:
            # after the source, as x86 does: xadd eax, eax leaves the sum
            statements.append(Write(destination, Read(Temp("r", size))))
        return statements

    def compare_exchange(self, destination_op, source_op):
        """cmpxchg [memory], source: where memory holds the accumulator, it becomes the source; otherwise the
        accumulator gets memory's value. The flags are those of cmp accumulator, memory."""
        if destination_op.type != X.X86_OP_MEM:
            raise NotLifted("cmpxchg with a register")
        memory = self.location(destination_op)
        size = memory.size
        accumulator = self.named_register(ACCUMULATOR[size])
        a, expected, ok = Temp("a", size), Temp("b", size), Temp("ok", FLAG_SIZE)
        statements = [Write(a, Read(accumulator)), Write(expected, Read(a)),
                      AtomicCompareExchange(ok, memory, expected, self.value(source_op, size))]
        # expected now holds memory's old value either way
        statements += add_or_subtract("-", a, expected)
        return statements + [If(negation(Read(ok)), (Write(accumulator, Read(expected)),))]

    def locked_update(self, operation, ops):
        """lock add, sub, inc, dec, and, or and xor on memory."""
        memory = self.location(ops[0])
        size = memory.size
        a, b, r = Temp("a", size), Temp("b", size), Temp("r", size)
        if operation in ("inc", "dec"):
            value = Const(1, size)
        else:
            value = self.value(ops[1], size)
        operator = LOCKED_UPDATES[operation]
        statements = [Write(b, value), AtomicUpdate(a, memory, operator, Read(b))]
        if operation in ("add", "sub"):
            return statements + add_or_subtract(operator, a, b)
        statements.append(Write(r, Op(operator, (Read(a), Read(b)), size)))
        smallest_negative = Const(1 << top_bit(size), size)
        if operation == "inc":   # CF is kept
            statements.append(Write(Flag("of"), condition("==", Read(r), smallest_negative)))
        elif operation == "dec":
            statements.append(Write(Flag("of"), condition("==", Read(a), smallest_negative)))
        else:
            statements += [Write(Flag("cf"), Const(0, FLAG_SIZE)), Write(Flag("of"), Const(0, FLAG_SIZE))]
        return statements + result_flags(Read(r), size)
