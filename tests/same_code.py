#!/usr/bin/env python3
"""Checks that a rewrite of a source file left its machine code unchanged, function by function.

For readability rewrites (reformatting, names, constants for magic numbers): compile the file before and after the
change with the same flags and without debug info, then compare the two objects:

    clang -O1 -g0 <the target's flags> -c before.c -o before.o
    clang -O1 -g0 <the target's flags> -c after.c -o after.o
    tests/same_code.py before.o after.o

A function counts as unchanged when its instructions are the same. Addresses are taken relative to the function's
start, so code that only moved within the file isn't reported. Prints the functions that differ, appeared or
disappeared; exits with 1 if there are any.
"""
import re
import subprocess
import sys

FUNCTION_LABEL = re.compile(r"^_?[A-Za-z_][\w.$]*:$")
INSTRUCTION = re.compile(r"^([0-9a-f]+)\t(.*)$")
ADDRESS = re.compile(r"(?<!#)0x([0-9a-f]+)")   # an address operand; "#0x..." is an immediate constant


def relative_addresses(instruction, start):
    def relative(match):
        offset = int(match.group(1), 16) - start
        return "+%x" % offset if 0 <= offset < 0x100000 else match.group(0)
    return ADDRESS.sub(relative, instruction)


def functions(object_file):
    """{function name: [instructions]} from otool's disassembly."""
    lines = subprocess.run(["otool", "-tV", object_file], capture_output=True, text=True,
                           check=True).stdout.splitlines()[1:]
    result = {}
    name = None
    start = None
    for line in lines:
        if FUNCTION_LABEL.match(line):
            name = line[:-1]
            start = None
            result[name] = []
            continue
        match = INSTRUCTION.match(line)
        if name is None or not match:
            continue
        address = int(match.group(1), 16)
        instruction = match.group(2)
        if start is None:
            start = address
        if instruction.startswith("adrp"):   # the page it names moves with the code; its relocation stays the same
            instruction = instruction.split(" ;")[0]
        result[name].append(relative_addresses(instruction, start))
    return result


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    before = functions(sys.argv[1])
    after = functions(sys.argv[2])
    only_before = sorted(set(before) - set(after))
    only_after = sorted(set(after) - set(before))
    differ = sorted(name for name in set(before) & set(after) if before[name] != after[name])
    print(f"{len(before)} functions before, {len(after)} after")
    for label, names in (("only before", only_before), ("only after", only_after), ("differ", differ)):
        if names:
            print(f"{label}: {', '.join(names)}")
    if only_before or only_after or differ:
        return 1
    print("every function's code is the same")
    return 0


if __name__ == "__main__":
    sys.exit(main())
