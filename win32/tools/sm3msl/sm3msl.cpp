// sm3msl: offline converter from D3D9 Shader Model 1-3 bytecode to Metal Shading Language, for recomps that replace
// a D3D9 renderer with a native Metal one. Nothing here runs in the game: the game's shaders are converted at build
// time (dxbc-spirv's sm3 frontend -> SPIR-V -> SPIRV-Cross -> MSL) into project-owned Metal shaders, and a C table
// describes each one so the renderer can bind it.
//
// usage: sm3msl [--pp-full] OUT_DIR SHADER.bin...
//   SHADER.bin  raw token stream (version token .. end token), named {vs,ps}_<fnv1a32 of the bytes>.bin
//   writes OUT_DIR/<name>.metal (entry point <name>) and OUT_DIR/sm3_shaders.inc (an Sm3ShaderInfo initializer list)
//
// Fixed binding model (sm3msl.h has the buffer layouts):
//   buffer(0..15)   vertex streams (vertex stage only; the renderer's vertex descriptor)
//   buffer(16 + k)  constant buffers, k = SM3_CBV_*: float constants, int, bool, alpha test, fog, clip planes,
//                   point args, sampler state, texture stage
//   texture(s), sampler(s)  sampler register s
//   vertex attribute(r)     input register v<r> (its usage/index are in the table)
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

#include "ir/ir.h"
#include "ir/ir_builder.h"
#include "ir/ir_legalize.h"
#include "ir/passes/ir_pass_lower_io.h"
#include "sm3/sm3_converter.h"
#include "spirv/spirv_builder.h"
#include "spirv/spirv_mapping.h"
#include "util/util_byte_stream.h"

#include "spirv_msl.hpp"

#include "sm3msl.h"

using namespace dxbc_spv;

