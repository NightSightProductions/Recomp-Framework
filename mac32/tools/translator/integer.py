"""Integer instructions: moves, the stack, arithmetic and logic, shifts and rotates, multiply and divide, bit
operations and the flags register."""
from capstone import x86 as X

from .registers import SIGNED, SIZE_MASK, Unsupported

ALU = ("add", "sub", "cmp", "and", "or", "xor", "test", "adc", "sbb")
LOGIC = {"and": "&", "test": "&", "or": "|", "xor": "^"}
UNARY = ("inc", "dec", "neg", "not")
SHIFTS = ("shl", "sal", "shr", "sar")
MULTIPLY_DIVIDE = ("imul", "mul", "div", "idiv")
SIGN_EXTENSIONS = {
    "cdq": "C.edx = (int32_t)C.eax < 0 ? 0xFFFFFFFFu : 0;",
    "cwde": "C.eax = (uint32_t)(int32_t)(int16_t)C.eax;",
    "cbw": "C.eax = (C.eax & 0xFFFF0000u) | (uint16_t)(int16_t)(int8_t)C.eax;",
    "cwd": "C.edx = (C.edx & 0xFFFF0000u) | (((int16_t)C.eax < 0) ? 0xFFFFu : 0);",
}
CARRY_FLAG = {"clc": "cf = 0;", "stc": "cf = 1;", "cmc": "cf ^= 1;"}
# eflags as pushfd stores it: the flags kept in the function's variables, IF (0x200) and the always-one bit 1
PUSH_FLAGS = "PUSH(0x202u | cf | (pf << 2) | (zf << 6) | (sf << 7) | (of << 11));"
POP_FLAGS = ("{ uint32_t f = POP(); cf = f & 1; pf = (f >> 2) & 1; zf = (f >> 6) & 1; sf = (f >> 7) & 1;"
             " of = (f >> 11) & 1; }")
# the low half of eax / edx as a 16-bit (or 8-bit pair) result, keeping the high half
SET_AX = "C.eax = (C.eax & 0xFFFF0000u) | ((uint32_t)(%s) & 0xFFFFu);"
SET_DX = "C.edx = (C.edx & 0xFFFF0000u) | ((uint32_t)(%s) & 0xFFFFu);"


def shift_count(ops):
    """A shift's or rotate's count, masked to 5 bits as the CPU does."""
    if len(ops) == 1:
        return "1u"
    if ops[1].type == X.X86_OP_IMM:
        return "%du" % (ops[1].imm & 31)
    return "(C.ecx & 31u)"


