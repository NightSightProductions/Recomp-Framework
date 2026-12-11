#!/usr/bin/env python3
"""Generate win32/runtime/steam32_slots.h from Valve's steam_api.json (Steamworks SDK, public/steam/steam_api.json):
for every interface version, each vtable slot's name, the stack bytes a 32-bit MSVC thiscall callee pops, and how
it returns its result. The runtime's Steam objects use the table to pop exactly what the game pushed.

usage: gen_steam32.py steam_api.json [more.json...] [--exact older.json...] out.h
  jsons after --exact add rows that only an exact version request finds: they never win the runtime's family
  fallback (a newer version of a known interface), so adding them changes nothing for games that use other versions
  several SDK versions can be merged: each adds the interface versions the earlier ones don't have (games ask for
  versions from their own SDK, which newer jsons may have dropped, e.g. SteamUtils010; and older ones lack newer
  versions whose slots moved, e.g. SteamFriends018 has no SetPersonaName)
  steam32_slots.h is built from Steamworks.NET's CodeGen/steam/steam_api.json (github.com/rlabrecque/Steamworks.NET)
  at ea51b02 (2026, SDK with SteamFriends018) followed by 5289ecd (2025-03, SteamFriends017 / SteamUtils010 era),
  then --exact steam_api_sdk141.json: Steamworks SDK 1.41 (2017; SteamClient017, SteamUser019, SteamFriends015, SteamUtils009 --
  Blacklight: Retribution's versions), from Steamworks.NET-CodeGen 8271761, converted from Valve's older flat
  "methods" format with the version strings from that SDK's headers and "class/struct/enum" type prefixes removed

Return kinds: v void, i eax, q edx:eax (64-bit integers), f st0 (float/double), S hidden return pointer (classes
such as CSteamID / CGameID and structs over 8 bytes: MSVC passes the pointer as the first stack argument, the callee
pops it and returns it in eax).
"""
import json
import re
import sys

PRIMITIVE_SIZES = {
    "void": 0, "bool": 1, "char": 1, "unsigned char": 1, "int8": 1, "uint8": 1, "signed char": 1,
    "short": 2, "unsigned short": 2, "int16": 2, "uint16": 2,
    "int": 4, "unsigned int": 4, "int32": 4, "uint32": 4, "long": 4, "unsigned long": 4, "float": 4,
    "int64": 8, "uint64": 8, "long long": 8, "unsigned long long": 8, "double": 8,
    "intptr_t": 4, "uintptr_t": 4, "size_t": 4, "uint64_steamid": 8, "uint64_gameid": 8,
}
CLASSES = {"CSteamID", "CGameID"}   # 8-byte classes, always returned through a hidden pointer
POINTER_SIZE = 4
STACK_SLOT = 4
MAX_TYPEDEF_DEPTH = 8


def clean(c_type):
    """A type without const and with single spaces."""
    c_type = re.sub(r"\bconst\b", "", c_type).strip()
    return re.sub(r"\s+", " ", c_type)


class Types:
    """The typedefs, enums and structs of one steam_api.json, for sizing parameters and return values."""

    def __init__(self, api):
        self.typedefs = {entry["typedef"]: entry["type"] for entry in api.get("typedefs", [])}
        self.enums = {entry["enumname"] for entry in api.get("enums", [])}
        for interface in api["interfaces"]:
            for entry in interface.get("enums", []):
                self.enums.add(entry["enumname"])
                self.enums.add(interface["classname"] + "::" + entry["enumname"])
        self.structs = {entry["struct"]: entry for entry in api.get("structs", [])}
        for entry in api.get("callback_structs", []):
            self.structs[entry["struct"]] = entry

    def size_of(self, c_type, depth=0):
        """Its size in bytes on 32-bit Windows, or None when the json doesn't say."""
        c_type = clean(c_type)
        if c_type.endswith("*") or c_type.endswith("&") or "[" in c_type:   # pointers, references, arrays decay
            return POINTER_SIZE
        if c_type in PRIMITIVE_SIZES:
            return PRIMITIVE_SIZES[c_type]
        if c_type in CLASSES:
            return 8
        if c_type in self.enums or c_type.split("::")[-1] in self.enums:
            return 4
        if c_type in self.typedefs and depth < MAX_TYPEDEF_DEPTH:
            return self.size_of(self.typedefs[c_type], depth + 1)
        if c_type in self.structs:
            return self.struct_size(c_type, depth)
        return None

    def struct_size(self, name, depth):
        total = 0
        for field in self.structs[name]["fields"]:
            field_type = field["fieldtype"]
            array = re.search(r"\[(\d+)\]", field_type)
            count = int(array.group(1)) if array else 1
            field_size = self.size_of(re.sub(r"\s*\[\d+\]", "", field_type), depth + 1)
            if field_size is None:   # an unknown field type (old SDK jsons): a 32-bit value
                field_size = 4
            total += field_size * count
        return total

    def return_kind(self, c_type):
        """(return kind, stack bytes of a hidden return pointer)."""
        c_type = clean(c_type)
        if c_type == "void":
            return "v", 0
        if c_type.endswith("*") or c_type.endswith("&"):
            return "i", 0
        if c_type in CLASSES:
            return "S", POINTER_SIZE
        base = c_type
        while base in self.typedefs:
            base = clean(self.typedefs[base])
        if base in ("float", "double"):
            return "f", 0
        size = self.size_of(c_type)
        if base in self.structs:
            if size is not None and size <= 8 and c_type not in CLASSES:
                return ("q" if size > 4 else "i"), 0
            return "S", POINTER_SIZE
        if size == 8:
            return "q", 0
        return "i", 0


