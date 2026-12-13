// vkd3d-shader for 32-bit guests: the seven vkd3d_shader_* functions Wine's d3dcompiler_43.dll imports from
// wined3d.dll, run on a native libvkd3d-shader instead of a translated wined3d. A game that translates Wine's
// d3dcompiler as a module (for D3DCompile, D3DPreprocess, D3DReflect) gets the HLSL compiler at native speed, and
// wined3d itself (its OpenGL and Vulkan back ends, its DllMain) stays out of the process.
//
// Built only with HLSL_COMPILER = vkd3d (win32.mk). vkd3d's API structures are stable across releases (new fields and
// structure types are only ever added), so a d3dcompiler built against an older vkd3d reads a newer one's results.
// The structures are converted between the guest's 32-bit layout and the host's; every buffer this file hands to the
// guest (shader code, messages, DXBC section tables) is in guest memory, and the matching vkd3d_shader_free_* frees it
// there.
#include "rt32.h"
#include <dlfcn.h>
#include <vkd3d_shader.h>

// ---- the native library ----

static struct {
    int (*compile)(const struct vkd3d_shader_compile_info *, struct vkd3d_shader_code *, char **);
    int (*preprocess)(const struct vkd3d_shader_compile_info *, struct vkd3d_shader_code *, char **);
    int (*parse_dxbc)(const struct vkd3d_shader_code *, uint32_t, struct vkd3d_shader_dxbc_desc *, char **);
    int (*serialize_dxbc)(size_t, const struct vkd3d_shader_dxbc_section_desc *, struct vkd3d_shader_code *, char **);
    void (*free_dxbc)(struct vkd3d_shader_dxbc_desc *);
    void (*free_messages)(char *);
    void (*free_shader_code)(struct vkd3d_shader_code *);
    const char *(*get_version)(unsigned int *, unsigned int *);
} vk;
static pthread_once_t vk_once = PTHREAD_ONCE_INIT;

// libvkd3d-shader.1.dylib from the app's Frameworks, else next to the binary
static void load_vkd3d(void) {
    const char *folders[2] = { "../Frameworks", "." };
    void *library = NULL;
    for (int k = 0; k < 2 && !library; k++) {
        char path[1200];
        snprintf(path, sizeof path, "%s/%s/libvkd3d-shader.1.dylib", rt_exe_dir, folders[k]);
        library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    }
    if (!library) {
        rt_log("[vkd3d] no libvkd3d-shader.1.dylib: %s", dlerror());
        return;
    }
    vk.compile = dlsym(library, "vkd3d_shader_compile");
    vk.preprocess = dlsym(library, "vkd3d_shader_preprocess");
    vk.parse_dxbc = dlsym(library, "vkd3d_shader_parse_dxbc");
    vk.serialize_dxbc = dlsym(library, "vkd3d_shader_serialize_dxbc");
    vk.free_dxbc = dlsym(library, "vkd3d_shader_free_dxbc");
    vk.free_messages = dlsym(library, "vkd3d_shader_free_messages");
    vk.free_shader_code = dlsym(library, "vkd3d_shader_free_shader_code");
    vk.get_version = dlsym(library, "vkd3d_shader_get_version");
    if (vk.get_version)
        rt_log("[vkd3d] %s", vk.get_version(NULL, NULL));
}
static int vkd3d_ready(void) {
    pthread_once(&vk_once, load_vkd3d);
    return vk.compile && vk.preprocess && vk.parse_dxbc && vk.serialize_dxbc && vk.free_dxbc && vk.free_messages &&
           vk.free_shader_code;
}

// ---- guest copies of what vkd3d returns ----

