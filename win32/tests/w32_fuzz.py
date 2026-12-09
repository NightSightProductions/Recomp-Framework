#!/usr/bin/env python3
"""Differential test of the win32 (i386) translator, one instruction at a time (the 32-bit counterpart of
win64/tests/insn_fuzz.py).

Every distinct instruction form of a 32-bit PE that encodes the same way in 64-bit mode (register and [base+index]
memory forms; not the 1-byte inc/dec, push/pop, absolute [disp32] -- RIP-relative in 64-bit mode --, stack or
segment operations) goes into `insn; pushf; pop <spare>; ret`. The same bytes run with the same random registers,
XMM registers and memory:
  - natively, under Rosetta, in an x86_64 harness whose data buffer sits below 4 GiB (small __PAGEZERO), so 32-bit
    register values address it exactly as they do in the guest, and
  - translated by recomp_w32.py and compiled for arm64 against cpu32.h, the buffer at GUEST_BASE + the same address.
The low 32 bits of eax..edi, xmm0-7, the flags (CF PF ZF SF OF) and the changed memory are compared.

usage: w32_fuzz.py GAME_EXE [--trials N] [--only mnemonic,...] [--max-forms N] [--ir]
  --ir  translate through the shared IR (recomp_w32.py --ir)
"""
import collections
import os
import random
import re
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
W32 = os.path.dirname(HERE)
FW = os.path.dirname(W32)
sys.path.insert(0, os.path.join(W32, "tools"))
import capstone as cs
from capstone import x86 as X
import recomp_w32

OUT = os.path.join(os.getcwd(), "build", "w32fuzz")
CODE_BASE = 0x00500000          # where the snippets pretend to live (guest addresses)
SLOT = 64
BUF = 0x20000000                # data buffer, the same 32-bit address on both sides
BUF_SIZE = 1 << 20
BUF_MID = BUF + BUF_SIZE // 2
GPRS = ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"]
POP = {"ebx": b"\x5b", "ebp": b"\x5d", "esi": b"\x5e", "edi": b"\x5f", "ecx": b"\x59", "edx": b"\x5a"}
SKIP = {"push", "pop", "pushal", "popal", "pushfd", "popfd", "leave", "enter", "cpuid", "rdtsc", "pause", "nop", "int3",
        "ud2", "hlt", "lfence", "sfence", "mfence", "prefetcht0", "prefetcht1", "prefetcht2", "prefetchnta", "prefetchw",
        "clflush", "stmxcsr", "ldmxcsr", "lea", "int", "into", "cld", "std", "sti", "cli", "inc", "dec", "bound", "arpl",
        "aaa", "aas", "aam", "aad", "daa", "das", "salc", "xlatb", "les", "lds", "lfs", "lgs", "lss", "fwait", "wait",
        "in", "out", "insb", "insd", "insw", "outsb", "outsd", "outsw", "iretd", "retf", "lahf", "sahf", "emms"}
# AVX, x87, rep/loop/lock prefixes and jumps
SKIP_PREFIXES = ("v", "f", "rep", "loop", "lock", "j")
STACK_AND_SEGMENT_REGISTERS = {"esp", "sp", "eip", "fs", "gs", "cs", "ds", "es", "ss"}
STRING_OP = re.compile(r"(movs|stos|lods|cmps|scas)[bwd]$")

# the harness's output record (w32_fuzz_harness.c Record): 16 registers, 16 XMM registers, padding, the number of
# changed bytes (0xFFFFFFFF: the snippet faulted) and up to 64 (offset, value) changes
RECORD_SIZE = 16 * 8 + 16 * 16 + 8 + 4 + 64 * 5
RECORD_XMM = 128
RECORD_CHANGE_COUNT = 392
FAULTED = 0xFFFFFFFF


def gpr(name):
    """The 32-bit register a capstone register name is part of, or None."""
    register = recomp_w32.REG.get(name.lower())
    if register:
        return register[0]
    return None


def is_branch(insn):
    return (insn.group(cs.CS_GRP_JUMP) or insn.group(cs.CS_GRP_CALL) or insn.group(cs.CS_GRP_RET)
            or insn.group(cs.CS_GRP_INT))


