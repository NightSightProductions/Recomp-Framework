// hlsl_precompile: compiles a game's HLSL shaders when the app is built, into the cache d3dcompiler32.c reads
// (Resources/hlsl_cache.bin), so the game's D3DCompile calls cost nothing when it runs.
//
//   hlsl_precompile <libvkd3d-shader.dylib> <game.exe> <list> <out>
//
// The list has one compile per line, as the runtime's RT_HLSL_RECORD writes them (# starts a comment):
//   <source address> <source size> <entry> <profile> <flags> <effect flags> [NAME=VALUE ...]
// The source is read from the executable at that address, so the list holds no game code. The compile settings and
// keys come from runtime/hlsl_vkd3d.h, the same as the runtime's. A compile that fails stops the build.
#include "../runtime/hlsl_vkd3d.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>

static int (*vk_compile)(const struct vkd3d_shader_compile_info *, struct vkd3d_shader_code *, char **);
static void (*vk_free_messages)(char *);
static void (*vk_free_shader_code)(struct vkd3d_shader_code *);
static const char *(*vk_get_version)(unsigned int *, unsigned int *);

static uint8_t *read_file(const char *path, size_t *size) {
    FILE *file = fopen(path, "rb");
    if (!file)
        return NULL;
    fseek(file, 0, SEEK_END);
    long length = ftell(file);
    fseek(file, 0, SEEK_SET);
    uint8_t *bytes = malloc(length > 0 ? (size_t)length + 1 : 1);
    *size = fread(bytes, 1, (size_t)length, file);
    bytes[*size] = 0;
    fclose(file);
    return bytes;
}
static uint32_t u32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

// The bytes at a virtual address of a 32-bit PE image, if `size` of them are in one section's file data
static const uint8_t *image_bytes(const uint8_t *image, size_t image_size, uint32_t address, uint32_t size) {
    if (image_size < 0x40 || image[0] != 'M' || image[1] != 'Z')
        return NULL;
    uint32_t nt = u32(image + 0x3c);
    if (nt + 0x18 + 0x60 > image_size || u32(image + nt) != 0x00004550)   // "PE\0\0"
        return NULL;
    unsigned sections = image[nt + 6] | image[nt + 7] << 8;
    unsigned optional_size = image[nt + 0x14] | image[nt + 0x15] << 8;
    uint32_t base = u32(image + nt + 0x18 + 0x1c);
    const uint8_t *table = image + nt + 0x18 + optional_size;
    for (unsigned k = 0; k < sections; k++) {
        const uint8_t *section = table + 40 * k;
        if ((size_t)(section + 40 - image) > image_size)
            return NULL;
        uint32_t start = base + u32(section + 12), raw_size = u32(section + 16), raw = u32(section + 20);
        if (address >= start && (uint64_t)address + size <= (uint64_t)start + raw_size &&
            (uint64_t)raw + (address - start) + size <= image_size)
            return image + raw + (address - start);
    }
    return NULL;
}

typedef struct {
    uint64_t key;
    struct vkd3d_shader_code code;
} Entry;