static uint32_t guest_copy(const void *data, size_t size) {
    uint32_t copy = gmalloc((uint32_t)(size ? size : 1));
    if (size)
        memcpy(G2H(copy), data, size);
    return copy;
}
// char **messages: the native string becomes a guest one (or stays NULL)
static void put_messages(uint32_t guest_messages, char *messages) {
    if (guest_messages)
        wr32(guest_messages, messages ? guest_copy(messages, strlen(messages) + 1) : 0);
    if (messages)
        vk.free_messages(messages);
}
// struct vkd3d_shader_code { const void *code; size_t size; }: 8 bytes in the guest
#define CODE_SIZE 8
static void put_code(uint32_t guest_code, struct vkd3d_shader_code *code) {
    wr32(guest_code, guest_copy(code->code, code->size));
    wr32(guest_code + 4, (uint32_t)code->size);
    vk.free_shader_code(code);
}
static struct vkd3d_shader_code get_code(uint32_t guest_code) {
    return (struct vkd3d_shader_code){ gp(rd32(guest_code)), rd32(guest_code + 4) };
}

// ---- include callbacks: the guest's, called from native vkd3d ----

typedef struct {
    CPU *c;
    uint32_t open_include, close_include, context;   // guest function pointers and their context
} IncludeCallbacks;

// int open(const char *filename, bool local, const char *parent_data, void *context, struct vkd3d_shader_code *out)
static int call_open_include(const char *filename, bool local, const char *parent_data, void *context,
                             struct vkd3d_shader_code *out) {
    IncludeCallbacks *callbacks = context;
    uint32_t guest_name = guest_copy(filename, strlen(filename) + 1);
    uint32_t guest_out = gcalloc(1, CODE_SIZE);
    uint32_t args[5] = { guest_name, local, hg(parent_data), callbacks->context, guest_out };
    int result = (int)guest_call(callbacks->c, callbacks->open_include, 5, args);
    *out = get_code(guest_out);
    gfree(guest_out);
    gfree(guest_name);
    return result;
}
// void close(const struct vkd3d_shader_code *code, void *context)
static void call_close_include(const struct vkd3d_shader_code *code, void *context) {
    IncludeCallbacks *callbacks = context;
    uint32_t guest_code = gcalloc(1, CODE_SIZE);
    wr32(guest_code, hg(code->code));
    wr32(guest_code + 4, (uint32_t)code->size);
    uint32_t args[2] = { guest_code, callbacks->context };
    guest_call(callbacks->c, callbacks->close_include, 2, args);
    gfree(guest_code);
}

// ---- struct vkd3d_shader_compile_info and its chain, guest -> host ----

// The host copies of one compile_info chain, freed together
typedef struct {
    struct vkd3d_shader_compile_info info;
    struct vkd3d_shader_compile_option *options;
    struct vkd3d_shader_hlsl_source_info hlsl;
    struct vkd3d_shader_preprocess_info preprocess;
    struct vkd3d_shader_macro *macros;
    IncludeCallbacks callbacks;
} CompileInfo;

static void free_compile_info(CompileInfo *info) {
    free(info->options);
    free(info->macros);
}

