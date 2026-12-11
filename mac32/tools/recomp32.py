#!/usr/bin/env python3
"""Static recompiler: i386 Mach-O functions -> C operating on the guest CPU state (compiled for arm64).

usage: recomp32.py BINARY LO HI OUTDIR [--hle FILE] [--ir]
  BINARY  the original 32-bit Intel Mach-O executable
  LO HI   the address range (hex) to translate, normally the whole __text section
  --hle   guest functions replaced by native ones: "address name [outside]" per line; the runtime or the game
          project defines H_<name>. "outside" = only when that address lies outside LO..HI (partial builds)
  --ir    translate the instructions the shared IR covers (tools/ir) through it

The functions are the image's symbols (macho.py). The translator itself is in translator/; this file translates the
functions in [LO, HI) and writes OUTDIR/code_*.c, funcs.h and tables.c.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(__file__))
sys.path.insert(1, os.path.join(os.path.dirname(__file__), "..", "..", "tools"))   # the shared IR
from macho import Image
from translator.codegen import FuncGen
from translator.postpasses import plain_stack_accesses
from translator.program import Translator
from translator.registers import cname

FUNCTIONS_PER_FILE = 200
CODE_HEADER = '#include "rt.h"\n#include "funcs.h"\n#pragma clang diagnostic ignored "-Wunused-label"\n'
# imported names that are data, not functions: their gimports entry has no shim
DATA_IMPORT_PREFIXES = ("__ZTV", "__ZTI", "__ZTS", "_k", ".objc", "___CFConstantStringClassReference",
                        "__DefaultRuneLocale", "___stack_chk_guard", "___stdinp", "___stdoutp", "___stderrp",
                        "_NSApp", "_NSDefaultRunLoopMode")


def is_data_import(name):
    return name.startswith(DATA_IMPORT_PREFIXES) or "staticMetaObject" in name


# ---------------- the code files and funcs.h ----------------

def write_code_files(tr, outdir, functions):
    """OUTDIR/code_NNN.c, FUNCTIONS_PER_FILE functions each, replacing the code files of an earlier translation."""
    for name in os.listdir(outdir):
        if name.startswith("code_") and name.endswith(".c"):
            os.remove(os.path.join(outdir, name))
    bodies = [plain_stack_accesses(FuncGen(tr, address).gen()) for address in functions]
    for k in range(0, len(bodies), FUNCTIONS_PER_FILE):
        with open(os.path.join(outdir, "code_%03d.c" % (k // FUNCTIONS_PER_FILE)), "w") as f:
            f.write(CODE_HEADER + "\n\n".join(bodies[k:k + FUNCTIONS_PER_FILE]) + "\n")


def write_funcs_header(tr, outdir, functions):
    """funcs.h: every translated function, every import shim called and every HLE replacement."""
    lines = ["#pragma once\n"]
    lines += ["void F_%x(CPU *c);\n" % address for address in functions]
    lines += ["void I_%s(CPU *c);\n" % cname(name) for name in sorted(tr.imports)]
    lines += ["void H_%s(CPU *c);\n" % cname(name) for name in sorted(tr.hle.values())]
    with open(os.path.join(outdir, "funcs.h"), "w") as f:
        f.write("".join(lines))


# ---------------- tables.c ----------------

def table(declaration, entries, count_name, count, end="};\n"):
    """A C array and its length: `declaration` = {entries}; const int count_name = count;"""
    return declaration + " = {\n" + "".join(entries) + end + "const int %s = %d;\n" % (count_name, count)


def imported_names(img):
    """Every name a stub, a symbol pointer or an external relocation refers to."""
    return sorted({name for name in img.stubs.values() if name} | {name for name in img.ptrs.values() if name}
                  | {name for _, name in img.extrel})


def defined_imports(img, names):
    """The imported names the game itself defines (data, or a function), with their addresses. Added for BioShock
    Infinite, which reaches symbols it defines through symbol pointers."""
    text_lo = img.text.virtual_address
    text_hi = text_lo + img.text.size
    defined = {}
    for symbol in img.bin.symbols:
        if getattr(symbol, "numberof_sections", 0) > 0 and symbol.value \
                and (not (text_lo <= symbol.value < text_hi) or symbol.value in img.func_names):
            defined.setdefault(symbol.name, symbol.value)
    return [(name, defined[name]) for name in names if name in defined]


def function_table(img, functions):
    """gfuncs: every translated function, for indirect calls."""
    entries = ['  {0x%x, F_%x, "%s"},\n' % (address, address, img.func_names[address]) for address in functions]
    return table("const GFunc gfuncs[]", entries, "ngfuncs", len(functions))


def weak_shims(tr, imports):
    """Every import and HLE replacement gets a symbol: the runtime's or the game's own definition replaces the weak
    one, which reports that it isn't implemented."""
    shims = ['__attribute__((weak)) void I_%s(CPU *c) { unimpl_import(c, "%s"); }\n' % (cname(name), name)
             for name in imports]
    shims += ['__attribute__((weak)) void H_%s(CPU *c) { unimpl_import(c, "%s (HLE)"); }\n' % (cname(name), name)
              for _, name in sorted(tr.hle.items())]
    return shims


