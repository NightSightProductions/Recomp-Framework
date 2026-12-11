"""Integer instructions: arithmetic, logic, shifts, bit operations, exchange, multiply and divide.

Each instruction becomes one C block on the operands' unsigned values (a, b, the result r) that also sets the flags
x86 defines for it. The templates use named fields: %(type)s is the operand's unsigned C type, %(top)d the number of
its sign bit.
"""
from capstone import x86 as X

from .registers import UNSIGNED, SIGNED, SIZE_BITS, Unsupported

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
        if mnemonic in BIT_SCANS:
            self.bit_scan(mnemonic, ops[0], ops[1])
            return True
        if mnemonic == "bswap":
            destination = ops[0]
            self.emit(self.write(destination, "__builtin_bswap32(%s)" % self.read(destination)))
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
        names["flags"] = self.result_flags("r", size)
        if mnemonic in ("add", "adc"):
            # carry: the result wrapped around (with a carry in, it may equal a)
            names["carry"] = "r < a || (cf_in && r == a)" if mnemonic == "adc" else "r < a"
            names["store"] = self.write(destination, "r")
            self.emit("{ %(type)s a = %(a)s, b = %(b)s, r; uint32_t cf_in = cf; (void)cf_in;"
                      " r = (%(type)s)(a + b%(carry_in)s); cf = %(carry)s;"
                      " of = ((~(a ^ b) & (a ^ r)) >> %(top)d) & 1; %(flags)s %(store)s }" % names)
        else:
            # borrow: b (with the borrow in) was larger than a
            names["carry"] = "a < b || (cf_in && a == b)" if mnemonic == "sbb" else "a < b"
            names["store"] = "" if mnemonic == "cmp" else self.write(destination, "r")
            self.emit("{ %(type)s a = %(a)s, b = %(b)s, r; uint32_t cf_in = cf; (void)cf_in;"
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
                      " of = a == (%(type)s)((%(type)s)1 << %(top)d); %(flags)s %(store)s }" % names)
            return
        # inc/dec: CF is kept; overflow when the result (inc) or the input (dec) is the smallest negative number
        names["operator"] = "+" if mnemonic == "inc" else "-"
        names["overflow"] = "r" if mnemonic == "inc" else "a"
        self.emit("{ %(type)s a = %(a)s, r = (%(type)s)(a %(operator)s 1);"
                  " of = %(overflow)s == (%(type)s)((%(type)s)1 << %(top)d); %(flags)s %(store)s }" % names)

    # ---------------- shifts and rotates ----------------

    def shift_count(self, ops):
        """The masked count of a shift: an immediate, cl, or 1 (the one-operand forms)."""
        if len(ops) > 1 and ops[1].type == X.X86_OP_IMM:
            return "%d" % (ops[1].imm & 31)
        if len(ops) > 1:
            return "(uint32_t)(%s & 31)" % self.read(ops[1], 1)
        return "1"

    def shift(self, mnemonic, ops):
        destination = ops[0]
        size = destination.size
        bits = SIZE_BITS[size]
        names = dict(type=UNSIGNED[size], bits=bits, top=bits - 1, signed=SIGNED[size])
        names["count"] = self.shift_count(ops)
        names["a"] = self.read(destination)
        # shifts are done in 32-bit arithmetic (counts up to 31 on 8/16-bit operands)
        if mnemonic in ("shl", "sal"):
            body = ("r = (%(type)s)((uint32_t)a << k); cf = k <= %(bits)d ? ((uint32_t)a >> (%(bits)d - k)) & 1 : 0;"
                    " of = ((r >> %(top)d) & 1) ^ cf;")
        elif mnemonic == "shr":
            body = "r = (%(type)s)((uint32_t)a >> k); cf = ((uint32_t)a >> (k - 1)) & 1; of = (a >> %(top)d) & 1;"
        elif mnemonic == "sar":
            body = ("r = (%(type)s)((int32_t)(%(signed)s)a >> (k > %(top)d ? %(top)d : k));"
                    " cf = ((int32_t)(%(signed)s)a >> (k - 1 > %(top)d ? %(top)d : k - 1)) & 1; of = 0;")
        elif mnemonic == "rol":
            body = ("k %%= %(bits)d; r = k ? (%(type)s)((a << k) | (a >> (%(bits)d - k))) : a; cf = r & 1;"
                    " of = ((r >> %(top)d) & 1) ^ cf;")
        elif mnemonic == "ror":
            body = ("k %%= %(bits)d; r = k ? (%(type)s)((a >> k) | (a << (%(bits)d - k))) : a; cf = (r >> %(top)d) & 1;"
                    " of = cf ^ ((r >> %(below_top)d) & 1);")
        elif mnemonic == "rcl":
            # through the carry, one bit at a time
            body = ("for (uint32_t j = 0; j < k; j++) { uint32_t nc = (r >> %(top)d) & 1;"
                    " r = (%(type)s)((r << 1) | cf); cf = nc; } if (k == 1) of = ((r >> %(top)d) & 1) ^ cf;")
        else:
            body = ("if (k == 1) of = ((r >> %(top)d) & 1) ^ cf;"
                    " for (uint32_t j = 0; j < k; j++) { uint32_t nc = r & 1;"
                    " r = (%(type)s)((r >> 1) | ((uint32_t)cf << %(top)d)); cf = nc; }")
        names["below_top"] = bits - 2
        names["body"] = body % names
        names["store"] = self.write(destination, "r")
        if mnemonic in ("rol", "ror"):
            # rotates set only CF and OF
            self.emit("{ %(type)s a = %(a)s, r; uint32_t k = %(count)s; if (k) { %(body)s %(store)s } }" % names)
        elif mnemonic in ("rcl", "rcr"):
            self.emit("{ %(type)s r = %(a)s; uint32_t k = %(count)s; %(body)s %(store)s }" % names)
        else:
            names["flags"] = self.result_flags("r", size)
            self.emit("{ %(type)s a = %(a)s, r; uint32_t k = %(count)s; if (k) { %(body)s %(flags)s %(store)s } }"
                      % names)

    def double_shift(self, mnemonic, ops):
        """shld/shrd: shift the destination, filling from the source (32-bit operands only)."""
        destination, source = ops[0], ops[1]
        size = destination.size
        if size != 4:
            raise Unsupported(mnemonic + "16")
        if ops[2].type == X.X86_OP_IMM:
            count = "%d" % (ops[2].imm & 31)
        else:
            count = "(uint32_t)(C.ecx & 31)"
        if mnemonic == "shld":
            body = "r = (a << k) | (b >> (32 - k)); cf = (a >> (32 - k)) & 1;"
        else:
            body = "r = (a >> k) | (b << (32 - k)); cf = (a >> (k - 1)) & 1;"
        names = dict(count=count, body=body)
        names["a"] = self.read(destination)
        names["b"] = self.read(source, size)
        names["flags"] = self.result_flags("r", size)
        names["store"] = self.write(destination, "r")
        self.emit("{ uint32_t a = %(a)s, b = %(b)s, r; uint32_t k = %(count)s;"
                  " if (k) { %(body)s %(flags)s %(store)s } }" % names)

    # ---------------- bit operations ----------------

    def bit_test(self, mnemonic, destination, offset):
        size = destination.size
        if destination.type == X.X86_OP_MEM and offset.type == X.X86_OP_REG:
            # a bit string in memory: the offset is signed and can reach outside the operand
            names = dict(signed=SIGNED[size], update=BIT_STRING_UPDATE[mnemonic])
            names["base"] = self.address(destination)
            names["offset"] = self.read(offset)
            self.emit("{ int32_t o = (%(signed)s)%(offset)s; uint32_t a = %(base)s + (uint32_t)(o >> 3);"
                      " uint8_t v = rd8(a), k = o & 7; cf = (v >> k) & 1; %(update)s }" % names)
            return
        if offset.type == X.X86_OP_IMM:
            bit = "(%d & %d)" % (offset.imm, SIZE_BITS[size] - 1)
        else:
            bit = "(%s & %d)" % (self.read(offset, size), SIZE_BITS[size] - 1)
        names = dict(type=UNSIGNED[size], bit=bit)
        names["value"] = self.read(destination)
        update = BIT_TEST_UPDATE[mnemonic]
        names["store"] = self.write(destination, update) if update else ""
        self.emit("{ %(type)s v = %(value)s, b = (%(type)s)(1u << %(bit)s); cf = (v & b) != 0; %(store)s }" % names)

    def bit_scan(self, mnemonic, destination, source):
        bits = SIZE_BITS[destination.size]
        value = "(uint32_t)%s" % self.read(source)
        if mnemonic == "bsf":
            self.emit("{ uint32_t v = %s; zf = v == 0; if (v) %s }"
                      % (value, self.write(destination, "__builtin_ctz(v)")))
        elif mnemonic == "bsr":
            self.emit("{ uint32_t v = %s; zf = v == 0; if (v) %s }"
                      % (value, self.write(destination, "31 - __builtin_clz(v)")))
        elif mnemonic == "popcnt":
            self.emit("{ uint32_t v = %s; %s zf = v == 0; cf = 0; }"
                      % (value, self.write(destination, "__builtin_popcount(v)")))
        elif mnemonic == "tzcnt":
            self.emit("{ uint32_t v = %s; uint32_t r = v ? (uint32_t)__builtin_ctz(v) : %d; cf = v == 0;"
                      " zf = r == 0; %s }" % (value, bits, self.write(destination, "r")))
        else:
            # lzcnt: counted in 32 bits, minus the bits above the operand
            self.emit("{ uint32_t v = %s; uint32_t r = v ? (uint32_t)__builtin_clz(v) - %d : %d; cf = v == 0;"
                      " zf = r == 0; %s }" % (value, 32 - bits, bits, self.write(destination, "r")))

    def exchange(self, first, second):
        if first.type == X.X86_OP_MEM or second.type == X.X86_OP_MEM:
            # with memory, xchg is atomic (an implicit lock)
            if first.type == X.X86_OP_MEM:
                memory, register = first, second
            else:
                memory, register = second, first
            names = dict(type=UNSIGNED[memory.size])
            names["address"] = self.address(memory)
            names["value"] = self.read(register)
            names["store"] = self.write(register, "v")
            self.emit("{ %(type)s v = __atomic_exchange_n((%(type)s *)G2H(%(address)s), %(value)s, __ATOMIC_SEQ_CST);"
                      " %(store)s }" % names)
            return
        names = dict(type=UNSIGNED[first.size])
        names["first"] = self.read(first)
        names["store_first"] = self.write(first, self.read(second))
        names["store_second"] = self.write(second, "t")
        self.emit("{ %(type)s t = %(first)s; %(store_first)s %(store_second)s }" % names)

    # ---------------- multiply and divide ----------------

    def muldiv(self, mnemonic, ops):
        if mnemonic == "imul" and len(ops) >= 2:
            self.signed_multiply(ops)
        elif ops[0].size == 4:
            self.multiply_divide_32(mnemonic, self.read(ops[0]))
        elif ops[0].size == 2:
            self.multiply_divide_16(mnemonic, self.read(ops[0]))
        else:
            self.multiply_divide_8(mnemonic, self.read(ops[0]))
        return True

    def signed_multiply(self, ops):
        """imul with two or three operands: the truncated product, CF = OF = whether it was truncated."""
        destination = ops[0]
        size = destination.size
        names = dict(type=UNSIGNED[size], signed=SIGNED[size])
        if len(ops) == 3:
            names["a"] = self.read(ops[1], size)
            names["b"] = self.read(ops[2], size)
        else:
            names["a"] = self.read(destination)
            names["b"] = self.read(ops[1], size)
        names["flags"] = self.result_flags("r", size)
        names["store"] = self.write(destination, "r")
        self.emit("{ int64_t p = (int64_t)(%(signed)s)%(a)s * (int64_t)(%(signed)s)%(b)s; %(type)s r = (%(type)s)p;"
                  " cf = of = p != (int64_t)(%(signed)s)r; %(flags)s %(store)s }" % names)

    def multiply_divide_32(self, mnemonic, value):
        """edx:eax = eax * value, or eax, edx = the quotient and remainder of edx:eax / value."""
        if mnemonic == "mul":
            self.emit("{ uint64_t p = (uint64_t)C.eax * %s; C.eax = (uint32_t)p; C.edx = (uint32_t)(p >> 32);"
                      " cf = of = C.edx != 0; }" % value)
        elif mnemonic == "imul":
            self.emit("{ int64_t p = (int64_t)(int32_t)C.eax * (int32_t)%s; C.eax = (uint32_t)p;"
                      " C.edx = (uint32_t)((uint64_t)p >> 32); cf = of = p != (int32_t)p; }" % value)
        elif mnemonic == "div":
            self.emit("{ uint64_t nn = ((uint64_t)C.edx << 32) | C.eax; uint32_t dd = %s; C.eax = (uint32_t)(nn / dd);"
                      " C.edx = (uint32_t)(nn %% dd); }" % value)
        else:
            self.emit("{ int64_t nn = (int64_t)(((uint64_t)C.edx << 32) | C.eax); int32_t dd = (int32_t)%s;"
                      " C.eax = (uint32_t)(int32_t)(nn / dd); C.edx = (uint32_t)(int32_t)(nn %% dd); }" % value)

    def multiply_divide_16(self, mnemonic, value):
        """dx:ax = ax * value, or ax, dx = the quotient and remainder of dx:ax / value."""
        if mnemonic in ("mul", "imul"):
            if mnemonic == "mul":
                names = dict(wide="uint32_t", narrow="uint16_t", overflow="(C.edx & 0xFFFF) != 0")
            else:
                names = dict(wide="int32_t", narrow="int16_t", overflow="p != (int16_t)p")
            names["value"] = value
            self.emit("{ %(wide)s p = (%(wide)s)(%(narrow)s)C.eax * (%(narrow)s)%(value)s;"
                      " C.eax = (C.eax & ~0xFFFFu) | (uint16_t)p;"
                      " C.edx = (C.edx & ~0xFFFFu) | (uint16_t)((uint32_t)p >> 16);"
                      " cf = of = %(overflow)s; }" % names)
            return
        if mnemonic == "div":
            names = dict(wide="uint32_t", narrow="uint16_t")
        else:
            names = dict(wide="int32_t", narrow="int16_t")
        names["value"] = value
        self.emit("{ %(wide)s nn = (%(wide)s)(((uint32_t)(uint16_t)C.edx << 16) | (uint16_t)C.eax);"
                  " %(narrow)s dd = (%(narrow)s)%(value)s; C.eax = (C.eax & ~0xFFFFu) | (uint16_t)(nn / dd);"
                  " C.edx = (C.edx & ~0xFFFFu) | (uint16_t)(nn %% dd); }" % names)

    def multiply_divide_8(self, mnemonic, value):
        """ax = al * value, or al, ah = the quotient and remainder of ax / value."""
        if mnemonic in ("mul", "imul"):
            if mnemonic == "mul":
                names = dict(wide="uint32_t", narrow="uint8_t", overflow="(p >> 8) != 0")
            else:
                names = dict(wide="int32_t", narrow="int8_t", overflow="p != (int8_t)p")
            names["value"] = value
            self.emit("{ %(wide)s p = (%(wide)s)(%(narrow)s)C.eax * (%(narrow)s)%(value)s;"
                      " C.eax = (C.eax & ~0xFFFFu) | (uint16_t)p; cf = of = %(overflow)s; }" % names)
            return
        if mnemonic == "div":
            names = dict(wide="uint32_t", dividend="uint16_t", narrow="uint8_t")
        else:
            names = dict(wide="int32_t", dividend="int16_t", narrow="int8_t")
        names["value"] = value
        self.emit("{ %(wide)s nn = (%(wide)s)(%(dividend)s)C.eax; %(narrow)s dd = (%(narrow)s)%(value)s;"
                  " C.eax = (C.eax & ~0xFFFFu) | (uint8_t)(nn / dd) | ((uint16_t)(uint8_t)(nn %% dd) << 8); }" % names)
