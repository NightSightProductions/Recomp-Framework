// Resources of the loaded images (the executable and the translated DLLs): kernel32's FindResource, LoadResource,
// LockResource, SizeofResource and user32's LoadString, read from the resource directory in guest memory, where the
// loader put each image's headers and .rsrc section.
#include "rt32.h"
#include <strings.h>

const RtModule *rt_module_at(uint32_t base);   // rt32.c
int rt_module_is_loaded(const RtModule *m);

#define DOS_HEADER_PE_OFFSET 0x3C
#define PE_RESOURCE_DIRECTORY 0x88   // DataDirectory[2] of a PE32 optional header, from the PE signature: rva, size
#define DIRECTORY_ENTRY_COUNTS 12   // IMAGE_RESOURCE_DIRECTORY: named entries, then ID entries
#define DIRECTORY_HEADER_SIZE 16
#define SUBDIRECTORY 0x80000000u
#define NAME_IS_STRING 0x80000000u
#define RT_STRING 6
#define ERROR_RESOURCE_NOT_FOUND 1814
#define MAX_NAME 256

// The image a module handle names (0: the executable); 0 when it isn't a loaded image
static uint32_t image_base(uint32_t module) {
    if (!module || module == gimage_base)
        return gimage_base;
    const RtModule *translated = rt_module_at(module);
    if (translated && rt_module_is_loaded(translated))
        return module;
    return 0;
}
// The guest address of the image's resource directory, or 0
static uint32_t resource_root(uint32_t base) {
    uint32_t pe_header = base + rd32(base + DOS_HEADER_PE_OFFSET);
    uint32_t rva = rd32(pe_header + PE_RESOURCE_DIRECTORY);
    return rva ? base + rva : 0;
}

// A resource type or name: an ID, or a string compared without case. "#123" is the ID 123.
typedef struct {
    uint32_t id;
    char name[MAX_NAME];
} ResourceName;
static ResourceName resource_name(uint32_t argument, int wide) {
    ResourceName result = { 0 };
    if (argument < 0x10000) {
        result.id = argument;
        return result;
    }
    if (wide)
        w_to_utf8(G2H(argument), result.name, sizeof result.name);
    else
        snprintf(result.name, sizeof result.name, "%s", (const char *)G2H(argument));
    if (result.name[0] == '#') {
        result.id = (uint32_t)strtoul(result.name + 1, NULL, 10);
        result.name[0] = 0;
    }
    return result;
}

// The entry of a directory that matches; any entry when the name is NULL (the first language). 0 when none does.
static uint32_t find_entry(uint32_t root, uint32_t directory, const ResourceName *wanted) {
    uint32_t named = rd16(directory + DIRECTORY_ENTRY_COUNTS);
    uint32_t ids = rd16(directory + DIRECTORY_ENTRY_COUNTS + 2);
    for (uint32_t i = 0; i < named + ids; i++) {
        uint32_t entry = directory + DIRECTORY_HEADER_SIZE + 8 * i;
        uint32_t name = rd32(entry);
        if (!wanted)
            return entry;
        if (name & NAME_IS_STRING) {
            if (!wanted->name[0])
                continue;
            uint32_t string = root + (name & ~NAME_IS_STRING);
            uint16_t length = rd16(string);
            uint16_t characters[MAX_NAME];
            uint16_t copy = length < MAX_NAME - 1 ? length : MAX_NAME - 1;
            memcpy(characters, G2H(string + 2), 2u * copy);
            characters[copy] = 0;
            char text[MAX_NAME * 3];
            w_to_utf8(characters, text, sizeof text);
            if (!strcasecmp(text, wanted->name))
                return entry;
        } else if (!wanted->name[0] && name == wanted->id)
            return entry;
    }
    return 0;
}
static uint32_t entry_subdirectory(uint32_t root, uint32_t entry) {
    uint32_t offset = rd32(entry + 4);
    return offset & SUBDIRECTORY ? root + (offset & ~SUBDIRECTORY) : 0;
}
// The IMAGE_RESOURCE_DATA_ENTRY of a resource (an HRSRC), in any language; 0 when there is none
static uint32_t find_resource(uint32_t base, const ResourceName *type, const ResourceName *name) {
    uint32_t root = base ? resource_root(base) : 0;
    if (!root)
        return 0;
    uint32_t type_entry = find_entry(root, root, type);
    uint32_t names = type_entry ? entry_subdirectory(root, type_entry) : 0;
    uint32_t name_entry = names ? find_entry(root, names, name) : 0;
    uint32_t languages = name_entry ? entry_subdirectory(root, name_entry) : 0;
    uint32_t language_entry = languages ? find_entry(root, languages, NULL) : 0;
    if (!language_entry || rd32(language_entry + 4) & SUBDIRECTORY)
        return 0;
    return root + rd32(language_entry + 4);
}

