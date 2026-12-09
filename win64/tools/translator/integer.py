"""Integer instructions: arithmetic, logic, shifts, bit operations, multiply and divide.

Each instruction becomes one C block on the operands' unsigned values (a, b, the result r) that also sets the flags
x86 defines for it. The templates use named fields: %(type)s is the operand's unsigned C type, %(top)d the number of
its sign bit.
"""
from capstone import x86 as X

from .registers import UNSIGNED, SIGNED, SIZE_BITS

ADD_SUB = ("add", "sub", "cmp", "adc", "sbb")
LOGIC = {"and": "&", "or": "|", "xor": "^", "test": "&"}
SHIFTS = ("shl", "sal", "shr", "sar", "rol", "ror", "rcl", "rcr")
BIT_TESTS = ("bt", "bts", "btr", "btc")
BIT_SCANS = ("bsf", "bsr", "tzcnt", "lzcnt", "popcnt")
# bit test in memory with a register offset: the byte written back
BIT_STRING_UPDATE = {"bt": "", "bts": "wr8(a, v | (1u << k));", "btr": "wr8(a, v & ~(1u << k));",
                     "btc": "wr8(a, v ^ (1u << k));"}
BIT_TEST_UPDATE = {"bt": None, "bts": "v | b", "btr": "v & ~b", "btc": "v ^ b"}


