#!/usr/bin/env python3
"""Static recompiler: Win64 x86-64 PE -> C (compiled for arm64).

Each guest function becomes  void F_<addr>(CPU *c).  Guest memory is identity-mapped, so
memory operands become direct loads/stores.  Flags are function-local variables computed per
instruction; clang removes the ones that are never read.

usage: recomp64.py IMAGE OUTDIR [options]
  --native FILE    guest functions replaced by native C: "address name" lines
  --patches FILE   guest instructions replaced by C: "address code" lines
  --plain-memory FILE  guest functions whose loads and stores go without x86's memory order: one address a line
  --probes FILE    C run before guest instructions, for debugging: "address code" lines
  --module NAME    IMAGE is a DLL: its tables register it as module NAME at startup
  --rebase HEX     load IMAGE at this base instead of its preferred one (DLLs: see MODULE_RULES in win64.mk)
  --no-abi-trim    reload every register after a call, not just the volatile ones (hand-written assembly)
  --v8-builtins FILE  the image holds V8's builtins, whose ranges FILE lists (tools/v8_builtins.py writes it): each
                   is one function, entered wherever a branch goes into it
  --only ADDR,...  translate only these functions (hex), for debugging
  --ir             translate the instructions the shared IR covers (tools/ir) through it
  --avx            translate AVX, AVX2, FMA, F16C, BMI1/2 and MOVBE (translator/avx.py), for a game compiled for AVX2;
                   the runtime reports them in CPUID when the game sets rt_game.cpu_avx2
  --live-registers  store only the registers something reads at calls and returns (translator/live_registers.py)
  --carry-flags    a jump into a function that reads flags first carries them there (translator/carried_flags.py)

The translator itself is in translator/; this file reads the options, translates the functions in parallel and
writes OUTDIR/code_*.c, funcs.h and tables.c.
"""
import collections
import multiprocessing as mp
import os
import sys

sys.path.insert(0, os.path.dirname(__file__))
sys.path.insert(1, os.path.join(os.path.dirname(__file__), "..", "..", "tools"))   # the shared IR
from translator.registers import REG, cname   # REG: also used by tests/insn_fuzz.py
from translator.codegen import FuncGen, PROBES, PATCHES, PLAIN_MEMORY
from translator.discovery import Translator
from translator.live_registers import LiveRegisters, NO_FLOW

FUNCTIONS_PER_FILE = 300

# The whole-image translator. A module global, so that the worker processes (forked from this one) inherit it.
TR = None
NATIVE = {}   # guest function address -> native C replacement (from --native FILE: "addr name" lines)
LIVE = None   # the LiveRegisters of the image (--live-registers)


# ---------------- translating functions (in the worker processes) ----------------

def generate(address):
    function = FuncGen(TR, address)
    if LIVE is None:
        return function.gen()
    return function.gen(LIVE.stores(function, address in NATIVE))


def chunk_flows(addresses):
    """Runs in a worker process: each function's Flow, for LiveRegisters."""
    TR.unsupported = collections.Counter()
    flows = {}
    for address in addresses:
        try:
            flows[address] = FuncGen(TR, address).flow()
        except Exception:
            flows[address] = NO_FLOW
    return flows


def find_live_registers(addresses):
    chunks = [addresses[k:k + FUNCTIONS_PER_FILE] for k in range(0, len(addresses), FUNCTIONS_PER_FILE)]
    flows = {}
    with mp.get_context("fork").Pool(os.cpu_count()) as pool:
        for part in pool.imap(chunk_flows, chunks):
            flows.update(part)
    return LiveRegisters(flows, NATIVE)


def native_wrapper(address):
    """A function replaced by a native implementation (runtime/native.c): the native code takes Win64 args from c
    and sets rax; the wrapper does the guest `ret`. The translation is kept as F_<addr>__orig and runs instead when
    RT_NATIVE_OFF lists the address (or "all"), for A/B testing a replacement."""
    native_name = NATIVE[address]
    try:
        original = generate(address)
        original = original.replace("void F_%x(CPU *c) {" % address, "static void F_%x__orig(CPU *c) {" % address, 1)
    except Exception:
        original = "static void F_%x__orig(CPU *c) { bad_insn(c, 0x%xull, \"no translation\"); }" % (address, address)
    return ("void %s(CPU *c);\n" % native_name
            + "int rt_native_enabled(uint64_t a);\n"
            + original + "\n"
            + "void F_%x(CPU *c) { static int on = -1; if (on < 0) on = rt_native_enabled(0x%xull);" % (address, address)
            + " if (on) { %s(c); c->rsp += 8; } else F_%x__orig(c); }" % (native_name, address))