def interface_version(interface):
    """The version string the game asks for. Interfaces without one in the json (ISteamClient) go in under their
    family name ("SteamClient"), which the runtime matches against any "SteamClient0NN" request; callback
    interfaces have no vtable to offer (None)."""
    if interface.get("version_string"):
        return interface["version_string"]
    if interface["classname"] == "ISteamClient":
        return interface["classname"][1:]
    return None


def slots_of(interface, types, unknown):
    """(method name, stack bytes popped, return kind) for each vtable slot; unknown collects unsized types."""
    slots = []
    for method in interface["methods"]:
        kind, popped = types.return_kind(method["returntype"])
        for parameter in method.get("params", []):
            size = types.size_of(parameter["paramtype"])
            if size is None:
                unknown.add(parameter["paramtype"])
                size = 4
            popped += (size + STACK_SLOT - 1) & ~(STACK_SLOT - 1)   # stack slots are 4-byte aligned
        slots.append((method["methodname"], popped, kind))
    return slots


def table_name(version):
    return "ss_" + re.sub(r"\W", "_", version)


def write_header(rows, output):
    with open(output, "w") as out:
        out.write("// generated by win32/tools/gen_steam32.py from the Steamworks SDK's steam_api.json: one row per "
                  "interface\n")
        out.write("// version, one entry per vtable slot {name, stack bytes popped (32-bit thiscall), return kind}\n"
                  "#pragma once\n")
        out.write("typedef struct { const char *name; unsigned short argbytes; char ret; } SteamSlot;\n")
        out.write("typedef struct { const char *iface, *version; int n; const SteamSlot *slots; int exact_only; } "
                  "SteamIface;\n")
        for _, version, slots, _ in rows:
            out.write("static const SteamSlot %s[] = {\n" % table_name(version))
            out.write("".join('  {"%s", %d, \'%s\'},\n' % slot for slot in slots))
            out.write("};\n")
        out.write("static const SteamIface steam_ifaces[] = {\n")
        out.write("".join('  {"%s", "%s", %d, %s, %d},\n' % (classname, version, len(slots), table_name(version), exact)
                          for classname, version, slots, exact in rows))
        out.write("};\n#define NSTEAM_IFACES %d\n" % len(rows))


def main(sources, output, exact_from):
    """sources from index exact_from on (those after --exact) add rows only an exact version request finds."""
    rows = []   # (class name, version, slots, exact only), the first json's versions first
    seen = set()
    unknown = set()
    for index, source in enumerate(sources):
        exact = 1 if index >= exact_from else 0
        api = json.load(open(source))
        types = Types(api)
        for interface in api["interfaces"]:
            version = interface_version(interface)
            if not version or version in seen:
                continue
            seen.add(version)
            rows.append((interface["classname"], version, slots_of(interface, types, unknown), exact))
    write_header(rows, output)
    print("%d interface versions -> %s" % (len(rows), output))
    if unknown:
        print("types sized as 4 bytes (unknown):", ", ".join(sorted(unknown)))


if __name__ == "__main__":
    sources = sys.argv[1:-1]
    exact_from = sources.index("--exact") if "--exact" in sources else len(sources)
    sources = [source for source in sources if source != "--exact"]
    if not sources or not sys.argv[-1].endswith(".h"):
        sys.exit("usage: gen_steam32.py steam_api.json [more.json...] out.h")
    main(sources, sys.argv[-1], exact_from)
