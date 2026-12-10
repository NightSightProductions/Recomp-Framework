// D3DX's compiled-shader buffers use the normal stdcall COM ABI.
#include "com32.h"
#include <vkd3d_shader.h>
#include <sys/stat.h>

typedef struct { ComObj base; uint32_t data, size; } ShaderBuffer;
static uint32_t buffer_pointer(CPU *c, ComObj *o, const ComMethod *m) { return ((ShaderBuffer *)o)->data; }
static uint32_t buffer_size(CPU *c, ComObj *o, const ComMethod *m) { return ((ShaderBuffer *)o)->size; }
static void buffer_destroy(ComObj *o) { gfree(((ShaderBuffer *)o)->data); free(o); }
static const ComMethod buffer_methods[] = {
    COM_IUNKNOWN, {"GetBufferPointer", 1, buffer_pointer, 0}, {"GetBufferSize", 1, buffer_size, 0}
};
static ComClass buffer_class = {"ID3DXBuffer", 5, buffer_methods, 0, buffer_destroy};
static uint32_t make_buffer(const void *data, size_t size) {
    ShaderBuffer *b = calloc(1, sizeof *b);
    b->data = gmalloc((uint32_t)size); b->size = (uint32_t)size;
    memcpy(G2H(b->data), data, size); return com_wrap(&b->base, &buffer_class);
}
SHIM(d3dx9_43_D3DXCompileShader, 10) {
    if (ARG(7)) wr32(ARG(7), 0);
    if (ARG(8)) wr32(ARG(8), 0);
    if (ARG(9)) wr32(ARG(9), 0);
    if (!ARG(0) || !ARG(5) || !ARG(7)) return 0x80070057u;
    if (ARG(2) || ARG(3) || ARG(9)) {
        rt_log("[d3dx9] macro/include/constant-table compilation not implemented"); return 0x80004001u;
    }
    struct vkd3d_shader_hlsl_source_info hlsl = {
        .type = VKD3D_SHADER_STRUCTURE_TYPE_HLSL_SOURCE_INFO,
        .entry_point = STR(4), .profile = STR(5),
    };
    struct vkd3d_shader_compile_info info = {
        .type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO, .next = &hlsl,
        .source = {PTR(0), ARG(1)}, .source_type = VKD3D_SHADER_SOURCE_HLSL,
        .target_type = VKD3D_SHADER_TARGET_D3D_BYTECODE,
        .log_level = VKD3D_SHADER_LOG_WARNING,
    };
    struct vkd3d_shader_code code = {0}; char *messages = NULL;
    {   // RT_DUMP_SHADERS=1: keep the HLSL source and the compiled bytecode for offline inspection
        static int on = -1; if (on < 0) on = getenv("RT_DUMP_SHADERS") != NULL;
        if (on) {
            static int seq;
            char dir[1200], f[1300];
            snprintf(dir, sizeof dir, "%s/shaders", rt_data_dir); mkdir(dir, 0755);
            snprintf(f, sizeof f, "%s/hlsl_%03d_%s_%s.txt", dir, seq++, STR(4), STR(5));
            FILE *o = fopen(f, "wb");
            if (o) { fwrite(PTR(0), 1, ARG(1), o); fclose(o); rt_log("[d3dx9] HLSL source -> %s", f); }
        }
    }
    int result = vkd3d_shader_compile(&info, &code, &messages);
    if (messages && *messages) {
        rt_log("[d3dx9] %s", messages);
        if (ARG(8)) wr32(ARG(8), make_buffer(messages, strlen(messages) + 1));
    }
    if (result >= 0) wr32(ARG(7), make_buffer(code.code, code.size));
    rt_log("[d3dx9] compiled %s %s: %d (%zu bytes)", STR(4), STR(5), result, code.size);
    vkd3d_shader_free_shader_code(&code); vkd3d_shader_free_messages(messages);
    return result < 0 ? 0x80004005u : 0;
}
