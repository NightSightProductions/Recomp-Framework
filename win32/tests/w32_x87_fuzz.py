#!/usr/bin/env python3
"""Differential test of the win32 translator's x87 code (w32_fuzz.py skips x87: its state can't be set from
registers). Every x87 opcode (D8-DF) is tested in register form (st(1), st(2)) and in memory form ([esi+0x18]):

    movsd [esi], xmm0 ; movsd [esi+8], xmm1 ; movsd [esi+0x10], xmm2 ; movsd [esi+0x18], xmm3
    fld qword [esi+0x10] ; fld qword [esi+8] ; fld qword [esi]       ; st0..st2 = xmm0, xmm1, xmm2
    <insn>
    fnstsw ax ; fstp qword [edi] ; fstp qword [edi+8] ; fstp qword [edi+0x10] ; fstp qword [edi+0x18]

natively under Rosetta and translated; the stored stack, and the status word's condition codes and stack top in ax,
must match. usage: w32_x87_fuzz.py GAME_EXE [--trials N]
"""
import collections
import os
import random
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import w32_fuzz
import capstone as cs

PRE = bytes.fromhex("f20f1106" "f20f114e08" "f20f115610" "f20f115e18" "dd4610" "dd4608" "dd06")
POST = bytes.fromhex("dfe0" "dd1f" "dd5f08" "dd5f10" "dd5f18")
SKIP_REG = {"fstp1", "fst", "fstp", "fnop", "fstpnce", "ffree", "ffreep", "fdecstp", "fincstp", "fninit", "fnclex"}
# control, store and load instructions: the snippet's own loads and stores set the stack up and read it back
SKIP_PREFIXES = ("fn", "fld", "fst", "fx", "fb", "fist", "fisttp")
SKIP_LOADS = ("fld", "fldcw", "fldenv", "frstor", "fsave", "fnsave", "fldt")
# the no-operand forms seen in real code
NO_OPERAND_FORMS = (b"\xd9\xe0", b"\xd9\xe1", b"\xd9\xe4", b"\xd9\xe8", b"\xd9\xee", b"\xd9\xfa", b"\xd9\xfc",
                    b"\xde\xc9", b"\xde\xe9", b"\xde\xe1", b"\xde\xf9", b"\xde\xf1", b"\xde\xd9", b"\xd9\xc9",
                    b"\xdd\xd9", b"\xdd\xe1", b"\xdd\xe9", b"\xda\xe9")
ADDRESS_REGISTERS = {("b", "esi"), ("b", "edi")}
SPARE = "ebx"

