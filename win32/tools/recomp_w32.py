#!/usr/bin/env python3
"""Static recompiler: Win32 i386 PE -> C (compiled for arm64).

The 32-bit Windows counterpart of win64/tools/recomp64.py; its instruction semantics, register caching and packed-SSE
codegen are carried over, with the i386 differences:
  - guest memory is a 4 GiB window at GUEST_BASE (cpu32.h): guest address a is host GUEST_BASE + a. arm64 macOS
    reserves the low 4 GiB of every process (__PAGEZERO can't shrink), so the image can't sit at its own address;
  - eight 32-bit GPRs; fs: addresses the thread's TEB (C.fsbase, SEH chain at fs:[0]);
  - no .pdata and (MSVC /FIXED) no relocations: functions are found from the entry point, direct call targets,
    and code pointers in the data sections (vtables, callbacks) that sit on a 16-byte function boundary;
  - jump tables hold absolute addresses ("jmp [idx*4 + table]"), optionally behind a byte index table;
  - imports are called through IAT slots: stdcall shims pop their own arguments (see win32/runtime/rt32.h);
  - x87 compares set the status word (C.fsw) for the fnstsw ax / sahf / test ah idioms of 32-bit MSVC code.

usage: recomp_w32.py ORIG.exe OUTDIR [options]
  --native FILE    guest functions replaced by native C: "address name" lines
  --patches FILE   guest instructions replaced by C: "address code" lines; "address @call N_name" turns the
                   instruction into a call to the host native N_name (which reads ARG(i) and pops its own arguments,
                   like an import shim)
  --probes FILE    C run before guest instructions, for debugging: "address code" lines
  --abi-trim       after a call, reload only the registers the i386 C ABI doesn't preserve
  --ir             translate the instructions the shared IR covers (tools/ir) through it
  --funcs FILE     function starts known exactly (a decompilation's function list): "address size" lines, added as
                   strong starts; a guessed start inside one of them becomes a weak start (an entry point that never
                   ends the function)
  --code-patch FILE  "address hex-bytes" lines written over the image before translating: code a DLL rewrites at
                   run time (the runtime's RT_CODE_PATCHES records such changes)
  --module NAME.dll --base HEX
                   translate a DLL shipped with the game, loaded at HEX (its relocations applied for that base): its
                   own tables (rt_mod_<name>) instead of the executable's
  --via-iat DLL,DLL...  the DLLs translated as modules: calls into them go through their IAT slots (call_ind)
  --discover2      more function-start heuristics and jump-table fallbacks (translator/options.py); off: the
                   original discovery, unchanged output for existing games. --module and --code-patch imply calls
                   to targets outside the image through call_ind.
  --cxx-eh         MSVC C++ exception handling: funclets and catch handlers become function starts, and functions
                   with catch blocks run under a setjmp frame (the runtime's _CxxThrowException needs RT_F_CXX_EH)
  --table-memory-bounds
                   a jump table's bound check may compare the memory its index is loaded from (GCC: the check
                   hoisted above the prologue); see translator/options.py
  --eflags-id      popfd keeps EFLAGS' ID and AC bits and pushfd pushes them back, for code that checks for CPUID
                   (translator/options.py)
  --jobs N         worker processes (default: one per CPU)
  --only ADDR,...  translate only these functions (hex), for debugging

The translator itself is in translator/; this file reads the options, translates the functions in parallel and
writes OUTDIR/code_*.c, funcs.h and tables.c.
"""
import collections
import multiprocessing as mp
import os
import sys

sys.path.insert(0, os.path.dirname(__file__))
sys.path.insert(1, os.path.join(os.path.dirname(__file__), "..", "..", "tools"))   # the shared IR
from pe32 import PE32
from translator import options
from translator.registers import REG, cname, import_symbol   # REG: also used by tests/w32_fuzz.py
from translator.codegen import FuncGen, PROBES, PATCHES, CALL_PATCH
from translator.discovery import Translator

FUNCTIONS_PER_FILE = 400
CODE_HEADER = '#include "cpu32.h"\n#include "funcs.h"\n#pragma clang diagnostic ignored "-Wunused-label"\n'

# The whole-image translator. A module global, so that the worker processes (forked from this one) inherit it.
TR = None
NATIVE = {}   # guest function address -> native C replacement (from --native FILE: "addr name" lines)


# ---------------- translating functions (in the worker processes) ----------------

