#!/usr/bin/env python3
"""Generate d3d11_thunks.h: one guest-callable shim per method of the Direct3D 11 and DXGI interfaces.

A Direct3D object is a pointer to a table of functions (its vtable). The game gets the objects of a native
Direct3D 11 library (DXMT), whose tables hold arm64 functions; the runtime's Direct3D 11 bridge
(runtime/optional/d3d11_dxmt.c) sends the game's call of such a function to the shim written here for that
method. The shim reads the arguments from where a Win64 call has them, calls the function and stores what it
returns where the game expects it.

Guest (Win64) and host (arm64 macOS) lay out the structures of these interfaces the same, so arguments pass
through unchanged, with these exceptions:
  - float arguments come from xmm0-3 when they are among the first four, like every other argument's register
  - a structure passed by value is in its slot when it is 1, 2, 4 or 8 bytes long, else the slot points to it
  - text in 16-bit characters (WCHAR) is converted for the call: the host's wchar_t is 32 bits
  - structures that hold such text are listed in MANUAL; the bridge writes those methods by hand
An interface a call hands back (a `IThing **` argument, or a `void **` after the interface's IID) is "adopted":
the bridge learns its vtable's functions, so the game can call them.

A method an interface inherits gets one shim, named after the interface that declares it.

usage: gen_d3d11.py <include/native/directx> out.h
"""
import re
import sys
from pathlib import Path

HEADERS = ["d3dcommon.h", "dxgi.h", "dxgi1_2.h", "dxgi1_3.h", "dxgi1_4.h", "dxgi1_5.h", "dxgi1_6.h",
           "d3d11.h", "d3d11_1.h", "d3d11_2.h", "d3d11_3.h", "d3d11_4.h", "d3d11sdklayers.h"]

# written by hand in the bridge: their structure holds WCHAR text
MANUAL = {
    ("IDXGIAdapter", "GetDesc"), ("IDXGIAdapter1", "GetDesc1"), ("IDXGIAdapter2", "GetDesc2"),
    ("IDXGIAdapter4", "GetDesc3"), ("IDXGIOutput", "GetDesc"), ("IDXGIOutput6", "GetDesc1"),
}

# IUnknown is declared by the Windows headers, not by the ones read here
IID_OF_IUNKNOWN = "0x00000000, 0x0000, 0x0000, { 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 }"

VTABLE = re.compile(r"typedef struct (\w+)Vtbl \{(.*?)\} \1Vtbl;", re.S)
SECTION = re.compile(r"/\*\*\* (\w+) methods \*\*\*/")
METHOD = re.compile(r"([\w\s\*]+?)\s*\(\s*STDMETHODCALLTYPE\s*\*\s*(\w+)\s*\)\s*\((.*?)\);", re.S)
PARAMETER = re.compile(r"(.*?)\s*\b(\w+)\s*(\[\w*\])?$")   # type, name, [array]
GUID = re.compile(r"DEFINE_GUID\(IID_(\w+),\s*([^)]*)\);")
OUT_INTERFACE = re.compile(r"(I\w+) \*\*")   # exactly: `IThing *const *` is an array the game passes in

FLOAT_TYPES = ("FLOAT", "float", "double", "DOUBLE")
WIDE_TEXT_TYPES = ("const WCHAR *", "LPCWSTR")
IID_TYPES = ("REFIID", "REFGUID")


class Parameter:
    def __init__(self, text):
        found = PARAMETER.match(" ".join(text.split()))
        self.type = found.group(1).strip()
        self.name = found.group(2)
        if found.group(3):   # an array parameter is a pointer
            self.type += " *"
        self.type = self.type.replace("* *", "**")


class Method:
    def __init__(self, declared_by, returns, name, parameters):
        self.declared_by = declared_by
        self.returns = returns
        self.name = name
        self.parameters = parameters   # without This
        self.shim = "T_%s_%s" % (declared_by, name)


def read_interfaces(folder):
    """Every interface of the headers, in order: {name: [Method]}, and their IIDs: {name: "0x..., ..."}."""
    interfaces, iids = {}, {"IUnknown": IID_OF_IUNKNOWN}
    for header in HEADERS:
        text = (folder / header).read_text(errors="replace")
        for name, initializer in GUID.findall(text):
            iids[name] = guid_initializer(initializer)
        for name, body in VTABLE.findall(text):
            if name not in interfaces:
                interfaces[name] = read_methods(body)
    return interfaces, iids


def guid_initializer(numbers):
    """DEFINE_GUID's eleven numbers as the C initializer of a GUID: three, then the eight bytes in braces."""
    parts = [part.strip() for part in numbers.split(",")]
    return "%s, { %s }" % (", ".join(parts[:3]), ", ".join(parts[3:]))


def read_methods(body):
    """The methods of one vtable, each with the interface whose section of the table it is in."""
    methods = []
    sections = [(found.start(), found.group(1)) for found in SECTION.finditer(body)]
    for found in METHOD.finditer(body):
        declared_by = [name for start, name in sections if start < found.start()][-1]
        returns = " ".join(found.group(1).split())
        parameters = [Parameter(text) for text in found.group(3).split(",")][1:]   # the first is This
        methods.append(Method(declared_by, returns, found.group(2), parameters))
    return methods