namespace {

struct FixedMapping : spirv::ResourceMapping {
    spirv::DescriptorBinding mapDescriptor(ir::ScalarType type, uint32_t space, uint32_t index) override {
        spirv::DescriptorBinding binding;
        binding.set = 0;
        binding.binding = type == ir::ScalarType::eCbv ? SM3_BUFFER_BASE + index : index;
        return binding;
    }
    uint32_t mapPushData(ir::ShaderStageMask) override {
        return 0;
    }
};

struct Decl {
    uint32_t reg;
    uint32_t usage;
    uint32_t index;
};
struct Info {
    std::string name;
    uint32_t hash = 0;
    uint32_t stage = 0;
    uint32_t major = 0;
    uint32_t minor = 0;
    std::vector<Decl> inputs;
    std::vector<Decl> outputs;
    uint32_t sampler_types[16] = { 0 };
    uint32_t cbv_mask = 0;
};

// How many tokens follow the instruction at tokens[i]. Shader model 2 and 3 store that count in the opcode token
// (bits 24-27); shader model 1 leaves those bits zero. There, every parameter token has bit 31 set, so an instruction
// runs until the next token without it. def is the exception: its four constants are raw floats, which can have bit
// 31 clear. Reading shader model 1 the model 2 way goes wrong at the first def: the float 1.0 (0x3F800000) reads as
// a length of 15 and the scan jumps over the input declarations that follow it.
size_t instruction_length(const std::vector<uint32_t> &tokens, size_t i, uint32_t major) {
    uint32_t opcode = tokens[i] & 0xFFFF;
    if (opcode == 0xFFFE)   // comment: its length in the upper half
        return tokens[i] >> 16;
    if (major >= 2)
        return (tokens[i] >> 24) & 0xF;
    if (opcode == 0x51)   // def c#, x, y, z, w
        return 5;
    size_t end = i + 1;
    while (end < tokens.size() && (tokens[end] & 0x80000000u))
        end++;
    return end - i - 1;
}

// the parts of the token stream the renderer needs: input/output declarations and sampler types
void scan_tokens(const std::vector<uint32_t> &tokens, Info &info) {
    info.stage = (tokens[0] >> 16) == 0xFFFE ? SM3_STAGE_VERTEX : SM3_STAGE_PIXEL;
    info.major = (tokens[0] >> 8) & 0xFF;
    info.minor = tokens[0] & 0xFF;
    for (size_t i = 1; i < tokens.size() && tokens[i] != 0x0000FFFFu;) {
        uint32_t opcode = tokens[i] & 0xFFFF;
        size_t length = instruction_length(tokens, i, info.major);
        if (opcode == 0x1F && i + 2 < tokens.size()) {   // dcl
            uint32_t usage_token = tokens[i + 1];
            uint32_t register_token = tokens[i + 2];
            uint32_t type = ((register_token >> 28) & 7) | ((register_token >> 8) & 0x18);
            uint32_t number = register_token & 0x7FF;
            if (type == 10) {   // sampler s#: 2 2d, 3 cube, 4 volume
                if (number < 16)
                    info.sampler_types[number] = (usage_token >> 27) & 0xF;
            } else if (type == 1) {   // input v#
                info.inputs.push_back({ number, usage_token & 0x1F, (usage_token >> 16) & 0xF });
            } else if (type == 6) {   // SM3 output o#
                info.outputs.push_back({ number, usage_token & 0x1F, (usage_token >> 16) & 0xF });
            }
        }
        i += 1 + length;
    }
}

// The vertex inputs as the converted shader declares them ("float4 v0_position0 [[attribute(0)]];"): any input the
// token scan missed is added, since the renderer leaves an unlisted input out of the vertex descriptor and the
// pipeline is refused ("Vertex attribute v0_position0(0) is missing from the vertex descriptor"). The scan's list comes
// first: the converter's names for some usages ("weight", "blend", "specular0" for color1) aren't matched here.
void inputs_from_msl(const std::string &msl, Info &info) {
    static const char *const usage_names[14] = {   // D3DDECLUSAGE_* order
        "position", "blendweight", "blendindices", "normal", "psize", "texcoord", "tangent",
        "binormal", "tessfactor",  "positiont",    "color",  "fog",   "depth",    "sample",
    };
    std::regex field(R"(\n\s*\w+ v(\d+)_([a-z]+)(\d*) \[\[attribute\((\d+)\)\]\];)");
    std::vector<Decl> found;
    for (std::sregex_iterator it(msl.begin(), msl.end(), field), end; it != end; ++it) {
        std::string semantic = (*it)[2].str();
        std::string index = (*it)[3].str();
        int usage = -1;
        for (int u = 0; u < 14; u++)
            if (semantic == usage_names[u])
                usage = u;
        if (usage < 0)
            continue;
        found.push_back({ (uint32_t)std::stoul((*it)[4].str()), (uint32_t)usage,
                          index.empty() ? 0u : (uint32_t)std::stoul(index) });
    }
    for (const Decl &decl : found) {
        bool have = false;
        for (const Decl &known : info.inputs)
            if (known.reg == decl.reg)
                have = true;
        if (!have)
            info.inputs.push_back(decl);
    }
}

extern "C" int sm3msl_pp_full = 0;   // see sm3msl.h

bool convert(const std::vector<uint32_t> &tokens, Info &info, std::string &msl, std::string &error) {
    ir::Builder builder;
    util::ByteReader reader(tokens.data(), tokens.size() * 4);
    sm3::Converter::Options converter_options = {};
    converter_options.name = info.name.c_str();
    converter_options.includeDebugNames = true;
    sm3::Converter converter(reader, converter_options);
    if (!converter.convertShader(builder)) {
        error = "sm3 conversion failed";
        return false;
    }

    ir::CompileOptions compile_options = {};
    // sm3msl_pp_full (opt-in): partial precision (_pp) runs at full precision: D3D9-era AMD and Nvidia cards ignored
    // the hint (fp24/fp32), and shaders were written for that. As real 16-bit floats (max 65504) Fallout: New Vegas's
    // point lights, which square a world-space distance, cut off hard about 256 units out; colors band too
    if (sm3msl_pp_full)
        compile_options.min16Options.enableFloat16 = false;
    compile_options.cseOptions.relocateDescriptorLoad = true;
    compile_options.descriptorIndexing.optimizeDescriptorIndexing = true;
    ir::legalizeIr(builder, compile_options);

    {
        ir::LowerIoPass pass(builder);
        pass.lowerSampleCountToSpecConstant(0u);
        static const ir::BuiltIn order[SM3_CBV_COUNT] = {
            ir::BuiltIn::eLegacyConstFloat, ir::BuiltIn::eLegacyConstInt,     ir::BuiltIn::eLegacyConstBool,
            ir::BuiltIn::eLegacyAlphaTest,  ir::BuiltIn::eLegacyFog,          ir::BuiltIn::eLegacyClipPlanes,
            ir::BuiltIn::eLegacyPointArgs,  ir::BuiltIn::eLegacySamplerState, ir::BuiltIn::eLegacyTextureStage,
        };
        for (uint32_t k = 0; k < SM3_CBV_COUNT; k++)
            pass.lowerLegacyBuiltInToCbv(order[k], 0u, k);
    }

    FixedMapping mapping;
    spirv::SpirvBuilder::Options spirv_options = {};
    spirv_options.includeDebugNames = true;
    spirv_options.floatControls2 = false;
    const auto round_modes = ir::RoundMode::eNearestEven | ir::RoundMode::eZero;
    spirv_options.supportedRoundModesF64 = round_modes;
    spirv_options.supportedRoundModesF32 = round_modes;
    spirv_options.supportedRoundModesF16 = round_modes;
    const auto denorm_modes = ir::DenormMode::eFlush | ir::DenormMode::ePreserve;
    spirv_options.supportedDenormModesF64 = denorm_modes;
    spirv_options.supportedDenormModesF32 = denorm_modes;
    spirv_options.supportedDenormModesF16 = denorm_modes;
    spirv::SpirvBuilder spirv_builder(builder, mapping, spirv_options);
    spirv_builder.buildSpirvBinary();
    size_t size = 0;
    spirv_builder.getSpirvBinary(size, nullptr);
    std::vector<uint32_t> spirv(size / 4);
    spirv_builder.getSpirvBinary(size, spirv.data());

    try {
        spirv_cross::CompilerMSL compiler(std::move(spirv));
        auto msl_options = compiler.get_msl_options();
        msl_options.platform = spirv_cross::CompilerMSL::Options::macOS;
        msl_options.msl_version = spirv_cross::CompilerMSL::Options::make_msl_version(2, 3);
        msl_options.enable_decoration_binding = true;
        compiler.set_msl_options(msl_options);
        auto entry_points = compiler.get_entry_points_and_stages();
        if (entry_points.size() != 1) {
            error = "expected one entry point";
            return false;
        }
        compiler.rename_entry_point(entry_points[0].name, info.name, entry_points[0].execution_model);
        msl = compiler.compile();
        auto resources = compiler.get_shader_resources();
        for (auto &buffer : resources.uniform_buffers) {
            uint32_t binding = compiler.get_decoration(buffer.id, spv::DecorationBinding);
            if (binding >= SM3_BUFFER_BASE && binding < SM3_BUFFER_BASE + SM3_CBV_COUNT)
                info.cbv_mask |= 1u << (binding - SM3_BUFFER_BASE);
        }
    } catch (const std::exception &exception) {
        error = std::string("spirv-cross: ") + exception.what();
        return false;
    }
    return true;
}

// D3D9 converts integer vertex formats (UBYTE4, SHORT2/4) to float shader inputs without normalizing; Metal
// can't. The runtime binds them as the normalized formats and every float input is scaled back by
// rn_attr_scale[attribute] (buffer(SM3_ATTR_SCALE_BUFFER), 1 for other formats): a float4, so the components a
// two-component format doesn't have (z = 0, w = 1 filled in) stay as they are.
std::string scale_inputs(const std::string &msl, const std::string &name) {
    size_t struct_start = msl.find("struct " + name + "_in\n{");
    if (struct_start == std::string::npos)
        return msl;
    size_t struct_end = msl.find("};", struct_start);
    std::string body = msl.substr(struct_start, struct_end - struct_start);
    std::string scale_lines;
    std::regex field(R"(\n\s*(float[234]?) (\w+) \[\[attribute\((\d+)\)\]\];)");
    for (std::sregex_iterator it(body.begin(), body.end(), field), end; it != end; ++it)
        scale_lines += "    in." + (*it)[2].str() + " *= rn_attr_scale[" + (*it)[3].str() + "];\n";
    if (scale_lines.empty())
        return msl;
    std::string out = msl;
    size_t entry_point = out.find("vertex " + name + "_out " + name + "(");
    if (entry_point == std::string::npos)
        return msl;
    size_t close = out.find(")\n{", entry_point);
    out.insert(close, ", constant float4* rn_attr_scale [[buffer(" + std::to_string(SM3_ATTR_SCALE_BUFFER) + ")]]");
    size_t brace = out.find("{\n", entry_point) + 2;
    out.insert(brace, scale_lines);
    return out;
}

// D3D9's alpha test lives in every pixel shader (dxbc-spirv: `if (!alphaTest(...)) discard_fragment();`). Guard it
// with function constant SM3_FC_ALPHA_TEST so the renderer can specialize a variant without it: no discard at all,
// which keeps Apple GPUs' hidden surface removal and early depth working on the (most common) draws without alpha
// test. Unspecialized, the constant is true and the shader behaves as converted.
std::string alpha_test_variant(const std::string &msl) {
    if (msl.find("if (!alphaTest(") == std::string::npos)
        return msl;
    std::string out = msl;
    size_t using_namespace = out.find("using namespace metal;\n");
    if (using_namespace == std::string::npos)
        return msl;
    out.insert(using_namespace + 24,
               "\nconstant bool rn_alpha_test_fc [[function_constant(" + std::to_string(SM3_FC_ALPHA_TEST) +
                   ")]];\n"
                   "constant bool rn_alpha_test = is_function_constant_defined(rn_alpha_test_fc) ? rn_alpha_test_fc : "
                   "true;\n");
    for (size_t position = 0; (position = out.find("if (!alphaTest(", position)) != std::string::npos; position += 20)
        out.replace(position, 15, "if (rn_alpha_test && !alphaTest(");
    return out;
}

}   // namespace