def has_xmm_operand(insn):
    return any(op.type == X.X86_OP_REG and insn.reg_name(op.reg).startswith("xmm") for op in insn.operands)


def operand_key(insn, op):
    """The form of one operand ("m4i", "r1h", "x16", "i1"...), or None for one the harnesses can't set up."""
    if op.type == X.X86_OP_MEM:
        if op.mem.segment != 0 or not op.mem.base or op.mem.base == op.mem.index or abs(op.mem.disp) > 0x40000:
            return None
        return "m%d%s" % (op.size, "i" if op.mem.index else "")
    if op.type == X.X86_OP_REG:
        register = insn.reg_name(op.reg)
        if register.startswith(("st", "mm", "ymm")):
            return None
        if register not in recomp_w32.REG and not register.startswith("xmm"):
            return None
        if register.startswith("xmm"):
            kind = "x"
        else:
            kind = "r"
        if register in ("ah", "bh", "ch", "dh"):
            high_byte = "h"
        else:
            high_byte = ""
        return kind + str(op.size) + high_byte
    return "i%d" % op.size


def form_key(insn):
    """(mnemonic, operand forms...) of an instruction the harnesses can run, or None."""
    mnemonic = insn.mnemonic
    if is_branch(insn):
        return None
    if mnemonic in SKIP or mnemonic.startswith(SKIP_PREFIXES):
        return None
    if STRING_OP.match(mnemonic) and not has_xmm_operand(insn):
        return None
    if insn.bytes[0] in range(0x40, 0x50) or insn.bytes[0] == 0x67:   # REX in 64-bit mode / address size
        return None
    regs_read, regs_write = insn.regs_access()
    touched = {insn.reg_name(register) for register in list(regs_read) + list(regs_write)}
    if touched & STACK_AND_SEGMENT_REGISTERS:
        return None
    key = [mnemonic]
    for op in insn.operands:
        part = operand_key(insn, op)
        if part is None:
            return None
        key.append(part)
    return tuple(key)


def collect(pe, md, starts, max_per=2):
    """{form key: up to max_per different (encoding, instruction)} from the code at each function start."""
    forms = collections.OrderedDict()
    for start in starts:
        try:
            data = pe.read(start, min(0x600, pe.code_end(start) - start))
        except (KeyError, StopIteration):
            continue
        for insn in md.disasm(data, start):
            if insn.mnemonic in ("ret", "jmp", "int3"):
                break
            key = form_key(insn)
            if key is None:
                continue
            samples = forms.setdefault(key, [])
            if len(samples) < max_per and not any(encoding == bytes(insn.bytes) for encoding, _ in samples):
                samples.append((bytes(insn.bytes), insn))
    return forms


class FakePE:
    """The test snippets, laid out as an image for the translator."""

    text_lo = CODE_BASE

    def __init__(self, code):
        self.code = code
        self.base = CODE_BASE
        self.size = len(code)
        self.iat = {}
        self.sections = []

    def read(self, address, size):
        offset = address - CODE_BASE
        return bytes(self.code[offset:offset + size])

    def is_code(self, address):
        return CODE_BASE <= address < CODE_BASE + len(self.code)

    def code_end(self, address):
        return CODE_BASE + len(self.code)

    @property
    def text_hi(self):
        return CODE_BASE + len(self.code)


class FakeTR:
    """The parts of the translator (translator/discovery.py Translator) that FuncGen reads."""

    def __init__(self, pe, md, addrs):
        self.pe = pe
        self.md = md
        self.funcs = self.strong = set(addrs)
        self.unsupported = collections.Counter()
        self.imports_used = set()
        self.noreturn = set()


def option(name, default):
    """The value after --name on the command line, or default."""
    if name in sys.argv:
        return sys.argv[sys.argv.index(name) + 1]
    return default


