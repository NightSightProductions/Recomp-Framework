"""AVX, AVX2, FMA, F16C, BMI1/BMI2 and MOVBE (recomp64.py --avx), for games compiled for AVX2 (/arch:AVX2), whose
ordinary code is VEX-encoded.

A ymm register is two halves: the low 128 bits are the xmm register (C.xmm[n]), the high 128 bits C.ymmh[n] (cpu.h).
As on the hardware, every VEX instruction that writes an xmm register clears the high half of its ymm register.

Most VEX instructions are an SSE instruction in three-operand form, and their 256-bit forms are that instruction in
each 128-bit half: vOP d, s1, s2 is OP on a copy of s1 with s2, stored in d. Those reuse the SSE translators
(sse_scalar.py, sse_packed.py) through virtual operands (operands.py): VirtualXmm stands for a C value (the copy, or
C.ymmh[n]) where they expect an xmm register, HalfMemory for one half of a 32-byte memory operand. The instructions
that cross the two halves, change the vector width, or have no SSE counterpart are translated here.

AVX-512 (EVEX-encoded: zmm and opmask registers, and the EVEX forms on xmm and ymm) is not translated: games only run
it behind a CPUID check, and the runtime does not report it.
"""
import re

from capstone import x86 as X

from .operands import VirtualXmm, HalfMemory
from .registers import UNSIGNED, SIGNED, LOAD, STORE, Unsupported
from .sse_scalar import VEX_COMPARE

# prefixes that may come before a VEX (0xC4, 0xC5) or EVEX (0x62) prefix
LEGACY_PREFIXES = (0x26, 0x2E, 0x36, 0x3E, 0x64, 0x65, 0x66, 0x67, 0xF0, 0xF2, 0xF3)
EVEX_PREFIX = 0x62

# the SSE form shifts its one register in place (psllw xmm, imm); the VEX form shifts a source into the destination
# (vpsllw xmm1, xmm2, imm)
SHIFT_BY_IMMEDIATE = re.compile(r"ps(ll|rl|ra)(w|d|q)$|ps(ll|rl)dq$")
# SSE instructions whose first xmm operand is only read: they set the flags (and pcmp?stri ecx, pcmp?strm xmm0)
FIRST_OPERAND_READ_ONLY = ("comiss", "ucomiss", "comisd", "ucomisd", "ptest", "pcmpistri", "pcmpestri", "pcmpistrm",
                           "pcmpestrm")
# VEX dot products, rounded as x86 does: each product, then the sums pairwise (never fused into one multiply-add)
DOT_PRODUCTS = {"vdpps": ("f", "float", 4), "vdppd": ("d", "double", 2)}
# 256-bit forms whose immediate has separate bits for each half: mnemonic -> (bits per half, mask)
IMMEDIATE_PER_HALF = {"blendps": (4, 0xF), "blendpd": (2, 0x3), "shufpd": (2, 0x3), "mpsadbw": (3, 0x7)}

FMA = re.compile(r"vf(nmadd|nmsub|madd|msub|maddsub|msubadd)(132|213|231)(ps|pd|ss|sd)$")
# operand order of the FMA forms: which operands (1-based) are multiplied, and which is added
FMA_ORDER = {"132": (1, 3, 2), "213": (2, 1, 3), "231": (2, 3, 1)}
GATHER = re.compile(r"v(p?)gather([dq])(ps|pd|d|q)$")
BROADCAST_SIZE = {"vbroadcastss": 4, "vbroadcastsd": 8, "vpbroadcastb": 1, "vpbroadcastw": 2, "vpbroadcastd": 4,
                  "vpbroadcastq": 8, "vbroadcastf128": 16, "vbroadcasti128": 16}
VARIABLE_SHIFT = re.compile(r"vps(ll|rl|ra)v(d|q)$")
EXTEND = re.compile(r"vpmov([sz])x(b|w|d)(w|d|q)$")
ELEMENT_SIZE = {"b": 1, "w": 2, "d": 4, "q": 8}
UNSIGNED_FIELD = {1: "b", 2: "w", 4: "u", 8: "q"}
SIGNED_FIELD = {1: "c", 2: "h", 4: "i", 8: "l"}
# converts whose 256-bit form changes the vector width: 128-bit source -> 256-bit result, or 256 -> 128
WIDENING_CONVERTS = {"vcvtps2pd": "d_[k / 2].d[k %% 2] = s_.f[k];", "vcvtdq2pd": "d_[k / 2].d[k %% 2] = s_.i[k];"}
NARROWING_CONVERTS = {"vcvtpd2ps": "r_.f[k] = (float)s_[k / 2].d[k %% 2];",
                      "vcvttpd2dq": "r_.i[k] = cvt_i32(s_[k / 2].d[k %% 2]);",
                      "vcvtpd2dq": "r_.i[k] = cvt_i32(sse_round(c, s_[k / 2].d[k %% 2]));"}
BMI = ("andn", "bextr", "blsr", "blsi", "blsmsk", "bzhi", "shlx", "shrx", "sarx", "rorx", "pdep", "pext", "mulx",
       "movbe")