// guest layouts (offsets): compile_info { type 0, next 4, source {code 8, size 12}, source_type 16, target_type 20,
// options 24, option_count 28, log_level 32, source_name 36 }; hlsl_source_info { type 0, next 4, entry_point 8,
// secondary_code {12, 16}, profile 20 }; preprocess_info { type 0, next 4, macros 8, macro_count 12,
// pfn_open_include 16, pfn_close_include 20, include_context 24 }; macro { name 0, value 4 }; option { name 0, value 4 }
static int get_compile_info(CPU *c, uint32_t guest, CompileInfo *out) {
    memset(out, 0, sizeof *out);
    if (rd32(guest) != VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO)
        return 0;
    struct vkd3d_shader_compile_info *info = &out->info;
    info->type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO;
    info->source = get_code(guest + 8);
    info->source_type = rd32(guest + 16);
    info->target_type = rd32(guest + 20);
    info->option_count = rd32(guest + 28);
    info->log_level = rd32(guest + 32);
    info->source_name = gp(rd32(guest + 36));
    if (info->option_count) {
        out->options = calloc(info->option_count, sizeof *out->options);
        for (unsigned k = 0; k < info->option_count; k++) {
            out->options[k].name = rd32(rd32(guest + 24) + 8 * k);
            out->options[k].value = rd32(rd32(guest + 24) + 8 * k + 4);
        }
        info->options = out->options;
    }
    const void **link = &info->next;
    for (uint32_t next = rd32(guest + 4); next; next = rd32(next + 4)) {
        switch (rd32(next)) {
        case VKD3D_SHADER_STRUCTURE_TYPE_HLSL_SOURCE_INFO:
            out->hlsl.type = VKD3D_SHADER_STRUCTURE_TYPE_HLSL_SOURCE_INFO;
            out->hlsl.entry_point = gp(rd32(next + 8));
            out->hlsl.secondary_code = get_code(next + 12);
            out->hlsl.profile = gp(rd32(next + 20));
            *link = &out->hlsl;
            link = &out->hlsl.next;
            break;
        case VKD3D_SHADER_STRUCTURE_TYPE_PREPROCESS_INFO: {
            struct vkd3d_shader_preprocess_info *preprocess = &out->preprocess;
            preprocess->type = VKD3D_SHADER_STRUCTURE_TYPE_PREPROCESS_INFO;
            preprocess->macro_count = rd32(next + 12);
            if (preprocess->macro_count) {
                out->macros = calloc(preprocess->macro_count, sizeof *out->macros);
                for (unsigned k = 0; k < preprocess->macro_count; k++) {
                    out->macros[k].name = gp(rd32(rd32(next + 8) + 8 * k));
                    out->macros[k].value = gp(rd32(rd32(next + 8) + 8 * k + 4));
                }
                preprocess->macros = out->macros;
            }
            out->callbacks = (IncludeCallbacks){ c, rd32(next + 16), rd32(next + 20), rd32(next + 24) };
            if (out->callbacks.open_include)
                preprocess->pfn_open_include = call_open_include;
            if (out->callbacks.close_include)
                preprocess->pfn_close_include = call_close_include;
            preprocess->include_context = &out->callbacks;
            *link = preprocess;
            link = &preprocess->next;
            break;
        }
        default:   // a structure this bridge doesn't convert: compile without it, as an older vkd3d would
            rt_log("[vkd3d] compile_info: structure type %u left out", rd32(next));
            break;
        }
    }
    return 1;
}

// ---- the imports (cdecl) ----

#define VKD3D_ERROR_GUEST VKD3D_ERROR_NOT_IMPLEMENTED

// int vkd3d_shader_compile(const struct vkd3d_shader_compile_info *, struct vkd3d_shader_code *out, char **messages)
static uint32_t compile_or_preprocess(CPU *c, int preprocess) {
    if (ARG(2))
        wr32(ARG(2), 0);
    CompileInfo info;
    if (!vkd3d_ready() || !get_compile_info(c, ARG(0), &info))
        return (uint32_t)VKD3D_ERROR_GUEST;
    struct vkd3d_shader_code code = { 0 };
    char *messages = NULL;
    int result = (preprocess ? vk.preprocess : vk.compile)(&info.info, &code, &messages);
    free_compile_info(&info);
    if (result >= 0)
        put_code(ARG(1), &code);
    put_messages(ARG(2), messages);
    return (uint32_t)result;
}
CSHIM(wined3d_vkd3d_shader_compile) {
    return compile_or_preprocess(c, 0);
}
CSHIM(wined3d_vkd3d_shader_preprocess) {
    return compile_or_preprocess(c, 1);
}

