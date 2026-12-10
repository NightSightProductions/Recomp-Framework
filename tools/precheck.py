#!/usr/bin/env python3
"""Report game imports the runtime does not implement, before building or launching.

The translator emits a weak `I_<dll>_<name>` stub for every import; a runtime shim
of the same name (or a translated module's export shim) overrides it at link time.
An import with no strong definition is therefore exactly one that would call
`unimpl_import` (returning 0, or aborting under RT_STRICT=1). This tool compares a
Windows executable's imports against the shims the framework actually provides.

usage: precheck.py GAME_EXE [--framework DIR] [--project DIR] [--arch auto|32|64]
                   [--allow FILE] [--json] [--strict] [--quiet]
"""
import argparse
import importlib.util
import json
import re
import struct
import sys
from pathlib import Path

# The 32-bit translator maps every Universal CRT / VC runtime DLL onto one key.
CRT_DLLS = ("api-ms-win-crt-", "ucrtbase", "vcruntime", "msvcp", "msvcr")


def load_module(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


def cname(s):
    return re.sub(r"[^A-Za-z0-9_]", "_", s)


def dll_key(dll):
    d = dll.lower()
    if d.startswith(CRT_DLLS):
        return "crt"
    return d[:-4] if d.endswith(".dll") else d


def imp_sym(full):
    dll, name = full.split("!", 1)
    name = "ord" + name[1:] if name.startswith("#") else name
    return cname("%s_%s" % (dll_key(dll), name))


def pe_machine(path):
    with open(path, "rb") as f:
        if f.read(2) != b"MZ":
            raise ValueError("not a Windows PE file")
        f.seek(0x3C)
        offset = struct.unpack("<I", f.read(4))[0]
        f.seek(offset)
        if f.read(4) != b"PE\0\0":
            raise ValueError("invalid PE header")
        return struct.unpack("<H", f.read(2))[0]


def imports(exe, bits, framework):
    """[(dll_lower, 'dll!name', shim_symbol)] using the translator's own naming."""
    here = Path(__file__).resolve().parent
    if bits == 64:
        pe = load_module(str(here / "pe.py"), "precheck_pe").PE(str(exe))
        rows = [(full.split("!", 1)[0].lower(), full, "I_" + cname(full)) for full in pe.iat.values()]
    else:
        pe = load_module(str(here / "../win32/tools/pe32.py"), "precheck_pe").PE32(str(exe))
        rows = [(full.split("!", 1)[0].lower(), full, "I_" + imp_sym(full)) for full in pe.iat.values()]
    return sorted(set(rows))


_BLOCK = re.compile(r"/\*.*?\*/", re.S)
_LINE = re.compile(r"//[^\n]*")
_ID = re.compile(r"\bI_[A-Za-z0-9_]+\b")
# The win32 runtime often defines shims with macros (SHIM(kernel32_Sleep, 1){...}), so the literal
# I_<name> never appears in the text: expand the macro calls to the symbol they define.
_MACRO = re.compile(r"\b(?:SHIM|CSHIM|RAWSHIM)\s*\(\s*([A-Za-z0-9_]+)")


def runtime_symbols(framework, bits):
    root = framework / ("runtime" if bits == 64 else "win32/runtime")
    symbols = set()
    for path in root.iterdir():
        if path.suffix not in (".c", ".m", ".cpp", ".h"):
            continue
        text = _LINE.sub("", _BLOCK.sub("", path.read_text(errors="replace")))
        symbols.update(_ID.findall(text))
        symbols.update("I_" + name for name in _MACRO.findall(text))
    return symbols


_GENERATED = ("gen", "build", ".venv", "pgo", "modules", "external")


def _strong_lines(path):
    text = _LINE.sub("", _BLOCK.sub("", path.read_text(errors="replace")))
    for line in text.splitlines():
        if "unimpl_import" in line or "__attribute__((weak))" in line:
            continue            # a translator-generated stub: the import is not implemented
        yield line


def project_symbols(project):
    """Shims defined by the game project's own sources (e.g. game.c), not generated code."""
    symbols = set()
    if not project:
        return symbols
    for path in Path(project).rglob("*"):
        if path.suffix not in (".c", ".m", ".cpp", ".h"):
            continue
        if any(part in _GENERATED or part.startswith("gen_") for part in path.parts):
            continue
        for line in _strong_lines(path):
            symbols.update(_ID.findall(line))
            symbols.update("I_" + name for name in _MACRO.findall(line))
    return symbols


def module_symbols(project):
    """Strong export shims from translated modules (their generated tables), not weak stubs."""
    symbols = set()
    if not project:
        return symbols
    for path in Path(project).glob("gen*/tables.c"):
        for line in _strong_lines(path):
            symbols.update(re.findall(r"\bvoid\s+(I_[A-Za-z0-9_]+)\s*\(", line))
    return symbols


def allowlist(path):
    names = set()
    if path and Path(path).is_file():
        for line in Path(path).read_text().splitlines():
            line = line.split("#", 1)[0].strip()
            if line:
                names.add(line if line.startswith("I_") else "I_" + cname(line))
    return names


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--framework", type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument("--project", type=Path)
    parser.add_argument("--arch", choices=["auto", "32", "64"], default="auto")
    parser.add_argument("--allow", type=Path, help="file of imports/symbols known to be optional")
    parser.add_argument("--json", action="store_true")
    parser.add_argument("--strict", action="store_true", help="exit 1 when imports are missing")
    parser.add_argument("--quiet", action="store_true", help="only print a summary line")
    args = parser.parse_args()
    exe = args.exe.expanduser().resolve()
    if not exe.is_file():
        raise ValueError("executable not found: " + str(exe))
    machine = pe_machine(exe)
    if machine not in (0x14C, 0x8664):
        raise ValueError("unsupported PE machine 0x%X" % machine)
    bits = (32 if machine == 0x14C else 64) if args.arch == "auto" else int(args.arch)
    if (bits == 32) != (machine == 0x14C):
        raise ValueError("--arch %d disagrees with the executable" % bits)
    framework = args.framework.expanduser().resolve()
    rows = imports(exe, bits, framework)
    implemented = (runtime_symbols(framework, bits) | project_symbols(args.project)
                   | module_symbols(args.project) | allowlist(args.allow))
    missing = {(dll, name, symbol) for dll, name, symbol in rows if symbol not in implemented}
    grouped = {}
    for dll, name, symbol in sorted(missing):
        grouped.setdefault(dll, []).append((name.split("!", 1)[1], symbol))
    result = {"exe": str(exe), "bits": bits, "imports": len(rows),
              "implemented": len(rows) - len(missing), "missing": len(missing),
              "dlls": {dll: sorted({symbol for _, symbol in entries}) for dll, entries in sorted(grouped.items())}}
    if args.json:
        print(json.dumps(result, indent=2))
    else:
        print("%s: %d/%d imports implemented" % (exe.name, result["implemented"], result["imports"]))
        if missing and not args.quiet:
            print("Unimplemented imports (would call unimpl_import):")
            for dll, entries in sorted(grouped.items()):
                print("  %s (%d): %s" % (dll, len(entries), ", ".join(name for name, _ in entries)))
            print("\nDefine these shims (or mark them optional with --allow):")
            for _, _, symbol in sorted(missing, key=lambda row: row[2]):
                print("  " + symbol)
    if missing and args.strict:
        return 1
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (ValueError, OSError, ImportError) as error:
        print("precheck: " + str(error), file=sys.stderr)
        sys.exit(2)
