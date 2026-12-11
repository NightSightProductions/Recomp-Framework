#!/usr/bin/env python3
"""Map a COM call-site histogram (RT_COM_CALLSITES=1 writes <data dir>/com_callsites.txt: "count retaddr Class::Method")
to the guest functions making the calls, using the /*@addr*/ tags of the generated C.

usage: callsites.py com_callsites.txt GEN_DIR [--by-method]
  default:    per calling function, the methods it calls (sorted by total calls)
  --by-method per method, the functions that call it
"""
import collections
import os
import re
import sys

FUNCTION_START = re.compile(r"^void F_([0-9a-f]+)\(CPU \*c\) \{")
ADDRESS_TAG = re.compile(r"/\*@([0-9a-f]+)\*/")


def read_histogram(path):
    """[(count, return address, method)] from the runtime's histogram."""
    rows = []
    for line in open(path):
        fields = line.split()
        if len(fields) == 3:
            rows.append((int(fields[0]), int(fields[1], 16), fields[2]))
    return rows


def calling_functions(gen_dir, return_addresses):
    """{return address: {guest functions holding the call}}.

    The call instruction ends at the return address: the caller is the function whose body has a tag for an address
    below the return address followed by the tag of the return address itself."""
    owners = {}
    for file_name in sorted(os.listdir(gen_dir)):
        if not file_name.endswith(".c"):
            continue
        function = None
        previous_tag = None
        for line in open(os.path.join(gen_dir, file_name)):
            match = FUNCTION_START.match(line)
            if match:
                function = int(match.group(1), 16)
                previous_tag = None
                continue
            if function is None:
                continue
            for tag in ADDRESS_TAG.findall(line):
                address = int(tag, 16)
                if address in return_addresses and previous_tag is not None and previous_tag < address:
                    owners.setdefault(address, set()).add(function)
                previous_tag = address
    return owners


def function_label(function):
    if function:
        return "F_%x" % function
    return "?"


def total_calls(item):
    return -sum(item[1].values())


def main():
    histogram_path = sys.argv[1]
    gen_dir = sys.argv[2]
    rows = read_histogram(histogram_path)
    owners = calling_functions(gen_dir, {return_address for _, return_address, _ in rows})
    by_function = collections.defaultdict(collections.Counter)
    by_method = collections.defaultdict(collections.Counter)
    for count, return_address, method in rows:
        functions = owners.get(return_address) or {None}
        # the lowest address when several functions share the return address; None (not found) only on its own
        function = min(functions, key=lambda candidate: (candidate is None, candidate))
        by_function[function][method] += count
        by_method[method][(function, return_address)] += count
    if "--by-method" in sys.argv:
        for method, callers in sorted(by_method.items(), key=total_calls):
            print("%10d  %s" % (sum(callers.values()), method))
            for (function, return_address), count in callers.most_common():
                print("            %10d  %s  (ret %08x)" % (count, function_label(function), return_address))
    else:
        for function, methods in sorted(by_function.items(), key=total_calls):
            print("%10d  %s" % (sum(methods.values()), function_label(function)))
            for method, count in methods.most_common():
                print("            %10d  %s" % (count, method))


if __name__ == "__main__":
    main()