// ---- library entry (runtime conversion of shaders that were not converted at build time) ----
extern "C" char *sm3msl_convert(const uint32_t *tokens, uint32_t ntokens, Sm3ShaderInfo *out, char *err,
                                size_t errlen) {
    std::vector<uint32_t> token_list(tokens, tokens + ntokens);
    Info info;
    info.hash = sm3_hash(tokens, ntokens);
    scan_tokens(token_list, info);
    char name[32];
    snprintf(name, sizeof name, "%s_%08x", info.stage == SM3_STAGE_VERTEX ? "vs" : "ps", info.hash);
    info.name = name;
    std::string msl;
    std::string error;
    if (!convert(token_list, info, msl, error)) {
        if (err)
            snprintf(err, errlen, "%s", error.c_str());
        return nullptr;
    }
    if (info.stage == SM3_STAGE_VERTEX)
        inputs_from_msl(msl, info);
    if (info.stage == SM3_STAGE_VERTEX)
        msl = scale_inputs(msl, info.name);
    else
        msl = alpha_test_variant(msl);
    memset(out, 0, sizeof *out);
    out->hash = info.hash;
    out->stage = (uint8_t)info.stage;
    out->major = (uint8_t)info.major;
    out->function = strdup(name);
    out->cbv_mask = info.cbv_mask;
    for (int k = 0; k < 16; k++)
        out->sampler_type[k] = (uint8_t)info.sampler_types[k];
    out->ninputs = (uint8_t)std::min<size_t>(info.inputs.size(), SM3_MAX_IO);
    for (int k = 0; k < out->ninputs; k++)
        out->inputs[k] = { (uint8_t)info.inputs[k].reg, (uint8_t)info.inputs[k].usage, (uint8_t)info.inputs[k].index };
    out->noutputs = (uint8_t)std::min<size_t>(info.outputs.size(), SM3_MAX_IO);
    for (int k = 0; k < out->noutputs; k++)
        out->outputs[k] = { (uint8_t)info.outputs[k].reg, (uint8_t)info.outputs[k].usage,
                            (uint8_t)info.outputs[k].index };
    return strdup(msl.c_str());
}