def registers_touched(insn):
    """The 32-bit registers the instruction reads, writes or addresses memory with."""
    regs_read, regs_write = insn.regs_access()
    touched = {gpr(insn.reg_name(register)) for register in list(regs_read) + list(regs_write)} - {None}
    for op in insn.operands:
        if op.type == X.X86_OP_REG and gpr(insn.reg_name(op.reg)):
            touched.add(gpr(insn.reg_name(op.reg)))
        if op.type == X.X86_OP_MEM:
            if op.mem.base:
                touched.add(gpr(insn.reg_name(op.mem.base)))
            if op.mem.index:
                touched.add(gpr(insn.reg_name(op.mem.index)))
    return touched


def make_tests(forms, only, max_forms):
    """(key, bytes, spare register, address registers, text) for each sample."""
    tests = []
    for key, samples in forms.items():
        if only and key[0] not in only:
            continue
        for encoding, insn in samples:
            touched = registers_touched(insn)
            # the register the snippet pops the flags into: one the instruction doesn't use
            spare = next((register for register in POP if register not in touched), None)
            if not spare:
                continue
            address_registers = set()
            for op in insn.operands:
                if op.type == X.X86_OP_MEM:
                    address_registers.add(("b", gpr(insn.reg_name(op.mem.base))))
                    if op.mem.index:
                        address_registers.add(("i", gpr(insn.reg_name(op.mem.index))))
            if any(register is None for _, register in address_registers):
                continue
            tests.append((key, encoding, spare, address_registers, insn.mnemonic + " " + insn.op_str))
        if len(tests) >= max_forms:
            break
    return tests


def snippet_code(tests):
    """Each test in its own slot: insn; pushf; pop <spare>; ret, padded with int3."""
    code = bytearray()
    for _, encoding, spare, _, _ in tests:
        snippet = encoding + b"\x9c" + POP[spare] + b"\xc3"
        code += snippet + b"\xcc" * (SLOT - len(snippet))
    return code


def write_arm_code(code, md, addrs, use_ir):
    """The snippets translated by the translator's own code generator, for the arm64 harness."""
    translator = FakeTR(FakePE(code), md, addrs)
    translator.use_ir = use_ir
    recomp_w32.TR = translator
    bodies = []
    for address in addrs:
        try:
            bodies.append(recomp_w32.FuncGen(translator, address).gen())
        except Exception:
            bodies.append('void F_%x(CPU *c) { bad_insn(c, 0x%xu, "translator error"); }' % (address, address))
    function_list = ",".join("F_%x" % address for address in addrs)
    with open(os.path.join(OUT, "arm_code.c"), "w") as f:
        f.write('#include "cpu32.h"\n#pragma clang diagnostic ignored "-Wunused-label"\n')
        f.write("".join("void F_%x(CPU *c);\n" % address for address in addrs))
        f.write("\n\n".join(bodies))
        f.write("\nconst gfn fuzz_fns[] = {%s};\nconst int fuzz_n = %d;\n" % (function_list, len(addrs)))
    with open(os.path.join(OUT, "code.bin"), "wb") as f:
        f.write(code)


class RandomInputs:
    """Register and XMM values that hit the interesting cases: zero, signs, limits, NaN-free floats."""

    def __init__(self, seed):
        self.rnd = random.Random(seed)

    def float_value(self):
        rnd = self.rnd
        choice = rnd.random()
        if choice < 0.1:
            return rnd.choice([0.0, -0.0, 1.0, -1.0, 0.5, 2.0, 1e-30, 65536.0, 2147483648.0, -2147483649.0, 1e10, 3.5,
                               -2.5])
        if choice < 0.55:
            return rnd.uniform(-1000, 1000)
        return rnd.uniform(-1, 1)

    def xmm(self):
        rnd = self.rnd
        choice = rnd.random()
        if choice < 0.4:
            return struct.pack("<4f", *[self.float_value() for _ in range(4)])
        if choice < 0.6:
            return struct.pack("<2d", self.float_value(), self.float_value())
        if choice < 0.8:
            return bytes(rnd.getrandbits(8) for _ in range(16))
        return struct.pack("<4i", *[rnd.randint(-40000, 40000) for _ in range(4)])

    def gpr(self):
        rnd = self.rnd
        choice = rnd.random()
        if choice < 0.4:
            return rnd.getrandbits(32)
        if choice < 0.65:
            return rnd.randint(0, 70)
        if choice < 0.8:
            return rnd.choice([0, 1, 0xFFFFFFFF, 0x80000000, 0x7FFFFFFF, 0xFFFF, 0x8000])
        return (-rnd.randint(1, 1000)) & 0xFFFFFFFF


