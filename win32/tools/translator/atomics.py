"""Lock-prefixed instructions and the always-atomic cmpxchg/xadd/cmpxchg8b, as host atomics on the guest memory
window (G2H: the host address of a guest address)."""
from capstone import x86 as X

from .registers import UNSIGNED, SIZE_BITS, ACCUMULATOR, Unsupported

ALWAYS_ATOMIC = ("cmpxchg", "xadd", "cmpxchg8b")
ARITHMETIC = ("inc", "dec", "add", "sub", "or", "and", "xor")
FETCH_FUNCTION = {"inc": "add", "dec": "sub", "add": "add", "sub": "sub", "or": "or", "and": "and", "xor": "xor"}
OPERATOR = {"add": "+", "sub": "-", "or": "|", "and": "&", "xor": "^"}
BIT_FETCH_FUNCTION = {"bts": "or", "btr": "and", "btc": "xor"}


class AtomicOps:
    """Atomic instructions for FuncGen."""

    def atomic(self, instruction, mnemonic, ops):
        if mnemonic.startswith("lock "):
            operation = mnemonic[5:]
        elif mnemonic in ALWAYS_ATOMIC:
            operation = mnemonic
        else:
            return False
        destination = ops[0]
        size = destination.size
        unsigned_type = UNSIGNED[size]
        if operation == "cmpxchg8b":
            self.compare_exchange_8(destination)
            return True
        if destination.type != X.X86_OP_MEM:
            # cmpxchg/xadd with a register destination: nothing to make atomic
            if operation == "xadd":
                self.exchange_add_registers(destination, ops[1])
                return True
            if operation == "cmpxchg":
                self.compare_exchange_register(destination, ops[1])
                return True
            raise Unsupported(mnemonic)
        pointer = "(%s *)G2H(%s)" % (unsigned_type, self.address(destination))
        if operation == "xadd":
            self.exchange_add(pointer, size, ops[1])
            return True
        if operation == "cmpxchg":
            self.compare_exchange(pointer, size, ops[1])
            return True
        if operation in ARITHMETIC:
            self.atomic_arithmetic(operation, pointer, size, ops)
            return True
        if operation in BIT_FETCH_FUNCTION:
            self.atomic_bit_test(operation, pointer, size, ops[1])
            return True
        if operation == "xchg":
            return self.alu(instruction, "xchg", ops)
        raise Unsupported(mnemonic)

    def compare_exchange_8(self, op):
        # compare edx:eax with m64: equal -> ZF=1, m64 = ecx:ebx; else ZF=0, edx:eax = m64 (other flags kept)
        pointer = "(uint64_t *)G2H(%s)" % self.address(op)
        self.emit("{ uint64_t exp = ((uint64_t)C.edx << 32) | C.eax, nv = ((uint64_t)C.ecx << 32) | C.ebx;"
                  " zf = __atomic_compare_exchange_n(%s, &exp, nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);"
                  " if (!zf) { C.eax = (uint32_t)exp; C.edx = (uint32_t)(exp >> 32); } }" % pointer)

    def exchange_add_registers(self, destination, source):
        size = destination.size
        names = dict(type=UNSIGNED[size])
        names["a"] = self.read(destination)
        names["b"] = self.read(source)
        names["store_source"] = self.write(source, "a")
        names["store_destination"] = self.write(destination, "r")
        names["flags"] = self.result_flags("r", size)
        self.emit("{ %(type)s a = %(a)s, b = %(b)s, r = (%(type)s)(a + b); %(store_source)s %(store_destination)s"
                  " cf = r < a; %(flags)s }" % names)

    def compare_exchange_register(self, destination, source):
        size = destination.size
        names = dict(type=UNSIGNED[size], top=SIZE_BITS[size] - 1)
        names["current"] = self.read(destination)
        names["flags"] = self.result_flags("r", size)
        names["store_new"] = self.write(destination, self.read(source))
        names["store_accumulator"] = self.write_named(ACCUMULATOR[size], "cur")
        self.emit("{ %(type)s cur = %(current)s, exp = (%(type)s)C.eax, r = (%(type)s)(exp - cur); cf = exp < cur;"
                  " of = (((exp ^ cur) & (exp ^ r)) >> %(top)d) & 1; %(flags)s"
                  " if (zf) { %(store_new)s } else { %(store_accumulator)s } }" % names)

    def exchange_add(self, pointer, size, source):
        names = dict(type=UNSIGNED[size], pointer=pointer, top=SIZE_BITS[size] - 1)
        names["b"] = self.read(source)
        names["store_source"] = self.write(source, "a")
        names["flags"] = self.result_flags("r", size)
        self.emit("{ %(type)s b = %(b)s, a = __atomic_fetch_add(%(pointer)s, b, __ATOMIC_SEQ_CST),"
                  " r = (%(type)s)(a + b);"
                  " %(store_source)s cf = r < a; of = ((~(a ^ b) & (a ^ r)) >> %(top)d) & 1; %(flags)s }" % names)

    def compare_exchange(self, pointer, size, source):
        names = dict(type=UNSIGNED[size], pointer=pointer, top=SIZE_BITS[size] - 1)
        names["new"] = self.read(source)
        names["on_failure"] = "if (!ok) { %s }" % self.write_named(ACCUMULATOR[size], "exp")
        names["flags"] = self.result_flags("r", size)
        self.emit("{ %(type)s exp = (%(type)s)C.eax, acc = exp, r;"
                  " int ok = __atomic_compare_exchange_n(%(pointer)s, &exp, %(new)s, 0, __ATOMIC_SEQ_CST,"
                  " __ATOMIC_SEQ_CST); %(on_failure)s r = (%(type)s)(acc - exp); cf = acc < exp;"
                  " of = (((acc ^ exp) & (acc ^ r)) >> %(top)d) & 1; %(flags)s zf = ok; }" % names)

    def atomic_arithmetic(self, operation, pointer, size, ops):
        unsigned_type = UNSIGNED[size]
        top = SIZE_BITS[size] - 1
        if operation in ("inc", "dec"):
            value = "1"
        else:
            value = self.read(ops[1], size)
        function = FETCH_FUNCTION[operation]
        # the flags of the plain instruction: CF and OF for add and sub, logic clears them, inc and dec keep CF
        if operation == "add":
            carry_overflow = "cf = r < a; of = ((~(a ^ b) & (a ^ r)) >> %d) & 1;" % top
        elif operation == "sub":
            carry_overflow = "cf = a < b; of = (((a ^ b) & (a ^ r)) >> %d) & 1;" % top
        elif function in ("or", "and", "xor"):
            carry_overflow = "of = 0; cf = 0;"
        elif operation == "inc":
            carry_overflow = "of = r == (%s)((%s)1 << %d);" % (unsigned_type, unsigned_type, top)
        else:
            carry_overflow = "of = a == (%s)((%s)1 << %d);" % (unsigned_type, unsigned_type, top)
        names = dict(type=unsigned_type, value=value, function=function, pointer=pointer,
                     operator=OPERATOR[function], flags=self.result_flags("r", size), carry_overflow=carry_overflow)
        self.emit("{ %(type)s b = (%(type)s)%(value)s,"
                  " a = __atomic_fetch_%(function)s(%(pointer)s, b, __ATOMIC_SEQ_CST),"
                  " r = (%(type)s)(a %(operator)s b); %(flags)s %(carry_overflow)s }" % names)

    def atomic_bit_test(self, operation, pointer, size, offset):
        unsigned_type = UNSIGNED[size]
        if offset.type == X.X86_OP_IMM:
            bit = "(%d & %d)" % (offset.imm, SIZE_BITS[size] - 1)
        else:
            bit = "(%s & %d)" % (self.read(offset, size), SIZE_BITS[size] - 1)
        if operation == "btr":
            mask = "(%s)~(1u << %s)" % (unsigned_type, bit)
        else:
            mask = "(%s)(1u << %s)" % (unsigned_type, bit)
        self.emit("{ %s a = __atomic_fetch_%s(%s, %s, __ATOMIC_SEQ_CST); cf = (a >> %s) & 1; }"
                  % (unsigned_type, BIT_FETCH_FUNCTION[operation], pointer, mask, bit))