class Immediate:
    """An immediate operand with another value: the bits of a 256-bit form's immediate that apply to one half."""
    type = X.X86_OP_IMM

    def __init__(self, value, size):
        self.imm = value
        self.size = size


def is_evex(instruction):
    for byte in instruction.bytes:
        if byte not in LEGACY_PREFIXES:
            return byte == EVEX_PREFIX
    return False


class AvxOps:
    """VEX instructions and BMI for FuncGen (with --avx)."""

    # ---------------- operands ----------------

    def vector_register(self, op):
        """("xmm" or "ymm", n) for a vector register operand, else (None, None)."""
        if op.type != X.X86_OP_REG or isinstance(op, VirtualXmm):
            return None, None
        name = self.reg_name(op.reg)
        if name.startswith(("xmm", "ymm")):
            return name[:3], int(name[3:])
        if name.startswith(("zmm", "k")):
            raise Unsupported("avx-512 " + name)
        return None, None

    def is_ymm(self, op):
        return self.vector_register(op)[0] == "ymm"

    def half_ref(self, op, half):
        """The C value of one 128-bit half of a vector register: C.xmm[n] (low) or C.ymmh[n] (high)."""
        kind, number = self.vector_register(op)
        if half:
            return "C.ymmh[%d]" % number
        return "C.xmm[%d]" % number

    def half_value(self, op, half):
        """One half of a vector register or a 16/32-byte memory operand, as an XMM expression."""
        if op.type == X.X86_OP_MEM:
            return "rdx(%s)" % self.address(HalfMemory(op, 16 * half))
        return self.half_ref(op, half)

    def partial_load(self, op):
        """A memory operand of up to 16 bytes, as an XMM with its bytes at the bottom (no read past its end)."""
        if op.size == 16:
            return "rdx(%s)" % self.address(op)
        if op.size in (1, 2, 4, 8):
            return "({ XMM t_ = {0}; t_.%s[0] = %s(%s); t_; })" % (UNSIGNED_FIELD[op.size], LOAD[op.size],
                                                                   self.address(op))
        raise Unsupported("load size %d" % op.size)

    def clear_upper(self, op):
        """A VEX instruction writing an xmm register clears the high half of its ymm register."""
        kind, number = self.vector_register(op)
        if kind == "xmm":
            self.emit("C.ymmh[%d] = (XMM){0};" % number)

    def store_vector(self, op, low, high):
        """Store a result (XMM expressions; high is None for a 128-bit result) in a register or memory."""
        if op.type == X.X86_OP_MEM:
            self.emit("wrx(%s, %s);" % (self.address(op), low))
            if high is not None:
                self.emit("wrx(%s, %s);" % (self.address(HalfMemory(op, 16)), high))
            return
        kind, number = self.vector_register(op)
        self.emit("C.xmm[%d] = %s;" % (number, low))
        if kind == "ymm":
            self.emit("C.ymmh[%d] = %s;" % (number, high if high is not None else "(XMM){0}"))
        else:
            self.emit("C.ymmh[%d] = (XMM){0};" % number)

    # ---------------- the instructions ----------------

    def avx(self, instruction, mnemonic, ops):
        if not getattr(self.tr, "use_avx", False):
            return False
        if mnemonic in BMI:
            return self.bmi(mnemonic, ops)
        if not mnemonic.startswith("v") or mnemonic in ("verr", "verw"):
            return False
        if is_evex(instruction):
            raise Unsupported("avx-512 " + mnemonic)
        for op in ops:
            self.vector_register(op)   # raises for zmm and opmask registers
        for family in (self.vex_moves_and_lanes, self.vex_arithmetic, self.vex_conversions, self.vex_memory):
            if family(instruction, mnemonic, ops):
                return True
        return self.vex_as_sse(instruction, mnemonic, ops)

    # ---------------- VEX forms of SSE instructions ----------------

    def vex_as_sse(self, instruction, mnemonic, ops):
        """vOP: OP in three-operand form, on each 128-bit half of a 256-bit operation."""
        sse = mnemonic[1:]
        if not any(self.is_ymm(op) for op in ops):
            self.vex_half(instruction, sse, list(ops), None)
            return True
        # 256-bit: an xmm operand (a shift count) is read before the low half of the destination is written
        opened = 0
        operands = list(ops)
        for position, op in enumerate(operands):
            kind, number = self.vector_register(op)
            if kind == "xmm" and position > 0:
                self.emit("{ XMM vx%d_ = C.xmm[%d];" % (position, number))
                operands[position] = VirtualXmm("vx%d_" % position)
                opened += 1
        for half in (0, 1):
            self.vex_half(instruction, sse, [self.half_operand(sse, op, half) for op in operands], half)
        if opened:
            self.emit("}" * opened)
        return True

    def half_operand(self, sse, op, half):
        """One half's operand of a 256-bit operation."""
        if isinstance(op, VirtualXmm):
            return op
        if op.type == X.X86_OP_IMM:
            if sse in IMMEDIATE_PER_HALF:
                bits, mask = IMMEDIATE_PER_HALF[sse]
                return Immediate((op.imm >> (bits * half)) & mask, op.size)
            return op
        if op.type == X.X86_OP_MEM:
            if op.size == 32:
                return HalfMemory(op, 16 * half)
            return op
        if self.is_ymm(op):
            return VirtualXmm(self.half_ref(op, half))
        return op

    def vex_half(self, instruction, sse, ops, half):
        """The SSE instruction on one half (half None: a 128-bit VEX instruction, which clears the upper half)."""
        registers_and_memory = [op for op in ops if op.type != X.X86_OP_IMM]
        immediates = [op for op in ops if op.type == X.X86_OP_IMM]
        destination = ops[0]
        three_operand = len(registers_and_memory) == 3
        in_place_shift = len(registers_and_memory) == 2 and immediates and SHIFT_BY_IMMEDIATE.match(sse)
        if three_operand or in_place_shift:
            # OP on a copy of the first source, then stored in the destination
            first_source = registers_and_memory[1]
            self.emit("{ XMM vex_ = %s;" % self.xmm_ref(first_source))
            copy = VirtualXmm("vex_")
            self.sse_instruction(instruction, sse, [copy] + registers_and_memory[2:] + immediates)
            self.emit("%s = vex_; }" % self.xmm_ref(destination))
        else:
            self.sse_instruction(instruction, sse, ops)
        if half is None and sse in ("pcmpistrm", "pcmpestrm"):
            self.emit("C.ymmh[0] = (XMM){0};")   # the mask goes to xmm0
        elif half is None and sse not in FIRST_OPERAND_READ_ONLY:
            self.clear_upper(destination)

    def sse_instruction(self, instruction, sse, ops):
        if self.sse(instruction, sse, ops) or self.vec(instruction, sse, ops):
            return
        raise Unsupported("vex " + sse)

    # ---------------- moves across lanes and halves ----------------

    def vex_moves_and_lanes(self, instruction, mnemonic, ops):
        if mnemonic == "vzeroupper":
            self.emit("memset(C.ymmh, 0, sizeof C.ymmh);")
            return True
        if mnemonic == "vzeroall":
            for number in range(16):
                self.emit("C.xmm[%d] = (XMM){0};" % number)
            self.emit("memset(C.ymmh, 0, sizeof C.ymmh);")
            return True
        if mnemonic in BROADCAST_SIZE:
            self.broadcast(mnemonic, ops)
            return True
        if mnemonic in ("vinsertf128", "vinserti128"):
            destination, first, second, selector = ops
            inserted = self.half_value(second, 0)
            if selector.imm & 1:
                low, high = self.half_value(first, 0), inserted
            else:
                low, high = inserted, self.half_value(first, 1)
            self.emit("{ XMM lo_ = %s, hi_ = %s;" % (low, high))
            self.store_vector(destination, "lo_", "hi_")
            self.emit("}")
            return True
        if mnemonic in ("vextractf128", "vextracti128"):
            destination, source, selector = ops
            self.emit("{ XMM r_ = %s;" % self.half_ref(source, selector.imm & 1))
            self.store_vector(destination, "r_", None)
            self.emit("}")
            return True
        if mnemonic in ("vperm2f128", "vperm2i128"):
            destination, first, second, control = ops
            self.emit("{ XMM s_[4] = { %s, %s, %s, %s }, r_[2];" % (
                self.half_value(first, 0), self.half_value(first, 1),
                self.half_value(second, 0), self.half_value(second, 1)))
            for half in (0, 1):
                selector = (control.imm >> (4 * half)) & 0xF
                if selector & 8:
                    self.emit("r_[%d] = (XMM){0};" % half)
                else:
                    self.emit("r_[%d] = s_[%d];" % (half, selector & 3))
            self.store_vector(destination, "r_[0]", "r_[1]")
            self.emit("}")
            return True
        if mnemonic in ("vpermilps", "vpermilpd"):
            self.permute_in_lanes(mnemonic, ops)
            return True
        if mnemonic in ("vpermd", "vpermps"):
            destination, indices, table = ops
            self.emit("{ XMM t_[2] = { %s, %s }, i_[2] = { %s, %s }, r_[2];"
                      " for (int k = 0; k < 8; k++) { uint32_t j = i_[k / 4].u[k %% 4] & 7;"
                      " r_[k / 4].u[k %% 4] = t_[j / 4].u[j %% 4]; }"
                      % (self.half_value(table, 0), self.half_value(table, 1),
                         self.half_value(indices, 0), self.half_value(indices, 1)))
            self.store_vector(destination, "r_[0]", "r_[1]")
            self.emit("}")
            return True
        if mnemonic in ("vpermq", "vpermpd"):
            destination, source, control = ops
            self.emit("{ XMM s_[2] = { %s, %s }, r_[2];" % (self.half_value(source, 0), self.half_value(source, 1)))
            for k in range(4):
                j = (control.imm >> (2 * k)) & 3
                self.emit("r_[%d].q[%d] = s_[%d].q[%d];" % (k // 2, k % 2, j // 2, j % 2))
            self.store_vector(destination, "r_[0]", "r_[1]")
            self.emit("}")
            return True
        if mnemonic == "vpblendd":
            destination, first, second, control = ops
            halves = 2 if self.is_ymm(destination) else 1
            for half in range(halves):
                lanes = ", ".join("%d" % (4 + k if control.imm >> (4 * half + k) & 1 else k) for k in range(4))
                self.emit("{ XMM a_ = %s, b_ = %s; a_.vu = __builtin_shufflevector(a_.vu, b_.vu, %s); %s = a_; }"
                          % (self.half_value(first, half), self.half_value(second, half), lanes,
                             self.half_ref(destination, half)))
            if halves == 1:
                self.clear_upper(destination)
            return True
        if mnemonic in ("vblendvps", "vblendvpd", "vpblendvb"):
            field, sign_bit = {"vblendvps": ("vi", 31), "vblendvpd": ("vl", 63), "vpblendvb": ("vc", 7)}[mnemonic]
            destination, first, second, mask = ops
            halves = 2 if self.is_ymm(destination) else 1
            self.emit("{ XMM r_[2];")
            for half in range(halves):
                self.emit("{ XMM a_ = %s, b_ = %s, m_ = %s; r_[%d].%s = VSEL(m_.%s >> %d, b_.%s, a_.%s); }"
                          % (self.half_value(first, half), self.half_value(second, half), self.half_value(mask, half),
                             half, field, field, sign_bit, field, field))
            self.store_vector(destination, "r_[0]", "r_[1]" if halves == 2 else None)
            self.emit("}")
            return True
        if mnemonic in ("vmovmskps", "vmovmskpd", "vpmovmskb") and self.is_ymm(ops[1]):
            destination, source = ops
            lanes, field, top = {"vmovmskps": (4, "u", 31), "vmovmskpd": (2, "q", 63), "vpmovmskb": (16, "b", 7)}[
                mnemonic]
            self.emit("{ XMM s_[2] = { %s, %s }; uint32_t r_ = 0; for (int k = 0; k < %d; k++)"
                      " r_ |= (uint32_t)(s_[k / %d].%s[k %% %d] >> %d) << k; %s }"
                      % (self.half_ref(source, 0), self.half_ref(source, 1), 2 * lanes, lanes, field, lanes, top,
                         self.write(destination, "r_", 4)))
            return True
        if mnemonic in ("vtestps", "vtestpd", "vptest"):
            self.vector_test(mnemonic, ops)
            return True
        extend = EXTEND.match(mnemonic)
        if extend and self.is_ymm(ops[0]):
            self.extend_to_ymm(extend.groups(), ops)
            return True
        return False

    def broadcast(self, mnemonic, ops):
        destination, source = ops
        size = BROADCAST_SIZE[mnemonic]
        if size == 16:
            self.emit("{ XMM r_ = %s;" % self.half_value(source, 0))
            self.store_vector(destination, "r_", "r_")
            self.emit("}")
            return
        if source.type == X.X86_OP_MEM:
            value = "%s(%s)" % (LOAD[size], self.address(source))
        else:
            value = "%s.%s[0]" % (self.half_ref(source, 0), UNSIGNED_FIELD[size])
        field = UNSIGNED_FIELD[size]
        self.emit("{ XMM r_; %s v_ = %s; for (int k = 0; k < %d; k++) r_.%s[k] = v_;"
                  % (UNSIGNED[size], value, 16 // size, field))
        self.store_vector(destination, "r_", "r_" if self.is_ymm(destination) else None)
        self.emit("}")

    def permute_in_lanes(self, mnemonic, ops):
        """vpermilps/vpermilpd: a shuffle inside each 128-bit half, by an immediate or by a control vector."""
        destination, source, control = ops
        halves = 2 if self.is_ymm(destination) else 1
        self.emit("{ XMM r_[2];")
        for half in range(halves):
            source_half = self.half_value(source, half)
            if control.type == X.X86_OP_IMM and mnemonic == "vpermilps":
                lanes = ", ".join(str((control.imm >> (2 * k)) & 3) for k in range(4))
                self.emit("{ XMM s_ = %s; r_[%d].vu = __builtin_shufflevector(s_.vu, s_.vu, %s); }"
                          % (source_half, half, lanes))
            elif control.type == X.X86_OP_IMM:
                lanes = ", ".join(str((control.imm >> (2 * half + k)) & 1) for k in range(2))
                self.emit("{ XMM s_ = %s; r_[%d].vq = __builtin_shufflevector(s_.vq, s_.vq, %s); }"
                          % (source_half, half, lanes))
            elif mnemonic == "vpermilps":
                self.emit("{ XMM s_ = %s, m_ = %s; for (int k = 0; k < 4; k++) r_[%d].u[k] = s_.u[m_.u[k] & 3]; }"
                          % (source_half, self.half_value(control, half), half))
            else:   # vpermilpd: bit 1 of each control quadword
                self.emit("{ XMM s_ = %s, m_ = %s; for (int k = 0; k < 2; k++)"
                          " r_[%d].q[k] = s_.q[(m_.q[k] >> 1) & 1]; }"
                          % (source_half, self.half_value(control, half), half))
        self.store_vector(destination, "r_[0]", "r_[1]" if halves == 2 else None)
        self.emit("}")

    def vector_test(self, mnemonic, ops):
        """vtestps/vtestpd (the lanes' sign bits) and vptest (all bits): ZF if first AND second is zero, CF if
        NOT first AND second is zero. OF, SF, AF and PF are cleared."""
        first, second = ops
        halves = 2 if self.is_ymm(first) else 1
        mask = {"vtestps": "0x8000000080000000ull", "vtestpd": "0x8000000000000000ull", "vptest": "~0ull"}[mnemonic]
        self.emit("{ uint64_t and_ = 0, andn_ = 0;")
        for half in range(halves):
            self.emit("{ XMM a_ = %s, b_ = %s; for (int k = 0; k < 2; k++) {"
                      " and_ |= a_.q[k] & b_.q[k] & %s; andn_ |= ~a_.q[k] & b_.q[k] & %s; } }"
                      % (self.half_value(first, half), self.half_value(second, half), mask, mask))
        self.emit("zf = and_ == 0; cf = andn_ == 0; of = 0; sf = 0; pr = 1; }")

    def extend_to_ymm(self, groups, ops):
        """vpmovsx/vpmovzx into a ymm register: the source's low elements, widened to 256 bits."""
        signedness, from_width, to_width = groups
        from_size, to_size = ELEMENT_SIZE[from_width], ELEMENT_SIZE[to_width]
        destination, source = ops
        count = 32 // to_size
        if source.type == X.X86_OP_MEM:
            loaded = self.partial_load(source)
        else:
            loaded = self.half_ref(source, 0)
        from_field = (SIGNED_FIELD if signedness == "s" else UNSIGNED_FIELD)[from_size]
        cast = "(%s)(%s)" % (UNSIGNED[to_size], SIGNED[to_size]) if signedness == "s" else "(%s)" % UNSIGNED[to_size]
        per_half = 16 // to_size
        self.emit("{ XMM s_ = %s, r_[2]; for (int k = 0; k < %d; k++) r_[k / %d].%s[k %% %d] = %ss_.%s[k];"
                  % (loaded, count, per_half, UNSIGNED_FIELD[to_size], per_half, cast, from_field))
        self.store_vector(destination, "r_[0]", "r_[1]")
        self.emit("}")

    # ---------------- arithmetic without an SSE counterpart ----------------

    def vex_arithmetic(self, instruction, mnemonic, ops):
        fma = FMA.match(mnemonic)
        if fma:
            self.fused_multiply_add(fma.groups(), ops)
            return True
        compare = VEX_COMPARE.match(mnemonic)
        if compare:
            if self.is_ymm(ops[0]):
                for half in (0, 1):
                    self.vex_compare(mnemonic, [VirtualXmm(self.half_ref(ops[0], half)),
                                                VirtualXmm(self.half_ref(ops[1], half)),
                                                self.half_operand(mnemonic, ops[2], half)])
            elif not self.vex_compare(mnemonic, ops):
                raise Unsupported("vex " + mnemonic)
            else:
                self.clear_upper(ops[0])
            return True
        shift = VARIABLE_SHIFT.match(mnemonic)
        if shift:
            self.variable_shift(shift.groups(), ops)
            return True
        if mnemonic in DOT_PRODUCTS:
            self.dot_product(mnemonic, ops)
            return True
        return False

    def dot_product(self, mnemonic, ops):
        """vdpps/vdppd: the products of the lanes in immediate bits 4-7 (others +0), summed as x86 does (dpps:
        (p0 + p1) + (p2 + p3)), stored in the lanes in bits 0-3 (others zero); vdpps ymm does each half."""
        field, value_type, lanes = DOT_PRODUCTS[mnemonic]
        destination, first, second, control = ops
        halves = 2 if self.is_ymm(destination) else 1
        for half in range(halves):
            products = " ".join("%s p%d_ = %s;" % (value_type, k, "a_.%s[%d] * b_.%s[%d]" % (field, k, field, k)
                                                   if control.imm >> (4 + k) & 1 else "0")
                                for k in range(lanes))
            if lanes == 4:
                total = "%s s01_ = p0_ + p1_; %s s23_ = p2_ + p3_; %s t_ = s01_ + s23_;" % ((value_type,) * 3)
            else:
                total = "%s t_ = p0_ + p1_;" % value_type
            stores = " ".join("r_.%s[%d] = t_;" % (field, k) for k in range(lanes) if control.imm >> k & 1)
            self.emit("{ XMM a_ = %s, b_ = %s, r_ = {0}; %s %s %s %s = r_; }"
                      % (self.half_value(first, half), self.half_value(second, half), products, total, stores,
                         self.half_ref(destination, half)))
        if halves == 1:
            self.clear_upper(destination)

    def fused_multiply_add(self, groups, ops):
        """vfmadd/vfmsub/vfnmadd/vfnmsub/vfmaddsub/vfmsubadd with the operand order 132, 213 or 231: one rounding,
        as the hardware does it (fmaf/fma). The scalar forms keep the destination's other lanes."""
        operation, order, kind = groups
        multiplied_first, multiplied_second, added = FMA_ORDER[order]
        scalar = kind in ("ss", "sd")
        field = "f" if kind in ("ps", "ss") else "d"
        function = "fmaf" if field == "f" else "fma"
        lanes = 1 if scalar else (4 if field == "f" else 2)
        halves = 2 if self.is_ymm(ops[0]) else 1
        for half in range(halves):
            values = []
            for position in range(3):
                op = ops[position]
                if op.type == X.X86_OP_MEM and scalar:
                    loader = "rdf" if field == "f" else "rdd"
                    values.append("({ XMM t_ = {0}; t_.%s[0] = %s(%s); t_; })" % (field, loader, self.address(op)))
                else:
                    values.append(self.half_value(op, half))
            statements = []
            for lane in range(lanes):
                product_sign = "-" if operation.startswith("n") else ""
                if operation in ("madd", "nmadd"):
                    added_sign = ""
                elif operation in ("msub", "nmsub"):
                    added_sign = "-"
                elif operation == "maddsub":
                    added_sign = "-" if lane % 2 == 0 else ""
                else:   # msubadd
                    added_sign = "" if lane % 2 == 0 else "-"
                names = {"f": field, "k": lane, "fn": function, "product": product_sign, "added": added_sign,
                         "a": multiplied_first, "b": multiplied_second, "c": added}
                statements.append("r_.%(f)s[%(k)d] = %(fn)s(%(product)sv%(a)d_.%(f)s[%(k)d], v%(b)d_.%(f)s[%(k)d],"
                                  " %(added)sv%(c)d_.%(f)s[%(k)d]);" % names)
            self.emit("{ XMM v1_ = %s, v2_ = %s, v3_ = %s, r_ = v1_; %s %s = r_; }"
                      % (values[0], values[1], values[2], " ".join(statements), self.half_ref(ops[0], half)))
        if halves == 1:
            self.clear_upper(ops[0])

    def variable_shift(self, groups, ops):
        """vpsllvd/q, vpsrlvd/q, vpsravd: each lane shifted by the count in the same lane of the second source."""
        kind, width = groups
        bits = 32 if width == "d" else 64
        lanes = 128 // bits
        unsigned_field, signed_field = ("u", "i") if width == "d" else ("q", "l")
        if kind == "ll":
            expression = "n_ >= %d ? 0 : a_.%s[k] << n_" % (bits, unsigned_field)
            target = unsigned_field
        elif kind == "rl":
            expression = "n_ >= %d ? 0 : a_.%s[k] >> n_" % (bits, unsigned_field)
            target = unsigned_field
        else:
            expression = "a_.%s[k] >> (n_ >= %d ? %d : n_)" % (signed_field, bits, bits - 1)
            target = signed_field
        destination, source, counts = ops
        halves = 2 if self.is_ymm(destination) else 1
        for half in range(halves):
            self.emit("{ XMM a_ = %s, n_v_ = %s, r_; for (int k = 0; k < %d; k++) { uint64_t n_ = n_v_.%s[k];"
                      " r_.%s[k] = %s; } %s = r_; }"
                      % (self.half_value(source, half), self.half_value(counts, half), lanes, unsigned_field, target,
                         expression, self.half_ref(destination, half)))
        if halves == 1:
            self.clear_upper(destination)

    # ---------------- conversions that change the width ----------------

    def vex_conversions(self, instruction, mnemonic, ops):
        if mnemonic in WIDENING_CONVERTS and self.is_ymm(ops[0]):
            destination, source = ops
            loaded = self.half_value(source, 0)
            self.emit("{ XMM s_ = %s, d_[2]; for (int k = 0; k < 4; k++) %s"
                      % (loaded, WIDENING_CONVERTS[mnemonic] % ()))
            self.store_vector(destination, "d_[0]", "d_[1]")
            self.emit("}")
            return True
        if mnemonic in NARROWING_CONVERTS and (self.is_ymm(ops[1]) or ops[1].size == 32):
            destination, source = ops
            self.emit("{ XMM s_[2] = { %s, %s }, r_; for (int k = 0; k < 4; k++) %s"
                      % (self.half_value(source, 0), self.half_value(source, 1), NARROWING_CONVERTS[mnemonic] % ()))
            self.store_vector(destination, "r_", None)
            self.emit("}")
            return True
        if mnemonic == "vcvtph2ps":
            destination, source = ops
            count = 8 if self.is_ymm(destination) else 4
            loaded = self.partial_load(source) if source.type == X.X86_OP_MEM else self.half_ref(source, 0)
            self.emit("{ XMM s_ = %s, r_[2] = { 0 }; for (int k = 0; k < %d; k++)"
                      " r_[k / 4].f[k %% 4] = rt_half_to_float(s_.w[k]);" % (loaded, count))
            self.store_vector(destination, "r_[0]", "r_[1]" if count == 8 else None)
            self.emit("}")
            return True
        if mnemonic == "vcvtps2ph":
            destination, source, control = ops
            rounding = control.imm & 7
            if rounding not in (0, 4):
                raise Unsupported("vcvtps2ph rounding %d" % rounding)   # only to nearest (or MXCSR's, assumed so)
            count = 8 if self.is_ymm(source) else 4
            self.emit("{ XMM s_[2] = { %s, %s }, r_ = {0}; for (int k = 0; k < %d; k++)"
                      " r_.w[k] = rt_float_to_half(s_[k / 4].f[k %% 4]);"
                      % (self.half_ref(source, 0), self.half_ref(source, 1) if count == 8 else "(XMM){0}", count))
            if destination.type == X.X86_OP_MEM and count == 4:
                self.emit("wr64(%s, r_.q[0]);" % self.address(destination))
            elif destination.type == X.X86_OP_MEM:
                self.emit("wrx(%s, r_);" % self.address(destination))
            else:
                self.store_vector(destination, "r_", None)
            self.emit("}")
            return True
        return False

    # ---------------- masked moves and gathers ----------------

    def vex_memory(self, instruction, mnemonic, ops):
        if mnemonic in ("vmaskmovps", "vmaskmovpd", "vpmaskmovd", "vpmaskmovq"):
            self.masked_move(mnemonic, ops)
            return True
        gather = GATHER.match(mnemonic)
        if gather:
            self.gather(gather.groups(), ops)
            return True
        return False

    def masked_move(self, mnemonic, ops):
        """Loads or stores only the lanes whose mask sign bit is set; the others are not touched in memory (and
        read as zero), so a masked-off lane past the end of a buffer does not fault."""
        size = 4 if mnemonic in ("vmaskmovps", "vpmaskmovd") else 8
        field, signed_field = (UNSIGNED_FIELD[size], SIGNED_FIELD[size])
        per_half = 16 // size
        if ops[0].type == X.X86_OP_MEM:
            memory, mask, source = ops
            lanes = per_half * (2 if self.is_ymm(source) else 1)
            self.emit("{ XMM m_[2] = { %s, %s }, s_[2] = { %s, %s }; for (int k = 0; k < %d; k++)"
                      " if (m_[k / %d].%s[k %% %d] < 0) %s(%s + %d * k, s_[k / %d].%s[k %% %d]); }"
                      % (self.half_ref(mask, 0), self.half_ref(mask, 1) if lanes > per_half else "(XMM){0}",
                         self.half_ref(source, 0), self.half_ref(source, 1) if lanes > per_half else "(XMM){0}",
                         lanes, per_half, signed_field, per_half, STORE[size], self.address(memory), size, per_half,
                         field, per_half))
            return
        destination, mask, memory = ops
        wide = self.is_ymm(destination)
        lanes = per_half * (2 if wide else 1)
        self.emit("{ XMM m_[2] = { %s, %s }, r_[2] = { 0 }; for (int k = 0; k < %d; k++)"
                  " if (m_[k / %d].%s[k %% %d] < 0) r_[k / %d].%s[k %% %d] = %s(%s + %d * k);"
                  % (self.half_ref(mask, 0), self.half_ref(mask, 1) if wide else "(XMM){0}", lanes, per_half,
                     signed_field, per_half, per_half, field, per_half, LOAD[size], self.address(memory), size))
        self.store_vector(destination, "r_[0]", "r_[1]" if wide else None)
        self.emit("}")

    def gather(self, groups, ops):
        """vgather/vpgather: each element whose mask sign bit is set is loaded from base + index[k] * scale + disp
        (VSIB: the index is a vector register); then the whole mask register is cleared."""
        integer, index_width, element = groups
        destination, memory, mask = ops
        element_size = 4 if element in ("ps", "d") else 8
        index_size = 4 if index_width == "d" else 8
        index_name = self.reg_name(memory.mem.index)
        index_number = int(index_name[3:])
        index_bytes = 32 if index_name.startswith("ymm") else 16
        destination_bytes = 32 if self.is_ymm(destination) else 16
        count = min(destination_bytes // element_size, index_bytes // index_size)
        base = "0"
        if memory.mem.base:
            base = self.register_term(memory.mem.base)
        if memory.mem.segment == X.X86_REG_GS:
            base = "C.gsbase + " + base
        element_lanes = 16 // element_size
        index_lanes = 16 // index_size
        self.emit("{ XMM d_[2] = { %s, %s }, m_[2] = { %s, %s }, i_[2] = { C.xmm[%d], C.ymmh[%d] };"
                  " uint64_t b_ = (uint64_t)(%s) + 0x%xull;"
                  " for (int k = 0; k < %d; k++) if (m_[k / %d].%s[k %% %d] < 0)"
                  " d_[k / %d].%s[k %% %d] = %s(b_ + (uint64_t)((int64_t)i_[k / %d].%s[k %% %d] * %d));"
                  % (self.half_ref(destination, 0), self.half_ref(destination, 1), self.half_ref(mask, 0),
                     self.half_ref(mask, 1), index_number, index_number, base,
                     memory.mem.disp & 0xFFFFFFFFFFFFFFFF, count, element_lanes, SIGNED_FIELD[element_size],
                     element_lanes, element_lanes, UNSIGNED_FIELD[element_size], element_lanes, LOAD[element_size],
                     index_lanes, SIGNED_FIELD[index_size], index_lanes, memory.mem.scale))
        # elements past the gathered ones are cleared, and so is the mask
        self.emit("for (int k = %d; k < %d; k++) d_[k / %d].%s[k %% %d] = 0;"
                  % (count, destination_bytes // element_size, element_lanes, UNSIGNED_FIELD[element_size],
                     element_lanes))
        self.store_vector(destination, "d_[0]", "d_[1]" if destination_bytes == 32 else None)
        kind, mask_number = self.vector_register(mask)
        self.emit("C.xmm[%d] = (XMM){0}; C.ymmh[%d] = (XMM){0}; }" % (mask_number, mask_number))

    # ---------------- BMI1, BMI2, MOVBE (general registers) ----------------

    def bmi(self, mnemonic, ops):
        if mnemonic == "movbe":
            destination, source = ops
            swap = {2: "__builtin_bswap16", 4: "__builtin_bswap32", 8: "__builtin_bswap64"}[destination.size]
            self.emit(self.write(destination, "%s(%s)" % (swap, self.read(source))))
            return True
        size = ops[0].size
        bits = size * 8
        value_type = UNSIGNED[size]
        if mnemonic == "mulx":
            high, low, source = ops
            if size == 8:
                self.emit("{ unsigned __int128 p_ = (unsigned __int128)C.rdx * %s; %s %s }"
                          % (self.read(source), self.write(low, "(uint64_t)p_"), self.write(high, "(uint64_t)(p_ >> 64)")))
            else:
                self.emit("{ uint64_t p_ = (uint64_t)(uint32_t)C.rdx * %s; %s %s }"
                          % (self.read(source), self.write(low, "(uint32_t)p_"), self.write(high, "(uint32_t)(p_ >> 32)")))
            return True
        if mnemonic in ("shlx", "shrx", "sarx"):
            destination, source, count = ops
            amount = "(%s & %d)" % (self.read(count), bits - 1)
            if mnemonic == "shlx":
                value = "(%s)(%s << %s)" % (value_type, self.read(source), amount)
            elif mnemonic == "shrx":
                value = "(%s)(%s >> %s)" % (value_type, self.read(source), amount)
            else:
                value = "(%s)((%s)%s >> %s)" % (value_type, SIGNED[size], self.read(source), amount)
            self.emit(self.write(destination, value))
            return True
        if mnemonic == "rorx":
            destination, source, count = ops
            amount = count.imm & (bits - 1)
            if amount == 0:
                self.emit(self.write(destination, self.read(source)))
            else:
                self.emit("{ %s v_ = %s; %s }" % (value_type, self.read(source),
                                                  self.write(destination, "(%s)((v_ >> %d) | (v_ << %d))"
                                                             % (value_type, amount, bits - amount))))
            return True
        if mnemonic in ("pdep", "pext"):
            destination, source, mask = ops
            if mnemonic == "pdep":
                loop = "for (%s b_ = 1; m_; b_ <<= 1) { if (s_ & b_) r_ |= m_ & -m_; m_ &= m_ - 1; }" % value_type
            else:
                loop = "for (%s b_ = 1; m_; b_ <<= 1) { if (s_ & m_ & -m_) r_ |= b_; m_ &= m_ - 1; }" % value_type
            self.emit("{ %s s_ = %s, m_ = %s, r_ = 0; %s %s }"
                      % (value_type, self.read(source), self.read(mask), loop, self.write(destination, "r_")))
            return True
        # the rest set flags: ZF and SF from the result, OF cleared, CF as each one says
        if mnemonic == "andn":
            destination, first, second = ops
            self.emit("{ %s r_ = (%s)(~%s & %s); %s cf = 0; of = 0; %s }"
                      % (value_type, value_type, self.read(first), self.read(second), self.write(destination, "r_"),
                         self.result_flags("r_", size)))
            return True
        if mnemonic == "bextr":
            destination, source, control = ops
            self.emit("{ %s s_ = %s; uint32_t c_ = (uint32_t)%s, start_ = c_ & 0xFF, length_ = (c_ >> 8) & 0xFF;"
                      " %s r_ = start_ >= %d ? 0 : s_ >> start_; if (length_ < %d) r_ &= ((%s)1 << length_) - 1;"
                      " %s cf = 0; of = 0; %s }"
                      % (value_type, self.read(source), self.read(control), value_type, bits, bits, value_type,
                         self.write(destination, "r_"), self.result_flags("r_", size)))
            return True
        if mnemonic == "bzhi":
            destination, source, index = ops
            self.emit("{ %s s_ = %s; uint32_t n_ = (uint32_t)%s & 0xFF; %s r_ = n_ < %d ? s_ & (((%s)1 << n_) - 1) : s_;"
                      " %s cf = n_ > %d; of = 0; %s }"
                      % (value_type, self.read(source), self.read(index), value_type, bits, value_type,
                         self.write(destination, "r_"), bits - 1, self.result_flags("r_", size)))
            return True
        # blsr, blsi, blsmsk: CF from the source
        destination, source = ops
        expressions = {"blsr": ("s_ & (s_ - 1)", "s_ == 0"), "blsi": ("s_ & (0 - s_)", "s_ != 0"),
                       "blsmsk": ("s_ ^ (s_ - 1)", "s_ == 0")}
        result, carry = expressions[mnemonic]
        self.emit("{ %s s_ = %s; %s r_ = (%s)(%s); %s cf = %s; of = 0; %s }"
                  % (value_type, self.read(source), value_type, value_type, result, self.write(destination, "r_"),
                     carry, self.result_flags("r_", size)))
        return True
