"""The program being translated: the Mach-O image, the address range to translate, the HLE replacements, the C++
exception tables, and what translating it found (the imports called, the instructions without a translation)."""
import capstone as cs

import eh32

from .registers import cname


def read_hle(path, lo, hi):
    """The --hle file: "address name [outside]" per line, '#' starts a comment. A guest function at address is
    replaced by the native H_<name> (from the runtime or the game project). "outside": only when the address lies
    outside LO..HI (a partial build that doesn't translate it)."""
    hle = {}
    if not path:
        return hle
    with open(path) as f:
        for line in f:
            fields = line.split("#")[0].split()
            if len(fields) < 2:
                continue
            address = int(fields[0], 16)
            if "outside" in fields[2:] and lo <= address < hi:
                continue
            hle[address] = fields[1]
    return hle


class Translator:
    def __init__(self, img, lo, hi, hle_path=None):
        self.img = img
        self.lo = lo
        self.hi = hi
        self.md = cs.Cs(cs.CS_ARCH_X86, cs.CS_MODE_32)
        self.md.detail = True
        self.unsupported = {}   # mnemonic -> count, in the order first seen
        self.imports = set()    # the imports the translated code calls
        eh_frame = {section.name: section for section in img.bin.sections}.get("__eh_frame")
        if eh_frame:
            self.eh_fdes, self.eh_sites = eh32.parse(img.read, eh_frame.virtual_address, eh_frame.size)
        else:
            self.eh_fdes, self.eh_sites = [], {}
        self.eh_lost = 0    # landing pads outside the function whose call site has them
        self.eh_funcs = 0   # functions with landing pads (translated with a B_ body)
        self.hle = read_hle(hle_path, lo, hi)

    def functions(self):
        """The function starts to translate, in address order."""
        return [address for address in self.img.func_addrs if self.lo <= address < self.hi]

    def hle_name(self, address):
        return "H_" + cname(self.hle[address])

    def imp(self, name):
        """The import shim I_<name>, recorded as called."""
        self.imports.add(name)
        return "I_" + cname(name)
