"""Passes over a function's generated C: stack accesses, constant loads and register caching (as in the win64
translator, win64/tools/translator/postpasses.py).

FuncGen first writes every instruction against the CPU struct (C.eax, C.xmm[3], rd32(address)...). These passes then
rewrite the finished function's C text, in this order: plain_stack_accesses, const_loads, cache_registers.
"""
import re
import sys

from .registers import GPRS


# ---------------- stack accesses ----------------

# esp-relative accesses touch only this thread's stack, so they need none of the memory ordering that the normal
# accessors keep for data other threads may share: rd32(...) becomes rds32(...), wrx(...) wrsx(...).
STACK_ACCESS = re.compile(r"\b(rd|wr)(8|16|32|64|f|d|x)\(\(uint32_t\)\(C\.esp\b")


def plain_stack_accesses(text):
    return STACK_ACCESS.sub(r"\1s\2((uint32_t)(C.esp", text)


# ---------------- constant loads ----------------

# Loads from fixed addresses inside the image's read-only sections read data that never changes: they become plain
# loads (rdc*) instead of the acquire loads that keep x86 ordering for shared data.
FIXED_ADDRESS_LOAD = re.compile(r"\b(rd8|rd16|rd32|rd64|rdf|rdd|rdx)\(0x([0-9a-f]+)u\)")
CONSTANT_LOADER = {"rd8": "rdc8", "rd16": "rdc16", "rd32": "rdc32", "rd64": "rdc64",
                   "rdf": "rdcf", "rdd": "rdcd", "rdx": "rdcx"}
LOAD_SIZE = {"rd8": 1, "rd16": 2, "rd32": 4, "rd64": 8, "rdf": 4, "rdd": 8, "rdx": 16}
IMAGE_SCN_MEM_WRITE = 0x80000000


def const_loads(pe, text):
    ranges = []
    for name, address, virtual_size, file_offset, file_size, characteristics in pe.sections:
        if not (characteristics & IMAGE_SCN_MEM_WRITE):
            ranges.append((address, address + virtual_size))
    import_slots = set(pe.iat)

    def replace(match):
        loader, hex_address = match.group(1), match.group(2)
        start = int(hex_address, 16)
        if start in import_slots:
            # the runtime fills the IAT at load time: still constant afterwards, but keep it plain
            return match.group(0)
        end = start + LOAD_SIZE[loader]
        if any(low <= start and end <= high for low, high in ranges):
            return "%s(0x%su)" % (CONSTANT_LOADER[loader], hex_address)
        return match.group(0)

    return FIXED_ADDRESS_LOAD.sub(replace, text)


# ---------------- register caching ----------------
# Guest registers live in locals (R_eax, X_3, ...) inside each function, so clang keeps them in host registers
# instead of loading/storing the CPU struct for every instruction. They are synced with the CPU struct only where
# other code can observe them: before calls out of the function (translated functions, indirect calls, runtime shims,
# helpers taking c) the registers this function writes are stored, and after them every register it uses is
# reloaded; before returning, the written ones are stored.

GPR_IN_STRUCT = re.compile(r"\bC\.(%s)\b" % "|".join(GPRS))
XMM_IN_STRUCT = re.compile(r"\bC\.xmm\[(\d+)\]")
ASSIGNMENT = r"\s*(?:[-+*/&|^%]|<<|>>)?=(?!=)"
GPR_WRITE = re.compile(r"\bR_(\w+)(?:%s|\s*(?:\+\+|--))" % ASSIGNMENT)
XMM_WRITE = re.compile(r"\bX_(\d+)(?:\.\w+(?:\[[^\]]*\])?)?%s" % ASSIGNMENT)   # X_n =, X_n.f[k] =, X_n.vu =

# Statements that hand control (and the CPU struct) to other code: calls of translated functions (F_), imports (I_),
# host natives (N_) and the runtime helpers that take c.
BARRIER = re.compile(r"\b(F_[0-9a-f]+|I_\w+|N_\w+|call_ind|missing_func|bad_insn|bad_jump|cpu_cpuid|unimpl_import"
                     r"|cpu_int)"
                     r"\(c(?:,(?:\"(?:[^\"\\]|\\.)*\"|[^;\"])*)?\);")
RETURN = re.compile(r"\breturn;")

# i386 C ABI (cdecl/stdcall/thiscall/fastcall): ebx, ebp, esi, edi survive a call; eax, ecx, edx and every xmm
# register don't. LTCG can give internal functions custom conventions, so trimming is opt-in (--abi-trim).
VOLATILE_GPRS = {"eax", "ecx", "edx", "esp"}
TRIMMED_CALLS = ("F_", "I_", "call_ind")   # the barriers that are calls under that ABI
ABI_TRIM = "--abi-trim" in sys.argv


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
        text += "    uint32_t %s;\n" % ", ".join("R_%s = C.%s" % (gpr, gpr) for gpr in gprs)
    if xmms:
        text += "    XMM %s;\n" % ", ".join("X_%d = C.xmm[%d]" % (xmm, xmm) for xmm in xmms)
    return text


def cache_registers(text):
    # \b: leave the x87 FPUSH(c, v) / FPOP(c) alone
    text = re.sub(r"\bPUSH\(c, ", "PUSHL(", text)
    text = re.sub(r"\bPOP\(c\)", "POPL()", text)
    text = GPR_IN_STRUCT.sub(r"R_\1", text)
    text = XMM_IN_STRUCT.sub(r"X_\1", text)

    used_gprs = set(re.findall(r"\bR_(\w+)\b", text)) & set(GPRS)
    used_xmms = set(int(x) for x in re.findall(r"\bX_(\d+)\b", text))
    written_gprs = set(GPR_WRITE.findall(text)) & set(GPRS)
    written_xmms = set(int(x) for x in XMM_WRITE.findall(text))
    if re.search(r"\b(PUSHL\(|POPL\(\))", text):
        used_gprs.add("esp")
        written_gprs.add("esp")
    if not used_gprs and not used_xmms:
        return text

    # in the CPU struct's order, so the generated C doesn't depend on set order
    used_gprs = [gpr for gpr in GPRS if gpr in used_gprs]
    used_xmms = sorted(used_xmms)
    written_gprs = [gpr for gpr in GPRS if gpr in written_gprs]
    written_xmms = sorted(written_xmms)

    store = store_statements(written_gprs, written_xmms)
    reload_all = load_statements(used_gprs, used_xmms)
    reload_volatile = load_statements([gpr for gpr in used_gprs if gpr in VOLATILE_GPRS], used_xmms)

    def around_barrier(match):
        if ABI_TRIM and match.group(1).startswith(TRIMMED_CALLS):
            reload = reload_volatile
        else:
            reload = reload_all
        return "{ %s%s %s}" % (store, match.group(0), reload)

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
