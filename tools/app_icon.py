#!/usr/bin/env python3
"""Extract the game's application icon (the first RT_GROUP_ICON's largest image) as a PNG.

usage: app_icon.py GAME_EXE OUT.png
Windows stores 256x256 icons as embedded PNG data; smaller ones are DIBs, which are wrapped in a
one-image .ico that sips can convert.
"""
import os
import struct
import subprocess
import sys
import tempfile

import lief

RT_GROUP_ICON = 14
GROUP_HEADER_SIZE = 6    # GRPICONDIR: reserved, type, count
GROUP_ENTRY = "<BBBBHHIH"   # GRPICONDIRENTRY: width, height, colours, reserved, planes, bit count, size, icon ID
GROUP_ENTRY_SIZE = 14


def icon_rank(entry):
    """Larger icons first, then more colour bits. A width of 0 means 256 pixels."""
    width = entry[0] or 256
    bit_count = entry[5]
    return (width, bit_count)


exe = sys.argv[1]
out = sys.argv[2]
binary = lief.parse(exe)
icons = {icon.id: icon for icon in binary.resources_manager.icons}
best = None
for resource_type in binary.resources.childs:
    if resource_type.id != RT_GROUP_ICON:
        continue
    group = list(resource_type.childs)[0]
    directory = bytes(list(group.childs)[0].content)
    count = struct.unpack_from("<H", directory, 4)[0]
    entries = []
    for k in range(count):
        entries.append(struct.unpack_from(GROUP_ENTRY, directory, GROUP_HEADER_SIZE + GROUP_ENTRY_SIZE * k))
    largest = max(entries, key=icon_rank)
    icon_id = largest[7]
    best = icons[icon_id]
    break
if best is None:
    sys.exit("no icon group in " + exe)
data = bytes(best.pixels)
if data[:8] == b"\x89PNG\r\n\x1a\n":
    open(out, "wb").write(data)
else:
    with tempfile.TemporaryDirectory() as tmp:
        ico = os.path.join(tmp, "icon.ico")
        best.save(ico)
        subprocess.run(["sips", "-s", "format", "png", ico, "--out", out], check=True, capture_output=True)
print("%s: %s icon -> %s" % (exe, "PNG" if data[:4] == b"\x89PNG" else "DIB", out))