def translate_function(address):
    try:
        return generate(address)
    except Exception as error:
        TR.unsupported["<error>"] += 1
        message = str(error).replace('"', "'")[:80]
        return "void F_%x(CPU *c) { bad_insn(c, 0x%xull, \"translator error: %s\"); }" % (address, address, message)


def translate_chunk(addresses):
    """Runs in a worker process: the C of each function, and what the worker saw (unsupported instructions and
    the imports called)."""
    TR.unsupported = collections.Counter()
    TR.imports_used = set()
    bodies = []
    for address in addresses:
        if address in NATIVE:
            bodies.append(native_wrapper(address))
        else:
            bodies.append(translate_function(address))
    return bodies, TR.unsupported, TR.imports_used


# ---------------- writing the output ----------------

def write_if_changed(path, text):
    """Leave unchanged generated files alone so make only rebuilds what changed."""
    try:
        with open(path) as f:
            if f.read() == text:
                return
    except FileNotFoundError:
        pass
    with open(path, "w") as f:
        f.write(text)


def write_code_files(outdir, addresses, unsupported, imports_used):
    """OUTDIR/code_NNNN.c, FUNCTIONS_PER_FILE functions each, translated in parallel. Files left over from an
    earlier run with more functions are removed."""
    stale = {name for name in os.listdir(outdir) if name.startswith("code_") and name.endswith(".c")}
    chunks = [addresses[k:k + FUNCTIONS_PER_FILE] for k in range(0, len(addresses), FUNCTIONS_PER_FILE)]
    header = '#include "cpu.h"\n#include "funcs.h"\n#pragma clang diagnostic ignored "-Wunused-label"\n'
    with mp.get_context("fork").Pool(os.cpu_count()) as pool:
        for number, (bodies, chunk_unsupported, chunk_imports) in enumerate(pool.imap(translate_chunk, chunks)):
            unsupported.update(chunk_unsupported)
            imports_used |= chunk_imports
            name = "code_%04d.c" % number
            stale.discard(name)
            write_if_changed(os.path.join(outdir, name), header + "\n\n".join(bodies) + "\n")
    for name in stale:
        os.remove(os.path.join(outdir, name))


def write_funcs_header(outdir, import_names):
    with open(os.path.join(outdir, "funcs.h"), "w") as f:
        f.write("#pragma once\n")
        # setjmp sites: the host setjmp runs in the translated caller's frame; longjmp (runtime) restores the guest
        # registers saved here and jumps back, and the site then returns its value in rax
        f.write("#include <setjmp.h>\n")
        f.write("jmp_buf *rt_sj_prepare(CPU *c);\n")
        f.write("void rt_sj_resumed(CPU *c);\n")
        f.write("#define rt_setjmp_site(c) do { if (setjmp(*rt_sj_prepare(c))) rt_sj_resumed(c); } while (0)\n")
        # catch sites: a function with a try block, entered again here when one of its catch blocks has run; it then
        # finishes in the catch continuation, which returns for it (runtime/cxxeh.c)
        f.write("jmp_buf *rt_eh_prepare(CPU *c);\n")
        f.write("void rt_eh_resumed(CPU *c);\n")
        f.write("#define rt_eh_site(c) do { if (_setjmp(*rt_eh_prepare(c))) { rt_eh_resumed(c); return; } } while (0)\n")
        for address in sorted(TR.funcs_set):
            f.write("void F_%x(CPU *c);\n" % address)
        for name in import_names:
            f.write("void I_%s(CPU *c);\n" % cname(name))


