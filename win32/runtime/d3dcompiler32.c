// d3dcompiler_43.dll for 32-bit guests, on a native libvkd3d-shader: D3DCompile, D3DPreprocess and D3DReflect.
//
// D3DCompile first looks in a cache of shaders compiled when the app was built (Resources/hlsl_cache.bin, made by
// tools/hlsl_precompile.c from the game's list of compiles), so a compile the list names costs nothing when the game
// runs; anything else compiles here, and the log says so. hlsl_vkd3d.h holds the compile settings and cache keys both
// sides share. D3DReflect reads the shader's own tables (its RDEF chunk, and the signatures through vkd3d) and returns
// an ID3D11ShaderReflection as d3dcompiler_43 lays it out (the June 2010 SDK's structures).
//
// Built only with HLSL_COMPILER = vkd3d (win32.mk). Without it, stubs32.c's d3dcompiler_43 functions fail as before.
//
// RT_HLSL_TRACE=1 logs every compile and reflection. RT_HLSL_RECORD=<file> appends a line to <file> for each compile
// that ran here and whose source (or the same text) is in the game's executable: the line format
// tools/hlsl_precompile.c reads, so a game's list of compiles can be made by playing.
#include "com32.h"
#include "hlsl_vkd3d.h"
#include "tables32.h"
#include <dlfcn.h>
#include <time.h>

#define S_OK 0u
#define E_FAIL 0x80004005u
#define E_INVALIDARG 0x80070057u
#define E_OUTOFMEMORY 0x8007000Eu
#define E_NOTIMPL 0x80004001u
#define COUNT(array) ((int)(sizeof(array) / sizeof *(array)))

// ---- the native library ----

static struct {
    int (*compile)(const struct vkd3d_shader_compile_info *, struct vkd3d_shader_code *, char **);
    int (*preprocess)(const struct vkd3d_shader_compile_info *, struct vkd3d_shader_code *, char **);
    int (*scan)(const struct vkd3d_shader_compile_info *, char **);
    int (*parse_dxbc)(const struct vkd3d_shader_code *, uint32_t, struct vkd3d_shader_dxbc_desc *, char **);
    void (*free_dxbc)(struct vkd3d_shader_dxbc_desc *);
    void (*free_scan_signature_info)(struct vkd3d_shader_scan_signature_info *);
    void (*free_messages)(char *);
    void (*free_shader_code)(struct vkd3d_shader_code *);
    const char *(*get_version)(unsigned int *, unsigned int *);
} vk;
static pthread_once_t vk_once = PTHREAD_ONCE_INIT;
static int trace;

static void load_cache(void);

// libvkd3d-shader.1.dylib from the app's Frameworks, else next to the binary
static void load_vkd3d(void) {
    trace = getenv("RT_HLSL_TRACE") && *getenv("RT_HLSL_TRACE") == '1';
    const char *folders[2] = { "../Frameworks", "." };
    void *library = NULL;
    for (int k = 0; k < 2 && !library; k++) {
        char path[1200];
        snprintf(path, sizeof path, "%s/%s/libvkd3d-shader.1.dylib", rt_exe_dir, folders[k]);
        library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    }
    if (!library) {
        rt_log("[hlsl] no libvkd3d-shader.1.dylib: %s", dlerror());
        return;
    }
    vk.compile = dlsym(library, "vkd3d_shader_compile");
    vk.preprocess = dlsym(library, "vkd3d_shader_preprocess");
    vk.scan = dlsym(library, "vkd3d_shader_scan");
    vk.parse_dxbc = dlsym(library, "vkd3d_shader_parse_dxbc");
    vk.free_dxbc = dlsym(library, "vkd3d_shader_free_dxbc");
    vk.free_scan_signature_info = dlsym(library, "vkd3d_shader_free_scan_signature_info");
    vk.free_messages = dlsym(library, "vkd3d_shader_free_messages");
    vk.free_shader_code = dlsym(library, "vkd3d_shader_free_shader_code");
    vk.get_version = dlsym(library, "vkd3d_shader_get_version");
    if (vk.get_version)
        rt_log("[hlsl] %s", vk.get_version(NULL, NULL));
    load_cache();
}
static int vkd3d_ready(void) {
    pthread_once(&vk_once, load_vkd3d);
    return vk.compile && vk.preprocess && vk.scan && vk.parse_dxbc && vk.free_dxbc && vk.free_scan_signature_info &&
           vk.free_messages && vk.free_shader_code && vk.get_version;
}

static uint32_t hresult_from_vkd3d(int result) {
    switch (result) {
    case VKD3D_OK: return S_OK;
    case VKD3D_ERROR_OUT_OF_MEMORY: return E_OUTOFMEMORY;
    case VKD3D_ERROR_INVALID_ARGUMENT: return E_INVALIDARG;
    case VKD3D_ERROR_NOT_IMPLEMENTED: return E_NOTIMPL;
    default: return E_FAIL;
    }
}

// ---- ID3DBlob (ID3D10Blob): a guest buffer ----

typedef struct {
    ComObj base;
    uint32_t data, size;
} Blob;