def image_tables(img, imports):
    """The imports, stubs, symbol pointers, static initialisers, segments and the like."""
    sections = {section.name: section for section in img.bin.sections}
    parts = []
    parts.append(table("const GImport gimports[]",
                       ['  {"%s", %s},\n' % (name, "0" if is_data_import(name) else "I_" + cname(name))
                        for name in imports],
                       "ngimports", len(imports)))
    defined = defined_imports(img, imports)
    parts.append(table("const GDef gdefs[]", ['  {"%s", 0x%x},\n' % entry for entry in defined],
                       "ngdefs", len(defined), end="{0, 0}};\n"))
    stubs = [(address, name) for address, name in sorted(img.stubs.items()) if name]
    parts.append(table("const GStub gstubs[]", ['  {0x%x, I_%s, "%s"},\n' % (a, cname(n), n) for a, n in stubs],
                       "ngstubs", len(stubs)))
    pointers = [(address, name) for address, name in sorted(img.ptrs.items()) if name]
    parts.append(table("const GPtr gptrs[]", ['  {0x%x, "%s"},\n' % entry for entry in pointers],
                       "ngptrs", len(pointers)))
    mod_init = sections["__mod_init_func"]
    initialisers = [int.from_bytes(img.read(mod_init.virtual_address + 4 * k, 4), "little")
                    for k in range(mod_init.size // 4)]
    parts.append("const uint32_t gmodinit[] = {%s};\nconst int ngmodinit = %d;\n"
                 % (", ".join("0x%x" % v for v in initialisers), len(initialisers)))
    cfstrings = sections.get("__cfstring")
    if cfstrings:
        cfstring_range = (cfstrings.virtual_address, cfstrings.virtual_address + cfstrings.size)
    else:
        cfstring_range = (0, 0)
    parts.append("const uint32_t gcfstr_lo = 0x%x, gcfstr_hi = 0x%x;\n" % cfstring_range)
    parts.append(table("const GPtr gextrel[]", ['  {0x%x, "%s"},\n' % (address, name) for address, name in img.extrel],
                       "ngextrel", len(img.extrel)))
    parts.append(table("const GSeg gsegs[]", ['  {"%s", 0x%x, 0x%x, 0x%x, 0x%x},\n' % s for s in img.segments],
                       "ngsegs", len(img.segments)))
    return parts


def exception_tables(tr):
    """C++ exceptions: the FDE ranges, the call sites that have landing pads, and their catch actions."""
    parts = [table("const GFde gfdes[]", ["  {0x%x, 0x%x},\n" % fde for fde in tr.eh_fdes], "ngfdes", len(tr.eh_fdes))]
    sites, actions = [], []
    for function, call_sites in tr.eh_sites.items():
        for start, end, landing_pad, site_actions in call_sites:
            sites.append((start, end, landing_pad, function, len(actions), len(site_actions)))
            actions.extend(site_actions)
    sites.sort()
    parts.append(table("const GEHSite gehsites[]", ["  {0x%x, 0x%x, 0x%x, 0x%x, %d, %d},\n" % s for s in sites],
                       "ngehsites", len(sites)))
    action_entries = "".join("  {%d, 0x%x, %d},\n" % (filter_, type_info, 1 if indirect else 0)
                             for filter_, type_info, indirect in actions)
    parts.append(table("const GEHAct gehacts[]", [action_entries or "  {0, 0, 0},\n"], "ngehacts", len(actions)))
    return parts


def write_tables(tr, outdir, functions):
    img = tr.img
    imports = imported_names(img)
    parts = ['#include "rt.h"\n#include "tables.h"\n#include "funcs.h"\n']
    parts.append(function_table(img, functions))
    parts += weak_shims(tr, imports)
    parts += image_tables(img, imports)
    parts += exception_tables(tr)
    with open(os.path.join(outdir, "tables.c"), "w") as f:
        f.write("".join(parts))


# ---------------- main ----------------

def translate(tr, outdir):
    functions = tr.functions()
    os.makedirs(outdir, exist_ok=True)
    write_code_files(tr, outdir, functions)
    write_funcs_header(tr, outdir, functions)
    write_tables(tr, outdir, functions)
    known = set(functions)
    unmatched = sum(1 for a in tr.eh_sites if a not in known and tr.lo <= a < tr.hi)
    print("C++ EH: %d functions with landing pads wrapped, %d FDEs with landing pads not matching a function start,"
          " %d landing pads outside their function" % (tr.eh_funcs, unmatched, tr.eh_lost))
    print("functions: %d  imports used: %d" % (len(functions), len(tr.imports)))
    if tr.unsupported:
        print("UNSUPPORTED:", tr.unsupported)


def main():
    args = sys.argv[1:]
    use_ir = "--ir" in args
    if use_ir:
        args.remove("--ir")
    hle = None
    if "--hle" in args:
        k = args.index("--hle")
        hle = args[k + 1]
        del args[k:k + 2]
    path, lo, hi, outdir = args[0], int(args[1], 16), int(args[2], 16), args[3]
    tr = Translator(Image(path), lo, hi, hle)
    tr.use_ir = use_ir
    translate(tr, outdir)


if __name__ == "__main__":
    main()