def write_function_table(f, table_name):
    f.write("%s[] = {\n" % table_name)
    for address in sorted(TR.funcs_set):
        f.write("  {0x%xull, F_%x},\n" % (address, address))
    f.write("};\n")


def write_import_fallbacks(f, import_names):
    """Imports the runtime doesn't implement: a weak stub that reports the call."""
    for name in import_names:
        f.write('__attribute__((weak)) void I_%s(CPU *c) { unimpl_import(c, "%s"); }\n' % (cname(name), name))


def write_import_entries(f, pe):
    for slot, name in sorted(pe.iat.items()):
        f.write('  {0x%xull, "%s", I_%s},\n' % (slot, name, cname(name)))


def write_section_entries(f, pe):
    for section in pe.sections:
        f.write('  {"%s", 0x%xull, 0x%x, 0x%x, 0x%x, 0x%x},\n' % section)


def write_exe_tables(outdir, pe, import_names):
    """The game executable: global tables the runtime reads (tables.h)."""
    with open(os.path.join(outdir, "tables.c"), "w") as f:
        f.write('#include "cpu.h"\n#include "tables.h"\n#include "funcs.h"\n')
        write_function_table(f, "const GFunc gfuncs")
        f.write("const int ngfuncs = %d;\n" % len(TR.funcs_set))
        write_import_fallbacks(f, import_names)
        f.write("const GImport gimports[] = {\n")
        write_import_entries(f, pe)
        f.write("};\nconst int ngimports = %d;\n" % len(pe.iat))
        f.write("const GSection gsections[] = {\n")
        write_section_entries(f, pe)
        f.write("};\nconst int ngsections = %d;\n" % len(pe.sections))
        f.write("const uint64_t gimage_base = 0x%xull, gimage_size = 0x%xull, gentry = 0x%xull;\n"
                % (pe.base, pe.size, pe.entry))
        tls = pe.tls or dict(start=0, end=0, index=0, callbacks=[], zero=0)
        f.write("const uint64_t gtls_start = 0x%xull, gtls_end = 0x%xull, gtls_index = 0x%xull;\n"
                % (tls["start"], tls["end"], tls["index"]))
        f.write('const char gimage_sha256[] = "%s";\n' % pe.loaded_sha256)


def write_module_tables(outdir, module, pe, import_names):
    """A DLL: the same tables, file-local, behind one GModule that registers itself at startup."""
    c_name = cname(module)
    with open(os.path.join(outdir, "tables.c"), "w") as f:
        f.write('#include "cpu.h"\n#include "tables.h"\n#include "funcs.h"\n')
        write_function_table(f, "static const GFunc funcs")
        write_import_fallbacks(f, import_names)
        f.write("static const GImport imports[] = {\n")
        write_import_entries(f, pe)
        f.write("  {0, 0, 0}\n};\n")
        f.write("static const GSection sections[] = {\n")
        write_section_entries(f, pe)
        f.write("};\n")
        # relocated slots: the loader adds `delta` to these after reading the file (only when rebased)
        relocs = pe.relocs if pe.delta else []
        f.write("static const uint64_t relocs[] = {\n")
        for slot in relocs:
            f.write("  0x%xull,\n" % slot)
        f.write("  0\n};\n")
        f.write('const GModule gmod_%s = { "%s", funcs, %d, imports, %d, sections, %d, 0x%xull, 0x%xull, 0x%xull, '
                'relocs, %d, %dll, "%s" };\n'
                % (c_name, module.lower(), len(TR.funcs_set), len(pe.iat), len(pe.sections), pe.base, pe.size,
                   pe.entry, len(relocs), pe.delta, pe.loaded_sha256))
        if pe.tls:
            # static TLS: the runtime assigns the index and gives every thread a copy of the template
            tls = pe.tls
            f.write("void rt_register_module_tls(const GModule *m, uint64_t start, uint64_t end, uint64_t index, "
                    "uint32_t zero);\n")
            f.write("__attribute__((constructor)) static void register_tls(void) { "
                    "rt_register_module_tls(&gmod_%s, 0x%xull, 0x%xull, 0x%xull, %d); }\n"
                    % (c_name, tls["start"], tls["end"], tls["index"], tls["zero"]))
        # exports called through another module's import table (I_<dll>_dll_<name>): load the DLL on first use,
        # then run the code
        dll = module.lower() + ".dll"
        for name, address in sorted(pe.exports.items()):
            if name.startswith("#"):
                continue
            f.write("void I_%s(CPU *c) { rt_module_call(c, &gmod_%s, 0x%xull); }\n"
                    % (cname(dll + "!" + name), c_name, address))
        # the same exports by their ordinals, which some importers use instead of the names (I_<dll>_dll__<number>)
        for ordinal, address in sorted(pe.export_ordinals.items()):
            f.write("void I_%s(CPU *c) { rt_module_call(c, &gmod_%s, 0x%xull); }\n"
                    % (cname("%s!#%d" % (dll, ordinal)), c_name, address))
        f.write("__attribute__((constructor)) static void register_module(void) { rt_register_module(&gmod_%s); }\n"
                % c_name)


