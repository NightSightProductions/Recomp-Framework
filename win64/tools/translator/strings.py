"""String instructions: movs, stos, lods, cmps, scas, with and without rep (the direction flag is always clear)."""
import re

from .registers import UNSIGNED, SIZE_BITS, LOAD, STORE, Unsupported

STRING_FORM = re.compile(r"(rep |repe |repne |repz |repnz )?(movs|stos|lods|cmps|scas)([bwdq])$")
ELEMENT_SIZE = {"b": 1, "w": 2, "d": 4, "q": 8}
ACCUMULATOR = {1: "al", 2: "ax", 4: "eax", 8: "rax"}


class StringOps:
    """String instructions for FuncGen."""

    def strop(self, instruction, mnemonic, ops):
        form = STRING_FORM.match(mnemonic)
        if not form:
            return False
        if any(self.is_xmm(op) for op in ops):
            return False   # SSE movsd/cmpsd share the mnemonic
        repeat, operation, width = form.groups()
        size = ELEMENT_SIZE[width]
        if operation == "movs":
            self.move_string(repeat, size)
        elif operation == "stos":
            self.store_string(repeat, size)
        elif operation == "lods":
            if repeat:
                raise Unsupported("rep lods")
            self.emit("{ %s v = %s(C.rsi); C.rsi += %d; %s }"
                      % (UNSIGNED[size], LOAD[size], size, self.write_named(ACCUMULATOR[size], "v")))
        else:
            self.compare_string(repeat, operation, size)
        return True

    def move_string(self, repeat, size):
        if not repeat:
            self.emit("%s(C.rdi, %s(C.rsi)); C.rsi += %d; C.rdi += %d;" % (STORE[size], LOAD[size], size, size))
            return
        # x86 copies element by element, forward: when the destination starts inside the source
        # (src < dst < src + len) values propagate (MSVC uses `rep movsd` with rsi = rdi - 4 to fill an array
        # with its last element), which memmove would not do. Other cases are a plain memmove.
        names = dict(size=size, load=LOAD[size], store=STORE[size])
        self.emit("{ uint64_t k = C.rcx, s_ = C.rsi, d_ = C.rdi;"
                  " if (d_ > s_ && d_ < s_ + k * %(size)d) {"
                  " for (uint64_t j = 0; j < k; j++) %(store)s(d_ + j * %(size)d, %(load)s(s_ + j * %(size)d)); }"
                  " else memmove(P8(d_), P8(s_), k * %(size)d);"
                  " C.rsi += k * %(size)d; C.rdi += k * %(size)d; C.rcx = 0; }" % names)

    def store_string(self, repeat, size):
        unsigned_type = UNSIGNED[size]
        if not repeat:
            self.emit("%s(C.rdi, (%s)C.rax); C.rdi += %d;" % (STORE[size], unsigned_type, size))
            return
        if size == 1:
            self.emit("{ uint64_t k = C.rcx; memset(P8(C.rdi), (uint8_t)C.rax, k); C.rdi += k; C.rcx = 0; }")
            return
        names = dict(type=unsigned_type, store=STORE[size], size=size)
        self.emit("{ uint64_t k = C.rcx; %(type)s v = (%(type)s)C.rax;"
                  " for (uint64_t j = 0; j < k; j++) %(store)s(C.rdi + j * %(size)d, v);"
                  " C.rdi += k * %(size)d; C.rcx = 0; }" % names)

    def compare_string(self, repeat, operation, size):
        """cmps (memory at rsi with memory at rdi) and scas (the accumulator with memory at rdi), flags like cmp."""
        unsigned_type = UNSIGNED[size]
        if operation == "cmps":
            left = "%s(C.rsi)" % LOAD[size]
            advance = "C.rsi += %d; C.rdi += %d;" % (size, size)
        else:
            left = "(%s)C.rax" % unsigned_type
            advance = "C.rdi += %d;" % size
        names = dict(type=unsigned_type, left=left, load=LOAD[size], top=SIZE_BITS[size] - 1,
                     flags=self.result_flags("r", size), advance=advance)
        one = ("{ %(type)s a = %(left)s, b = %(load)s(C.rdi), r = (%(type)s)(a - b); cf = a < b;"
               " of = (((a ^ b) & (a ^ r)) >> %(top)d) & 1; %(flags)s %(advance)s }" % names)
        if not repeat:
            self.emit(one)
            return
        # repe: while equal; repne: while not equal
        condition = "zf" if repeat.strip() in ("repe", "repz", "rep") else "!zf"
        self.emit("while (C.rcx) { %s C.rcx--; if (!(%s)) break; }" % (one, condition))
