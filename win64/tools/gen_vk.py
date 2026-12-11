#!/usr/bin/env python3
"""Generate runtime/vk_thunks.h: one guest-callable shim per Vulkan command in vulkan_core.h.

Guest (Win64) Vulkan structs have the same layout as host (arm64 macOS) ones, so arguments pass
through unchanged: each thunk reads the Win64 argument slots, casts them to the real parameter
types and calls the host entry point (resolved lazily through vkGetInstanceProcAddr).
  - integer / pointer / handle / enum args come from rcx, rdx, r8, r9, then the stack
  - float args come from xmm0-3 (same position), then the stack
  - const VkAllocationCallbacks* is always passed as NULL (its callbacks are guest code)
Commands that need translation are listed in MANUAL and written by hand in runtime/vulkan.c.

usage: gen_vk.py vulkan_core.h out.h
"""
import re
import sys

MANUAL = {
    "vkGetInstanceProcAddr", "vkGetDeviceProcAddr",
    "vkCreateInstance", "vkCreateDevice", "vkCreateRenderPass", "vkCreateSwapchainKHR", "vkQueuePresentKHR",
    "vkCreateQueryPool",
    "vkGetQueryPoolResults", "vkGetPhysicalDeviceSurfacePresentModesKHR", "vkAcquireNextImageKHR", "vkCreateImage",
    "vkCreateSampler", "vkCreateImageView", "vkCreateShaderModule", "vkCreateGraphicsPipelines", "vkCmdBindPipeline",
    "vkCmdDrawIndexed", "vkCmdDraw", "vkCmdDrawIndexedIndirect", "vkCmdDrawIndirect", "vkCmdDispatch",
    "vkCmdDispatchIndirect", "vkCreateComputePipelines", "vkEnumerateInstanceExtensionProperties",
    "vkCreateDebugReportCallbackEXT", "vkDestroyDebugReportCallbackEXT",
    "vkCreateDebugUtilsMessengerEXT", "vkDestroyDebugUtilsMessengerEXT",
    "vkGetPhysicalDeviceMemoryProperties", "vkGetPhysicalDeviceMemoryProperties2",
    "vkGetPhysicalDeviceMemoryProperties2KHR", "vkAllocateMemory", "vkGetBufferMemoryRequirements",
    "vkGetImageMemoryRequirements", "vkGetBufferMemoryRequirements2", "vkGetImageMemoryRequirements2",
    "vkGetBufferMemoryRequirements2KHR", "vkGetImageMemoryRequirements2KHR", "vkGetDeviceBufferMemoryRequirements",
    "vkGetDeviceImageMemoryRequirements", "vkGetDeviceBufferMemoryRequirementsKHR",
    "vkGetDeviceImageMemoryRequirementsKHR", "vkGetPhysicalDeviceFeatures", "vkGetPhysicalDeviceFeatures2",
    "vkGetPhysicalDeviceFeatures2KHR", "vkGetPhysicalDeviceProperties2", "vkGetPhysicalDeviceProperties2KHR",
}
RETURNS_64_BITS = {"uint64_t", "VkDeviceAddress", "VkDeviceSize"}
RETURNS_32_BITS = {"VkResult", "uint32_t", "VkBool32", "int32_t"}
PLAIN_INTEGER_TYPES = ("uint32_t", "int32_t", "uint64_t", "int64_t", "size_t", "uint16_t", "uint8_t", "int")

PROTOTYPE = re.compile(r"VKAPI_ATTR\s+([\w\s\*]+?)\s+VKAPI_CALL\s+(vk\w+)\(\s*(.*?)\);", re.S)
PARAMETER = re.compile(r"(.*?)\s*\b(\w+)\s*(\[\w+\])?$")   # type, name, [array]
FEATURES = re.compile(r"typedef struct VkPhysicalDeviceFeatures \{(.*?)\} VkPhysicalDeviceFeatures;", re.S)
REGISTER_SLOTS = ["A0", "A1", "A2", "A3"]


def argument(name, index, parameter):
    """The C expression that reads argument index (declared as parameter) from the guest's Win64 call."""
    found = PARAMETER.match(parameter)
    c_type = found.group(1).strip()
    if found.group(3):   # an array parameter is a pointer
        c_type += "*"
    slot = REGISTER_SLOTS[index] if index < 4 else "AN(%d)" % index
    if c_type == "const VkAllocationCallbacks*":
        return "NULL"
    if c_type == "float":
        return "AF(%d)" % index if index < 4 else "rdf(c->rsp + 8 + 8 * %d)" % index
    if c_type == "double":
        return "AD(%d)" % index if index < 4 else "rdd(c->rsp + 8 + 8 * %d)" % index
    if "*" in c_type or c_type.startswith("Vk") or c_type in PLAIN_INTEGER_TYPES:
        return "(%s)(uintptr_t)%s" % (c_type, slot)
    raise SystemExit("%s: unhandled parameter type %r" % (name, c_type))


def thunk(return_type, name, parameters):
    """The host entry point and the shim for one command. Failed VkResults are logged (once per command and code):
    a failed pipeline is a missing effect."""
    if parameters.strip() == "void":
        declared = []
    else:
        declared = [" ".join(parameter.split()) for parameter in parameters.split(",")]
    arguments = [argument(name, index, parameter) for index, parameter in enumerate(declared)]
    call = "p_%s(%s)" % (name, ", ".join(arguments))
    if return_type == "void":
        body = call + ";"
        when_missing = ""
    elif return_type == "VkResult":
        body = '{ VkResult r_ = %s; if (r_ < 0) vk_failed("%s", r_); RET((uint32_t)r_); }' % (call, name)
        when_missing = "RET((uint32_t)VK_ERROR_EXTENSION_NOT_PRESENT);"
    elif return_type in RETURNS_32_BITS:
        body = "RET((uint32_t)%s);" % call
        when_missing = "RET(0);"
    elif return_type in RETURNS_64_BITS:
        body = "RET((uint64_t)%s);" % call
        when_missing = "RET(0);"
    else:
        raise SystemExit("%s: unhandled return type %r" % (name, return_type))
    return ("static PFN_%s p_%s;\nvoid I_vulkan_1_dll_%s(CPU *c) { VK_LOAD(%s, %s); %s }\n"
            % (name, name, name, name, when_missing, body))


def feature_names(header_text):
    """VkPhysicalDeviceFeatures' members, in order, for the runtime's feature log."""
    members = re.findall(r"VkBool32\s+(\w+);", FEATURES.search(header_text).group(1))
    lines = ",\n".join('    "%s"' % member for member in members)
    return "static const char *const vk_feature_names[] = {\n%s\n};\n" % lines


def main(header, output):
    header_text = open(header).read()
    seen = set()
    parts = []
    for return_type, name, parameters in PROTOTYPE.findall(header_text):
        if name in seen or name in MANUAL:
            continue
        seen.add(name)
        parts.append(thunk(return_type, name, parameters))
    parts.append(feature_names(header_text))
    with open(output, "w") as out:
        out.write("// Generated by tools/gen_vk.py from vulkan_core.h - do not edit.\n")
        out.write("// %d thunks; included by runtime/vulkan.c, which defines VK_LOAD.\n\n" % len(parts))
        out.write("\n".join(parts))
    print("%s: %d thunks (%d hand-written commands skipped)" % (output, len(parts), len(MANUAL)))


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
