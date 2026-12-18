#!/usr/bin/env python3
"""Differential test of the translator, one instruction at a time.

Every distinct instruction form used by the game's executable (mnemonic + operand kinds and sizes) is put in a
tiny function `insn; pushfq; pop <spare>; ret`. The same bytes run twice with the same random registers, XMM
registers and memory:
  - as real x86-64 code, under Rosetta (an x86_64 harness that maps the bytes executable), and
  - translated by tools/recomp64.py and compiled for arm64,
and every general register, XMM register, the flags (CF PF ZF SF OF) and the changed memory are compared.
Any difference is a translation bug (or, for floating point, a NaN/denormal convention to look at).

usage: win64/tests/insn_fuzz.py GAME_EXE [--trials N] [--only mnemonic,...] [--max-forms N] [--ir] [--avx]
  --ir   translate through the shared IR (recomp64.py --ir)
  --avx  the VEX (AVX, AVX2, FMA, F16C) and BMI forms instead, translated with recomp64.py --avx; the upper halves of
         the ymm registers are set and compared too (Rosetta runs AVX2 from macOS 15). Gathers and AVX-512 are left out
"""
import collections
import os
import random
import re
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))   # the framework's win64/ folder
FW = os.path.dirname(ROOT)
sys.path.insert(0, os.path.join(ROOT, "tools"))
import capstone as cs
from capstone import x86 as X
import recomp64
from pe import PE
from translator.discovery import Translator
from translator.avx import BMI, GATHER, is_evex

OUT = os.path.join(FW, "build", "fuzz")
CODE_BASE = 0x150000000          # where the translated snippets pretend to live
SLOT = 64
BUF = 0x2a0000000                # data buffer: the same fixed address in both harnesses
BUF_SIZE = 1 << 20
BUF_MID = BUF + BUF_SIZE // 2
GPRS = ["rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi"] + ["r%d" % i for i in range(8, 16)]
POP = {"rbx": b"\x5b", "rbp": b"\x5d", "rsi": b"\x5e", "rdi": b"\x5f",
       "r12": b"\x41\x5c", "r13": b"\x41\x5d", "r14": b"\x41\x5e", "r15": b"\x41\x5f"}
SKIP = {"push", "pop", "pushfq", "popfq", "leave", "enter", "syscall", "cpuid", "rdtsc", "rdtscp", "xgetbv",
        "pause", "nop", "int3", "ud2", "hlt", "lfence", "sfence", "mfence", "prefetcht0", "prefetcht1", "prefetcht2",
        "prefetchnta", "prefetchw", "clflush", "xchg", "cmpxchg16b", "stmxcsr", "ldmxcsr", "fxsave", "fxrstor",
        "xsave", "xrstor", "xsaveopt", "rdrand", "rdseed", "lea", "endbr64", "int", "into", "cld", "std", "sti", "cli"}
# privileged, segment and port instructions: they fault in user mode
SYSTEM_INSTRUCTIONS = ("lds", "les", "lfs", "lgs", "lss", "arpl", "lar", "lsl", "verr", "verw", "sldt", "str", "ltr",
                       "lldt", "in", "out", "insb", "insw", "insd", "outsb", "outsw", "outsd", "iretd", "iretq",
                       "sgdt", "sidt", "lgdt", "lidt", "smsw", "lmsw", "clts", "invlpg", "wbinvd", "invd", "rdmsr",
                       "wrmsr", "rdpmc", "swapgs", "sysret", "sysenter", "sysexit")
AVX = "--avx" in sys.argv
STACK_AND_SEGMENT_REGISTERS = {"rsp", "esp", "sp", "rip", "fs", "gs", "cs", "ds", "es", "ss"}


def reg64(name):
    """canonical 64-bit register name for a capstone register name, or None"""
    lower = name.lower()
    if lower in recomp64.REG:
        return recomp64.REG[lower][0]
    return None


STRING_OP = re.compile(r"^(rep |repe |repne |repz |repnz )?(movs|stos|lods|cmps|scas)[bwdq]$")


def is_branch(insn):
    return (insn.group(cs.CS_GRP_JUMP) or insn.group(cs.CS_GRP_CALL) or insn.group(cs.CS_GRP_RET)
            or insn.group(cs.CS_GRP_INT))


def has_xmm_operand(insn):
    return any(op.type == X.X86_OP_REG and insn.reg_name(op.reg).startswith("xmm") for op in insn.operands)


