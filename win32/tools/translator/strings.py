"""String instructions: movs, stos, lods, cmps, scas, with and without rep. They honour the direction flag (df, a
function-local flag set by std/cld): each step moves by +size, or -size when df is set."""
import re

from .registers import UNSIGNED, SIZE_BITS, LOAD, STORE, ACCUMULATOR

STRING_FORM = re.compile(r"(rep |repe |repne |repz |repnz )?(movs|stos|lods|cmps|scas)([bwd])$")
ELEMENT_SIZE = {"b": 1, "w": 2, "d": 4}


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
        step = "(df ? -%d : %d)" % (size, size)
        if operation == "movs":
            self.move_string(repeat, size, step)
        elif operation == "stos":
            self.store_string(repeat, size, step)
        elif operation == "lods":
            one = "{ %s v = %s(C.esi); C.esi += %s; %s }" % (UNSIGNED[size], LOAD[size], step,
                                                             self.write_named(ACCUMULATOR[size], "v"))
            if repeat:
                self.emit("while (C.ecx) { %s C.ecx--; }" % one)
            else:
                self.emit(one)
        else:
            self.compare_string(repeat, operation, size, step)
        return True

    def move_string(self, repeat, size, step):
        if not repeat:
            self.emit("%s(C.edi, %s(C.esi)); C.esi += %s; C.edi += %s;" % (STORE[size], LOAD[size], step, step))
            return
        # Forward: x86 copies element by element, so when the destination starts inside the source
        # (src < dst < src + len) values propagate (MSVC fills arrays that way), which memmove would not do. Other
        # cases are a plain memmove. Backward (df set): one element at a time.
        names = dict(size=size, load=LOAD[size], store=STORE[size])
        self.emit("if (!df) { uint32_t k = C.ecx, s_ = C.esi, d_ = C.edi; if (d_ > s_ && d_ < s_ + k * %(size)d) {"
                  " for (uint32_t j = 0; j < k; j++) %(store)s(d_ + j * %(size)d, %(load)s(s_ + j * %(size)d)); }"
                  " else memmove(G2H(d_), G2H(s_), (size_t)k * %(size)d); C.esi += k * %(size)d;"
                  " C.edi += k * %(size)d; C.ecx = 0; }"
                  " else { while (C.ecx) { %(store)s(C.edi, %(load)s(C.esi)); C.esi -= %(size)d; C.edi -= %(size)d;"
                  " C.ecx--; } }" % names)

    def store_string(self, repeat, size, step):
        unsigned_type = UNSIGNED[size]
        if not repeat:
            self.emit("%s(C.edi, (%s)C.eax); C.edi += %s;" % (STORE[size], unsigned_type, step))
            return
        if size == 1:
            self.emit("if (!df) { uint32_t k = C.ecx; memset(G2H(C.edi), (uint8_t)C.eax, k); C.edi += k; C.ecx = 0; }"
                      " else { while (C.ecx) { wr8(C.edi, (uint8_t)C.eax); C.edi--; C.ecx--; } }")
            return
        names = dict(type=unsigned_type, store=STORE[size], step=step)
        self.emit("{ uint32_t k = C.ecx; %(type)s v = (%(type)s)C.eax;"
                  " for (uint32_t j = 0; j < k; j++) { %(store)s(C.edi, v); C.edi += %(step)s; } C.ecx = 0; }" % names)

    def compare_string(self, repeat, operation, size, step):
        """cmps (memory at esi with memory at edi) and scas (the accumulator with memory at edi), flags like cmp."""
        unsigned_type = UNSIGNED[size]
        if operation == "cmps":
            left = "%s(C.esi)" % LOAD[size]
            advance = "C.esi += %s; C.edi += %s;" % (step, step)
        else:
            left = "(%s)C.eax" % unsigned_type
            advance = "C.edi += %s;" % step
        names = dict(type=unsigned_type, left=left, load=LOAD[size], top=SIZE_BITS[size] - 1,
                     flags=self.result_flags("r", size), advance=advance)
        one = ("{ %(type)s a = %(left)s, b = %(load)s(C.edi), r = (%(type)s)(a - b); cf = a < b;"
               " of = (((a ^ b) & (a ^ r)) >> %(top)d) & 1; %(flags)s %(advance)s }" % names)
        if not repeat:
            self.emit(one)
            return
        # repe: while equal; repne: while not equal
        condition = "zf" if repeat.strip() in ("repe", "repz", "rep") else "!zf"
        self.emit("while (C.ecx) { %s C.ecx--; if (!(%s)) break; }" % (one, condition))
