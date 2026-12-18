"""Passes over a function's generated C: stack accesses, constant loads and register caching.

FuncGen first writes every instruction against the CPU struct (C.rax, C.xmm[3], rd32(address)...). These passes then
rewrite the finished function's C text, in this order: plain_stack_accesses, const_loads, plain_memory_accesses
(listed functions only), cache_registers.
"""
import re
import sys

from .registers import GPR64


# ---------------- stack accesses ----------------

# rsp-relative accesses touch only this thread's stack, so they need none of the memory ordering that the normal
# accessors keep for data other threads may share: rd32(...) becomes rds32(...), wrx(...) wrsx(...).
STACK_ACCESS = re.compile(r"\b(rd|wr)(8|16|32|64|f|d|x)\(\(uint64_t\)\(C\.rsp\b")


def plain_stack_accesses(text):
    return STACK_ACCESS.sub(r"\1s\2((uint64_t)(C.rsp", text)


# ---------------- functions without x86's memory order ----------------

# For the functions listed with --plain-memory: every ordinary load and store becomes the plain accessor of its size.
# Locked instructions and fences have accessors of their own, so they keep their meaning.
ORDERED_ACCESS = re.compile(r"\b(rd|wr)(8|16|32|64|f|d|x)\(")


def plain_memory_accesses(text):
    return ORDERED_ACCESS.sub(r"\1s\2(", text)


# ---------------- constant loads ----------------

# Loads from fixed addresses inside the image's read-only sections (.rdata, .text, .pdata...) read data that never
# changes: they become plain loads (rdc*) instead of the acquire loads that keep x86 ordering for shared data.
FIXED_ADDRESS_LOAD = re.compile(r"\b(rd8|rd16|rd32|rd64|rdf|rdd|rdx)\(0x([0-9a-f]+)ull\)")
CONSTANT_LOADER = {"rd8": "rdc8", "rd16": "rdc16", "rd32": "rdc32", "rd64": "rdc64",
                   "rdf": "rdcf", "rdd": "rdcd", "rdx": "rdcx"}
LOAD_SIZE = {"rd8": 1, "rd16": 2, "rd32": 4, "rd64": 8, "rdf": 4, "rdd": 8, "rdx": 16}
IMAGE_SCN_MEM_WRITE = 0x80000000


def readonly_ranges(pe):
    """[(start, end)] of the image's sections that aren't writable (computed once per image)."""
    if not hasattr(pe, "_ro"):
        sections = getattr(pe, "sections", None) or []
        pe._ro = []
        for name, address, virtual_size, file_offset, file_size, characteristics in sections:
            if not (characteristics & IMAGE_SCN_MEM_WRITE):
                pe._ro.append((address, address + virtual_size))
    return pe._ro


def const_loads(pe, text):
    ranges = readonly_ranges(pe)
    if not ranges:
        return text

    def replace(match):
        loader, hex_address = match.group(1), match.group(2)
        start = int(hex_address, 16)
        end = start + LOAD_SIZE[loader]
        if any(low <= start and end <= high for low, high in ranges):
            return "%s(0x%sull)" % (CONSTANT_LOADER[loader], hex_address)
        return match.group(0)

    return FIXED_ADDRESS_LOAD.sub(replace, text)


# ---------------- register caching ----------------
# Guest registers live in locals (R_rax, X_3, ...) inside each function, so clang keeps them in host
# registers instead of loading/storing the CPU struct for every instruction. They are synced with the CPU
# struct only where other code can observe them: before calls out of the function (translated functions,
# indirect calls, runtime shims, helpers taking c) the registers this function writes are stored, and
# after them every register it uses is reloaded; before returning, the written ones are stored.