WIN = 64 << 10   # the harness's compared window (w32_fuzz_harness.c WIN)
EDI = (w32_fuzz.BUF_MID + 0x100) - (w32_fuzz.BUF_MID - WIN // 2)   # edi's offset in the window
INPUT_RECORD_SIZE = 16 * 8 + 256 + 4   # registers, XMM registers, memory seed
INPUT_XMM = 16 * 8


def instruction_encoding(opcode, reg, form):
    """The bytes of the x87 instruction opcode /reg in form "r1" (st(1)), "r2" (st(2)) or "m" ([esi+0x18])."""
    if form == "m":
        return bytes([opcode, 0x46 | reg << 3]) + b"\x18"
    if form == "r1":
        return bytes([opcode, 0xC0 | reg << 3 | 1])
    return bytes([opcode, 0xC0 | reg << 3 | 2])


def is_skipped(mnemonic):
    if mnemonic in SKIP_REG:
        return True
    if mnemonic.startswith(SKIP_PREFIXES) and mnemonic not in ("fld", "fxch"):
        return True
    return mnemonic in SKIP_LOADS


def make_tests(md):
    """(key, bytes, spare register, address registers, text) for each x87 instruction form."""
    tests = []
    seen = set()
    for opcode in range(0xD8, 0xE0):
        for reg in range(8):
            for form in ("r1", "r2", "m"):
                encoding = instruction_encoding(opcode, reg, form)
                insn = next(md.disasm(encoding, 0), None)
                if not insn or insn.size != len(encoding):
                    continue
                if is_skipped(insn.mnemonic):
                    continue
                text = insn.mnemonic + " " + insn.op_str
                if text in seen:
                    continue
                seen.add(text)
                tests.append((("x87", insn.mnemonic), PRE + encoding + POST, SPARE, set(ADDRESS_REGISTERS), text))
    for encoding in NO_OPERAND_FORMS:
        insn = next(md.disasm(encoding, 0))
        tests.append((("x87", insn.mnemonic), PRE + encoding + POST, SPARE, set(ADDRESS_REGISTERS),
                      insn.mnemonic + " " + insn.op_str))
    return tests


def snippet_code(tests):
    # PRE (27 bytes), the instruction (up to 3), POST (13) and pushf/pop/ret (3) fit in a slot
    code = bytearray()
    for _, encoding, spare, _, _ in tests:
        snippet = encoding + b"\x9c" + w32_fuzz.POP[spare] + b"\xc3"
        assert len(snippet) <= w32_fuzz.SLOT, len(snippet)
        code += snippet + b"\xcc" * (w32_fuzz.SLOT - len(snippet))
    return code


def write_inputs(tests, trials):
    rnd = random.Random(99)

    def double_value():
        choice = rnd.random()
        if choice < 0.15:
            return rnd.choice([0.0, -0.0, 1.0, -1.0, 0.5, 2.0, 3.0, -2.5, 100.0, 1e-3])
        if choice < 0.6:
            return rnd.uniform(-100, 100)
        return float(rnd.randint(-50, 50))

    with open(os.path.join(w32_fuzz.OUT, "inputs.bin"), "wb") as f:
        f.write(struct.pack("<III", len(tests), trials, w32_fuzz.SLOT))
        for _, _, _, _, text in tests:
            for _ in range(trials):
                gprs = [rnd.getrandbits(32) for _ in range(16)]
                gprs[w32_fuzz.GPRS.index("esi")] = w32_fuzz.BUF_MID - 0x100
                gprs[w32_fuzz.GPRS.index("edi")] = w32_fuzz.BUF_MID + 0x100
                gprs[4] = 0
                xmms = b"".join(struct.pack("<2d", double_value(), double_value()) for _ in range(16))
                # memory operands of the integer forms read [esi+0x18] as int16/int32: make them small integers
                if text.startswith("fi"):
                    xmms = xmms[:48] + struct.pack("<ii", rnd.randint(-40, 40), 0) + xmms[56:]
                f.write(struct.pack("<16Q", *gprs) + xmms + struct.pack("<I", rnd.getrandbits(32)))


def fill(seed):
    """The harness's xorshift fill of the window."""
    state = (seed | 1) & 0xFFFFFFFF
    window = bytearray(WIN)
    for i in range(WIN):
        state ^= (state << 13) & 0xFFFFFFFF
        state ^= state >> 17
        state ^= (state << 5) & 0xFFFFFFFF
        window[i] = state & 0xFF
    return window


def depth(mnemonic):
    """Values left on the stack after the instruction (the snippet loads 3)."""
    if mnemonic in ("fcompp", "fucompp"):
        return 1
    if mnemonic.endswith("p") or mnemonic.endswith("pi") or mnemonic in ("fstp",):
        return 2
    return 3


def stored(record, seed, count):
    """The doubles the snippet stored at [edi]: the window rebuilt from the seed with the record's changes."""
    window = fill(seed)
    change_count = struct.unpack_from("<I", record, w32_fuzz.RECORD_CHANGE_COUNT)[0]
    for k in range(min(change_count, 64)):
        offset, value = struct.unpack_from("<IB", record, w32_fuzz.RECORD_CHANGE_COUNT + 4 + 5 * k)
        if offset < WIN:
            window[offset] = value
    return [struct.unpack_from("<d", window, EDI + 8 * j)[0] for j in range(count)]


def close(x, y):
    if x != x and y != y:   # both NaN
        return True
    return x == y or abs(x - y) <= 1e-9 * max(abs(x), abs(y), 1e-300)


def compare(tests, trials):
    x86_out = open(os.path.join(w32_fuzz.OUT, "x86h.out"), "rb").read()
    arm_out = open(os.path.join(w32_fuzz.OUT, "armh.out"), "rb").read()
    inputs = open(os.path.join(w32_fuzz.OUT, "inputs.bin"), "rb").read()[12:]
    record_size = w32_fuzz.RECORD_SIZE
    bad = collections.OrderedDict()
    for test, (key, _, _, _, text) in enumerate(tests):
        count = depth(key[1])
        for trial in range(trials):
            offset = (test * trials + trial) * record_size
            x86_record = x86_out[offset:offset + record_size]
            arm_record = arm_out[offset:offset + record_size]
            if struct.unpack_from("<I", x86_record, w32_fuzz.RECORD_CHANGE_COUNT)[0] == w32_fuzz.FAULTED:
                continue
            input_offset = (test * trials + trial) * INPUT_RECORD_SIZE
            seed = struct.unpack_from("<I", inputs, input_offset + INPUT_XMM + 256)[0]
            # C0 C2 C3 only matter after compares (Rosetta reports an unreliable TOP)
            is_compare = "com" in key[1] or key[1] in ("ftst", "fxam")
            mask = 0x4500 if is_compare else 0
            x86_status = struct.unpack_from("<Q", x86_record, 0)[0] & mask   # ax: fnstsw
            arm_status = struct.unpack_from("<Q", arm_record, 0)[0] & mask
            x86_values = stored(x86_record, seed, count)
            arm_values = stored(arm_record, seed, count)
            if x86_status != arm_status or not all(close(x, y) for x, y in zip(x86_values, arm_values)):
                # the low doubles of xmm0..xmm3: st0, st1, st2 and the memory operand
                st0, st1, st2, memory = (struct.unpack_from("<d", inputs, input_offset + INPUT_XMM + 16 * k)[0]
                                         for k in range(4))
                bad.setdefault(text, []).append(
                    "in st0..2=%g,%g,%g m=%g | fsw x86=%04x arm=%04x | out x86=%s arm=%s" % (
                        st0, st1, st2, memory, x86_status, arm_status, ",".join("%g" % v for v in x86_values),
                        ",".join("%g" % v for v in arm_values)))
    print("%d of %d x87 tests differ" % (len(bad), len(tests)))
    for text, failures in bad.items():
        print("  %-28s %2d/%d  %s" % (text, len(failures), trials, failures[0][:170]))


def main():
    trials = int(w32_fuzz.option("--trials", 32))
    md = cs.Cs(cs.CS_ARCH_X86, cs.CS_MODE_32)
    md.detail = True
    tests = make_tests(md)
    print("%d x87 tests x %d trials" % (len(tests), trials))
    os.makedirs(w32_fuzz.OUT, exist_ok=True)
    code = snippet_code(tests)
    addrs = [w32_fuzz.CODE_BASE + w32_fuzz.SLOT * k for k in range(len(tests))]
    w32_fuzz.write_arm_code(code, md, addrs, use_ir=False)
    write_inputs(tests, trials)
    w32_fuzz.build_and_run_harnesses()
    compare(tests, trials)


if __name__ == "__main__":
    main()