def address_trial(rnd, address_registers, gprs):
    """Base registers point into the buffer, index registers hold small values."""
    for kind, register in address_registers:
        index = GPRS.index(register)
        if kind == "b":
            gprs[index] = BUF_MID + rnd.randint(-64, 64)
        else:
            gprs[index] = rnd.randint(0, 16)
        used_as_index_too = any(other_kind == "i" and other == register for other_kind, other in address_registers)
        if kind == "b" and used_as_index_too:
            gprs[index] = rnd.randint(0, 16)


def division_trial(rnd, text, gprs):
    """No #DE: a small dividend and, when the divisor is a register, a non-zero one."""
    gprs[0] = rnd.randint(0, 1 << 20)
    gprs[2] = 0
    if " " in text:
        divisor = text.split(" ", 1)[1].strip()
    else:
        divisor = ""
    divisor_register = gpr(divisor) if divisor else None
    if divisor_register:
        gprs[GPRS.index(divisor_register)] = rnd.randint(1, 1000)


def write_inputs(tests, trials):
    inputs = RandomInputs(1234)
    with open(os.path.join(OUT, "inputs.bin"), "wb") as f:
        f.write(struct.pack("<III", len(tests), trials, SLOT))
        for key, _, _, address_registers, text in tests:
            for _ in range(trials):
                gprs = [inputs.gpr() for _ in range(16)]
                address_trial(inputs.rnd, address_registers, gprs)
                if key[0] in ("div", "idiv"):
                    division_trial(inputs.rnd, text, gprs)
                gprs[GPRS.index("esp")] = 0
                xmms = b"".join(inputs.xmm() for _ in range(16))
                f.write(struct.pack("<16Q", *gprs) + xmms + struct.pack("<I", inputs.rnd.getrandbits(32)))
    with open(os.path.join(OUT, "tests.txt"), "w") as f:
        for key, _, spare, _, text in tests:
            f.write("%s\t%s\t%s\n" % (" ".join(key), spare, text))


def run(cmd):
    result = subprocess.run(cmd, capture_output=True, text=True)
    if result.returncode:
        print(" ".join(cmd))
        print(result.stdout[-3000:], result.stderr[-3000:])
        sys.exit(1)


def build_and_run_harnesses():
    """Builds the x86_64 and arm64 harnesses and runs both; their records go to OUT/{x86h,armh}.out."""
    harness = os.path.join(HERE, "w32_fuzz_harness.c")
    run(["clang", "-O1", "-arch", "x86_64", "-DX86", "-Wl,-pagezero_size,0x1000", "-Wl,-image_base,0x100000000",
         harness, os.path.join(FW, "win64", "tests", "fuzz_x86.S"), "-o", os.path.join(OUT, "x86h")])
    run(["clang", "-O1", "-arch", "arm64", "-I" + os.path.join(W32, "runtime"), "-w", harness,
         os.path.join(OUT, "arm_code.c"), "-o", os.path.join(OUT, "armh")])
    for side in ("x86h", "armh"):
        if side == "x86h":
            architecture = "-x86_64"
        else:
            architecture = "-arm64"
        with open(os.path.join(OUT, side + ".out"), "wb") as output:
            result = subprocess.run(["arch", architecture, os.path.join(OUT, side), OUT],
                                    stdout=output, stderr=subprocess.PIPE)
            if result.returncode:
                print(side, "failed:", result.stderr.decode()[-2000:])
                sys.exit(1)


