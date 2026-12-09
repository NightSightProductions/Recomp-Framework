"""Atomic instructions: xchg with memory, lock-prefixed read-modify-writes and cmpxchg8b. Other threads may use the
same memory (spinlocks, reference counts, InterlockedExchange-style code), so they stay atomic on the host."""
from capstone import x86 as X

from .registers import Unsupported

EXCHANGE_TYPES = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t"}
FETCH_OPERATIONS = {"inc": "__atomic_add_fetch", "add": "__atomic_add_fetch",
                    "dec": "__atomic_sub_fetch", "sub": "__atomic_sub_fetch"}
LOGIC_FETCH_OPERATIONS = {"or": "__atomic_or_fetch", "and": "__atomic_and_fetch", "xor": "__atomic_xor_fetch"}


class AtomicOps:
    def atomics(self, instruction):
        mnemonic = instruction.mnemonic
        ops = instruction.operands
        if mnemonic == "xchg":
            self.exchange(ops)
        elif mnemonic in ("lock cmpxchg8b", "cmpxchg8b"):
            self.cmpxchg8b(ops[0])
        elif mnemonic.startswith("lock "):
            self.locked(mnemonic, ops)
        else:
            return False
        return True

    def exchange(self, ops):
        a, b = ops
        if b.type == X.X86_OP_MEM and a.type != X.X86_OP_MEM:
            a, b = b, a
        if a.type == X.X86_OP_MEM and a.size in EXCHANGE_TYPES:
            # xchg with memory is implicitly locked on x86
            c_type = EXCHANGE_TYPES[a.size]
            self.emit("{ uint32_t t = __atomic_exchange_n((%s *)(M + %s), (%s)%s, __ATOMIC_SEQ_CST); %s }"
                      % (c_type, self.address(a), c_type, self.read(b), self.write(b, "t")))
            return
        self.emit("{ uint32_t t = %s; %s %s }" % (self.read(a), self.write(a, self.read(b)), self.write(b, "t")))

    def cmpxchg8b(self, op):
        """Compare edx:eax with [m64]; equal: store ecx:ebx, else load it into edx:eax. An unaligned operand can't
        be a host atomic: it is compared and stored plainly."""
        address = self.address(op)
        self.emit("{ uint64_t exp = ((uint64_t)C.edx << 32) | C.eax, des = ((uint64_t)C.ecx << 32) | C.ebx;"
                  " uint32_t ga = %s;"
                  " if ((ga & 7) == 0) zf = __atomic_compare_exchange_n((uint64_t *)(M + ga), &exp, des, 0,"
                  " __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);"
                  " else { uint64_t cur = rd64(ga); zf = cur == exp; if (zf) wr64(ga, des); else exp = cur; }"
                  " if (!zf) { C.eax = (uint32_t)exp; C.edx = (uint32_t)(exp >> 32); } }" % address)

    def locked(self, mnemonic, ops):
        """lock xadd / inc / dec / add / sub / cmpxchg / or / and / xor on a 32-bit memory operand."""
        operation = mnemonic[len("lock "):]
        destination = ops[0]
        if destination.type != X.X86_OP_MEM or destination.size != 4:
            raise Unsupported(mnemonic)
        pointer = "(uint32_t *)(M + %s)" % self.address(destination)
        if operation == "xadd":
            self.emit("{ uint32_t b = %s; uint32_t a = __atomic_fetch_add(%s, b, __ATOMIC_SEQ_CST); uint32_t r = a + b;"
                      " cf = r < a; of = (((a ^ r) & (b ^ r)) >> 31) & 1; %s %s }"
                      % (self.read(ops[1]), pointer, self.result_flags("r", 4), self.write(ops[1], "a")))
        elif operation in FETCH_OPERATIONS:
            if operation in ("inc", "dec"):
                amount = "1u"
            else:
                amount = self.read(ops[1], 4)
            self.emit("{ uint32_t r = %s(%s, %s, __ATOMIC_SEQ_CST); %s }"
                      % (FETCH_OPERATIONS[operation], pointer, amount, self.result_flags("r", 4)))
        elif operation == "cmpxchg":
            self.emit("{ uint32_t exp = C.eax; zf = __atomic_compare_exchange_n(%s, &exp, %s, 0, __ATOMIC_SEQ_CST,"
                      " __ATOMIC_SEQ_CST); if (!zf) C.eax = exp; }" % (pointer, self.read(ops[1])))
        elif operation in LOGIC_FETCH_OPERATIONS:
            self.emit("{ uint32_t r = %s(%s, %s, __ATOMIC_SEQ_CST); cf = of = 0; %s }"
                      % (LOGIC_FETCH_OPERATIONS[operation], pointer, self.read(ops[1], 4), self.result_flags("r", 4)))
        else:
            raise Unsupported(mnemonic)