def read_argument(parameter, position):
    """The C expression for the parameter, which is the Win64 call's argument at position (This is 0)."""
    if parameter.type in FLOAT_TYPES and position < 4:
        return "ARGUMENT_IN_XMM(%s, %d)" % (parameter.type, position)
    return "ARGUMENT(%s, %d)" % (parameter.type, position)


def adoptions(method, interfaces):
    """The C statements that adopt the interfaces the method hands back."""
    statements = []
    for index, parameter in enumerate(method.parameters):
        position = index + 1
        before = method.parameters[index - 1] if index > 0 else None
        if parameter.type == "void **" and before and before.type in IID_TYPES:
            statements.append("bridge_adopt_by_iid(ARGUMENT(const GUID *, %d), ARGUMENT(void **, %d));"
                              % (position - 1, position))
            continue
        found = OUT_INTERFACE.fullmatch(parameter.type)
        if not found or found.group(1) not in interfaces:
            continue
        if parameter.name == "ppClassInstances":   # objects the game made itself, already adopted
            continue
        count = "1"
        if before and before.type == "UINT" and before.name.startswith("Num"):   # an array of that many
            count = "ARGUMENT(UINT, %d)" % (position - 1)
        statements.append("bridge_adopt(ARGUMENT(void **, %d), %s, &I_%s);" % (position, count, found.group(1)))
    return statements


def write_shim(out, method, interfaces):
    host_types = ["void *"] + [parameter.type for parameter in method.parameters]
    arguments = ["ARGUMENT(void *, 0)"]
    wide_texts = []
    for index, parameter in enumerate(method.parameters):
        position = index + 1
        if parameter.type in WIDE_TEXT_TYPES:
            wide_texts.append(position)
            arguments.append("wide_%d" % position)
        elif "WCHAR" in parameter.type or "WSTR" in parameter.type:
            raise SystemExit("%s::%s: no rule for the parameter type %r" % (method.declared_by, method.name,
                                                                          parameter.type))
        else:
            arguments.append(read_argument(parameter, position))
    call = "((%s (*)(%s))target)(%s)" % (method.returns, ", ".join(host_types), ", ".join(arguments))

    out.write("static void %s(CPU *c, uint64_t target) {\n" % method.shim)
    for position in wide_texts:
        out.write("    wchar_t *wide_%d = bridge_wide_text(ARGUMENT(const uint16_t *, %d));\n" % (position, position))
    adopted = adoptions(method, interfaces)
    if method.returns == "void":
        out.write("    %s;\n" % call)
    else:
        out.write("    %s result = %s;\n" % (method.returns, call))
    for position in wide_texts:
        out.write("    free(wide_%d);\n" % position)
    if adopted and method.returns == "HRESULT":   # what a failed call leaves in its outputs isn't an object
        out.write("    if (SUCCEEDED(result)) {\n")
        for statement in adopted:
            out.write("        %s\n" % statement)
        out.write("    }\n")
    else:
        for statement in adopted:
            out.write("    %s\n" % statement)
    if method.returns in FLOAT_TYPES:
        out.write("    RETURN_IN_XMM(result);\n")
    elif method.returns != "void":
        out.write("    RETURN(result);\n")
    out.write("}\n\n")


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    interfaces, iids = read_interfaces(Path(sys.argv[1]))
    with open(sys.argv[2], "w") as out:
        out.write("// Generated by tools/gen_d3d11.py from the Direct3D 11 and DXGI headers - do not edit.\n")
        out.write("// %d interfaces; included by runtime/optional/d3d11_dxmt.c.\n\n" % len(interfaces))
        for name in interfaces:
            out.write("static const BridgeInterface I_%s;\n" % name)
        out.write("\n")

        written = set()
        for name, methods in interfaces.items():
            for method in methods:
                if method.shim in written:
                    continue
                written.add(method.shim)
                if (method.declared_by, method.name) in MANUAL:
                    out.write("static void %s(CPU *c, uint64_t target);   // in the bridge\n\n" % method.shim)
                else:
                    write_shim(out, method, interfaces)

        for name, methods in interfaces.items():
            out.write("static const BridgeMethod M_%s[] = {\n" % name)
            for method in methods:
                out.write('    { "%s::%s", %s },\n' % (name, method.name, method.shim))
            out.write("};\n")
            out.write('static const BridgeInterface I_%s = { "%s", { %s }, M_%s, %d };\n\n'
                      % (name, name, iids.get(name, "0, 0, 0, { 0 }"), name, len(methods)))

        out.write("static const BridgeInterface *const bridge_interfaces[] = {\n")
        for name in interfaces:
            if name in iids:   # one without an IID can't be asked for by it
                out.write("    &I_%s,\n" % name)
        out.write("};\n")
    print("%s: %d interfaces, %d shims" % (sys.argv[2], len(interfaces), len(written)))


if __name__ == "__main__":
    main()