GPR_IN_STRUCT = re.compile(r"\bC\.(%s)\b" % "|".join(GPR64))
XMM_IN_STRUCT = re.compile(r"\bC\.xmm\[(\d+)\]")
ASSIGNMENT = r"\s*(?:[-+*/&|^%]|<<|>>)?=(?!=)"
GPR_WRITE = re.compile(r"\bR_(\w+)(?:%s|\s*(?:\+\+|--))" % ASSIGNMENT)
XMM_WRITE = re.compile(r"\bX_(\d+)(?:\.\w+(?:\[[^\]]*\])?)?%s" % ASSIGNMENT)   # X_n =, X_n.f[k] =, X_n.vu =

# Statements that hand control (and the CPU struct) to other code: calls of translated functions (F_), imports (I_)
# and the runtime helpers that take c.
BARRIER = re.compile(r"\b(F_[0-9a-f]+|I_\w+|call_ind|missing_func|bad_insn|bad_jump|cpu_cpuid|cpu_syscall_trap"
                     r"|unimpl_import|rt_setjmp_site)"
                     r"\(c(?:,(?:\"(?:[^\"\\]|\\.)*\"|[^;\"])*)?\);")
RETURN = re.compile(r"\breturn;")

# Win64 ABI: a call preserves rbx, rbp, rsi, rdi, r12-r15 and xmm6-15, so after a call only the volatile
# registers (and rsp, which the callee's `ret` moved) need reloading. Guest code is compiled C/C++ and the
# runtime never writes those registers except in cpuid (no exceptions or longjmp unwinding exist).
VOLATILE_GPRS = {"rax", "rcx", "rdx", "rsp", "r8", "r9", "r10", "r11"}
VOLATILE_XMMS = set(range(6))
FULL_RELOAD = ("cpu_cpuid", "cpu_syscall_trap", "rt_setjmp_site")   # after a longjmp every register comes back
ABI_TRIM = "--no-abi-trim" not in sys.argv   # off for hand-written asm-heavy modules (Bink)
# after a call_ind that leaves the function for a target that may be anywhere (live_registers.py)
UNKNOWN_TARGET = " /* any target */"
# a barrier, and whether the function ends there (a tail jump)
BARRIER_AND_TAIL = re.compile(BARRIER.pattern + r"((?:%s)?\s*return;)?" % re.escape(UNKNOWN_TARGET))


def store_statements(gprs, xmms):
    """C that copies the locals back into the CPU struct."""
    text = ""
    for gpr in gprs:
        text += "C.%s = R_%s; " % (gpr, gpr)
    for xmm in xmms:
        text += "C.xmm[%d] = X_%d; " % (xmm, xmm)
    return text


def load_statements(gprs, xmms):
    """C that copies the CPU struct into the locals."""
    text = ""
    for gpr in gprs:
        text += "R_%s = C.%s; " % (gpr, gpr)
    for xmm in xmms:
        text += "X_%d = C.xmm[%d]; " % (xmm, xmm)
    return text


def local_declarations(gprs, xmms):
    text = ""
    if gprs:
        text += "    uint64_t %s;\n" % ", ".join("R_%s = C.%s" % (gpr, gpr) for gpr in gprs)
    if xmms:
        text += "    XMM %s;\n" % ", ".join("X_%d = C.xmm[%d]" % (xmm, xmm) for xmm in xmms)
    return text


def in_set(registers, gprs, xmms):
    """Those of the registers that are in a set of live_registers.py (a bit each, in the CPU struct's order)."""
    return ([gpr for gpr in gprs if registers >> GPR64.index(gpr) & 1],
            [xmm for xmm in xmms if registers >> (16 + xmm) & 1])