static uint32_t blob_GetBufferPointer(CPU *c, ComObj *self, const ComMethod *m) {
    (void)c, (void)m;
    return ((Blob *)self)->data;
}
static uint32_t blob_GetBufferSize(CPU *c, ComObj *self, const ComMethod *m) {
    (void)c, (void)m;
    return ((Blob *)self)->size;
}
static void blob_destroy(ComObj *self) {
    gfree(((Blob *)self)->data);
    free(self);
}
static const ComMethod blob_methods[] = {
    COM_IUNKNOWN,
    { "GetBufferPointer", 1, blob_GetBufferPointer, 0 },
    { "GetBufferSize", 1, blob_GetBufferSize, 0 },
};
static ComClass blob_class = { "ID3DBlob", COUNT(blob_methods), blob_methods, 0, blob_destroy };

// a new blob holding a copy of `data`, written to the guest's ID3DBlob ** (if it gave one)
static void put_blob(uint32_t guest_out, const void *data, size_t size) {
    if (!guest_out)
        return;
    Blob *blob = calloc(1, sizeof *blob);
    blob->size = (uint32_t)size;
    blob->data = gmalloc(blob->size ? blob->size : 1);
    if (size)
        memcpy(G2H(blob->data), data, size);
    wr32(guest_out, com_wrap(&blob->base, &blob_class));
}
// vkd3d's messages as the guest's error blob (NULL when there are none), freeing them
static void put_messages(uint32_t guest_out, char *messages) {
    if (messages && *messages)
        put_blob(guest_out, messages, strlen(messages) + 1);
    if (messages)
        vk.free_messages(messages);
}

// ---- the cache of shaders compiled when the app was built ----

typedef struct {
    uint64_t key;
    uint32_t size;
    const uint8_t *data;
} CacheEntry;
static CacheEntry *cache;
static uint32_t cache_count;

static int compare_entries(const void *a, const void *b) {
    uint64_t x = ((const CacheEntry *)a)->key, y = ((const CacheEntry *)b)->key;
    return x < y ? -1 : x > y;
}
// Resources/hlsl_cache.bin, or next to the binary. Kept for the process's life; the entries point into it.
static void load_cache(void) {
    const char *folders[2] = { "../Resources", "." };
    FILE *file = NULL;
    char path[1200];
    for (int k = 0; k < 2 && !file; k++) {
        snprintf(path, sizeof path, "%s/%s/hlsl_cache.bin", rt_exe_dir, folders[k]);
        file = fopen(path, "rb");
    }
    if (!file)
        return;
    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    uint8_t *bytes = malloc(size > 0 ? (size_t)size : 1);
    size_t read = fread(bytes, 1, (size_t)size, file);
    fclose(file);
    const uint8_t *at = bytes, *end = bytes + read;
    size_t magic_size = strlen(HLSL_CACHE_MAGIC);
    uint32_t version;
    if (read < magic_size + 4 || memcmp(at, HLSL_CACHE_MAGIC, magic_size)) {
        rt_log("[hlsl] %s: not a shader cache", path);
        free(bytes);
        return;
    }
    at += magic_size;
    memcpy(&version, at, 4);
    at += 4;
    const char *built_with = (const char *)at;
    const uint8_t *nul = memchr(at, 0, (size_t)(end - at));
    if (version != HLSL_CACHE_VERSION || !nul || strcmp(built_with, vk.get_version(NULL, NULL))) {
        rt_log("[hlsl] %s: made by another vkd3d or format (%s, version %u); not used", path,
               nul ? built_with : "?", version);
        free(bytes);
        return;
    }
    at = nul + 1;
    uint32_t count = 0;
    if (end - at >= 4)
        memcpy(&count, at, 4);
    at += 4;
    cache = calloc(count ? count : 1, sizeof *cache);
    for (uint32_t k = 0; k < count && end - at >= 12; k++) {
        CacheEntry *entry = &cache[cache_count];
        memcpy(&entry->key, at, 8);
        memcpy(&entry->size, at + 8, 4);
        at += 12;
        if ((size_t)(end - at) < entry->size)
            break;
        entry->data = at;
        at += entry->size;
        cache_count++;
    }
    qsort(cache, cache_count, sizeof *cache, compare_entries);
    rt_log("[hlsl] %u shaders compiled at build time (%s)", cache_count, path);
}
static const CacheEntry *find_cached(uint64_t key) {
    CacheEntry wanted = { key, 0, NULL };
    return cache_count ? bsearch(&wanted, cache, cache_count, sizeof *cache, compare_entries) : NULL;
}

// ---- the guest's D3D_SHADER_MACRO list and ID3DInclude ----

// D3D_SHADER_MACRO { Name, Definition } pairs ending at a NULL Name; host pointers into guest memory
static struct vkd3d_shader_macro *get_macros(uint32_t guest, unsigned *count) {
    *count = 0;
    if (!guest)
        return NULL;
    while (rd32(guest + 8 * *count))
        ++*count;
    struct vkd3d_shader_macro *macros = calloc(*count ? *count : 1, sizeof *macros);
    for (unsigned k = 0; k < *count; k++) {
        macros[k].name = gp(rd32(guest + 8 * k));
        macros[k].value = gp(rd32(guest + 8 * k + 4));
    }
    return macros;
}

