"""Lock-prefixed instructions and the always-atomic cmpxchg/xadd, as host atomics (guest memory is identity-mapped,
so a guest address is a host pointer)."""
from capstone import x86 as X

from .registers import UNSIGNED, SIZE_BITS, Unsupported

ACCUMULATOR = {1: "al", 2: "ax", 4: "eax", 8: "rax"}
ALWAYS_ATOMIC = ("cmpxchg", "xadd", "cmpxchg16b")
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
        if operation == "cmpxchg16b" and ops[0].type == X.X86_OP_MEM:
            self.compare_exchange_16(ops[0])
            return True
        if ops[0].type != X.X86_OP_MEM:
            # cmpxchg/xadd with a register destination: nothing to make atomic
            if operation == "xadd":
                self.exchange_add_registers(ops[0], ops[1])
                return True
            if operation == "cmpxchg":
                self.compare_exchange_register(ops[0], ops[1])
                return True
            raise Unsupported(mnemonic)
        size = ops[0].size
        pointer = "(%s *)(uintptr_t)%s" % (UNSIGNED[size], self.address(ops[0]))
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
        raise Unsupported(mnemonic)

    def compare_exchange_16(self, op):
        # compare rdx:rax with m128: equal -> ZF=1, m128 = rcx:rbx; else ZF=0, rdx:rax = m128 (other flags kept).
        # A 16-byte compare-exchange is CASP on arm64 (LSE); the operand is 16-byte aligned, as x86 requires.
        pointer = "(unsigned __int128 *)(uintptr_t)%s" % self.address(op)
        self.emit("{ unsigned __int128 exp = ((unsigned __int128)C.rdx << 64) | C.rax,"
                  " des = ((unsigned __int128)C.rcx << 64) | C.rbx; "
                  "zf = __atomic_compare_exchange_n(%s, &exp, des, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); "
                  "if (!zf) { C.rax = (uint64_t)exp; C.rdx = (uint64_t)(exp >> 64); } }" % pointer)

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
        self.emit("{ %(type)s cur = %(current)s, exp = (%(type)s)C.rax, r = (%(type)s)(exp - cur); cf = exp < cur;"
                  " of = (((exp ^ cur) & (exp ^ r)) >> %(top)d) & 1; %(flags)s"
                  " if (zf) { %(store_new)s } else { %(store_accumulator)s } }" % names)

    def exchange_add(self, pointer, size, source):
        names = dict(type=UNSIGNED[size], pointer=pointer, top=SIZE_BITS[size] - 1)
        names["b_fetch"] = self.read(source)
        names["b"] = self.read(source)
        names["store_source"] = self.write(source, "a")
        names["flags"] = self.result_flags("r", size)
        self.emit("{ %(type)s a = __atomic_fetch_add(%(pointer)s, %(b_fetch)s, __ATOMIC_SEQ_CST), b = %(b)s,"
                  " r = (%(type)s)(a + b); %(store_source)s cf = r < a;"
                  " of = ((~(a ^ b) & (a ^ r)) >> %(top)d) & 1; %(flags)s }" % names)

    def compare_exchange(self, pointer, size, source):
        names = dict(type=UNSIGNED[size], pointer=pointer, top=SIZE_BITS[size] - 1)
        names["new"] = self.read(source)
        names["on_failure"] = "if (!ok) { %s }" % self.write_named(ACCUMULATOR[size], "exp")
        names["flags"] = self.result_flags("r", size)
        self.emit("{ %(type)s exp = (%(type)s)C.rax, acc = exp, r;"
                  " int ok = __atomic_compare_exchange_n(%(pointer)s, &exp, %(new)s, 0, __ATOMIC_SEQ_CST,"
                  " __ATOMIC_SEQ_CST); %(on_failure)s r = (%(type)s)(acc - exp); cf = acc < exp;"
                  " of = (((acc ^ exp) & (acc ^ r)) >> %(top)d) & 1; %(flags)s zf = ok; }" % names)

    def atomic_arithmetic(self, operation, pointer, size, ops):
        if operation in ("inc", "dec"):
            value = "1"
        else:
            value = self.read(ops[1], size)
        function = FETCH_FUNCTION[operation]
        top = SIZE_BITS[size] - 1
        # CF and OF for add and sub; logic clears them; inc and dec (which keep CF) set no flags here
        if function == "add" and operation == "add":
            carry_overflow = "cf = r < a; of = ((~(a ^ b) & (a ^ r)) >> %d) & 1;" % top
        elif function == "sub" and operation == "sub":
            carry_overflow = "cf = a < b; of = (((a ^ b) & (a ^ r)) >> %d) & 1;" % top
        elif function in ("or", "and", "xor"):
            carry_overflow = "of = 0; cf = 0;"
        else:
            carry_overflow = ""
        names = dict(type=UNSIGNED[size], value=value, function=function, pointer=pointer,
                     operator=OPERATOR[function], flags=self.result_flags("r", size), carry_overflow=carry_overflow)
        self.emit("{ %(type)s b = (%(type)s)%(value)s, a = __atomic_fetch_%(function)s(%(pointer)s, b, __ATOMIC_SEQ_CST),"
                  " r = (%(type)s)(a %(operator)s b); %(flags)s %(carry_overflow)s }" % names)

    def atomic_bit_test(self, operation, pointer, size, offset):
        unsigned_type = UNSIGNED[size]
        if offset.type == X.X86_OP_IMM:
            bit = "(%d & %d)" % (offset.imm, SIZE_BITS[size] - 1)
        else:
            bit = "(%s & %d)" % (self.read(offset, size), SIZE_BITS[size] - 1)
        if operation == "btr":
            mask = "~((%s)1 << %s)" % (unsigned_type, bit)
        else:
            mask = "((%s)1 << %s)" % (unsigned_type, bit)
        self.emit("{ %s a = __atomic_fetch_%s(%s, %s, __ATOMIC_SEQ_CST); cf = (a >> %s) & 1; }"
                  % (unsigned_type, BIT_FETCH_FUNCTION[operation], pointer, mask, bit))