// guest dxbc_desc { tag 0, checksum[4] 4, version 20, size 24, section_count 28, sections 32 }: 36 bytes;
// dxbc_section_desc { tag 0, data {code 4, size 8} }: 12 bytes
#define DXBC_SECTION_SIZE 12
// int vkd3d_shader_parse_dxbc(const struct vkd3d_shader_code *dxbc, uint32_t flags, struct vkd3d_shader_dxbc_desc *,
// char **messages): the sections point into the guest's DXBC, so their data pointers convert back to guest addresses
CSHIM(wined3d_vkd3d_shader_parse_dxbc) {
    if (ARG(3))
        wr32(ARG(3), 0);
    if (!vkd3d_ready())
        return (uint32_t)VKD3D_ERROR_GUEST;
    struct vkd3d_shader_code dxbc = get_code(ARG(0));
    struct vkd3d_shader_dxbc_desc desc;
    char *messages = NULL;
    int result = vk.parse_dxbc(&dxbc, ARG(1), &desc, &messages);
    if (result >= 0) {
        uint32_t guest_desc = ARG(2);
        wr32(guest_desc, desc.tag);
        for (int k = 0; k < 4; k++)
            wr32(guest_desc + 4 + 4 * k, desc.checksum[k]);
        wr32(guest_desc + 20, desc.version);
        wr32(guest_desc + 24, (uint32_t)desc.size);
        wr32(guest_desc + 28, (uint32_t)desc.section_count);
        uint32_t sections = gcalloc((uint32_t)(desc.section_count ? desc.section_count : 1), DXBC_SECTION_SIZE);
        for (size_t k = 0; k < desc.section_count; k++) {
            wr32(sections + DXBC_SECTION_SIZE * k, desc.sections[k].tag);
            wr32(sections + DXBC_SECTION_SIZE * k + 4, hg(desc.sections[k].data.code));
            wr32(sections + DXBC_SECTION_SIZE * k + 8, (uint32_t)desc.sections[k].data.size);
        }
        wr32(guest_desc + 32, sections);
        vk.free_dxbc(&desc);
    }
    put_messages(ARG(3), messages);
    return (uint32_t)result;
}
// void vkd3d_shader_free_dxbc(struct vkd3d_shader_dxbc_desc *): the guest section table parse_dxbc made
CSHIM(wined3d_vkd3d_shader_free_dxbc) {
    if (ARG(0) && rd32(ARG(0) + 32)) {
        gfree(rd32(ARG(0) + 32));
        wr32(ARG(0) + 32, 0);
    }
    return 0;
}
// int vkd3d_shader_serialize_dxbc(size_t section_count, const struct vkd3d_shader_dxbc_section_desc *sections,
// struct vkd3d_shader_code *dxbc, char **messages)
CSHIM(wined3d_vkd3d_shader_serialize_dxbc) {
    if (ARG(3))
        wr32(ARG(3), 0);
    if (!vkd3d_ready())
        return (uint32_t)VKD3D_ERROR_GUEST;
    size_t count = ARG(0);
    struct vkd3d_shader_dxbc_section_desc *sections = calloc(count ? count : 1, sizeof *sections);
    for (size_t k = 0; k < count; k++) {
        sections[k].tag = rd32(ARG(1) + DXBC_SECTION_SIZE * k);
        sections[k].data = get_code(ARG(1) + DXBC_SECTION_SIZE * k + 4);
    }
    struct vkd3d_shader_code dxbc = { 0 };
    char *messages = NULL;
    int result = vk.serialize_dxbc(count, sections, &dxbc, &messages);
    free(sections);
    if (result >= 0)
        put_code(ARG(2), &dxbc);
    put_messages(ARG(3), messages);
    return (uint32_t)result;
}
// the buffers this file gave the guest
CSHIM(wined3d_vkd3d_shader_free_messages) {
    if (ARG(0))
        gfree(ARG(0));
    return 0;
}
CSHIM(wined3d_vkd3d_shader_free_shader_code) {
    if (ARG(0) && rd32(ARG(0))) {
        gfree(rd32(ARG(0)));
        wr32(ARG(0), 0);
    }
    return 0;
}