typedef struct {
    CPU *c;
    uint32_t include;   // the guest's ID3DInclude *: vtable { Open, Close } (no IUnknown), stdcall
} Include;

// HRESULT Open(this, D3D_INCLUDE_TYPE, LPCSTR file, LPCVOID parent_data, LPCVOID *data, UINT *bytes). The data the
// guest returns stays in guest memory and vkd3d reads it there; parent_data is a pointer vkd3d had from us (the
// source, or an earlier Open's data), so it converts back to the guest's.
static int open_include(const char *filename, bool local, const char *parent_data, void *context,
                        struct vkd3d_shader_code *out) {
    Include *include = context;
    memset(out, 0, sizeof *out);
    uint32_t name = gmalloc((uint32_t)strlen(filename) + 1);
    memcpy(G2H(name), filename, strlen(filename) + 1);
    uint32_t results = gcalloc(2, 4);   // data, bytes
    uint32_t args[6] = { include->include, local ? 0u : 1u, name, hg(parent_data), results, results + 4 };
    uint32_t hr = guest_call(include->c, rd32(rd32(include->include)), 6, args);
    out->code = gp(rd32(results));
    out->size = rd32(results + 4);
    gfree(results);
    gfree(name);
    return (int32_t)hr < 0 ? VKD3D_ERROR : VKD3D_OK;
}
// HRESULT Close(this, LPCVOID data)
static void close_include(const struct vkd3d_shader_code *code, void *context) {
    Include *include = context;
    uint32_t args[2] = { include->include, hg(code->code) };
    guest_call(include->c, rd32(rd32(include->include) + 4), 2, args);
}

// ---- D3DCompile, D3DPreprocess ----

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

// a compile that ran here: one line for tools/hlsl_precompile.c, if the source (or the same bytes) is in the
// executable's image
// ("<source address> <size> <entry> <profile> <flags> <effect flags> [NAME=VALUE ...]")
static void record(uint32_t source, uint32_t size, const char *entry, const char *profile, uint32_t flags,
                   uint32_t effect_flags, const struct vkd3d_shader_macro *macros, unsigned count) {
    const char *path = getenv("RT_HLSL_RECORD");
    if (!path || !*path)
        return;
    if (source < gimage_base || source + size > gimage_base + gimage_size) {
        // a copy (the game built the text elsewhere): the same bytes in the executable will do
        const uint8_t *found = size ? memmem(G2H(gimage_base), gimage_size, G2H(source), size) : NULL;
        if (!found) {
            rt_log("[hlsl] not recorded: %s %s's source isn't in the executable", entry, profile);
            return;
        }
        source = hg(found);
    }
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    FILE *file = fopen(path, "a");
    if (file) {
        fprintf(file, "0x%08x %u %s %s 0x%x 0x%x", source, size, entry, profile, flags, effect_flags);
        for (unsigned k = 0; k < count; k++)
            fprintf(file, " %s=%s", macros[k].name, macros[k].value ? macros[k].value : "");
        fputc('\n', file);
        fclose(file);
    }
    pthread_mutex_unlock(&lock);
}

// HRESULT D3DCompile(LPCVOID src, SIZE_T size, LPCSTR source_name, const D3D_SHADER_MACRO *defines,
//                    ID3DInclude *include, LPCSTR entry, LPCSTR target, UINT flags1, UINT flags2,
//                    ID3DBlob **code, ID3DBlob **errors)
SHIM(d3dcompiler_43_D3DCompile, 11) {
    uint32_t source = ARG(0), size = ARG(1), guest_include = ARG(4), flags = ARG(7), effect_flags = ARG(8);
    const char *entry = STR(5) ? STR(5) : "", *profile = STR(6) ? STR(6) : "";
    if (ARG(9))
        wr32(ARG(9), 0);
    if (ARG(10))
        wr32(ARG(10), 0);
    if (!vkd3d_ready())
        return E_FAIL;
    if (!source || !STR(6))
        return E_INVALIDARG;
    unsigned macro_count;
    struct vkd3d_shader_macro *macros = get_macros(ARG(3), &macro_count);

    // A source that includes files isn't all in the key, so it never comes from the cache
    const char *text = G2H(source);
    int cacheable = !(guest_include && memmem(text, size, "#include", 8));
    uint64_t key = hlsl_key(text, size, entry, profile, flags, effect_flags, macros, macro_count);
    const CacheEntry *cached = cacheable ? find_cached(key) : NULL;
    if (cached) {
        if (trace)
            rt_log("[hlsl] %s %s: compiled at build time", entry, profile);
        put_blob(ARG(9), cached->data, cached->size);
        free(macros);
        return S_OK;
    }

    enum vkd3d_shader_target_type target = hlsl_target(profile);
    if (!target) {
        rt_log("[hlsl] %s %s: effect profiles in DXBC aren't supported", entry, profile);
        free(macros);
        return E_NOTIMPL;
    }
    struct vkd3d_shader_compile_option options[HLSL_MAX_OPTIONS];
    Include include = { c, guest_include };
    struct vkd3d_shader_hlsl_source_info hlsl = {
        .type = VKD3D_SHADER_STRUCTURE_TYPE_HLSL_SOURCE_INFO, .entry_point = entry, .profile = profile
    };
    struct vkd3d_shader_preprocess_info preprocess = {
        .type = VKD3D_SHADER_STRUCTURE_TYPE_PREPROCESS_INFO, .next = &hlsl, .macros = macros,
        .macro_count = macro_count, .pfn_open_include = guest_include ? open_include : NULL,
        .pfn_close_include = guest_include ? close_include : NULL, .include_context = &include
    };
    struct vkd3d_shader_compile_info info = {
        .type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO, .next = &preprocess, .source = { text, size },
        .source_type = VKD3D_SHADER_SOURCE_HLSL, .target_type = target, .options = options,
        .option_count = hlsl_options(flags, effect_flags, options), .log_level = VKD3D_SHADER_LOG_INFO,
        .source_name = STR(2)
    };
    struct vkd3d_shader_code code = { 0 };
    char *messages = NULL;
    double start = now_ms();
    int result = vk.compile(&info, &code, &messages);
    rt_log("[hlsl] %s %s (flags 0x%x): compiled at run time in %.1f ms%s%s", entry, profile, flags,
           now_ms() - start, result ? ", failed: " : "", result && messages ? messages : "");
    if (!result) {
        put_blob(ARG(9), code.code, code.size);
        vk.free_shader_code(&code);
        if (cacheable)
            record(source, size, entry, profile, flags, effect_flags, macros, macro_count);
    }
    put_messages(ARG(10), messages);
    free(macros);
    return hresult_from_vkd3d(result);
}