def main():
    exe = sys.argv[1]
    trials = int(option("--trials", 24))
    only_option = option("--only", None)
    only = set(only_option.split(",")) if only_option else None
    max_forms = int(option("--max-forms", 100000))
    os.makedirs(OUT, exist_ok=True)
    translator = recomp_w32.Translator(exe)
    md32 = cs.Cs(cs.CS_ARCH_X86, cs.CS_MODE_32)
    md32.detail = True
    forms = collect(translator.pe, md32, sorted(translator.funcs))
    tests = make_tests(forms, only, max_forms)
    print("%d instruction forms, %d tests x %d trials" % (len(forms), len(tests), trials))

    code = snippet_code(tests)
    addrs = [CODE_BASE + SLOT * k for k in range(len(tests))]
    write_arm_code(code, md32, addrs, "--ir" in sys.argv)
    write_inputs(tests, trials)
    build_and_run_harnesses()
    compare(tests, trials)


FLAGS_MASK = 0x8c5   # CF PF ZF SF OF
# flags an instruction leaves undefined: not compared
UNDEF = {"imul": 0xc4, "mul": 0xc4, "div": 0x8c5, "idiv": 0x8c5, "bsf": 0x885, "bsr": 0x885,
         "bt": 0x8c4, "bts": 0x8c4, "btr": 0x8c4, "btc": 0x8c4}
SHIFTS = ("shl", "shr", "sar", "sal", "rol", "ror", "rcl", "rcr", "shld", "shrd")


def undef_mask(text):
    mnemonic = text.split(" ")[0]
    if mnemonic in UNDEF:
        return UNDEF[mnemonic]
    if mnemonic in SHIFTS:
        # OF is only defined for shifts by 1
        last = text.split(",")[-1].strip()
        try:
            count = int(last, 0)
        except ValueError:
            count = None
        if count != 1:
            return 0x800
        return 0
    return 0


def record_differences(x86_record, arm_record, spare, text):
    """The registers, flags and memory in which two records differ."""
    x86_gprs = struct.unpack_from("<16Q", x86_record)
    arm_gprs = struct.unpack_from("<16Q", arm_record)
    differences = []
    for register in range(8):
        if register == 4:   # esp
            continue
        x86_value = x86_gprs[register] & 0xFFFFFFFF
        arm_value = arm_gprs[register] & 0xFFFFFFFF
        if GPRS[register] == spare:
            mask = FLAGS_MASK & ~undef_mask(text)
            x86_value &= mask
            arm_value &= mask
            name = "flags"
        else:
            name = GPRS[register]
        if x86_value != arm_value:
            differences.append("%s x86=%x arm=%x" % (name, x86_value, arm_value))
    for register in range(8):
        start = RECORD_XMM + 16 * register
        x86_xmm = x86_record[start:start + 16]
        arm_xmm = arm_record[start:start + 16]
        if x86_xmm != arm_xmm:
            differences.append("xmm%d x86=%s arm=%s" % (register, x86_xmm.hex(), arm_xmm.hex()))
    if x86_record[384:] != arm_record[384:]:
        differences.append("memory differs")
    return differences


def compare(tests, trials):
    x86_out = open(os.path.join(OUT, "x86h.out"), "rb").read()
    arm_out = open(os.path.join(OUT, "armh.out"), "rb").read()
    bad = collections.OrderedDict()
    for test, (_, _, spare, _, text) in enumerate(tests):
        for trial in range(trials):
            offset = (test * trials + trial) * RECORD_SIZE
            x86_record = x86_out[offset:offset + RECORD_SIZE]
            arm_record = arm_out[offset:offset + RECORD_SIZE]
            if x86_record == arm_record:
                continue
            if struct.unpack_from("<I", x86_record, RECORD_CHANGE_COUNT)[0] == FAULTED:
                continue
            differences = record_differences(x86_record, arm_record, spare, text)
            if differences:
                bad.setdefault(text, []).append(differences)
    print("%d of %d tests differ" % (len(bad), len(tests)))
    for text, failures in bad.items():
        print("  %-42s %2d/%d  %s" % (text[:42], len(failures), trials, "; ".join(failures[0])[:200]))
    print("by mnemonic:", dict(collections.Counter(text.split(" ")[0] for text in bad).most_common()))


if __name__ == "__main__":
    main()