int main(int argc, char **argv) {
    if (argc != 5) {
        fprintf(stderr, "usage: hlsl_precompile <libvkd3d-shader.dylib> <game.exe> <list> <out>\n");
        return 2;
    }
    void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        fprintf(stderr, "hlsl_precompile: %s\n", dlerror());
        return 1;
    }
    vk_compile = dlsym(library, "vkd3d_shader_compile");
    vk_free_messages = dlsym(library, "vkd3d_shader_free_messages");
    vk_free_shader_code = dlsym(library, "vkd3d_shader_free_shader_code");
    vk_get_version = dlsym(library, "vkd3d_shader_get_version");
    if (!vk_compile || !vk_free_messages || !vk_free_shader_code || !vk_get_version) {
        fprintf(stderr, "hlsl_precompile: %s isn't libvkd3d-shader\n", argv[1]);
        return 1;
    }
    size_t image_size, list_size;
    uint8_t *image = read_file(argv[2], &image_size);
    char *list = (char *)read_file(argv[3], &list_size);
    if (!image || !list) {
        fprintf(stderr, "hlsl_precompile: can't read %s\n", image ? argv[3] : argv[2]);
        return 1;
    }

    Entry *entries = NULL;
    unsigned count = 0, line_number = 0;
    for (char *line = strtok(list, "\n"); line; line = strtok(NULL, "\n")) {
        line_number++;
        char *comment = strchr(line, '#');
        if (comment)
            *comment = 0;
        char *words[64];
        int word_count = 0;
        for (char *save = NULL, *word = strtok_r(line, " \t\r", &save); word && word_count < 64;
             word = strtok_r(NULL, " \t\r", &save))
            words[word_count++] = word;
        if (!word_count)
            continue;
        if (word_count < 6) {
            fprintf(stderr, "%s:%u: expected <address> <size> <entry> <profile> <flags> <effect flags>\n", argv[3],
                    line_number);
            return 1;
        }
        uint32_t address = (uint32_t)strtoul(words[0], NULL, 0), size = (uint32_t)strtoul(words[1], NULL, 0);
        const char *entry = words[2], *profile = words[3];
        uint32_t flags = (uint32_t)strtoul(words[4], NULL, 0), effect_flags = (uint32_t)strtoul(words[5], NULL, 0);
        struct vkd3d_shader_macro macros[58];
        unsigned macro_count = 0;
        for (int k = 6; k < word_count; k++) {
            char *equals = strchr(words[k], '=');
            if (equals)
                *equals = 0;
            macros[macro_count++] = (struct vkd3d_shader_macro){ words[k], equals ? equals + 1 : "" };
        }
        const uint8_t *source = image_bytes(image, image_size, address, size);
        enum vkd3d_shader_target_type target = hlsl_target(profile);
        if (!source || !target) {
            fprintf(stderr, "%s:%u: %s\n", argv[3], line_number,
                    source ? "effect profiles in DXBC aren't supported" : "the source isn't in the executable");
            return 1;
        }

        struct vkd3d_shader_compile_option options[HLSL_MAX_OPTIONS];
        struct vkd3d_shader_hlsl_source_info hlsl = {
            .type = VKD3D_SHADER_STRUCTURE_TYPE_HLSL_SOURCE_INFO, .entry_point = entry, .profile = profile
        };
        struct vkd3d_shader_preprocess_info preprocess = { .type = VKD3D_SHADER_STRUCTURE_TYPE_PREPROCESS_INFO,
                                                           .next = &hlsl, .macros = macros,
                                                           .macro_count = macro_count };
        struct vkd3d_shader_compile_info info = {
            .type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO, .next = &preprocess, .source = { source, size },
            .source_type = VKD3D_SHADER_SOURCE_HLSL, .target_type = target, .options = options,
            .option_count = hlsl_options(flags, effect_flags, options), .log_level = VKD3D_SHADER_LOG_INFO
        };
        struct vkd3d_shader_code code = { 0 };
        char *messages = NULL;
        int result = vk_compile(&info, &code, &messages);
        if (result) {
            fprintf(stderr, "%s:%u: %s %s failed (%d)\n%s", argv[3], line_number, entry, profile, result,
                    messages ? messages : "");
            return 1;
        }
        vk_free_messages(messages);
        entries = realloc(entries, (count + 1) * sizeof *entries);
        entries[count++] = (Entry){ hlsl_key(source, size, entry, profile, flags, effect_flags, macros, macro_count),
                                    code };
    }

    FILE *out = fopen(argv[4], "wb");
    if (!out) {
        fprintf(stderr, "hlsl_precompile: can't write %s\n", argv[4]);
        return 1;
    }
    uint32_t version = HLSL_CACHE_VERSION;
    const char *built_with = vk_get_version(NULL, NULL);
    fwrite(HLSL_CACHE_MAGIC, 1, strlen(HLSL_CACHE_MAGIC), out);
    fwrite(&version, 4, 1, out);
    fwrite(built_with, 1, strlen(built_with) + 1, out);
    fwrite(&count, 4, 1, out);
    for (unsigned k = 0; k < count; k++) {
        uint32_t size = (uint32_t)entries[k].code.size;
        fwrite(&entries[k].key, 8, 1, out);
        fwrite(&size, 4, 1, out);
        fwrite(entries[k].code.code, 1, size, out);
        vk_free_shader_code(&entries[k].code);
    }
    fclose(out);
    printf("hlsl_precompile: %u shaders (%s) -> %s\n", count, built_with, argv[4]);
    return 0;
}