// HRESULT D3DPreprocess(LPCVOID src, SIZE_T size, LPCSTR source_name, const D3D_SHADER_MACRO *defines,
//                       ID3DInclude *include, ID3DBlob **text, ID3DBlob **errors)
SHIM(d3dcompiler_43_D3DPreprocess, 7) {
    if (ARG(5))
        wr32(ARG(5), 0);
    if (ARG(6))
        wr32(ARG(6), 0);
    if (!vkd3d_ready())
        return E_FAIL;
    if (!ARG(0))
        return E_INVALIDARG;
    unsigned macro_count;
    struct vkd3d_shader_macro *macros = get_macros(ARG(3), &macro_count);
    Include include = { c, ARG(4) };
    struct vkd3d_shader_compile_option option = { VKD3D_SHADER_COMPILE_OPTION_API_VERSION,
                                                  HLSL_VKD3D_API_VERSION };
    struct vkd3d_shader_preprocess_info preprocess = {
        .type = VKD3D_SHADER_STRUCTURE_TYPE_PREPROCESS_INFO, .macros = macros, .macro_count = macro_count,
        .pfn_open_include = ARG(4) ? open_include : NULL, .pfn_close_include = ARG(4) ? close_include : NULL,
        .include_context = &include
    };
    struct vkd3d_shader_compile_info info = {
        .type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO, .next = &preprocess, .source = { PTR(0), ARG(1) },
        .source_type = VKD3D_SHADER_SOURCE_HLSL, .target_type = VKD3D_SHADER_TARGET_NONE, .options = &option,
        .option_count = 1, .log_level = VKD3D_SHADER_LOG_INFO, .source_name = STR(2)
    };
    struct vkd3d_shader_code code = { 0 };
    char *messages = NULL;
    int result = vk.preprocess(&info, &code, &messages);
    if (trace || result)
        rt_log("[hlsl] preprocess %s: %d", STR(2) ? STR(2) : "", result);
    if (!result) {
        put_blob(ARG(5), code.code, code.size);
        vk.free_shader_code(&code);
    }
    put_messages(ARG(6), messages);
    free(macros);
    return hresult_from_vkd3d(result);
}

// ---- D3DReflect: ID3D11ShaderReflection over the shader's own tables ----
//
// The shader is copied into guest memory once, so every name and default value the descriptions point at is a guest
// address inside that copy; only the signatures' semantic names (from vkd3d) are copied out one by one.

#define TAG(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

typedef struct Reflection Reflection;
typedef struct {
    ComObj base;
    Reflection *owner;
    int buffer, variable;   // indices (-1: the "null" object an index out of range gets)
} Part;   // an ID3D11ShaderReflectionConstantBuffer or ID3D11ShaderReflectionVariable

typedef struct {
    uint32_t name;   // guest string
    uint32_t semantic_index, register_index, sysval, component_type, mask, used_mask, stream;
} Parameter;

struct Reflection {
    ComObj base;
    uint32_t dxbc;   // the guest copy
    const uint8_t *rdef;   // its RDEF chunk (host view), or NULL
    uint32_t rdef_guest, rdef_size;
    uint32_t version, creator, flags;
    uint32_t buffer_count, buffers_offset, binding_count, bindings_offset, binding_size, variable_size;
    Parameter *inputs, *outputs;
    uint32_t input_count, output_count;
    uint32_t strings;   // guest block holding the semantic names
    Part ***buffers;   // per constant buffer: [k][0] the buffer, [k][1..] its variables (each made on first use)
    Part *null_buffer, *null_variable;
};