// HRSRC -> the data's address in the image that holds it
static uint32_t resource_data(uint32_t module, uint32_t data_entry) {
    uint32_t base = image_base(module);
    return base ? base + rd32(data_entry) : 0;
}

// (module, name, type)
static uint32_t find_resource_call(uint32_t module, uint32_t name, uint32_t type, int wide) {
    ResourceName wanted_type = resource_name(type, wide);
    ResourceName wanted_name = resource_name(name, wide);
    uint32_t found = find_resource(image_base(module), &wanted_type, &wanted_name);
    if (!found)
        LAST_ERROR = ERROR_RESOURCE_NOT_FOUND;
    return found;
}
SHIM(kernel32_FindResourceA, 3) {
    return find_resource_call(ARG(0), ARG(1), ARG(2), 0);
}
SHIM(kernel32_FindResourceW, 3) {
    return find_resource_call(ARG(0), ARG(1), ARG(2), 1);
}
SHIM(kernel32_LoadResource, 2) {
    return ARG(1) ? resource_data(ARG(0), ARG(1)) : 0;
}
SHIM(kernel32_LockResource, 1) {
    return ARG(0);
}
SHIM(kernel32_SizeofResource, 2) {
    return ARG(1) ? rd32(ARG(1) + 4) : 0;
}
SHIM(kernel32_FreeResource, 1) {
    return 0;
}

// The string with this ID: strings come in tables of 16 (resource name id / 16 + 1), each a length then the
// characters. Its address and length, or 0.
static uint32_t find_string(uint32_t module, uint32_t id, uint32_t *length) {
    ResourceName type = { .id = RT_STRING };
    ResourceName table = { .id = id / 16 + 1 };
    uint32_t data_entry = find_resource(image_base(module), &type, &table);
    if (!data_entry)
        return 0;
    uint32_t string = resource_data(module, data_entry);
    for (uint32_t i = 0; i < id % 16; i++)
        string += 2 + 2u * rd16(string);
    *length = rd16(string);
    return *length ? string + 2 : 0;
}
// (module, id, buffer, size): the characters copied; with size 0, a pointer to the resource's own (unterminated)
// characters goes into the buffer
SHIM(user32_LoadStringW, 4) {
    uint32_t length = 0;
    uint32_t string = find_string(ARG(0), ARG(1), &length);
    uint32_t buffer = ARG(2);
    uint32_t size = ARG(3);
    if (!size) {
        wr32(buffer, string);
        return string ? length : 0;
    }
    uint32_t copy = string ? (length < size - 1 ? length : size - 1) : 0;
    memcpy(G2H(buffer), G2H(string), 2u * copy);
    wr16(buffer + 2 * copy, 0);
    return copy;
}
// The ANSI form: characters above 0xFF (outside the game's code page) become '?'
SHIM(user32_LoadStringA, 4) {
    uint32_t length = 0;
    uint32_t string = find_string(ARG(0), ARG(1), &length);
    uint32_t buffer = ARG(2);
    uint32_t size = ARG(3);
    if (!size)
        return 0;
    uint32_t copy = string ? (length < size - 1 ? length : size - 1) : 0;
    for (uint32_t i = 0; i < copy; i++) {
        uint16_t character = rd16(string + 2 * i);
        wr8(buffer + i, character < 0x100 ? (uint8_t)character : '?');
    }
    wr8(buffer + copy, 0);
    return copy;
}