// A shader's information read back from the renderer's on-disk cache: its vertex inputs are found again from its
// bytecode and converted source, so information stored by an older scan (shader model 1 inputs lost, or taken from the
// source alone) is put right without a new conversion.
extern "C" void sm3msl_check_inputs(const uint32_t *tokens, uint32_t ntokens, const char *msl, Sm3ShaderInfo *io) {
    if (!tokens || ntokens == 0 || !msl || !io || io->stage != SM3_STAGE_VERTEX)
        return;
    Info info;
    scan_tokens(std::vector<uint32_t>(tokens, tokens + ntokens), info);
    inputs_from_msl(msl, info);
    io->ninputs = (uint8_t)std::min<size_t>(info.inputs.size(), SM3_MAX_IO);
    for (int k = 0; k < io->ninputs; k++)
        io->inputs[k] = { (uint8_t)info.inputs[k].reg, (uint8_t)info.inputs[k].usage, (uint8_t)info.inputs[k].index };
}

#ifndef SM3MSL_LIB
int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--pp-full")) {
        sm3msl_pp_full = 1;
        argv++;
        argc--;
    }
    if (argc < 3) {
        fprintf(stderr, "usage: sm3msl [--pp-full] OUT_DIR SHADER.bin...\n");
        return 2;
    }
    std::string out_dir = argv[1];
    std::ostringstream table;
    int converted = 0;
    int failed = 0;
    for (int arg = 2; arg < argc; arg++) {
        std::ifstream file(argv[arg], std::ios::binary);
        std::vector<char> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        if (bytes.size() < 8 || bytes.size() % 4) {
            fprintf(stderr, "%s: not a shader\n", argv[arg]);
            failed++;
            continue;
        }
        std::vector<uint32_t> tokens(bytes.size() / 4);
        memcpy(tokens.data(), bytes.data(), bytes.size());
        Info info;
        uint32_t hash = 2166136261u;   // FNV-1a 32 of the file's bytes, like sm3_hash
        for (char byte : bytes)
            hash = (hash ^ (uint8_t)byte) * 16777619u;
        info.hash = hash;
        scan_tokens(tokens, info);
        char name[32];
        snprintf(name, sizeof name, "%s_%08x", info.stage == SM3_STAGE_VERTEX ? "vs" : "ps", hash);
        info.name = name;
        std::string msl;
        std::string error;
        if (!convert(tokens, info, msl, error)) {
            fprintf(stderr, "%s: %s\n", argv[arg], error.c_str());
            failed++;
            continue;
        }
        if (info.stage == SM3_STAGE_VERTEX)
            inputs_from_msl(msl, info);
        if (info.stage == SM3_STAGE_VERTEX)
            msl = scale_inputs(msl, info.name);
        else
            msl = alpha_test_variant(msl);
        std::ofstream(out_dir + "/" + info.name + ".metal") << msl;
        table << "{0x" << std::hex << info.hash << std::dec << "u, " << info.stage << ", " << info.major << ", \""
              << info.name << "\", 0x" << std::hex << info.cbv_mask << std::dec << "u, {";
        for (int sampler = 0; sampler < 16; sampler++)
            table << (sampler ? "," : "") << info.sampler_types[sampler];
        table << "}, " << info.inputs.size() << ", {";
        for (size_t i = 0; i < info.inputs.size() && i < SM3_MAX_IO; i++)
            table << (i ? "," : "") << "{" << info.inputs[i].reg << "," << info.inputs[i].usage << ","
                  << info.inputs[i].index << "}";
        table << "}, " << info.outputs.size() << ", {";
        for (size_t i = 0; i < info.outputs.size() && i < SM3_MAX_IO; i++)
            table << (i ? "," : "") << "{" << info.outputs[i].reg << "," << info.outputs[i].usage << ","
                  << info.outputs[i].index << "}";
        table << "}},\n";
        converted++;
    }
    std::ofstream(out_dir + "/sm3_shaders.inc") << table.str();
    fprintf(stderr, "sm3msl: %d converted, %d failed\n", converted, failed);
    return failed ? 1 : 0;
}
#endif