static uint32_t rdef_u32(const Reflection *r, uint32_t offset) {
    uint32_t value = 0;
    if (r->rdef && offset + 4 <= r->rdef_size)
        memcpy(&value, r->rdef + offset, 4);
    return value;
}
static uint32_t rdef_string(const Reflection *r, uint32_t offset) {   // a guest pointer to a name in the RDEF chunk
    return r->rdef && offset < r->rdef_size ? r->rdef_guest + offset : 0;
}

static ComClass buffer_class, variable_class;

static Part *new_part(Reflection *owner, int buffer, int variable, const ComClass *cls) {
    Part *part = calloc(1, sizeof *part);
    part->owner = owner;
    part->buffer = buffer;
    part->variable = variable;
    com_wrap(&part->base, cls);
    return part;
}
static uint32_t buffer_variable_count(const Reflection *r, int buffer) {
    return rdef_u32(r, r->buffers_offset + 24 * (uint32_t)buffer + 4);
}
static Part *get_buffer(Reflection *r, uint32_t index) {
    if (index >= r->buffer_count)
        return r->null_buffer;
    if (!r->buffers[index]) {
        uint32_t count = buffer_variable_count(r, (int)index);
        r->buffers[index] = calloc(count + 1, sizeof(Part *));
        r->buffers[index][0] = new_part(r, (int)index, -1, &buffer_class);
    }
    return r->buffers[index][0];
}
static Part *get_variable(Reflection *r, int buffer, uint32_t index) {
    if (buffer < 0 || index >= buffer_variable_count(r, buffer))
        return r->null_variable;
    get_buffer(r, (uint32_t)buffer);
    Part **slot = &r->buffers[buffer][1 + index];
    if (!*slot)
        *slot = new_part(r, buffer, (int)index, &variable_class);
    return *slot;
}

// ID3D11ShaderReflectionConstantBuffer (no IUnknown)
// GetDesc(D3D11_SHADER_BUFFER_DESC *): { Name, Type, Variables, Size, uFlags }
static uint32_t buffer_GetDesc(CPU *c, ComObj *self, const ComMethod *m) {
    (void)m;
    Part *part = (Part *)self;
    Reflection *r = part->owner;
    if (part->buffer < 0 || !M(1))
        return E_FAIL;
    uint32_t at = r->buffers_offset + 24 * (uint32_t)part->buffer;
    wr32(M(1), rdef_string(r, rdef_u32(r, at)));
    wr32(M(1) + 4, rdef_u32(r, at + 20));
    wr32(M(1) + 8, rdef_u32(r, at + 4));
    wr32(M(1) + 12, rdef_u32(r, at + 12));
    wr32(M(1) + 16, rdef_u32(r, at + 16));
    return S_OK;
}
static uint32_t buffer_GetVariableByIndex(CPU *c, ComObj *self, const ComMethod *m) {
    (void)m;
    Part *part = (Part *)self;
    return get_variable(part->owner, part->buffer, M(1))->base.guest;
}
static uint32_t buffer_GetVariableByName(CPU *c, ComObj *self, const ComMethod *m) {
    (void)m;
    Part *part = (Part *)self;
    Reflection *r = part->owner;
    const char *name = gp(M(1));
    if (part->buffer >= 0 && name) {
        uint32_t variables = rdef_u32(r, r->buffers_offset + 24 * (uint32_t)part->buffer + 8);
        for (uint32_t k = 0; k < buffer_variable_count(r, part->buffer); k++) {
            uint32_t at = rdef_u32(r, variables + r->variable_size * k);
            if (at < r->rdef_size && !strcmp((const char *)r->rdef + at, name))
                return get_variable(r, part->buffer, k)->base.guest;
        }
    }
    return r->null_variable->base.guest;
}
static const ComMethod buffer_methods[] = {
    { "GetDesc", 2, buffer_GetDesc, E_FAIL },
    { "GetVariableByIndex", 2, buffer_GetVariableByIndex, 0 },
    { "GetVariableByName", 2, buffer_GetVariableByName, 0 },
};
static ComClass buffer_class = { "ID3D11ShaderReflectionConstantBuffer", COUNT(buffer_methods), buffer_methods, 0,
                                 NULL };

