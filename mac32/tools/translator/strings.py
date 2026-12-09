"""The string instructions movs, stos, lods, scas and cmps, with and without a rep prefix. The direction flag is
taken to be clear: esi and edi count up."""
import re

from .registers import SIZE_MASK

STRING = re.compile(r"(rep |repe |repne )?(movs|stos|lods|scas|cmps)([bwd])$")
WIDTHS = {"b": 1, "w": 2, "d": 4}
ACCUMULATOR = {1: "(uint8_t)C.eax", 2: "(uint16_t)C.eax", 4: "C.eax"}
LOAD_ACCUMULATOR = {1: "(C.eax & 0xFFFFFF00u) | v", 2: "(C.eax & 0xFFFF0000u) | v", 4: "v"}


class StringOps:
    def strings(self, instruction):
        mnemonic = instruction.mnemonic
        match = STRING.match(mnemonic)
        if not match:
            return False
        if any(self.is_xmm(op) for op in instruction.operands):
            return False   # the SSE movsd / cmpsd, not the string instructions
        if mnemonic == "repe cmpsb":
            self.repe_cmpsb()
            return True
        prefix, operation, width = match.group(1), match.group(2), WIDTHS[match.group(3)]
        body = self.string_step(operation, width)
        if not prefix:
            self.emit(body)
        elif prefix == "rep ":
            self.emit(self.rep(operation, width, body))
        else:
            stop = "if (!zf) break;" if prefix == "repe " else "if (zf) break;"
            self.emit("while (C.ecx) { %s C.ecx--; %s }" % (body, stop))
        return True

    def string_step(self, operation, width):
        """One step of a string instruction."""
        bits = 8 * width
        if operation == "movs":
            return "wr%d(C.edi, rd%d(C.esi)); C.esi += %d; C.edi += %d;" % (bits, bits, width, width)
        if operation == "stos":
            return "wr%d(C.edi, %s); C.edi += %d;" % (bits, ACCUMULATOR[width], width)
        if operation == "lods":
            return "{ uint32_t v = rd%d(C.esi); C.esi += %d; C.eax = %s; }" % (bits, width, LOAD_ACCUMULATOR[width])
        if operation == "scas":
            return ("{ uint32_t a = %s, bb = rd%d(C.edi), r = (a - bb) & %s; C.edi += %d; cf = a < bb;"
                    " of = (((a ^ bb) & (a ^ r)) >> %d) & 1; %s }"
                    % (ACCUMULATOR[width], bits, SIZE_MASK[width], width, bits - 1, self.result_flags("r", width)))
        return ("{ uint32_t a = rd%d(C.esi), bb = rd%d(C.edi), r = (a - bb) & %s; C.esi += %d; C.edi += %d;"
                " cf = a < bb; of = (((a ^ bb) & (a ^ r)) >> %d) & 1; %s }"
                % (bits, bits, SIZE_MASK[width], width, width, bits - 1, self.result_flags("r", width)))

    @staticmethod
    def rep(operation, width, body):
        """rep movsd and rep stosb (memcpy and memset) as one memmove / memset; MC lets a memory watch see them."""
        if operation == "movs" and width == 4:
            return ("if (C.ecx) { MC(C.edi, 4 * C.ecx); memmove(M + C.edi, M + C.esi, 4ull * C.ecx);"
                    " C.esi += 4 * C.ecx; C.edi += 4 * C.ecx; C.ecx = 0; }")
        if operation == "stos" and width == 1:
            return ("if (C.ecx) { MC(C.edi, C.ecx); memset(M + C.edi, (uint8_t)C.eax, C.ecx); C.edi += C.ecx;"
                    " C.ecx = 0; }")
        return "while (C.ecx) { %s C.ecx--; }" % body

    def repe_cmpsb(self):
        """repe cmpsb (memcmp), comparing as unsigned bytes."""
        self.emit("while (C.ecx) { uint32_t a = rd8(C.esi), b = rd8(C.edi), r = a - b; C.esi++; C.edi++; C.ecx--;"
                  " cf = a < b; of = ((a ^ b) & (a ^ r) & 0x80u) != 0; %s if (!zf) break; }"
                  % self.result_flags("r", 1))
