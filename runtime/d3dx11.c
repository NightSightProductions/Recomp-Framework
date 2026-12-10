// d3dx11_43: the handful of D3DX11 helpers games import directly. The image helpers decode the container
// header and (for uncompressed/BC images) the pixel data, then create the texture through the game's real
// D3D11 device (the translated DXVK module, reached through its vtable).
#include "rt.h"
#include <string.h>

extern void *rt_heap_alloc(size_t n, int zero);
extern void rt_heap_free(void *p);

static uint32_t rd32le(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint16_t rd16le(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

// One parsed image: everything needed to create a texture and point at its mip 0.
typedef struct {
    uint32_t width, height, mips, format, depth;
    uint32_t data_offset;   // bytes from the source to mip 0's pixels
    uint32_t row_pitch;     // bytes per row (or per block row) of mip 0
    uint32_t mip0_size;
    int compressed, bottom_up, decodable;
} ImgDesc;

// DXGI formats: BC1_UNORM 71, BC2 74, BC3 77, B5G6R5 85, B8G8R8A8 87, B8G8R8X8 88, R8G8B8A8 28.
static int bc_block_bytes(uint32_t fmt) {
    switch (fmt) { case 70: case 71: case 72: return 8; case 74: case 75: case 77: case 78: case 79: case 80: case 81: case 82: case 83: case 84: return 16; default: return 16; }
}

static int parse_dds(const uint8_t *p, size_t n, ImgDesc *d) {
    if (n < 128 || memcmp(p, "DDS ", 4)) return 0;
    d->height = rd32le(p + 12); d->width = rd32le(p + 16); d->mips = rd32le(p + 28); d->depth = 1;
    uint32_t fourcc = rd32le(p + 84), bits = rd32le(p + 88);
    d->mips = d->mips ? d->mips : 1; d->bottom_up = 0; d->compressed = 0; d->decodable = 1;
    if (fourcc == 0x31545844) { d->format = 71; d->compressed = 1; }              // 'DXT1'
    else if (fourcc == 0x33545844) { d->format = 74; d->compressed = 1; }         // 'DXT3'
    else if (fourcc == 0x35545844) { d->format = 77; d->compressed = 1; }         // 'DXT5'
    else if (fourcc == 0x30315844 && n >= 132) {                                  // 'DX10'
        d->format = rd32le(p + 128);
        d->compressed = (d->format >= 70 && d->format <= 84) || (d->format >= 94 && d->format <= 99);
        // unsupported exotic formats fall back to a plain 8-bit RGBA read
    } else if (bits == 32) {
        uint32_t rm = rd32le(p + 92), bm = rd32le(p + 100);
        d->format = (rm == 0x00ff0000 && bm == 0x000000ff) ? 87 : 28;
    } else if (bits == 24) d->format = 88;
    else if (bits == 16) d->format = 85;
    else return 0;
    d->data_offset = fourcc == 0x30315844 ? 148 : 128;
    if (d->compressed) { uint32_t bs = bc_block_bytes(d->format); d->row_pitch = ((d->width + 3) / 4) * bs; d->mip0_size = d->row_pitch * ((d->height + 3) / 4); }
    else { uint32_t bpp = (d->format == 87 || d->format == 88 || d->format == 28 || d->format == 29) ? 4 : d->format == 85 ? 2 : 4;
           d->row_pitch = d->width * bpp; d->mip0_size = d->row_pitch * d->height; }
    return d->width && d->height;
}

static int parse_bmp(const uint8_t *p, size_t n, ImgDesc *d) {
    if (n < 54 || p[0] != 'B' || p[1] != 'M') return 0;
    d->data_offset = rd32le(p + 10);
    d->width = rd32le(p + 18);
    int32_t h = (int32_t)rd32le(p + 22);
    d->bottom_up = h > 0; d->height = h < 0 ? (uint32_t)-h : (uint32_t)h; d->depth = 1;
    uint16_t bpp = rd16le(p + 28);
    d->format = bpp == 32 ? 87 : bpp == 24 ? 88 : bpp == 16 ? 85 : 0;
    if (!d->format) return 0;
    d->row_pitch = ((d->width * bpp + 31) / 32) * 4; d->mip0_size = d->row_pitch * d->height;
    d->mips = 1; d->compressed = 0; d->decodable = 1;
    return d->width && d->height;
}

static int parse_png(const uint8_t *p, size_t n, ImgDesc *d) {
    if (n < 24 || !(p[0] == 0x89 && p[1] == 'P' && p[2] == 'N' && p[3] == 'G')) return 0;
    d->width = be32(p + 16); d->height = be32(p + 20); d->mips = 1; d->depth = 1;
    d->format = 28; d->data_offset = 0; d->row_pitch = d->width * 4; d->mip0_size = d->row_pitch * d->height;
    d->compressed = 0; d->bottom_up = 0; d->decodable = 0;   // no zlib in the 64-bit runtime: header only
    return d->width && d->height;
}

static int parse_image(const uint8_t *p, size_t n, ImgDesc *d) {
    memset(d, 0, sizeof *d);
    return parse_dds(p, n, d) || parse_bmp(p, n, d) || parse_png(p, n, d);
}

// D3DX11_IMAGE_INFO: Width, Height, Depth, MipLevels, ArraySize, Format, ResourceDimension, MiscFlags.
// D3DX11GetImageInfoFromMemory(pSrcData, SrcDataSize, pPump, pSrcInfo, pHResult): synchronous even with a pump.
void I_d3dx11_43_dll_D3DX11GetImageInfoFromMemory(CPU *c) {
    const uint8_t *p = PTR(A0);
    size_t n = (size_t)A1;
    uint64_t pump = A2, info = A3, hr_out = AN(4);
    ImgDesc d;
    const char *kind = parse_dds(p, n, &d) ? "dds" : parse_bmp(p, n, &d) ? "bmp" : parse_png(p, n, &d) ? "png" : "unknown";
    int ok = (d.width && d.height);
    uint64_t hr = ok ? 0 : 0x80004005ull;   // S_OK / E_FAIL
    if (ok && info) {
        wr32(info + 0, d.width); wr32(info + 4, d.height); wr32(info + 8, 1); wr32(info + 12, d.mips);
        wr32(info + 16, 1); wr32(info + 20, d.format); wr32(info + 24, 3); wr32(info + 28, 0);
    }
    rt_log("[d3dx11] GetImageInfoFromMemory(%p, %zu, pump=%s) -> %s %s %ux%u fmt %u mips %u\n",
           (const void *)p, n, pump ? "yes" : "no", ok ? "OK" : "E_FAIL", kind, d.width, d.height, d.format, d.mips);
    if (hr_out) wr32(hr_out, (uint32_t)hr);
    RET(hr);
}

// ---- a guest ID3D10Blob (D3DX11 returns one from CompileFromMemory) ----
#include <vkd3d_shader.h>
static void blob_query_interface(CPU *c) { if (A2) wr64(A2, 0); RET(0x80004002ull); }   // E_NOINTERFACE
static void blob_add_ref(CPU *c) { uint32_t rc = rd32(A0 + 8) + 1; wr32(A0 + 8, rc); RET(rc); }
static void blob_release(CPU *c) {
    uint32_t rc = rd32(A0 + 8); rc = rc ? rc - 1 : 0; wr32(A0 + 8, rc);
    RET(rc);   // the bytecode stays allocated: the game may still hold its pointer
}
static void blob_get_pointer(CPU *c) { RET(rd64(A0 + 16)); }
static void blob_get_size(CPU *c) { RET(rd64(A0 + 24)); }
static uint64_t make_blob(const void *data, size_t size) {
    static uint64_t vt;   // ID3D10Blob vtable: QueryInterface, AddRef, Release, GetBufferPointer, GetBufferSize
    if (!vt) {
        vt = G(rt_heap_alloc(5 * 8, 1));
        wr64(vt + 0, rt_host_fn(blob_query_interface, "ID3D10Blob::QueryInterface"));
        wr64(vt + 8, rt_host_fn(blob_add_ref, "ID3D10Blob::AddRef"));
        wr64(vt + 16, rt_host_fn(blob_release, "ID3D10Blob::Release"));
        wr64(vt + 24, rt_host_fn(blob_get_pointer, "ID3D10Blob::GetBufferPointer"));
        wr64(vt + 32, rt_host_fn(blob_get_size, "ID3D10Blob::GetBufferSize"));
    }
    uint64_t p = G(rt_heap_alloc(32, 1)), buf = G(rt_heap_alloc(size ? size : 1, 0));
    if (size) memcpy(PTR(buf), data, size);
    wr64(p + 0, vt); wr32(p + 8, 1); wr64(p + 16, buf); wr64(p + 24, size);
    return p;
}

// HRESULT D3DX11CompileFromMemory(...): compile HLSL to a D3D blob with vkd3d-shader.
void I_d3dx11_43_dll_D3DX11CompileFromMemory(CPU *c) {
    const uint8_t *src = PTR(A0);
    size_t n = (size_t)A1;
    uint64_t pDefines = A3, pInclude = AN(4);
    const char *entry = PTR(AN(5)), *target = PTR(AN(6));
    uint64_t ppShader = AN(10), ppErr = AN(11), pHR = AN(12);
    if (ppShader) wr64(ppShader, 0);
    if (ppErr) wr64(ppErr, 0);
    if (pHR) wr32(pHR, 0);
    if (!src || !n || !entry || !target) { if (pHR) wr32(pHR, 0x80070057u); RET(0x80070057ull); return; }   // E_INVALIDARG
    if (pDefines || pInclude) {
        rt_log("[d3dx11] CompileFromMemory: defines/includes are not supported\n");
        if (pHR) wr32(pHR, 0x80004001u);   // E_NOTIMPL
        RET(0x80004001ull); return;
    }
    struct vkd3d_shader_hlsl_source_info hlsl = {
        .type = VKD3D_SHADER_STRUCTURE_TYPE_HLSL_SOURCE_INFO,
        .entry_point = entry, .profile = target,
    };
    // Shader Model 4/5 needs the DXBC container; Shader Model 2/3 (including *_level_9_*) needs the D3D9
    // bytecode stream. vkd3d's D3D_BYTECODE target rejects a vs_4_0 profile.
    int sm4 = (strstr(target, "_4_") || strstr(target, "_5_")) && !strstr(target, "level_9");
    struct vkd3d_shader_compile_info info = {
        .type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO, .next = &hlsl,
        .source = { src, n }, .source_type = VKD3D_SHADER_SOURCE_HLSL,
        .target_type = sm4 ? VKD3D_SHADER_TARGET_DXBC_TPF : VKD3D_SHADER_TARGET_D3D_BYTECODE,
        .log_level = VKD3D_SHADER_LOG_WARNING,
    };
    struct vkd3d_shader_code code = { 0 }; char *messages = NULL;
    int result = vkd3d_shader_compile(&info, &code, &messages);
    if (messages && *messages) {
        rt_log("[d3dx11] %s", messages);
        if (ppErr) wr64(ppErr, make_blob(messages, strlen(messages) + 1));
    }
    if (result >= 0 && ppShader && code.code) wr64(ppShader, make_blob(code.code, code.size));
    rt_log("[d3dx11] compiled %s %s: %d (%zu bytes)\n", entry, target, result, code.code ? code.size : 0);
    vkd3d_shader_free_shader_code(&code); vkd3d_shader_free_messages(messages);
    uint64_t hr = result < 0 ? 0x80004005ull : 0;   // E_FAIL / S_OK
    if (pHR) wr32(pHR, (uint32_t)hr);
    RET(hr);
}

// HRESULT D3DX11CreateTextureFromMemory(ID3D11Device*, LPCVOID, SIZE_T, D3DX11_IMAGE_LOAD_INFO*,
//     ID3DX11ThreadPump*, IUnknown*, HRESULT*, ID3D11Resource**): decode the header and create the texture
// with the device's CreateTexture2D (ID3D11Device vtable slot 5), uploading mip 0.
void I_d3dx11_43_dll_D3DX11CreateTextureFromMemory(CPU *c) {
    uint64_t dev = A0, src = A1;
    size_t n = (size_t)A2;
    uint64_t load = A3;
    // D3DX11 changed this signature: the June 2010 RTM order ends (.., pSrcInfo, pHResult, ppTexture), but the
    // games here were compiled against the earlier order ending (.., ppTexture, pHResult, pSrcInfo). The game
    // reads its texture from argument 5, so take ppTexture = arg 5 when present.
    uint64_t a4 = AN(4), a5 = AN(5), a6 = AN(6), a7 = AN(7);
    uint64_t ppTex = a5 ? a5 : a7;
    uint64_t pHR = a6;
    if (ppTex) wr64(ppTex, 0);
    if (pHR) wr32(pHR, 0);
    ImgDesc d;
    if (!dev || !src || !parse_image(PTR(src), n, &d)) {
        rt_log("[d3dx11] CreateTextureFromMemory(dev=0x%llx, src=%p, n=%zu): cannot parse image\n", (unsigned long long)dev, (void *)PTR(src), n);
        if (pHR) wr32(pHR, 0x80004005u);
        RET(0x80004005ull); return;
    }
    rt_log("[d3dx11] CreateTextureFromMemory args: pump=%llx ppTex=%llx pHR=%llx a7=%llx\n",
           (unsigned long long)a4, (unsigned long long)a5, (unsigned long long)a6, (unsigned long long)a7);
    uint32_t w = d.width, h = d.height, fmt = d.format, mips = d.mips;
    if (load) {   // D3DX11_IMAGE_LOAD_INFO: Format +36, Width +0, Height +4, MipLevels +16
        uint32_t lf = rd32(load + 36), lw = rd32(load + 0), lh = rd32(load + 4), lm = rd32(load + 16);
        if (lf) fmt = lf;
        if (lw) w = lw;
        if (lh) h = lh;
        if (lm) mips = lm;
    }
    if (!d.decodable) {
        rt_log("[d3dx11] CreateTextureFromMemory: %ux%u fmt %u (compressed image needs a decoder) -> E_FAIL\n", w, h, fmt);
        if (pHR) wr32(pHR, 0x80004005u);
        RET(0x80004005ull); return;
    }
    // Only mip 0 is uploaded; the texture is created with one mip level so the initial data matches.
    if (mips != 1) { mips = 1; }
    uint32_t pitch = d.row_pitch, mip0 = d.mip0_size;
    if (w != d.width) pitch = (fmt == 88 && d.format == 87) ? w * 4 : pitch;   // a load-info resize: keep the source pitch
    (void)h;

    uint64_t desc = G(rt_heap_alloc(64, 1));   // D3D11_TEXTURE2D_DESC (44 bytes, padded)
    wr32(desc + 0, w); wr32(desc + 4, h); wr32(desc + 8, 1); wr32(desc + 12, 1);
    wr32(desc + 16, fmt); wr32(desc + 20, 1); wr32(desc + 24, 0);
    wr32(desc + 28, 0);            // D3D11_USAGE_DEFAULT
    wr32(desc + 32, 0x8);          // D3D11_BIND_SHADER_RESOURCE
    wr32(desc + 36, 0); wr32(desc + 40, 0);
    uint64_t pixels = src + d.data_offset;
    if (d.bottom_up) {             // BMP rows are bottom-up; copy them top-down for D3D
        uint64_t flip = G(rt_heap_alloc(mip0 ? mip0 : 1, 0));
        for (uint32_t y = 0; y < h; y++) memcpy(PTR(flip + y * pitch), PTR(pixels + (uint64_t)(h - 1 - y) * pitch), pitch);
        pixels = flip;
    }
    uint64_t sub = G(rt_heap_alloc(24, 1));    // D3D11_SUBRESOURCE_DATA
    wr64(sub + 0, pixels); wr32(sub + 8, pitch); wr32(sub + 12, mip0);

    uint64_t vt = rd64(dev), fn = rd64(vt + 5 * 8);   // ID3D11Device::CreateTexture2D
    uint64_t args[4] = { dev, desc, sub, ppTex };
    uint64_t hr = guest_call(c, fn, 4, args);
    rt_log("[d3dx11] CreateTextureFromMemory(dev=0x%llx, src=%p, n=%zu) %ux%u fmt %u pitch %u -> 0x%x\n",
           (unsigned long long)dev, (void *)PTR(src), n, w, h, fmt, pitch, (unsigned)hr);
    if (pHR) wr32(pHR, (uint32_t)hr);
    RET(hr);
}