def store_live_registers(text, stores, written_gprs, written_xmms, reload_all, reload_volatile):
    """The barriers and returns of a function with only the stores something reads (live_registers.py's Stores).
    Returns the text and what to store where the function falls off its end."""
    written = sum(1 << GPR64.index(gpr) for gpr in written_gprs) | sum(1 << (16 + xmm) for xmm in written_xmms)
    barriers = [(match.group(1), UNKNOWN_TARGET in (match.group(2) or "")) for match in BARRIER_AND_TAIL.finditer(text)]
    changed = stores.changed(written, barriers)

    def around_barrier(match):
        name, tail = match.group(1), match.group(2)
        call = match.group(0)[:len(match.group(0)) - len(tail or "")]
        passed = stores.passed(name, UNKNOWN_TARGET in (tail or ""))
        leaves = tail and name.startswith(("F_", "call_ind", "missing_func"))
        if leaves:
            # the function it jumps to returns for this one, with the registers as it leaves them
            store = store_statements(*in_set(passed | changed, written_gprs, written_xmms))
            return "{ %s%s return_here; }" % (store, call)
        store = store_statements(*in_set(passed, written_gprs, written_xmms))
        reload = reload_all if name in FULL_RELOAD else reload_volatile
        return "{ %s%s %s}%s" % (store, call, reload, tail or "")

    text = BARRIER_AND_TAIL.sub(around_barrier, text)
    store = store_statements(*in_set(stores.before_return(changed), written_gprs, written_xmms))
    text = RETURN.sub("{ %sreturn; }" % store, text)
    return text.replace("return_here;", "return;"), store


def cache_registers(text, stores=None):
    """stores: the function's Stores when the game's translation finds the live registers (live_registers.py)."""
    # \b: leave the x87 FPUSH(c, v) / FPOP(c) alone
    text = re.sub(r"\bPUSH\(c, ", "PUSHL(", text)
    text = re.sub(r"\bPOP\(c\)", "POPL()", text)
    text = GPR_IN_STRUCT.sub(r"R_\1", text)
    text = XMM_IN_STRUCT.sub(r"X_\1", text)

    used_gprs = set(re.findall(r"\bR_(\w+)\b", text)) & set(GPR64)
    used_xmms = set(int(x) for x in re.findall(r"\bX_(\d+)\b", text))
    written_gprs = set(GPR_WRITE.findall(text)) & set(GPR64)
    written_xmms = set(int(x) for x in XMM_WRITE.findall(text))
    if re.search(r"\b(PUSHL\(|POPL\(\))", text):
        used_gprs.add("rsp")
        written_gprs.add("rsp")
    if not used_gprs and not used_xmms:
        return text

    # in the CPU struct's order, so the generated C doesn't depend on set order
    used_gprs = [gpr for gpr in GPR64 if gpr in used_gprs]
    used_xmms = sorted(used_xmms)
    written_gprs = [gpr for gpr in GPR64 if gpr in written_gprs]
    written_xmms = sorted(written_xmms)

    store = store_statements(written_gprs, written_xmms)
    reload_all = load_statements(used_gprs, used_xmms)
    reload_volatile = load_statements([gpr for gpr in used_gprs if gpr in VOLATILE_GPRS],
                                      [xmm for xmm in used_xmms if xmm in VOLATILE_XMMS])

    def around_barrier(match):
        if match.group(1) in FULL_RELOAD or not ABI_TRIM:
            reload = reload_all
        else:
            reload = reload_volatile
        return "{ %s%s %s}" % (store, match.group(0), reload)

    if stores:
        text, store = store_live_registers(text, stores, written_gprs, written_xmms, reload_all, reload_volatile)
    else:
        text = BARRIER.sub(around_barrier, text)
        text = RETURN.sub("{ %sreturn; }" % store, text)

    # the declarations go right after "c->fn = ...;" (before any label)
    fn_line = text.index("c->fn = ")
    after_fn_line = text.index("\n", fn_line) + 1
    text = text[:after_fn_line] + local_declarations(used_gprs, used_xmms) + text[after_fn_line:]

    # a function that falls off the end (no explicit return) must still store its registers
    if text.rstrip().endswith("}"):
        closing_brace = text.rstrip().rfind("}")
        text = text[:closing_brace] + "    " + store + "\n" + text[closing_brace:]
    return text
