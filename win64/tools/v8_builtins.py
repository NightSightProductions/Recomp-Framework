#!/usr/bin/env python3
"""Lists the builtins of a V8 DLL, for recomp64.py --v8-builtins.

usage: v8_builtins.py V8_DLL OUTPUT

V8's builtins are machine code V8 generated when it was built, kept in the DLL as one blob of code. Even without its
JIT, V8 runs JavaScript through them. Their .pdata isn't laid out as a compiler's is (a builtin is several ranges,
with code between them that no range covers), so the translator needs each builtin's real extent. V8 keeps that in
its embedded data: one record for each builtin,

    { uint32 instruction offset, instruction length, metadata offset, metadata length }

with the instruction offsets counted from the start of the code blob. This finds the table (the longest run of such
records whose offsets start at 0 and climb), then the blob's address: the one at which the most .pdata ranges start
on a builtin. OUTPUT gets one line per builtin: its RVA and length, in hex.
"""
import collections
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(__file__))
from pe import PE

RECORD = struct.Struct("<4I")
MIN_BUILTINS = 500   # V8 has well over a thousand; a shorter run is something else
INT3 = 0xCC


def layout_records(data, position):
    """The (offset, length) of each record from position on, while the offsets climb."""
    records = []
    previous = -1
    while position + RECORD.size <= len(data):
        offset, length, _metadata_offset, _metadata_length = RECORD.unpack_from(data, position)
        if offset <= previous or length == 0:
            break
        records.append((offset, length))
        previous = offset
        position += RECORD.size
    return records


def find_layout_table(data):
    """The longest run of layout records in the file, starting with offset 0."""
    best = []
    position = 0
    while position + 2 * RECORD.size <= len(data):
        offset, length = struct.unpack_from("<2I", data, position)
        if offset == 0 and length:
            records = layout_records(data, position)
            if len(records) > len(best):
                best = records
            if len(records) >= MIN_BUILTINS:
                position += len(records) * RECORD.size
                continue
        position += 4
    return best


def first_instruction(pe, start, end):
    """Where the code of a .pdata range begins: after any int3 padding it starts on."""
    while start < end and pe.read(start, 1)[0] == INT3:
        start += 1
    return start


def find_blob(pe, records):
    """The blob's address: where the most .pdata ranges start on a builtin."""
    pdata_starts = [first_instruction(pe, start, end) for start, (end, _unwind) in pe.pdata.items()]
    votes = collections.Counter()
    offsets = [offset for offset, _length in records]
    # every builtin with a frame has a .pdata range at its start, so a few hundred ranges are plenty to vote with
    for start in pdata_starts[:2000]:
        for offset in offsets:
            if start - offset >= pe.base:
                votes[start - offset] += 1
    blob, count = votes.most_common(1)[0]
    return blob, count


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    dll, output = sys.argv[1], sys.argv[2]
    data = open(dll, "rb").read()
    records = find_layout_table(data)
    if len(records) < MIN_BUILTINS:
        sys.exit("%s: no V8 builtin table found" % dll)
    pe = PE(dll)
    blob, matches = find_blob(pe, records)
    with open(output, "w") as out:
        out.write("# V8's builtins in %s: RVA and length (hex), from tools/v8_builtins.py\n" % os.path.basename(dll))
        for offset, length in records:
            out.write("%x %x\n" % (blob + offset - pe.base, length))
    print("%d builtins, code at %#x (%d .pdata ranges start on one)" % (len(records), blob, matches))


if __name__ == "__main__":
    main()