// ID3D11ShaderReflectionVariable (no IUnknown)
// GetDesc(D3D11_SHADER_VARIABLE_DESC *): { Name, StartOffset, Size, uFlags, DefaultValue, StartTexture, TextureSize,
// StartSampler, SamplerSize }. Shader model 4 variables have no texture or sampler fields: -1 / 0 as d3dcompiler gives.
static uint32_t variable_GetDesc(CPU *c, ComObj *self, const ComMethod *m) {
    (void)m;
    Part *part = (Part *)self;
    Reflection *r = part->owner;
    if (part->variable < 0 || !M(1))
        return E_FAIL;
    uint32_t variables = rdef_u32(r, r->buffers_offset + 24 * (uint32_t)part->buffer + 8);
    uint32_t at = variables + r->variable_size * (uint32_t)part->variable;
    uint32_t default_value = rdef_u32(r, at + 20);
    wr32(M(1), rdef_string(r, rdef_u32(r, at)));
    wr32(M(1) + 4, rdef_u32(r, at + 4));
    wr32(M(1) + 8, rdef_u32(r, at + 8));
    wr32(M(1) + 12, rdef_u32(r, at + 12));
    wr32(M(1) + 16, default_value ? rdef_string(r, default_value) : 0);
    int extended = r->variable_size >= 40;
    wr32(M(1) + 20, extended ? rdef_u32(r, at + 24) : 0xFFFFFFFFu);
    wr32(M(1) + 24, extended ? rdef_u32(r, at + 28) : 0);
    wr32(M(1) + 28, extended ? rdef_u32(r, at + 32) : 0xFFFFFFFFu);
    wr32(M(1) + 32, extended ? rdef_u32(r, at + 36) : 0);
    return S_OK;
}
static uint32_t variable_GetBuffer(CPU *c, ComObj *self, const ComMethod *m) {
    (void)c, (void)m;
    Part *part = (Part *)self;
    return part->buffer < 0 ? part->owner->null_buffer->base.guest
                            : get_buffer(part->owner, (uint32_t)part->buffer)->base.guest;
}
static const ComMethod variable_methods[] = {
    { "GetDesc", 2, variable_GetDesc, E_FAIL },
    { "GetType", 1, NULL, 0 },   // not needed yet: logged once if a game asks
    { "GetBuffer", 1, variable_GetBuffer, 0 },
    { "GetInterfaceSlot", 2, NULL, 0xFFFFFFFFu },
};
static ComClass variable_class = { "ID3D11ShaderReflectionVariable", COUNT(variable_methods), variable_methods, 0,
                                   NULL };

