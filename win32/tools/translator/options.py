"""Translator options that change what it finds or writes, set once by recomp_w32.py's main() from the command line.

They are module attributes (read as options.NAME at the time of use) so the worker processes, forked after main()
sets them, see the same values. Every one of them is off by default: a game that sets none of them gets the C it
always got.
"""
import os

# --discover2: more function-start heuristics (a believable ret imm16, multi-byte no-op padding, a single int3,
# exported functions, runs of code pointers; switch-table starts and vtable neighbours weak) and the jump-table
# fallbacks (index 0 unused, negative indices)
DISCOVER2 = False

# --cxx-eh: MSVC C++ exception handling: FuncInfo funclets and catch handlers become (weak) function starts, and the
# functions with catch blocks run under a setjmp frame (the runtime's _CxxThrowException needs RT_F_CXX_EH)
CXX_EH = False

# calls and jumps to targets outside the image go through call_ind (code another module patched in, found at run
# time): on with --discover2, --module and --code-patch
OUTSIDE_IND = False

# --via-iat DLL,DLL...: lower-case names of the DLLs recompiled as modules; calls into them go through their IAT slot
# (call_ind on the address the runtime bound) instead of an import shim
VIA_IAT = set()

# --table-memory-bounds: a jump table's bound check may compare the memory its index is then loaded from
# (cmp dword [m], N; ja default; ...; mov index, [m]; jmp [index*4 + table]), as GCC writes a switch whose bound check
# it hoists above the prologue. Found, the table reads N + 1 entries (MinGW-built DLLs such as Wine's)
TABLE_MEMORY_BOUNDS = False

# --eflags-id: popfd keeps EFLAGS' ID (bit 21) and AC (bit 18) bits and pushfd pushes them back, as a real CPU does.
# Code that checks for CPUID flips ID and reads it back (Bink 2 does, before it picks its SSE2 decoder); without this
# it finds no CPUID and takes its no-SIMD path, or none
EFLAGS_ID = False

# --funcs FILE: function starts and sizes known exactly (a decompilation's function list): address -> size
KNOWN = {}

# debugging: RECOMP_TRACE_START=<hex address> reports what makes that address a strong start;
# RECOMP_TRACE_TABLES=1 reports the jump tables found only by the --discover2 fallbacks
TRACE_START = int(os.environ.get("RECOMP_TRACE_START", "0"), 16)
TRACE_TABLES = bool(os.environ.get("RECOMP_TRACE_TABLES"))


def via_iat(import_name):
    """Whether the import "dll!name" is a call into a DLL recompiled as a module."""
    return import_name.split("!")[0].lower() in VIA_IAT