def native_wrapper(address):
    """A function replaced by a native implementation: the native body reads stack arguments from c and sets eax;
    the wrapper does the guest's plain `ret` (callee-cleanup natives pop their own arguments, see rt32.h NATIVE_POP).
    The translation stays callable as F_<addr>__orig (rt32.h CALL_ORIG), so a native can wrap the original."""
    native_name = NATIVE[address]
    try:
        original = FuncGen(TR, address).gen()
        original = original.replace("void F_%x(CPU *c) {" % address, "void F_%x__orig(CPU *c) {" % address, 1)
    except Exception:
        original = "void F_%x__orig(CPU *c) { bad_insn(c, 0x%xu, \"no translation\"); }" % (address, address)
    return ("void %s(CPU *c);\n" % native_name
            + "int rt_native_enabled(uint32_t a);\n"
            + original + "\n"
            + "void F_%x(CPU *c) { static int on = -1; if (on < 0) on = rt_native_enabled(0x%xu);" % (address, address)
            + " if (on) { %s(c); c->esp += 4; } else F_%x__orig(c); }" % (native_name, address))


def translate_function(address):
    try:
        return FuncGen(TR, address).gen()
    except Exception as error:
        TR.unsupported["<error: %s>" % str(error)[:40]] += 1
        message = str(error).replace('"', "'").replace("\\", "/")[:80]
        return "void F_%x(CPU *c) { bad_insn(c, 0x%xu, \"translator error: %s\"); }" % (address, address, message)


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
    """Write a file only when its text changed, so make rebuilds only what did."""
    try:
        with open(path) as existing:
            if existing.read() == text:
                return
    except FileNotFoundError:
        pass
    with open(path, "w") as out:
        out.write(text)


def write_code_files(outdir, addresses, jobs, unsupported, imports_used):
    """OUTDIR/code_NNNN.c, FUNCTIONS_PER_FILE functions each, translated in parallel. Removes code files left over
    from a larger translation."""
    stale = {name for name in os.listdir(outdir) if name.startswith("code_") and name.endswith(".c")}
    chunks = [addresses[k:k + FUNCTIONS_PER_FILE] for k in range(0, len(addresses), FUNCTIONS_PER_FILE)]
    with mp.get_context("fork").Pool(jobs) as pool:
        for file_number, (bodies, chunk_unsupported, chunk_imports) in enumerate(pool.imap(translate_chunk, chunks)):
            unsupported.update(chunk_unsupported)
            imports_used |= chunk_imports
            name = "code_%04d.c" % file_number
            stale.discard(name)
            write_if_changed(os.path.join(outdir, name), CODE_HEADER + "\n\n".join(bodies) + "\n")
            if file_number % 20 == 0:
                print("  %d/%d files" % (file_number + 1, len(chunks)), flush=True)
    for name in stale:
        os.remove(os.path.join(outdir, name))


def write_funcs_header(outdir, import_names):
    """funcs.h: every translated function, the natives that patches call, and every import shim."""
    lines = ["#pragma once\n"]
    for address in TR.funcs_list:
        lines.append("void F_%x(CPU *c);\n" % address)
    patch_natives = {patch.split()[1] for patch in PATCHES.values() if patch.startswith(CALL_PATCH)}
    for name in sorted(patch_natives):
        lines.append("void %s(CPU *c);\n" % name)
    for name in import_names:
        lines.append("void I_%s(CPU *c);\n" % import_symbol(name))
    write_if_changed(os.path.join(outdir, "funcs.h"), "".join(lines))


def write_module_tables(outdir, path, module, pe, import_names):
    """tables.c of a DLL translated as a module: one RtModule, rt_mod_<name>, the runtime loads and binds."""
    name = module.lower()
    if name.endswith(".dll"):
        name = name[:-4]
    parts = ['#include "cpu32.h"\n#include "tables32.h"\n#include "funcs.h"\n']
    for import_name in import_names:
        parts.append('__attribute__((weak)) void I_%s(CPU *c) { unimpl_import(c, "%s"); }\n'
                     % (import_symbol(import_name), import_name))
    parts.append("static const GFunc m_funcs[] = {\n"
                 + "".join("  {0x%xu, F_%x},\n" % (address, address) for address in TR.funcs_list)
                 + "};\n")
    parts.append("static const GImport m_imports[] = {\n"
                 + "".join('  {0x%xu, "%s", I_%s},\n' % (slot, import_name, import_symbol(import_name))
                           for slot, import_name in sorted(pe.iat.items()))
                 + "  {0, 0, 0}\n};\n")
    parts.append("static const GSection m_sections[] = {\n"
                 + "".join('  {"%s", 0x%xu, 0x%x, 0x%x, 0x%x, 0x%x},\n' % section for section in pe.sections)
                 + "};\n")
    parts.append("static const GExport m_exports[] = {\n"
                 + "".join('  {%d, %s, 0x%xu},\n' % (ordinal, '"%s"' % export if export else "0", address)
                           for ordinal, (export, address) in sorted(pe.exports.items()))
                 + "  {0, 0, 0}\n};\n")
    preferred_base = PE32(path).base
    parts.append('const RtModule rt_mod_%s = {"%s", 0x%xu, 0x%xu, 0x%xu, 0x%xu, m_funcs, %d, m_imports, %d,'
                 ' m_sections, %d, m_exports, %d};\n'
                 % (cname(name), module, pe.base, preferred_base, pe.size, pe.entry, len(TR.funcs_list), len(pe.iat),
                    len(pe.sections), len(pe.exports)))
    write_if_changed(os.path.join(outdir, "tables.c"), "".join(parts))