// ID3D11ShaderReflection
// GetDesc(D3D11_SHADER_DESC *): 38 UINTs (152 bytes). Filled: Version, Creator, Flags and the five counts; the
// instruction statistics (the STAT chunk) are left 0.
static uint32_t reflection_GetDesc(CPU *c, ComObj *self, const ComMethod *m) {
    (void)m;
    Reflection *r = (Reflection *)self;
    if (!M(1))
        return E_FAIL;
    memset(G2H(M(1)), 0, 152);
    wr32(M(1), r->version);
    wr32(M(1) + 4, r->creator);
    wr32(M(1) + 8, r->flags);
    wr32(M(1) + 12, r->buffer_count);
    wr32(M(1) + 16, r->binding_count);
    wr32(M(1) + 20, r->input_count);
    wr32(M(1) + 24, r->output_count);
    return S_OK;
}
static uint32_t reflection_GetConstantBufferByIndex(CPU *c, ComObj *self, const ComMethod *m) {
    (void)m;
    return get_buffer((Reflection *)self, M(1))->base.guest;
}
static uint32_t reflection_GetConstantBufferByName(CPU *c, ComObj *self, const ComMethod *m) {
    (void)m;
    Reflection *r = (Reflection *)self;
    const char *name = gp(M(1));
    for (uint32_t k = 0; name && k < r->buffer_count; k++) {
        uint32_t at = rdef_u32(r, r->buffers_offset + 24 * k);
        if (at < r->rdef_size && !strcmp((const char *)r->rdef + at, name))
            return get_buffer(r, k)->base.guest;
    }
    return r->null_buffer->base.guest;
}
// D3D11_SHADER_INPUT_BIND_DESC { Name, Type, BindPoint, BindCount, uFlags, ReturnType, Dimension, NumSamples }
static void put_binding(Reflection *r, uint32_t index, uint32_t out) {
    uint32_t at = r->bindings_offset + r->binding_size * index;
    wr32(out, rdef_string(r, rdef_u32(r, at)));
    wr32(out + 4, rdef_u32(r, at + 4));
    wr32(out + 8, rdef_u32(r, at + 20));
    wr32(out + 12, rdef_u32(r, at + 24));
    wr32(out + 16, rdef_u32(r, at + 28));
    wr32(out + 20, rdef_u32(r, at + 8));
    wr32(out + 24, rdef_u32(r, at + 12));
    wr32(out + 28, rdef_u32(r, at + 16));
}
static uint32_t reflection_GetResourceBindingDesc(CPU *c, ComObj *self, const ComMethod *m) {
    (void)m;
    Reflection *r = (Reflection *)self;
    if (!M(2) || M(1) >= r->binding_count)
        return E_INVALIDARG;
    put_binding(r, M(1), M(2));
    return S_OK;
}
static uint32_t reflection_GetResourceBindingDescByName(CPU *c, ComObj *self, const ComMethod *m) {
    (void)m;
    Reflection *r = (Reflection *)self;
    const char *name = gp(M(1));
    for (uint32_t k = 0; name && M(2) && k < r->binding_count; k++) {
        uint32_t at = rdef_u32(r, r->bindings_offset + r->binding_size * k);
        if (at < r->rdef_size && !strcmp((const char *)r->rdef + at, name)) {
            put_binding(r, k, M(2));
            return S_OK;
        }
    }
    return E_INVALIDARG;
}
// D3D11_SIGNATURE_PARAMETER_DESC as the June 2010 SDK has it (28 bytes: no MinPrecision): { SemanticName,
// SemanticIndex, Register, SystemValueType, ComponentType, BYTE Mask, BYTE ReadWriteMask, Stream }. For outputs the
// bytecode's ReadWriteMask is the components never written, which vkd3d gives inverted.
static uint32_t put_parameter(const Parameter *list, uint32_t count, uint32_t index, uint32_t out, int output) {
    if (!out || index >= count)
        return E_INVALIDARG;
    const Parameter *p = &list[index];
    wr32(out, p->name);
    wr32(out + 4, p->semantic_index);
    wr32(out + 8, p->register_index);
    wr32(out + 12, p->sysval);
    wr32(out + 16, p->component_type);
    wr8(out + 20, (uint8_t)p->mask);
    wr8(out + 21, (uint8_t)(output ? 0xF ^ p->used_mask : p->used_mask));
    wr16(out + 22, 0);
    wr32(out + 24, p->stream);
    return S_OK;
}
static uint32_t reflection_GetInputParameterDesc(CPU *c, ComObj *self, const ComMethod *m) {
    (void)m;
    Reflection *r = (Reflection *)self;
    return put_parameter(r->inputs, r->input_count, M(1), M(2), 0);
}
static uint32_t reflection_GetOutputParameterDesc(CPU *c, ComObj *self, const ComMethod *m) {
    (void)m;
    Reflection *r = (Reflection *)self;
    return put_parameter(r->outputs, r->output_count, M(1), M(2), 1);
}
static void reflection_destroy(ComObj *self) {
    Reflection *r = (Reflection *)self;
    for (uint32_t k = 0; k < r->buffer_count; k++) {
        if (!r->buffers[k])
            continue;
        uint32_t count = buffer_variable_count(r, (int)k);
        for (uint32_t v = 0; v <= count; v++)
            if (r->buffers[k][v]) {
                com_unwrap_free(&r->buffers[k][v]->base);
                free(r->buffers[k][v]);
            }
        free(r->buffers[k]);
    }
    free(r->buffers);
    com_unwrap_free(&r->null_buffer->base);
    com_unwrap_free(&r->null_variable->base);
    free(r->null_buffer);
    free(r->null_variable);
    free(r->inputs);
    free(r->outputs);
    gfree(r->strings);
    gfree(r->dxbc);
    free(r);
}
static const ComMethod reflection_methods[] = {
    COM_IUNKNOWN,
    { "GetDesc", 2, reflection_GetDesc, E_FAIL },
    { "GetConstantBufferByIndex", 2, reflection_GetConstantBufferByIndex, 0 },
    { "GetConstantBufferByName", 2, reflection_GetConstantBufferByName, 0 },
    { "GetResourceBindingDesc", 3, reflection_GetResourceBindingDesc, E_INVALIDARG },
    { "GetInputParameterDesc", 3, reflection_GetInputParameterDesc, E_INVALIDARG },
    { "GetOutputParameterDesc", 3, reflection_GetOutputParameterDesc, E_INVALIDARG },
    // the rest aren't needed yet: each logs once if a game calls it
    { "GetPatchConstantParameterDesc", 3, NULL, E_INVALIDARG },
    { "GetVariableByName", 2, NULL, 0 },
    { "GetResourceBindingDescByName", 3, reflection_GetResourceBindingDescByName, E_INVALIDARG },
    { "GetMovInstructionCount", 1, NULL, 0 },
    { "GetMovcInstructionCount", 1, NULL, 0 },
    { "GetConversionInstructionCount", 1, NULL, 0 },
    { "GetBitwiseInstructionCount", 1, NULL, 0 },
    { "GetGSInputPrimitive", 1, NULL, 0 },
    { "IsSampleFrequencyShader", 1, NULL, 0 },
    { "GetNumInterfaceSlots", 1, NULL, 0 },
    { "GetMinFeatureLevel", 2, NULL, E_NOTIMPL },
};
static ComClass reflection_class = { "ID3D11ShaderReflection", COUNT(reflection_methods), reflection_methods, 0,
                                     reflection_destroy };

// the signature elements as Parameters, their names copied to the guest block at *strings
static Parameter *get_parameters(const struct vkd3d_shader_signature *signature, uint8_t *strings_host,
                                 uint32_t strings_guest, size_t *used) {
    Parameter *list = calloc(signature->element_count ? signature->element_count : 1, sizeof *list);
    for (unsigned k = 0; k < signature->element_count; k++) {
        const struct vkd3d_shader_signature_element *e = &signature->elements[k];
        size_t length = strlen(e->semantic_name) + 1;
        memcpy(strings_host + *used, e->semantic_name, length);
        list[k] = (Parameter){ strings_guest + (uint32_t)*used, e->semantic_index, e->register_index,
                               e->sysval_semantic, e->component_type, e->mask, e->used_mask, e->stream_index };
        *used += length;
    }
    return list;
}
static size_t names_size(const struct vkd3d_shader_signature *signature) {
    size_t size = 0;
    for (unsigned k = 0; k < signature->element_count; k++)
        size += strlen(signature->elements[k].semantic_name) + 1;
    return size;
}