# ---------------- options ----------------

def option(name):
    """The value after `name` on the command line, or None."""
    if name not in sys.argv:
        return None
    return sys.argv[sys.argv.index(name) + 1]


def read_patches(path):
    for line in open(path):
        line = line.split("#")[0].strip()
        if line:
            address, code = line.split(None, 1)
            PATCHES[int(address, 16)] = code


def read_probes(path):
    for line in open(path):
        line = line.strip()
        if line and not line.startswith("#"):
            address, code = line.split(None, 1)
            PROBES.setdefault(int(address, 16), []).append(code)


def read_natives(path):
    for line in open(path):
        fields = line.split("#")[0].split()
        if fields:
            NATIVE[int(fields[0], 16)] = fields[1]


def read_plain_memory(path):
    for line in open(path):
        fields = line.split("#")[0].split()
        if fields:
            PLAIN_MEMORY.add(int(fields[0], 16))


def main():
    global TR, LIVE
    image, outdir = sys.argv[1], sys.argv[2]
    module = option("--module")
    only = option("--only")
    rebase = option("--rebase")
    # --no-abi-trim is read by translator/postpasses.py
    if option("--patches"):
        read_patches(option("--patches"))
    if option("--probes"):
        read_probes(option("--probes"))
    if option("--native"):
        read_natives(option("--native"))
    if option("--plain-memory"):
        read_plain_memory(option("--plain-memory"))

    TR = Translator(image, int(rebase, 16) if rebase else None, v8_builtins=option("--v8-builtins"))
    TR.use_ir = "--ir" in sys.argv
    TR.carry_flags = "--carry-flags" in sys.argv
    TR.use_avx = "--avx" in sys.argv
    TR.find_live_registers = "--live-registers" in sys.argv
    TR.funcs_set = set(TR.funcs)
    TR.funcs = TR.funcs_set   # membership tests in FuncGen
    unknown = sorted(PLAIN_MEMORY - TR.funcs_set)
    if unknown:
        sys.exit("--plain-memory: not the start of a function: " + ", ".join("%x" % address for address in unknown))
    if only:
        addresses = [int(address, 16) for address in only.split(",")]
    else:
        addresses = sorted(TR.funcs_set)

    if TR.find_live_registers:
        if only or TR.builtins or "--no-abi-trim" in sys.argv:
            sys.exit("--live-registers needs the whole image, and code that keeps to the Win64 calling convention")
        LIVE = find_live_registers(addresses)
    os.makedirs(outdir, exist_ok=True)
    unsupported = collections.Counter()
    imports_used = set()
    write_code_files(outdir, addresses, unsupported, imports_used)
    pe = TR.pe
    import_names = sorted(set(pe.iat.values()))
    write_funcs_header(outdir, import_names)
    if module:
        write_module_tables(outdir, module, pe, import_names)
        print("translated %d functions (module %s), %d imports referenced"
              % (len(addresses), module, len(imports_used)))
    else:
        write_exe_tables(outdir, pe, import_names)
        print("translated %d functions (%d native), %d imports referenced"
              % (len(addresses), len(NATIVE), len(imports_used)))
    print("UNSUPPORTED:", dict(unsupported.most_common(60)))


if __name__ == "__main__":
    main()