class IntegerOps:
    def integer(self, instruction):
        mnemonic = instruction.mnemonic
        ops = instruction.operands
        if self.moves(mnemonic, ops):
            pass
        elif mnemonic in SIGN_EXTENSIONS:
            self.emit(SIGN_EXTENSIONS[mnemonic])
        elif mnemonic in ALU:
            self.alu(mnemonic, ops)
        elif mnemonic in UNARY:
            self.unary(mnemonic, ops[0])
        elif mnemonic in SHIFTS:
            self.shift(mnemonic, ops)
        elif mnemonic in MULTIPLY_DIVIDE:
            self.multiply_divide(mnemonic, ops)
        elif mnemonic in ("rol", "ror"):
            self.rotate(mnemonic, ops)
        elif mnemonic in ("shld", "shrd"):
            self.double_shift(mnemonic, ops)
        elif mnemonic in ("bt", "bsr", "bsf", "bswap"):
            self.bits(mnemonic, ops)
        elif mnemonic == "pushfd":
            self.emit(PUSH_FLAGS)
        elif mnemonic == "popfd":
            self.emit(POP_FLAGS)
        elif mnemonic in CARRY_FLAG:
            self.emit(CARRY_FLAG[mnemonic])
        else:
            return False
        return True

    def moves(self, mnemonic, ops):
        if mnemonic == "mov":
            self.emit(self.write(ops[0], self.read(ops[1], ops[0].size)))
        elif mnemonic == "movzx":
            self.emit(self.write(ops[0], "(uint32_t)" + self.read(ops[1])))
        elif mnemonic == "movsx":
            self.emit(self.write(ops[0], "(uint32_t)(int32_t)(%s)%s" % (SIGNED[ops[1].size], self.read(ops[1]))))
        elif mnemonic == "lea":
            self.emit(self.write(ops[0], self.address(ops[1])))
        elif mnemonic == "push":
            if ops[0].type == X.X86_OP_IMM:
                self.emit("PUSH((uint32_t)%s);" % self.read(ops[0], 4))
            else:
                self.emit("PUSH(%s);" % self.read(ops[0]))
        elif mnemonic == "pop":
            self.emit("{ uint32_t v = POP(); %s }" % self.write(ops[0], "v"))
        elif mnemonic == "leave":
            self.emit("C.esp = C.ebp; C.ebp = POP();")
        else:
            return False
        return True

    def alu(self, mnemonic, ops):
        """The two-operand arithmetic and logic instructions; cmp and test only set the flags."""
        destination, source = ops
        size = destination.size
        sign_bit = 8 * size - 1
        mask = SIZE_MASK[size]
        if mnemonic == "xor" and destination.type == X.X86_OP_REG and source.type == X.X86_OP_REG \
                and destination.reg == source.reg:
            self.emit(self.write(destination, "0") + " zf = 1; sf = 0; cf = 0; of = 0; pf = 1;")
            return
        a, b = self.read(destination), self.read(source, size)
        statements = ["uint32_t a = %s, b = %s, r;" % (a, b)]
        if mnemonic == "add":
            statements.append("r = (a + b) & %s;" % mask)
            statements.append("cf = r < a;")
            statements.append("of = (((a ^ r) & (b ^ r)) >> %d) & 1;" % sign_bit)
        elif mnemonic == "adc":
            statements.append("r = (a + b + cf) & %s;" % mask)
            statements.append("cf = (uint64_t)a + b + cf > %s;" % mask)
            statements.append("of = (((a ^ r) & (b ^ r)) >> %d) & 1;" % sign_bit)
        elif mnemonic == "sbb":
            statements.append("r = (a - b - cf) & %s; cf = (uint64_t)a < (uint64_t)b + cf;" % mask)
            statements.append("of = (((a ^ b) & (a ^ r)) >> %d) & 1;" % sign_bit)
        elif mnemonic in ("sub", "cmp"):
            statements.append("r = (a - b) & %s; cf = a < b;" % mask)
            statements.append("of = (((a ^ b) & (a ^ r)) >> %d) & 1;" % sign_bit)
        else:
            statements.append("r = a %s b; cf = 0; of = 0;" % LOGIC[mnemonic])
        statements.append(self.result_flags("r", size))
        if mnemonic not in ("cmp", "test"):
            statements.append(self.write(destination, "r"))
        self.emit("{ " + " ".join(statements) + " }")

    def unary(self, mnemonic, destination):
        size = destination.size
        sign_bit = 8 * size - 1
        mask = SIZE_MASK[size]
        a = self.read(destination)
        if mnemonic == "not":
            self.emit(self.write(destination, "~%s" % a))
            return
        if mnemonic == "inc":
            body = "r = (a + 1) & %s; of = r == (1u << %d);" % (mask, sign_bit)
        elif mnemonic == "dec":
            body = "r = (a - 1) & %s; of = a == (1u << %d);" % (mask, sign_bit)
        else:
            body = "r = (0u - a) & %s; cf = a != 0; of = a == (1u << %d);" % (mask, sign_bit)
        self.emit("{ uint32_t a = %s, r; %s %s %s }"
                  % (a, body, self.result_flags("r", size), self.write(destination, "r")))

    def shift(self, mnemonic, ops):
        """shl, shr and sar. A zero count changes nothing, flags included."""
        destination = ops[0]
        size = destination.size
        bits = 8 * size
        mask = SIZE_MASK[size]
        count = shift_count(ops)
        a = self.read(destination)
        if mnemonic in ("shl", "sal"):
            body = ("r = (uint32_t)(((uint64_t)a << cc) & %s); cf = ((uint64_t)a >> (%d - cc)) & 1;"
                    " of = ((r >> %d) & 1) ^ cf;" % (mask, bits, bits - 1))
        elif mnemonic == "shr":
            body = "r = a >> cc; cf = (a >> (cc - 1)) & 1; of = (a >> %d) & 1;" % (bits - 1)
        else:
            signed = SIGNED[size]
            body = ("r = (uint32_t)(((int32_t)(%s)a) >> cc) & %s; cf = (((int32_t)(%s)a) >> (cc - 1)) & 1; of = 0;"
                    % (signed, mask, signed))
        self.emit("{ uint32_t cc = %s; if (cc) { uint32_t a = %s, r; %s %s %s } }"
                  % (count, a, body, self.result_flags("r", size), self.write(destination, "r")))

    def rotate(self, mnemonic, ops):
        destination = ops[0]
        count = shift_count(ops)
        bits = 8 * destination.size
        if bits == 32:
            function = "rol32" if mnemonic == "rol" else "ror32"
            carry = "r & 1" if mnemonic == "rol" else "r >> 31"
            self.emit("{ uint32_t cc = %s; if (cc) { uint32_t r = %s(%s, cc); cf = %s; %s } }"
                      % (count, function, self.read(destination), carry, self.write(destination, "r")))
            return
        # an 8-bit or 16-bit rotate: the count is taken modulo the width
        if mnemonic == "rol":
            rotated = "(uint32_t)((a << k) | (a >> (%d - k)))" % bits
            carry = "r & 1"
        else:
            rotated = "(uint32_t)((a >> k) | (a << (%d - k)))" % bits
            carry = "(r >> %d) & 1" % (bits - 1)
        self.emit("{ uint32_t cc = %s; uint32_t k = %s; if (k) { uint32_t a = %s; uint32_t r = %s & %s; cf = %s; %s } }"
                  % (count, "(cc %% %d)" % bits, self.read(destination), rotated, SIZE_MASK[destination.size],
                     carry, self.write(destination, "r")))

    def double_shift(self, mnemonic, ops):
        """shld / shrd on 32-bit operands."""
        destination, source, count_operand = ops
        if count_operand.type == X.X86_OP_IMM:
            count = "%du" % (count_operand.imm & 31)
        else:
            count = "(C.ecx & 31u)"
        if destination.size != 4:
            raise Unsupported(mnemonic + "16")
        if mnemonic == "shld":
            body = "r = (a << cc) | (b >> (32 - cc)); cf = (a >> (32 - cc)) & 1;"
        else:
            body = "r = (a >> cc) | (b << (32 - cc)); cf = (a >> (cc - 1)) & 1;"
        self.emit("{ uint32_t cc = %s; if (cc) { uint32_t a = %s, b = %s, r; %s %s %s } }"
                  % (count, self.read(destination), self.read(source), body, self.result_flags("r", 4),
                     self.write(destination, "r")))

    def bits(self, mnemonic, ops):
        if mnemonic == "bswap":
            self.emit(self.write(ops[0], "__builtin_bswap32(%s)" % self.read(ops[0])))
        elif mnemonic == "bt":
            base, bit = ops
            if base.type == X.X86_OP_MEM and bit.type == X.X86_OP_REG:
                # a register bit offset reaches past the operand: a signed bit index from its address
                self.emit("{ int32_t bi = (int32_t)%s; cf = (rd8(%s + (uint32_t)(bi >> 3)) >> (bi & 7)) & 1; }"
                          % (self.read(bit), self.address(base)))
            else:
                self.emit("cf = (%s >> (%s & %d)) & 1;"
                          % (self.read(base), self.read(bit, base.size), 8 * base.size - 1))
        else:
            destination, source = ops
            if mnemonic == "bsr":
                index = "31 - __builtin_clz(v)"
            else:
                index = "__builtin_ctz(v)"
            # a zero source leaves the destination as it was
            self.emit("{ uint32_t v = %s; zf = v == 0; if (v) %s }"
                      % (self.read(source), self.write(destination, index)))

    # ---------- multiply and divide ----------

    def multiply_divide(self, mnemonic, ops):
        if mnemonic == "imul" and len(ops) >= 2:
            self.imul_explicit(ops)
            return
        source = ops[0]
        if source.size == 1:
            self.multiply_divide_byte(mnemonic, source)
        elif source.size == 2:
            self.multiply_divide_word(mnemonic, source)
        elif source.size != 4:
            raise Unsupported(mnemonic + "8/16")
        else:
            self.multiply_divide_dword(mnemonic, source)

    def imul_explicit(self, ops):
        """imul r, r/m and imul r, r/m, imm: the low half of the product."""
        destination = ops[0]
        if len(ops) == 3:
            a = self.read(ops[1])
            b = self.read(ops[2], destination.size)
        else:
            a = self.read(destination)
            b = self.read(ops[1], destination.size)
        if destination.size == 2:
            self.emit("{ int32_t p = (int32_t)(int16_t)%s * (int32_t)(int16_t)%s; cf = of = p != (int16_t)p; %s }"
                      % (a, b, self.write(destination, "(uint16_t)p")))
            return
        if destination.size != 4:
            raise Unsupported("imul16")
        self.emit("{ int64_t p = (int64_t)(int32_t)%s * (int64_t)(int32_t)%s; uint32_t r = (uint32_t)p; "
                  "cf = of = p != (int64_t)(int32_t)r; %s %s }"
                  % (a, b, self.result_flags("r", 4), self.write(destination, "r")))

    def multiply_divide_byte(self, mnemonic, source):
        """AX = AL * source; div: AL = AX / source, AH = AX % source."""
        value = "(uint8_t)%s" % self.read(source)
        ax = "(C.eax & 0xFFFFu)"
        if mnemonic == "mul":
            self.emit("{ uint32_t p = (uint32_t)(uint8_t)C.eax * %s; %s cf = of = (p >> 8) != 0; }"
                      % (value, SET_AX % "p"))
        elif mnemonic == "imul":
            self.emit("{ int32_t p = (int32_t)(int8_t)C.eax * (int32_t)(int8_t)%s; %s cf = of = p != (int8_t)p; }"
                      % (value, SET_AX % "p"))
        elif mnemonic == "div":
            self.emit("{ uint32_t nn = %s, dd = %s; uint32_t q = nn / dd, r = nn %% dd; %s }"
                      % (ax, value, SET_AX % "(q & 0xFF) | ((r & 0xFF) << 8)"))
        else:
            self.emit("{ int32_t nn = (int16_t)%s, dd = (int8_t)%s; int32_t q = nn / dd, r = nn %% dd; %s }"
                      % (ax, value, SET_AX % "((uint32_t)q & 0xFF) | (((uint32_t)r & 0xFF) << 8)"))

    def multiply_divide_word(self, mnemonic, source):
        """DX:AX = AX * source; div: AX = DX:AX / source, DX = the remainder."""
        value = "(uint16_t)%s" % self.read(source)
        if mnemonic == "mul":
            self.emit("{ uint32_t p = (uint32_t)(uint16_t)C.eax * %s; %s %s cf = of = (p >> 16) != 0; }"
                      % (value, SET_AX % "p", SET_DX % "p >> 16"))
        elif mnemonic == "imul":
            self.emit("{ int32_t p = (int32_t)(int16_t)C.eax * (int32_t)(int16_t)%s; %s %s cf = of = p != (int16_t)p; }"
                      % (value, SET_AX % "p", SET_DX % "(uint32_t)p >> 16"))
        elif mnemonic == "div":
            self.emit("{ uint32_t nn = ((C.edx & 0xFFFFu) << 16) | (C.eax & 0xFFFFu), dd = %s;"
                      " uint32_t q = nn / dd, r = nn %% dd; %s %s }" % (value, SET_AX % "q", SET_DX % "r"))
        else:
            self.emit("{ int32_t nn = (int32_t)(((C.edx & 0xFFFFu) << 16) | (C.eax & 0xFFFFu)), dd = (int16_t)%s;"
                      " int32_t q = nn / dd, r = nn %% dd; %s %s }" % (value, SET_AX % "q", SET_DX % "r"))

    def multiply_divide_dword(self, mnemonic, source):
        """EDX:EAX = EAX * source; div: EAX = EDX:EAX / source, EDX = the remainder."""
        value = self.read(source)
        if mnemonic == "mul":
            self.emit("{ uint64_t p = (uint64_t)C.eax * %s; C.eax = (uint32_t)p; C.edx = (uint32_t)(p >> 32);"
                      " cf = of = C.edx != 0; }" % value)
        elif mnemonic == "imul":
            self.emit("{ int64_t p = (int64_t)(int32_t)C.eax * (int32_t)%s; C.eax = (uint32_t)p;"
                      " C.edx = (uint32_t)((uint64_t)p >> 32); cf = of = p != (int32_t)C.eax; }" % value)
        elif mnemonic == "div":
            self.emit("{ uint64_t nn = ((uint64_t)C.edx << 32) | C.eax; uint32_t dd = %s;"
                      " C.eax = (uint32_t)(nn / dd); C.edx = (uint32_t)(nn %% dd); }" % value)
        else:
            self.emit("{ int64_t nn = (int64_t)(((uint64_t)C.edx << 32) | C.eax); int32_t dd = (int32_t)%s;"
                      " C.eax = (uint32_t)(int32_t)(nn / dd); C.edx = (uint32_t)(int32_t)(nn %% dd); }" % value)