// the RDEF header: { buffer count, buffers offset, binding count, bindings offset, minor, major, type (u16), flags,
// creator offset } and, from shader model 5, an "RD11" block with the record sizes
static int read_rdef(Reflection *r) {
    r->binding_size = 32;
    r->variable_size = 24;
    if (!r->rdef)
        return 1;
    if (r->rdef_size < 28)
        return 0;
    r->buffer_count = rdef_u32(r, 0);
    r->buffers_offset = rdef_u32(r, 4);
    r->binding_count = rdef_u32(r, 8);
    r->bindings_offset = rdef_u32(r, 12);
    r->flags = rdef_u32(r, 20);
    r->creator = rdef_string(r, rdef_u32(r, 24));
    if (r->rdef[17] >= 5) {
        uint32_t magic = rdef_u32(r, 28);
        if (magic != TAG('R', 'D', '1', '1') && magic != TAG('1', '1', 'D', 'R'))
            return 0;
        r->binding_size = rdef_u32(r, 40);
        r->variable_size = rdef_u32(r, 44);
        if ((r->binding_size != 32 && r->binding_size != 40) || r->variable_size != 40)
            return 0;
    }
    return r->buffers_offset + 24ull * r->buffer_count <= r->rdef_size &&
           r->bindings_offset + (uint64_t)r->binding_size * r->binding_count <= r->rdef_size;
}

// HRESULT D3DReflect(LPCVOID data, SIZE_T size, REFIID, void **reflector)
SHIM(d3dcompiler_43_D3DReflect, 4) {
    if (ARG(3))
        wr32(ARG(3), 0);
    if (!vkd3d_ready())
        return E_FAIL;
    if (!ARG(0) || !ARG(1) || !ARG(3))
        return E_INVALIDARG;

    Reflection *r = calloc(1, sizeof *r);
    r->dxbc = gmalloc(ARG(1));
    memcpy(G2H(r->dxbc), PTR(0), ARG(1));
    struct vkd3d_shader_code dxbc = { G2H(r->dxbc), ARG(1) };
    struct vkd3d_shader_dxbc_desc desc;
    struct vkd3d_shader_scan_signature_info signatures = { .type =
                                                               VKD3D_SHADER_STRUCTURE_TYPE_SCAN_SIGNATURE_INFO };
    struct vkd3d_shader_compile_info info = { .type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO, .next = &signatures,
                                              .source = dxbc, .source_type = VKD3D_SHADER_SOURCE_DXBC_TPF };
    int result = vk.scan(&info, NULL);
    if (result || vk.parse_dxbc(&dxbc, 0, &desc, NULL)) {
        if (!result)
            vk.free_scan_signature_info(&signatures);
        rt_log("[hlsl] D3DReflect: not a shader vkd3d can read (%d)", result);
        gfree(r->dxbc);
        free(r);
        return E_INVALIDARG;
    }
    for (size_t k = 0; k < desc.section_count; k++) {
        const struct vkd3d_shader_dxbc_section_desc *section = &desc.sections[k];
        if (section->tag == TAG('R', 'D', 'E', 'F') && !r->rdef) {
            r->rdef = section->data.code;
            r->rdef_guest = hg(section->data.code);
            r->rdef_size = (uint32_t)section->data.size;
        } else if ((section->tag == TAG('S', 'H', 'D', 'R') || section->tag == TAG('S', 'H', 'E', 'X')) &&
                   section->data.size >= 4)
            memcpy(&r->version, section->data.code, 4);
    }
    vk.free_dxbc(&desc);
    if (!read_rdef(r)) {
        rt_log("[hlsl] D3DReflect: an RDEF chunk this reader doesn't know");
        vk.free_scan_signature_info(&signatures);
        gfree(r->dxbc);
        free(r);
        return E_INVALIDARG;
    }

    size_t used = 0, size = names_size(&signatures.input) + names_size(&signatures.output);
    r->strings = gmalloc((uint32_t)(size ? size : 1));
    r->inputs = get_parameters(&signatures.input, G2H(r->strings), r->strings, &used);
    r->outputs = get_parameters(&signatures.output, G2H(r->strings), r->strings, &used);
    r->input_count = signatures.input.element_count;
    r->output_count = signatures.output.element_count;
    vk.free_scan_signature_info(&signatures);

    r->buffers = calloc(r->buffer_count ? r->buffer_count : 1, sizeof *r->buffers);
    r->null_buffer = calloc(1, sizeof(Part));
    *r->null_buffer = (Part){ .owner = r, .buffer = -1, .variable = -1 };
    com_wrap(&r->null_buffer->base, &buffer_class);
    r->null_variable = calloc(1, sizeof(Part));
    *r->null_variable = (Part){ .owner = r, .buffer = -1, .variable = -1 };
    com_wrap(&r->null_variable->base, &variable_class);

    if (trace)
        rt_log("[hlsl] D3DReflect: version 0x%x, %u buffers, %u bindings, %u inputs, %u outputs", r->version,
               r->buffer_count, r->binding_count, r->input_count, r->output_count);
    wr32(ARG(3), com_wrap(&r->base, &reflection_class));
    return S_OK;
}