def write_tables(outdir, pe, import_names):
    """tables.c: the function table (for indirect calls), the imports, the sections and the image layout."""
    parts = ['#include "cpu32.h"\n#include "tables32.h"\n#include "funcs.h"\n']
    parts.append("const GFunc gfuncs[] = {\n"
                 + "".join("  {0x%xu, F_%x},\n" % (address, address) for address in TR.funcs_list)
                 + "};\n")
    parts.append("const int ngfuncs = %d;\n" % len(TR.funcs_list))
    # imports the runtime doesn't implement fail when called, naming themselves
    for name in import_names:
        parts.append('__attribute__((weak)) void I_%s(CPU *c) { unimpl_import(c, "%s"); }\n'
                     % (import_symbol(name), name))
    parts.append("const GImport gimports[] = {\n"
                 + "".join('  {0x%xu, "%s", I_%s},\n' % (slot, name, import_symbol(name))
                           for slot, name in sorted(pe.iat.items()))
                 + "};\n")
    parts.append("const int ngimports = %d;\n" % len(pe.iat))
    parts.append("const GSection gsections[] = {\n"
                 + "".join('  {"%s", 0x%xu, 0x%x, 0x%x, 0x%x, 0x%x},\n' % section for section in pe.sections)
                 + "};\n")
    parts.append("const int ngsections = %d;\n" % len(pe.sections))
    parts.append("const uint32_t gimage_base = 0x%xu, gimage_size = 0x%xu, gentry = 0x%xu;\n"
                 % (pe.base, pe.size, pe.entry))
    write_if_changed(os.path.join(outdir, "tables.c"), "".join(parts))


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


def read_known_functions(path):
    for line in open(path):
        fields = line.split("#")[0].split()
        if fields:
            options.KNOWN[int(fields[0], 16)] = int(fields[1], 0)


def read_options():
    """The options in translator/options.py."""
    via_iat = option("--via-iat")
    if via_iat:
        options.VIA_IAT.update(name.strip().lower() for name in via_iat.split(",") if name.strip())
    if option("--funcs"):
        read_known_functions(option("--funcs"))
    options.DISCOVER2 = "--discover2" in sys.argv
    options.TABLE_MEMORY_BOUNDS = "--table-memory-bounds" in sys.argv
    options.CXX_EH = "--cxx-eh" in sys.argv
    options.EFLAGS_ID = "--eflags-id" in sys.argv
    options.OUTSIDE_IND = options.DISCOVER2 or bool(option("--module")) or bool(option("--code-patch"))


def read_natives(path):
    for line in open(path):
        fields = line.split("#")[0].split()
        if fields:
            NATIVE[int(fields[0], 16)] = fields[1]


def main():
    global TR
    image = sys.argv[1]
    outdir = sys.argv[2]
    jobs = int(option("--jobs") or os.cpu_count())
    only = option("--only")
    # --abi-trim is read by translator/postpasses.py
    if option("--patches"):
        read_patches(option("--patches"))
    if option("--probes"):
        read_probes(option("--probes"))
    if option("--native"):
        read_natives(option("--native"))
    read_options()
    module = option("--module")
    base = int(option("--base"), 16) if option("--base") else None

    TR = Translator(image, base, option("--code-patch"), module)
    TR.use_ir = "--ir" in sys.argv
    TR.funcs_list = TR.funcs
    TR.funcs = set(TR.funcs)   # membership tests in FuncGen
    if only:
        addresses = [int(address, 16) for address in only.split(",")]
    else:
        addresses = TR.funcs_list

    os.makedirs(outdir, exist_ok=True)
    unsupported = collections.Counter()
    imports_used = set()
    write_code_files(outdir, addresses, jobs, unsupported, imports_used)
    pe = TR.pe
    import_names = sorted(set(pe.iat.values()), key=import_symbol)
    write_funcs_header(outdir, import_names)
    if module:
        write_module_tables(outdir, image, module, pe, import_names)
        print("module %s at 0x%x: %d functions, %d exports, %d imports"
              % (module, pe.base, len(addresses), len(pe.exports), len(pe.iat)))
        print("UNSUPPORTED:", dict(unsupported.most_common(60)))
        return
    write_tables(outdir, pe, import_names)
    print("translated %d functions (%d native), %d of %d imports referenced"
          % (len(addresses), len(NATIVE), len(imports_used), len(pe.iat)))
    print("UNSUPPORTED:", dict(unsupported.most_common(60)))


if __name__ == "__main__":
    main()