class IntegerOps:
    """Integer instructions for FuncGen."""

    def alu(self, instruction, mnemonic, ops):
        if mnemonic in ADD_SUB and len(ops) == 2:
            self.add_sub(mnemonic, ops[0], ops[1])
            return True
        if mnemonic in LOGIC and len(ops) == 2:
            self.logic(mnemonic, ops[0], ops[1])
            return True
        if mnemonic in ("inc", "dec", "neg", "not"):
            self.unary(mnemonic, ops[0])
            return True
        if mnemonic in SHIFTS:
            self.shift(mnemonic, ops)
            return True
        if mnemonic in ("shld", "shrd"):
            self.double_shift(mnemonic, ops)
            return True
        if mnemonic in BIT_TESTS:
            self.bit_test(mnemonic, ops[0], ops[1])
            return True
        if mnemonic == "crc32":
            self.crc32c(ops[0], ops[1])
            return True
        if mnemonic in BIT_SCANS:
            self.bit_scan(mnemonic, ops[0], ops[1])
            return True
        if mnemonic == "bswap":
            destination = ops[0]
            self.emit(self.write(destination, "__builtin_bswap%d(%s)" % (SIZE_BITS[destination.size],
                                                                         self.read(destination))))
            return True
        if mnemonic == "xchg":
            self.exchange(ops[0], ops[1])
            return True
        if mnemonic in ("imul", "mul", "div", "idiv"):
            return self.muldiv(mnemonic, ops)
        return False

    # ---------------- arithmetic and logic ----------------

    def add_sub(self, mnemonic, destination, source):
        size = destination.size
        names = dict(type=UNSIGNED[size], top=SIZE_BITS[size] - 1)
        names["a"] = self.read(destination)
        names["b"] = self.read(source, size)
        if mnemonic == "adc":
            names["carry_in"] = " + (%s)cf" % UNSIGNED[size]
        elif mnemonic == "sbb":
            names["carry_in"] = " - (%s)cf" % UNSIGNED[size]
        else:
            names["carry_in"] = ""
        if mnemonic in ("add", "adc"):
            # carry: the result wrapped around (with a carry in, it may equal a)
            names["carry"] = "r < a || (cf_in && r == a)" if mnemonic == "adc" else "r < a"
            names["flags"] = self.result_flags("r", size)
            names["store"] = self.write(destination, "r")
            self.emit("{ %(type)s a = %(a)s, b = %(b)s, r; uint64_t cf_in = cf; (void)cf_in;"
                      " r = (%(type)s)(a + b%(carry_in)s); cf = %(carry)s;"
                      " of = ((~(a ^ b) & (a ^ r)) >> %(top)d) & 1; %(flags)s %(store)s }" % names)
        else:
            # borrow: b (with the borrow in) was larger than a
            names["carry"] = "a < b || (cf_in && a == b)" if mnemonic == "sbb" else "a < b"
            names["store"] = "" if mnemonic == "cmp" else self.write(destination, "r")
            names["flags"] = self.result_flags("r", size)
            self.emit("{ %(type)s a = %(a)s, b = %(b)s, r; uint64_t cf_in = cf; (void)cf_in;"
                      " r = (%(type)s)(a - b%(carry_in)s); cf = %(carry)s;"
                      " of = (((a ^ b) & (a ^ r)) >> %(top)d) & 1; %(flags)s %(store)s }" % names)

    def logic(self, mnemonic, destination, source):
        size = destination.size
        same_register = (source.type == X.X86_OP_REG and destination.type == X.X86_OP_REG
                         and source.reg == destination.reg)
        if mnemonic == "xor" and same_register:
            # the zeroing idiom: known flags
            self.emit(self.write(destination, "0") + " cf = 0; of = 0; zf = 1; sf = 0; pr = 0;")
            return
        store = "" if mnemonic == "test" else self.write(destination, "r")
        names = dict(type=UNSIGNED[size], operator=LOGIC[mnemonic], store=store)
        names["a"] = self.read(destination)
        names["b"] = self.read(source, size)
        names["flags"] = self.result_flags("r", size)
        self.emit("{ %(type)s r = (%(type)s)(%(a)s %(operator)s %(b)s); cf = 0; of = 0; %(flags)s %(store)s }" % names)

    def unary(self, mnemonic, destination):
        size = destination.size
        if mnemonic == "not":
            self.emit(self.write(destination, "~%s" % self.read(destination)))
            return
        names = dict(type=UNSIGNED[size], top=SIZE_BITS[size] - 1)
        names["a"] = self.read(destination)
        names["flags"] = self.result_flags("r", size)
        names["store"] = self.write(destination, "r")
        if mnemonic == "neg":
            self.emit("{ %(type)s a = %(a)s, r = (%(type)s)(0 - a); cf = a != 0;"
                      " of = a == (%(type)s)1 << %(top)d; %(flags)s %(store)s }" % names)
            return
        # inc/dec: CF is kept; overflow when the result (inc) or the input (dec) is the smallest negative number
        names["operator"] = "+" if mnemonic == "inc" else "-"
        names["overflow"] = "r" if mnemonic == "inc" else "a"
        self.emit("{ %(type)s a = %(a)s, r = (%(type)s)(a %(operator)s 1);"
                  " of = %(overflow)s == (%(type)s)1 << %(top)d; %(flags)s %(store)s }" % names)

    # ---------------- shifts and rotates ----------------

    def shift_count(self, size, count):
        """The masked count of a shift: an immediate, cl, or 1 (the one-operand forms)."""
        mask = 63 if size == 8 else 31
        if count is None:
            return "1"
        if count.type == X.X86_OP_IMM:
            return "%d" % (count.imm & mask)
        return "(uint32_t)(%s & %d)" % (self.read(count, 1), mask)

    def zero_count_write(self, destination):
        """A zero count changes nothing, except that a 32-bit register write still clears the upper half."""
        if destination.size == 4 and destination.type == X.X86_OP_REG:
            return " else { %s }" % self.write(destination, "a")
        return ""

    def shift(self, mnemonic, ops):
        destination = ops[0]
        size = destination.size
        bits = SIZE_BITS[size]
        unsigned_type = UNSIGNED[size]
        names = dict(type=unsigned_type, bits=bits, top=bits - 1)
        names["unchanged"] = self.zero_count_write(destination)
        names["count"] = self.shift_count(size, ops[1] if len(ops) > 1 else None)
        names["a"] = self.read(destination)
        if mnemonic in ("rol", "ror"):
            if mnemonic == "rol":
                names["body"] = ("k %%= %(bits)d; r = k ? (%(type)s)((a << k) | (a >> (%(bits)d - k))) : a;"
                                 " cf = r & 1; of = ((r >> %(top)d) & 1) ^ cf;" % names)
            else:
                names["below_top"] = bits - 2
                names["body"] = ("k %%= %(bits)d; r = k ? (%(type)s)((a >> k) | (a << (%(bits)d - k))) : a;"
                                 " cf = (r >> %(top)d) & 1; of = cf ^ ((r >> %(below_top)d) & 1);" % names)
            # rotates leave ZF, SF and PF alone
            names["store"] = self.write(destination, "r")
            self.emit("{ %(type)s a = %(a)s, r; uint32_t k = %(count)s; if (k) { %(body)s %(store)s }%(unchanged)s }"
                      % names)
            return
        if mnemonic in ("rcl", "rcr"):
            # through the carry, one bit at a time (rare)
            if mnemonic == "rcl":
                # OF (count 1) = MSB(result) ^ CF
                names["body"] = ("for (uint32_t j = 0; j < k; j++) { uint64_t nc = (r >> %(top)d) & 1;"
                                 " r = (%(type)s)((r << 1) | cf); cf = nc; }"
                                 " if (k == 1) of = ((r >> %(top)d) & 1) ^ cf;" % names)
            else:
                # OF (count 1) = MSB(original) ^ CF(original)
                names["body"] = ("if (k == 1) of = ((r >> %(top)d) & 1) ^ cf;"
                                 " for (uint32_t j = 0; j < k; j++) { uint64_t nc = r & 1;"
                                 " r = (%(type)s)((r >> 1) | ((%(type)s)cf << %(top)d)); cf = nc; }" % names)
            names["store"] = self.write(destination, "r")
            self.emit("{ %(type)s r = %(a)s; uint32_t k = %(count)s; %(body)s %(store)s }" % names)
            return
        if mnemonic in ("shl", "sal"):
            names["body"] = "r = (%(type)s)(a << k); cf = (a >> (%(bits)d - k)) & 1; of = ((r >> %(top)d) & 1) ^ cf;" % names
        elif mnemonic == "shr":
            names["body"] = "r = (%(type)s)(a >> k); cf = (a >> (k - 1)) & 1; of = (a >> %(top)d) & 1;" % names
        else:
            names["signed"] = SIGNED[size]
            names["body"] = ("r = (%(type)s)((%(signed)s)a >> k); cf = ((%(signed)s)a >> (k - 1)) & 1; of = 0;"
                             % names)
        names["flags"] = self.result_flags("r", size)
        names["store"] = self.write(destination, "r")
        self.emit("{ %(type)s a = %(a)s, r; uint32_t k = %(count)s;"
                  " if (k) { %(body)s %(flags)s %(store)s }%(unchanged)s }" % names)

    def double_shift(self, mnemonic, ops):
        """shld/shrd: shift the destination, filling with bits of the source."""
        destination, source, count = ops[0], ops[1], ops[2]
        size = destination.size
        bits = SIZE_BITS[size]
        mask = 63 if size == 8 else 31
        names = dict(type=UNSIGNED[size], bits=bits)
        if count.type == X.X86_OP_IMM:
            names["count"] = "%d" % (count.imm & mask)
        else:
            names["count"] = "(uint32_t)(C.rcx & %d)" % mask
        if mnemonic == "shld":
            names["body"] = "r = (%(type)s)((a << k) | (b >> (%(bits)d - k))); cf = (a >> (%(bits)d - k)) & 1;" % names
        else:
            names["body"] = "r = (%(type)s)((a >> k) | (b << (%(bits)d - k))); cf = (a >> (k - 1)) & 1;" % names
        names["unchanged"] = self.zero_count_write(destination)
        names["a"] = self.read(destination)
        names["b"] = self.read(source, size)
        names["flags"] = self.result_flags("r", size)
        names["store"] = self.write(destination, "r")
        self.emit("{ %(type)s a = %(a)s, b = %(b)s, r; uint32_t k = %(count)s;"
                  " if (k) { %(body)s %(flags)s %(store)s }%(unchanged)s }" % names)

    # ---------------- bit operations ----------------

    def bit_test(self, mnemonic, destination, offset):
        size = destination.size
        if destination.type == X.X86_OP_MEM and offset.type == X.X86_OP_REG:
            # bit string in memory: the register offset may address beyond the operand
            address = self.address(destination)
            self.emit("{ int64_t o = (%s)%s; uint64_t a = %s + (o >> 3); uint8_t v = rd8(a), k = o & 7;"
                      " cf = (v >> k) & 1; %s }"
                      % (SIGNED[size], self.read(offset), address, BIT_STRING_UPDATE[mnemonic]))
            return
        if offset.type == X.X86_OP_IMM:
            bit = "(%d & %d)" % (offset.imm, SIZE_BITS[size] - 1)
        else:
            bit = "(%s & %d)" % (self.read(offset, size), SIZE_BITS[size] - 1)
        update = BIT_TEST_UPDATE[mnemonic]
        value = self.read(destination)
        store = self.write(destination, update) if update else ""
        self.emit("{ %s v = %s, b = (%s)1 << %s; cf = (v & b) != 0; %s }"
                  % (UNSIGNED[size], value, UNSIGNED[size], bit, store))

    def crc32c(self, destination, source):
        """SSE4.2 crc32: the CRC-32C (Castagnoli) of 1, 2, 4 or 8 bytes, which arm64 has instructions for."""
        suffix = {1: "b", 2: "h", 4: "w", 8: "d"}[source.size]
        crc = "__builtin_arm_crc32c%s((uint32_t)%s, (%s)%s)" % (suffix, self.read(destination, 4),
                                                                UNSIGNED[source.size], self.read(source))
        self.emit(self.write(destination, crc, destination.size))

    def bit_scan(self, mnemonic, destination, source):
        size = destination.size
        suffix = {8: "ll", 4: "", 2: ""}[size]   # __builtin_ctz / __builtin_ctzll ...
        value = "(%s)%s" % ("uint64_t" if size == 8 else "uint32_t", self.read(source))
        if mnemonic == "bsf":
            self.emit("{ uint64_t v = %s; zf = v == 0; if (v) %s }"
                      % (value, self.write(destination, "__builtin_ctz%s(v)" % suffix)))
        elif mnemonic == "bsr":
            highest = 63 if size == 8 else 31
            self.emit("{ uint64_t v = %s; zf = v == 0; if (v) %s }"
                      % (value, self.write(destination, "%d - __builtin_clz%s(v)" % (highest, suffix))))
        elif mnemonic == "popcnt":
            self.emit("{ uint64_t v = %s; %s zf = v == 0; cf = 0; }"
                      % (value, self.write(destination, "__builtin_popcount%s(v)" % suffix)))
        elif mnemonic == "tzcnt":
            # GCC emits it (rep bsf) for __builtin_ctz even without -mbmi; same result as bsf for v != 0
            self.emit("{ uint64_t v = %s; uint64_t r = v ? (uint64_t)__builtin_ctz%s(v) : %d; cf = v == 0;"
                      " zf = r == 0; %s }" % (value, suffix, SIZE_BITS[size], self.write(destination, "r")))
        else:
            # lzcnt: a 16-bit operand is counted in a 32-bit value
            extra_zeros = 16 if size == 2 else 0
            self.emit("{ uint64_t v = %s; uint64_t r = v ? (uint64_t)__builtin_clz%s(v) - %d : %d; cf = v == 0;"
                      " zf = r == 0; %s }"
                      % (value, suffix, extra_zeros, SIZE_BITS[size], self.write(destination, "r")))

    def exchange(self, first, second):
        if first.type == X.X86_OP_MEM or second.type == X.X86_OP_MEM:
            # xchg with memory is atomic on x86 even without lock
            if first.type == X.X86_OP_MEM:
                memory, register = first, second
            else:
                memory, register = second, first
            unsigned_type = UNSIGNED[memory.size]
            self.emit("{ %s v = __atomic_exchange_n((%s *)(uintptr_t)%s, %s, __ATOMIC_SEQ_CST); %s }"
                      % (unsigned_type, unsigned_type, self.address(memory), self.read(register),
                         self.write(register, "v")))
            return
        first_value = self.read(first)
        store_first = self.write(first, self.read(second))
        store_second = self.write(second, "t")
        self.emit("{ %s t = %s; %s %s }" % (UNSIGNED[first.size], first_value, store_first, store_second))

    # ---------------- multiply and divide ----------------

    def muldiv(self, mnemonic, ops):
        if mnemonic == "imul" and len(ops) >= 2:
            self.signed_multiply(ops)
            return True
        source = ops[0]
        size = source.size
        value = self.read(source)
        if size == 8:
            self.emit(self.multiply_divide_64(mnemonic, value))
        elif size == 4:
            self.emit(self.multiply_divide_32(mnemonic, value))
        elif size == 2:
            self.emit(self.multiply_divide_16(mnemonic, value))
        else:
            self.emit(self.multiply_divide_8(mnemonic, value))
        return True

    def signed_multiply(self, ops):
        """imul with two or three operands: destination = a * b, truncated; CF = OF = the product didn't fit."""
        destination = ops[0]
        size = destination.size
        if len(ops) == 3:
            a = self.read(ops[1], size)
            b = self.read(ops[2], size)
        else:
            a = self.read(destination)
            b = self.read(ops[1], size)
        if size == 8:
            self.emit("{ __int128 p = (__int128)(int64_t)%s * (int64_t)%s; uint64_t r = (uint64_t)p;"
                      " cf = of = p != (__int128)(int64_t)r; %s %s }"
                      % (a, b, self.result_flags("r", 8), self.write(destination, "r")))
        else:
            names = dict(signed=SIGNED[size], unsigned=UNSIGNED[size], a=a, b=b)
            names["flags"] = self.result_flags("r", size)
            names["store"] = self.write(destination, "r")
            self.emit("{ int64_t p = (int64_t)(%(signed)s)%(a)s * (int64_t)(%(signed)s)%(b)s; %(unsigned)s r = (%(unsigned)s)p;"
                      " cf = of = p != (int64_t)(%(signed)s)r; %(flags)s %(store)s }" % names)

    def multiply_divide_64(self, mnemonic, value):
        """One-operand mul/imul/div/idiv on rdx:rax."""
        if mnemonic == "mul":
            return ("{ unsigned __int128 p = (unsigned __int128)C.rax * %s; C.rax = (uint64_t)p;"
                    " C.rdx = (uint64_t)(p >> 64); cf = of = C.rdx != 0; }" % value)
        if mnemonic == "imul":
            return ("{ __int128 p = (__int128)(int64_t)C.rax * (int64_t)%s; C.rax = (uint64_t)p;"
                    " C.rdx = (uint64_t)((unsigned __int128)p >> 64); cf = of = p != (int64_t)C.rax; }" % value)
        if mnemonic == "div":
            return ("{ unsigned __int128 nn = ((unsigned __int128)C.rdx << 64) | C.rax; uint64_t dd = %s;"
                    " C.rax = (uint64_t)(nn / dd); C.rdx = (uint64_t)(nn %% dd); }" % value)
        return ("{ __int128 nn = (__int128)(((unsigned __int128)C.rdx << 64) | C.rax); int64_t dd = (int64_t)%s;"
                " C.rax = (uint64_t)(int64_t)(nn / dd); C.rdx = (uint64_t)(int64_t)(nn %% dd); }" % value)

    def multiply_divide_32(self, mnemonic, value):
        """One-operand mul/imul/div/idiv on edx:eax."""
        if mnemonic == "mul":
            return ("{ uint64_t p = (uint64_t)(uint32_t)C.rax * %s; C.rax = (uint32_t)p;"
                    " C.rdx = (uint32_t)(p >> 32); cf = of = C.rdx != 0; }" % value)
        if mnemonic == "imul":
            return ("{ int64_t p = (int64_t)(int32_t)C.rax * (int32_t)%s; C.rax = (uint32_t)p;"
                    " C.rdx = (uint32_t)((uint64_t)p >> 32); cf = of = p != (int32_t)p; }" % value)
        if mnemonic == "div":
            return ("{ uint64_t nn = ((uint64_t)(uint32_t)C.rdx << 32) | (uint32_t)C.rax; uint32_t dd = %s;"
                    " C.rax = (uint32_t)(nn / dd); C.rdx = (uint32_t)(nn %% dd); }" % value)
        return ("{ int64_t nn = (int64_t)(((uint64_t)(uint32_t)C.rdx << 32) | (uint32_t)C.rax);"
                " int32_t dd = (int32_t)%s; C.rax = (uint32_t)(int32_t)(nn / dd);"
                " C.rdx = (uint32_t)(int32_t)(nn %% dd); }" % value)

    def multiply_divide_16(self, mnemonic, value):
        """One-operand mul/imul/div/idiv on dx:ax."""
        if mnemonic in ("mul", "imul"):
            if mnemonic == "mul":
                product_type, operand_type = "uint32_t", "uint16_t"
                overflow = "(C.rdx & 0xFFFF) != 0"   # the high half is non-zero
            else:
                product_type, operand_type = "int32_t", "int16_t"
                overflow = "p != (int16_t)p"         # the product doesn't fit in 16 signed bits
            names = dict(product=product_type, operand=operand_type, value=value, overflow=overflow)
            return ("{ %(product)s p = (%(product)s)(%(operand)s)C.rax * (%(operand)s)%(value)s;"
                    " C.rax = (C.rax & ~0xFFFFull) | (uint16_t)p;"
                    " C.rdx = (C.rdx & ~0xFFFFull) | (uint16_t)((uint32_t)p >> 16); cf = of = %(overflow)s; }" % names)
        if mnemonic == "div":
            dividend_type, operand_type = "uint32_t", "uint16_t"
        else:
            dividend_type, operand_type = "int32_t", "int16_t"
        names = dict(dividend=dividend_type, operand=operand_type, value=value)
        return ("{ %(dividend)s nn = (%(dividend)s)(((uint32_t)(uint16_t)C.rdx << 16) | (uint16_t)C.rax);"
                " %(operand)s dd = (%(operand)s)%(value)s;"
                " C.rax = (C.rax & ~0xFFFFull) | (uint16_t)(nn / dd);"
                " C.rdx = (C.rdx & ~0xFFFFull) | (uint16_t)(nn %% dd); }" % names)

    def multiply_divide_8(self, mnemonic, value):
        """One-operand mul/imul/div/idiv on ax (8-bit: the quotient in al, the remainder in ah)."""
        if mnemonic in ("mul", "imul"):
            if mnemonic == "mul":
                product_type, operand_type = "uint32_t", "uint8_t"
                overflow = "(p >> 8) != 0"
            else:
                product_type, operand_type = "int32_t", "int8_t"
                overflow = "p != (int8_t)p"   # doesn't fit in 8 signed bits
            names = dict(product=product_type, operand=operand_type, value=value, overflow=overflow)
            return ("{ %(product)s p = (%(product)s)(%(operand)s)C.rax * (%(operand)s)%(value)s;"
                    " C.rax = (C.rax & ~0xFFFFull) | (uint16_t)p; cf = of = %(overflow)s; }" % names)
        if mnemonic == "div":
            dividend_type, ax_type, operand_type = "uint32_t", "uint16_t", "uint8_t"
        else:
            dividend_type, ax_type, operand_type = "int32_t", "int16_t", "int8_t"
        names = dict(dividend=dividend_type, ax=ax_type, operand=operand_type, value=value)
        return ("{ %(dividend)s nn = (%(dividend)s)(%(ax)s)C.rax; %(operand)s dd = (%(operand)s)%(value)s;"
                " C.rax = (C.rax & ~0xFFFFull) | (uint8_t)(nn / dd) | ((uint16_t)(uint8_t)(nn %% dd) << 8); }" % names)