def add_sample(forms, key, insn, max_per):
    """Keeps up to max_per different encodings of each form."""
    samples = forms.setdefault(key, [])
    if len(samples) < max_per and not any(encoding == bytes(insn.bytes) for encoding, _ in samples):
        samples.append((bytes(insn.bytes), insn))


def operand_key(insn, op):
    """The form of one operand ("m8bi", "r4", "x16", "i1"...), or None for one the harnesses can't set up."""
    if op.type == X.X86_OP_MEM:
        if op.mem.base == X.X86_REG_RIP or op.mem.segment != 0 or op.mem.base == X.X86_REG_RSP:
            return None
        if abs(op.mem.disp) > 0x40000 or not op.mem.base or op.mem.base == op.mem.index:
            return None
        return "m%d%s%s" % (op.size, "b" if op.mem.base else "", "i" if op.mem.index else "")
    if op.type == X.X86_OP_REG:
        register = insn.reg_name(op.reg)
        if register.startswith("ymm") and AVX:
            return "y32"
        if register.startswith("ymm") or register.startswith("st") or register.startswith("mm"):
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


def collect(pe, md, max_per=2):
    forms = collections.OrderedDict()
    for start in pe.func_starts:
        end = pe.pdata[start][0]
        data = pe.read(start, min(end - start, 0x4000))
        for insn in md.disasm(data, start):
            mnemonic = insn.mnemonic
            if is_branch(insn):
                continue
            if STRING_OP.match(mnemonic) and not has_xmm_operand(insn):
                # string instructions (rep movs/stos/lods/cmps/scas): rsi/rdi point into the buffer, rcx is the count
                add_sample(forms, (mnemonic, "str"), insn, max_per)
                continue
            if AVX:
                vex = mnemonic.startswith("v") and mnemonic not in ("verr", "verw")
                if not (vex or mnemonic in BMI) or is_evex(insn) or GATHER.match(mnemonic):
                    continue
            elif mnemonic in SKIP or mnemonic.startswith(("v", "f", "rep", "loop")):
                continue
            regs_read, regs_write = insn.regs_access()
            touched = {insn.reg_name(register) for register in list(regs_read) + list(regs_write)}
            if touched & STACK_AND_SEGMENT_REGISTERS:
                continue
            if mnemonic in SYSTEM_INSTRUCTIONS:
                continue
            key = [mnemonic]
            usable = True
            for op in insn.operands:
                part = operand_key(insn, op)
                if part is None:
                    usable = False
                    break
                key.append(part)
            if not usable:
                continue
            add_sample(forms, tuple(key), insn, max_per)
    return forms


class FakePE:
    def __init__(self, code):
        self.code = code
        self.base = CODE_BASE
        self.size = len(code)
        self.iat = {}

    def read(self, address, size):
        offset = address - CODE_BASE
        return bytes(self.code[offset:offset + size])

    def contains(self, address):
        return CODE_BASE <= address < CODE_BASE + len(self.code)

    def is_code(self, address):
        return self.contains(address)


class FakeTR:
    def __init__(self, pe, md, addrs):
        self.pe = pe
        self.md = md
        self.funcs = set(addrs)
        self.regions = {address: [(address, address + SLOT)] for address in addrs}
        self.unsupported = collections.Counter()
        self.imports_used = set()
        self.noreturn = set()
        # what the translator keeps about V8 builtins and flags carried into a function: none in a snippet
        self.builtins = {}
        self.builtin_starts = []
        self.builtin_entries = set()
        self.carry_flags = False
        self.find_live_registers = False
        self.flag_reading_entries = {}

    builtin_containing = Translator.builtin_containing
    builtin_overlapping = Translator.builtin_overlapping


def option(name, default):
    """The value after --name on the command line, or default."""
    if name in sys.argv:
        return sys.argv[sys.argv.index(name) + 1]
    return default


def registers_touched(insn):
    """The 64-bit registers the instruction reads or writes."""
    regs_read, regs_write = insn.regs_access()
    touched = {reg64(insn.reg_name(register)) for register in list(regs_read) + list(regs_write)} - {None}
    for op in insn.operands:
        if op.type == X.X86_OP_REG and reg64(insn.reg_name(op.reg)):
            touched.add(reg64(insn.reg_name(op.reg)))
    return touched


def spare_register(touched):
    """A register the snippet can pop the flags into: one the instruction doesn't use."""
    return next((register for register in POP if register not in touched), None)


def make_tests(forms, only, max_forms):
    """(key, bytes, spare register, address registers, text) for each sample, and again with sahf before it (so the
    instruction starts from random flags)."""
    tests = []
    for key, samples in forms.items():
        if only and key[0] not in only:
            continue
        for encoding, insn in samples:
            touched = registers_touched(insn)
            spare = spare_register(touched)
            if not spare:
                continue
            address_registers = set()
            text = insn.mnemonic + " " + insn.op_str
            if key[1:] == ("str",):   # string instruction: source rsi, destination rdi, count rcx
                touched |= {"rsi", "rdi", "rcx", "rax"}
                spare = spare_register(touched)
                address_registers = {("s", "rsi"), ("d", "rdi")}
                tests.append((key, encoding, spare, address_registers, text))
                continue
            for op in insn.operands:
                if op.type == X.X86_OP_MEM:
                    if op.mem.base:
                        address_registers.add(("b", reg64(insn.reg_name(op.mem.base))))
                    if op.mem.index:
                        address_registers.add(("i", reg64(insn.reg_name(op.mem.index))))
            if any(register is None for _, register in address_registers):
                continue
            tests.append((key, encoding, spare, address_registers, text))
            tests.append((key, b"\x9e" + encoding, spare, address_registers, "sahf; " + text))
        if len(tests) >= max_forms:
            break
    return tests


def write_arm_code(code, md, addrs):
    """The snippets translated by the translator's own code generator, for the arm64 harness."""
    translator = FakeTR(FakePE(code), md, addrs)
    translator.use_ir = "--ir" in sys.argv
    translator.use_avx = AVX
    recomp64.TR = translator
    bodies = []
    for address in addrs:
        try:
            bodies.append(recomp64.FuncGen(translator, address).gen())
        except Exception:
            bodies.append('void F_%x(CPU *c) { bad_insn(c, 0x%xull, "translator error"); }' % (address, address))
    function_list = ",".join("F_%x" % address for address in addrs)
    with open(os.path.join(OUT, "arm_code.c"), "w") as f:
        f.write('#include "%s/runtime/cpu.h"\n#pragma clang diagnostic ignored "-Wunused-label"\n' % ROOT)
        f.write("".join("void F_%x(CPU *c);\n" % address for address in addrs))
        f.write("\n\n".join(bodies))
        f.write("\ntypedef void (*fn_t)(CPU *);\nconst fn_t fuzz_fns[] = {%s};\nconst int fuzz_n = %d;\n"
                % (function_list, len(addrs)))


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
        return struct.pack("<4i", *[rnd.randint(-5000, 5000) for _ in range(4)])

    def gpr(self):
        rnd = self.rnd
        choice = rnd.random()
        if choice < 0.25:
            return rnd.getrandbits(64)
        if choice < 0.5:
            return rnd.getrandbits(32)
        if choice < 0.7:
            return rnd.randint(0, 70)
        if choice < 0.8:
            return rnd.choice([0, 1, 0xFFFFFFFFFFFFFFFF, 0x80000000, 0x7FFFFFFF, 0x8000000000000000, 0xFFFFFFFF])
        return (-rnd.randint(1, 1000)) & 0xFFFFFFFFFFFFFFFF


def string_trial(inputs, key, gprs):
    """Registers for a string instruction: overlapping source and destination a third of the time."""
    rnd = inputs.rnd
    element_size = {"b": 1, "w": 2, "d": 4, "q": 8}[key[0][-1]]
    source = BUF_MID + rnd.randint(-256, 256)
    overlap = rnd.random() < 0.34
    gprs[GPRS.index("rsi")] = source
    if overlap:
        gprs[GPRS.index("rdi")] = source + element_size * rnd.randint(1, 4)
    else:
        gprs[GPRS.index("rdi")] = BUF_MID + rnd.randint(-256, 256)
    gprs[GPRS.index("rcx")] = rnd.randint(0, 64 // element_size)
    if key[0].startswith(("scas", "repe", "repne", "repz", "repnz")) and rnd.random() < 0.5:
        gprs[GPRS.index("rax")] &= 0xFF   # a value likely to occur in the buffer, so the scan can stop early


def address_trial(inputs, address_registers, locked, gprs):
    """Base registers point into the buffer, index registers hold small values. Atomics need aligned addresses on ARM
    (real data is aligned), so a locked instruction gets a 64-byte aligned base and no index."""
    rnd = inputs.rnd
    for kind, register in address_registers:
        index = GPRS.index(register)
        if kind == "b" and locked:
            gprs[index] = BUF_MID + 64 * rnd.randint(-2, 2)
        elif kind == "b":
            gprs[index] = BUF_MID + rnd.randint(-64, 64)
        elif locked:
            gprs[index] = 0
        else:
            gprs[index] = rnd.randint(0, 16)
        used_as_index_too = any(other_kind == "i" and other == register for other_kind, other in address_registers)
        if kind == "b" and used_as_index_too:
            gprs[index] = rnd.randint(0, 16)


def division_trial(inputs, text, gprs):
    """No #DE: a small dividend and a non-zero divisor."""
    rnd = inputs.rnd
    gprs[0] = rnd.randint(0, 1 << 20)
    gprs[2] = 0
    if " " in text:
        divisor = re.split(r",\s*", text.split(" ", 1)[1])[0]
    else:
        divisor = ""
    divisor_register = reg64(divisor.strip()) if divisor.strip() else None
    if divisor_register and divisor_register in GPRS:
        gprs[GPRS.index(divisor_register)] = rnd.randint(1, 1000)


def write_inputs(tests, trials):
    inputs = RandomInputs(1234)
    with open(os.path.join(OUT, "inputs.bin"), "wb") as f:
        f.write(struct.pack("<III", len(tests), trials, SLOT))
        for key, encoding, spare, address_registers, text in tests:
            for _ in range(trials):
                gprs = [inputs.gpr() for _ in range(16)]
                locked = text.replace("sahf; ", "").startswith("lock") or key[0] in ("xadd", "cmpxchg")
                if key[1:] == ("str",):
                    string_trial(inputs, key, gprs)
                else:
                    address_trial(inputs, address_registers, locked, gprs)
                    if key[0] in ("div", "idiv"):
                        division_trial(inputs, text, gprs)
                gprs[GPRS.index("rsp")] = 0
                xmms = b"".join(inputs.xmm() for _ in range(32 if AVX else 16))
                f.write(struct.pack("<16Q", *gprs) + xmms + struct.pack("<I", inputs.rnd.getrandbits(32)))


def run(cmd):
    result = subprocess.run(cmd, capture_output=True, text=True)
    if result.returncode:
        print(" ".join(cmd))
        print(result.stdout[-3000:], result.stderr[-3000:])
        sys.exit(1)


def build_and_run_harnesses():
    harness = os.path.join(ROOT, "tests", "fuzz_harness.c")
    runtime = os.path.join(ROOT, "runtime")
    avx_flags = ["-DAVX"] if AVX else []
    run(["clang", "-O1", "-arch", "x86_64", "-DX86"] + avx_flags + [harness, os.path.join(ROOT, "tests", "fuzz_x86.S"),
         "-o", os.path.join(OUT, "x86h")])
    run(["clang", "-O1", "-arch", "arm64", "-I" + runtime, "-w", "-mmacosx-version-min=26.0"] + avx_flags + [harness,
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
    pe = PE(exe)
    md = cs.Cs(cs.CS_ARCH_X86, cs.CS_MODE_64)
    md.detail = True
    forms = collect(pe, md)
    tests = make_tests(forms, only, max_forms)
    print("%d instruction forms, %d tests x %d trials" % (len(forms), len(tests), trials))

    # each test in its own slot: insn; pushfq; pop <spare>; ret
    code = bytearray()
    for _, encoding, spare, _, _ in tests:
        snippet = encoding + b"\x9c" + POP[spare] + b"\xc3"
        code += snippet + b"\xcc" * (SLOT - len(snippet))
    addrs = [CODE_BASE + SLOT * k for k in range(len(tests))]

    write_arm_code(code, md, addrs)
    with open(os.path.join(OUT, "code.bin"), "wb") as f:
        f.write(code)
    write_inputs(tests, trials)
    with open(os.path.join(OUT, "tests.txt"), "w") as f:
        for key, encoding, spare, _, text in tests:
            f.write("%s\t%s\t%s\n" % (" ".join(key), spare, text))
    build_and_run_harnesses()
    compare(tests, trials)


FLAGS_MASK = 0x8c5   # CF PF ZF SF OF (AF is not tracked: the game never reads it)
FLAG_OF = 0x800
# flags x86 leaves undefined after an instruction (any value is correct): not compared
UNDEF = {
    "imul": 0xc4, "mul": 0xc4,                                   # SF ZF PF
    "div": 0x8c5, "idiv": 0x8c5,                                 # all
    "bsf": 0x885, "bsr": 0x885,                                  # all but ZF
    "bt": 0x8c4, "bts": 0x8c4, "btr": 0x8c4, "btc": 0x8c4,       # all but CF
    "and": 0, "or": 0, "xor": 0, "test": 0,
    "popcnt": 0, "lzcnt": 0, "tzcnt": 0,
}
SHIFTS = ("shl", "shr", "sar", "sal", "rol", "ror", "rcl", "rcr", "shld", "shrd")


def undef_mask(text):
    text = text.replace("sahf; ", "")
    mnemonic = text.split(" ")[0]
    if mnemonic in UNDEF:
        return UNDEF[mnemonic]
    if mnemonic in SHIFTS:
        operands = text.split(" ", 1)[1] if " " in text else ""
        last = operands.split(",")[-1].strip()
        # OF is only defined for 1-bit shifts/rotates; a zero count leaves every flag alone
        try:
            count = int(last, 0)
        except ValueError:
            count = None
        if count != 1:
            return FLAG_OF
        return 0
    return 0


# a trial's result, Rec in fuzz_harness.c: registers, XMM registers (with --avx: then the upper halves of the ymm
# registers), padding, the count of changed buffer bytes and the changed bytes (offset and value)
VECTOR_BYTES = 512 if AVX else 256
RECORD_SIZE = 16 * 8 + VECTOR_BYTES + 8 + 4 + 64 * 5
XMM_OFFSET = 128
CHANGES_OFFSET = XMM_OFFSET + VECTOR_BYTES
FAULT_OFFSET = CHANGES_OFFSET + 8   # the count: 0xFFFFFFFF when the trial faulted


def record_differences(x86_record, arm_record, spare, text):
    """What differs between the two sides' results of one trial."""
    x86_gprs = struct.unpack_from("<16Q", x86_record)
    arm_gprs = struct.unpack_from("<16Q", arm_record)
    differences = []
    for register in range(16):
        if register == 4:   # rsp
            continue
        x86_value = x86_gprs[register]
        arm_value = arm_gprs[register]
        if GPRS[register] == spare:
            mask = FLAGS_MASK & ~undef_mask(text)
            x86_value &= mask
            arm_value &= mask
            name = "flags"
        else:
            name = GPRS[register]
        if x86_value != arm_value:
            differences.append("%s x86=%x arm=%x" % (name, x86_value, arm_value))
    x86_xmms = x86_record[XMM_OFFSET:CHANGES_OFFSET]
    arm_xmms = arm_record[XMM_OFFSET:CHANGES_OFFSET]
    for register in range(VECTOR_BYTES // 16):
        x86_xmm = x86_xmms[16 * register:16 * register + 16]
        arm_xmm = arm_xmms[16 * register:16 * register + 16]
        if x86_xmm != arm_xmm:
            name = "xmm%d" % register if register < 16 else "ymm%d.high" % (register - 16)
            differences.append("%s x86=%s arm=%s" % (name, x86_xmm.hex(), arm_xmm.hex()))
    if x86_record[CHANGES_OFFSET:] != arm_record[CHANGES_OFFSET:]:
        differences.append("memory differs")
    return differences


def compare(tests, trials):
    x86_results = open(os.path.join(OUT, "x86h.out"), "rb").read()
    arm_results = open(os.path.join(OUT, "armh.out"), "rb").read()
    bad = collections.OrderedDict()
    for test_index, (key, _, spare, _, text) in enumerate(tests):
        for k in range(trials):
            offset = (test_index * trials + k) * RECORD_SIZE
            x86_record = x86_results[offset:offset + RECORD_SIZE]
            arm_record = arm_results[offset:offset + RECORD_SIZE]
            if x86_record == arm_record:
                continue
            if struct.unpack_from("<I", x86_record, FAULT_OFFSET)[0] == 0xFFFFFFFF:
                continue   # faulted on real x86 (data, privileged)
            differences = record_differences(x86_record, arm_record, spare, text)
            if differences:
                bad.setdefault(text, []).append(differences)
    by_mnemonic = collections.Counter(text.split(" ")[0] for text in bad)
    print("%d of %d tests differ" % (len(bad), len(tests)))
    for text, failures in bad.items():
        print("  %-40s %2d/%d  %s" % (text[:40], len(failures), trials, "; ".join(failures[0])[:220]))
    print("by mnemonic:", dict(by_mnemonic.most_common()))


if __name__ == "__main__":
    main()
