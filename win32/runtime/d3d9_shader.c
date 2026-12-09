// Direct3D 9 shader bytecode (vs/ps 2.0, 2.x, 3.0) -> Metal Shading Language.
//
// The output is a body function named after the bytecode's hash, which d3d9_vs_source / d3d9_ps_source wrap in an
// entry point (vs_main / ps_main):
//   vertex: void vs_<hash>(thread float4 *v, thread VSRegs &o, constant VSConsts &k, <vertex textures>)
//   pixel:  void ps_<hash>(thread PSRegs &in, thread PSORegs &o, constant PSConsts &k, <textures>)
// Registers become locals; constants read the constant buffer (k.c / k.i / k.b) unless the shader defines them
// (def), in which case a local holds the value. Varyings use D3D semantic names, see the VSOut / PSIn structs in
// the common prelude (d3d9_msl_prelude), so any vertex shader links with any pixel shader.
#include "d3d9_internal.h"
#include "d3d9_prelude.h"
#include <stdarg.h>

enum {
    T_TEMP = 0,
    T_INPUT = 1,
    T_CONST = 2,
    T_ADDR = 3,
    T_TEXTURE = 3,
    T_RASTOUT = 4,
    T_ATTROUT = 5,
    T_OUTPUT = 6,
    T_TEXCRDOUT = 6,
    T_CONSTINT = 7,
    T_COLOROUT = 8,
    T_DEPTHOUT = 9,
    T_SAMPLER = 10,
    T_CONSTBOOL = 14,
    T_LOOP = 15,
    T_MISC = 17,
    T_LABEL = 18,
    T_PREDICATE = 19
};
enum {
    U_POSITION = 0,
    U_BLENDWEIGHT,
    U_BLENDINDICES,
    U_NORMAL,
    U_PSIZE,
    U_TEXCOORD,
    U_TANGENT,
    U_BINORMAL,
    U_TESSFACTOR,
    U_POSITIONT,
    U_COLOR,
    U_FOG,
    U_DEPTH,
    U_SAMPLE
};

// instruction opcodes (D3DSHADER_INSTRUCTION_OPCODE_TYPE, the ones this translator reads)
enum {
    OP_NOP = 0,
    OP_MOV = 1,
    OP_ADD = 2,
    OP_SUB = 3,
    OP_MAD = 4,
    OP_MUL = 5,
    OP_RCP = 6,
    OP_RSQ = 7,
    OP_DP3 = 8,
    OP_DP4 = 9,
    OP_MIN = 10,
    OP_MAX = 11,
    OP_SLT = 12,
    OP_SGE = 13,
    OP_EXP = 14,
    OP_LOG = 15,
    OP_LIT = 16,
    OP_DST = 17,
    OP_LRP = 18,
    OP_FRC = 19,
    OP_M4x4 = 20,
    OP_M4x3 = 21,
    OP_M3x4 = 22,
    OP_M3x3 = 23,
    OP_M3x2 = 24,
    OP_CALL = 25,
    OP_CALLNZ = 26,
    OP_LOOP = 27,
    OP_RET = 28,
    OP_ENDLOOP = 29,
    OP_LABEL = 30,
    OP_DCL = 31,
    OP_POW = 32,
    OP_CRS = 33,
    OP_SGN = 34,
    OP_ABS = 35,
    OP_NRM = 36,
    OP_SINCOS = 37,
    OP_REP = 38,
    OP_ENDREP = 39,
    OP_IF = 40,
    OP_IFC = 41,
    OP_ELSE = 42,
    OP_ENDIF = 43,
    OP_BREAK = 44,
    OP_BREAKC = 45,
    OP_MOVA = 46,
    OP_DEFB = 47,
    OP_DEFI = 48,
    OP_TEXKILL = 65,
    OP_TEX = 66,
    OP_EXPP = 78,
    OP_LOGP = 79,
    OP_CND = 80,
    OP_DEF = 81,
    OP_CMP = 88,
    OP_DP2ADD = 90,
    OP_DSX = 91,
    OP_DSY = 92,
    OP_TEXLDD = 93,
    OP_SETP = 94,
    OP_TEXLDL = 95,
    OP_BREAKP = 96,
    OP_COMMENT = 0xFFFE,
    OP_END = 0xFFFF,
};
#define OPCODE_MASK 0xFFFF
#define COMMENT_LENGTH(token) (((token) >> 16) & 0x7FFF)   // in tokens
#define INSTRUCTION_LENGTH(token) (((token) >> 24) & 0xF)   // operand tokens (SM2+)
#define INSTRUCTION_CONTROL(token) (((token) >> 16) & 0xFF)   // comparison, texld variant
#define INSTRUCTION_PREDICATED(token) (((token) >> 28) & 1)
// operand token fields
#define OPERAND_RELATIVE(token) (((token) >> 13) & 1)   // followed by a relative-address token
#define OPERAND_SWIZZLE(token) (((token) >> 16) & 0xFF)
#define OPERAND_WRITE_MASK(token) (((token) >> 16) & 0xF)
#define OPERAND_SATURATE(token) (((token) >> 20) & 1)
#define OPERAND_MODIFIER(token) (((token) >> 24) & 0xF)
#define REGISTER_NUMBER_MASK 0x7FFu

// source modifiers (D3DSHADER_PARAM_SRCMOD_TYPE >> D3DSP_SRCMOD_SHIFT)
enum {
    SRCMOD_NONE = 0,
    SRCMOD_NEG = 1,
    SRCMOD_BIAS = 2,
    SRCMOD_BIASNEG = 3,
    SRCMOD_SIGN = 4,
    SRCMOD_SIGNNEG = 5,
    SRCMOD_COMP = 6,
    SRCMOD_X2 = 7,
    SRCMOD_X2NEG = 8,
    SRCMOD_ABS = 11,
    SRCMOD_ABSNEG = 12,
    SRCMOD_NOT = 13,
};
// comparisons of ifc / breakc / setp (D3DSHADER_COMPARISON)
enum { CMP_GT = 1, CMP_EQ = 2, CMP_GE = 3, CMP_LT = 4, CMP_NE = 5, CMP_LE = 6 };
// sampler texture types (D3DSAMPLER_TEXTURE_TYPE >> D3DSP_TEXTURETYPE_SHIFT)
enum { SAMPLER_2D = 2, SAMPLER_CUBE = 3, SAMPLER_VOLUME = 4 };
// texld variants (instruction control)
enum { TEXLD_PROJECTED = 1, TEXLD_BIASED = 2 };
#define SHADER_VERSION_PIXEL 0xFFFF   // version token's high word
#define SHADER_VERSION_VERTEX 0xFFFE
#define FNV1A_OFFSET_BASIS 2166136261u
#define FNV1A_PRIME 16777619u

typedef struct {
    char *text;
    size_t length, capacity;
} TextBuffer;
static void append(TextBuffer *buffer, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    va_list args_copy;
    va_copy(args_copy, args);
    int added = vsnprintf(NULL, 0, fmt, args);
    va_end(args);
    if (added < 0) {
        va_end(args_copy);
        return;
    }
    if (buffer->length + (size_t)added + 1 > buffer->capacity) {
        buffer->capacity = (buffer->length + (size_t)added + 1) * 2;
        buffer->text = realloc(buffer->text, buffer->capacity);
    }
    vsnprintf(buffer->text + buffer->length, (size_t)added + 1, fmt, args_copy);
    va_end(args_copy);
    buffer->length += (size_t)added;
}

typedef struct {
    const uint32_t *tokens;
    size_t token_count, pc;   // pc: the token being read
    int pixel_shader, major, minor;
    ShaderInfo *info;
    TextBuffer body;
    int indent;
    // defined constants
    uint8_t def_f[256], def_i[16], def_b[16];
    float def_fv[256][4];
    int32_t def_iv[16][4];
    uint32_t def_bv[16];
    // declarations
    struct {
        int used, usage, index;
    } vin[16], vout[12], pin[16];
    int temps, uses_a0, uses_p0, uses_loop, writes_depth, color_outputs, ps_t_used;
    int failed;
} Translator;

static int reg_type(uint32_t token) {
    return (int)(((token >> 28) & 7) | ((token >> 8) & 0x18));
}
static int reg_num(uint32_t token) {
    return (int)(token & REGISTER_NUMBER_MASK);
}

static void fail(Translator *tr, const char *fmt, ...) {
    if (tr->failed)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tr->info->error, sizeof tr->info->error, fmt, ap);
    va_end(ap);
    tr->failed = 1;
}

// semantic name of a varying: a member of the prelude's VSOut / PSIn
static const char *semantic(int usage, int index, char *buf) {
    switch (usage) {
    case U_TEXCOORD:
        if (index < 10) {
            sprintf(buf, "TEXCOORD%d", index);
            return buf;
        }
        break;
    case U_COLOR:
        if (index < 2) {
            sprintf(buf, "COLOR%d", index);
            return buf;
        }
        break;
    case U_FOG:
        return "FOG0";
    case U_NORMAL:
        return "NORMAL0";
    case U_TANGENT:
        return "TANGENT0";
    case U_BINORMAL:
        return "BINORMAL0";
    case U_POSITION:
        if (index > 0) {
            sprintf(buf, "TEXCOORD%d", 9);
            return buf;
        }
        break;   // extra positions as varyings
    default:
        break;
    }
    sprintf(buf, "TEXCOORD9");
    return buf;
}

static const char *swizzle_text(uint32_t swizzle, char *out) {
    static const char components[4] = { 'x', 'y', 'z', 'w' };
    for (int i = 0; i < 4; i++)
        out[i] = components[(swizzle >> (2 * i)) & 3];
    out[4] = 0;
    return out;
}

// base register expression (a float4 lvalue or rvalue), without swizzle or modifiers
static void reg_expr(Translator *tr, uint32_t token, uint32_t relative, int has_relative, char *out, size_t out_size) {
    int type = reg_type(token);
    int number = reg_num(token);
    char offset[64] = "";
    if (has_relative) {
        int relative_type = reg_type(relative);
        char swizzle[5];
        swizzle_text(OPERAND_SWIZZLE(relative), swizzle);
        if (relative_type == T_LOOP)
            snprintf(offset, sizeof offset, "aL + ");
        else
            snprintf(offset, sizeof offset, "a0.%c + ", swizzle[0]);
    }
    switch (type) {
    case T_TEMP:
        snprintf(out, out_size, "r%d", number);
        if (number + 1 > tr->temps)
            tr->temps = number + 1;
        break;
    case T_INPUT:
        if (tr->pixel_shader) {
            if (tr->major < 3)
                snprintf(out, out_size, "in.COLOR%d", number);
            else {
                char name[32];
                snprintf(out, out_size, "in.%s",
                         tr->pin[number & 15].used
                             ? semantic(tr->pin[number & 15].usage, tr->pin[number & 15].index, name)
                             : "TEXCOORD9");
            }
        } else if (has_relative)
            snprintf(out, out_size, "v[%s%d]", offset, number);
        else
            snprintf(out, out_size, "v[%d]", number);
        break;
    case T_CONST:
        if (!has_relative && number < 256 && tr->def_f[number])
            snprintf(out, out_size, "d%d", number);
        else {
            snprintf(out, out_size, has_relative ? "k.c[clamp(%s%d, 0, %d)]" : "k.c[%s%d]", offset, number,
                     (tr->pixel_shader ? PS_CONST_F : VS_CONST_F) - 1);
            if (has_relative)
                tr->info->max_const_f = tr->pixel_shader ? PS_CONST_F : VS_CONST_F;
            else if (number + 1 > tr->info->max_const_f)
                tr->info->max_const_f = number + 1;
        }
        break;
    case T_ADDR:   // vs: a0; ps (2.x): t# texture coordinate input
        if (tr->pixel_shader) {
            snprintf(out, out_size, "in.TEXCOORD%d", number);
            tr->ps_t_used |= 1 << number;
        } else {
            snprintf(out, out_size, "float4(a0)");
            tr->uses_a0 = 1;
        }
        break;
    case T_RASTOUT:
        snprintf(out, out_size, number == 0 ? "o.position" : number == 1 ? "o.FOG0" : "o.psize4");
        break;
    case T_ATTROUT:
        snprintf(out, out_size, "o.COLOR%d", number & 1);
        break;
    case T_OUTPUT:
        if (tr->major >= 3) {
            char name[32];
            if (!tr->vout[number & 15].used)
                snprintf(out, out_size, "o.TEXCOORD9");
            else if (tr->vout[number & 15].usage == U_POSITION && tr->vout[number & 15].index == 0)
                snprintf(out, out_size, "o.position");
            else if (tr->vout[number & 15].usage == U_PSIZE)
                snprintf(out, out_size, "o.psize4");
            else
                snprintf(out, out_size, "o.%s",
                         semantic(tr->vout[number & 15].usage, tr->vout[number & 15].index, name));
        } else
            snprintf(out, out_size, "o.TEXCOORD%d", number);
        break;
    case T_CONSTINT:
        if (number < 16 && tr->def_i[number])
            snprintf(out, out_size, "float4(di%d)", number);
        else
            snprintf(out, out_size, "float4(k.i[%d])", number);
        break;
    case T_CONSTBOOL:
        snprintf(out, out_size, (number < 16 && tr->def_b[number]) ? "float4(db%d)" : "float4(k.b[%d] != 0)", number);
        break;
    case T_COLOROUT:
        snprintf(out, out_size, "o.color%d", number);
        tr->color_outputs |= 1 << number;
        break;
    case T_DEPTHOUT:
        snprintf(out, out_size, "o.depth4");
        tr->writes_depth = 1;
        break;
    case T_LOOP:
        snprintf(out, out_size, "float4(aL)");
        tr->uses_loop = 1;
        break;
    case T_MISC:
        snprintf(out, out_size, number == 0 ? "in.vpos" : "float4(in.face ? 1.0 : -1.0)");
        break;
    case T_PREDICATE:
        snprintf(out, out_size, "float4(p0)");
        tr->uses_p0 = 1;
        break;
    case T_SAMPLER:
        snprintf(out, out_size, "s%d", number);
        break;
    default:
        fail(tr, "register type %d", type);
        snprintf(out, out_size, "float4(0)");
        break;
    }
}

// source operand with swizzle and modifier; `reg_add` offsets the register number (matrix rows)
static void src_from(Translator *tr, uint32_t token, uint32_t relative, int reg_add, char *out, size_t out_size) {
    int has_relative = OPERAND_RELATIVE(token);
    uint32_t offset_token = (token & ~REGISTER_NUMBER_MASK) | ((token + (uint32_t)reg_add) & REGISTER_NUMBER_MASK);
    char base[160];
    char swizzle[5];
    reg_expr(tr, offset_token, relative, has_relative, base, sizeof base);
    swizzle_text(OPERAND_SWIZZLE(token), swizzle);
    char value[200];
    if (!strcmp(swizzle, "xyzw"))
        snprintf(value, sizeof value, "%s", base);
    else
        snprintf(value, sizeof value, "(%s).%s", base, swizzle);
    switch (OPERAND_MODIFIER(token)) {
    case SRCMOD_NONE:
        snprintf(out, out_size, "%s", value);
        break;
    case SRCMOD_NEG:
        snprintf(out, out_size, "(-%s)", value);
        break;
    case SRCMOD_BIAS:
        snprintf(out, out_size, "(%s - 0.5)", value);
        break;
    case SRCMOD_BIASNEG:
        snprintf(out, out_size, "(0.5 - %s)", value);
        break;
    case SRCMOD_SIGN:
        snprintf(out, out_size, "(2.0 * %s - 1.0)", value);
        break;
    case SRCMOD_SIGNNEG:
        snprintf(out, out_size, "(1.0 - 2.0 * %s)", value);
        break;
    case SRCMOD_COMP:
        snprintf(out, out_size, "(1.0 - %s)", value);
        break;
    case SRCMOD_X2:
        snprintf(out, out_size, "(2.0 * %s)", value);
        break;
    case SRCMOD_X2NEG:
        snprintf(out, out_size, "(-2.0 * %s)", value);
        break;
    case SRCMOD_ABS:
        snprintf(out, out_size, "abs(%s)", value);
        break;
    case SRCMOD_ABSNEG:
        snprintf(out, out_size, "(-abs(%s))", value);
        break;
    case SRCMOD_NOT:
        snprintf(out, out_size, "float4(!bool4(%s))", value);
        break;
    default:
        snprintf(out, out_size, "%s", value);
        fail(tr, "source modifier %u", OPERAND_MODIFIER(token));
        break;
    }
}
static void src_n(Translator *tr, int reg_add, char *out, size_t out_size) {
    uint32_t token = tr->tokens[tr->pc++];
    uint32_t relative = 0;
    if (OPERAND_RELATIVE(token) && tr->major >= 2)
        relative = tr->tokens[tr->pc++];
    src_from(tr, token, relative, reg_add, out, out_size);
}
static void src(Translator *tr, char *out, size_t out_size) {
    src_n(tr, 0, out, out_size);
}

// a destination operand
typedef struct {
    char name[160];
    char mask[5];   // the written components, "xyzw" or fewer
    int saturate, mask_length;
} Dst;
static void dst(Translator *tr, Dst *dest) {
    uint32_t token = tr->tokens[tr->pc++];
    uint32_t relative = 0;
    int has_relative = OPERAND_RELATIVE(token);
    if (has_relative)
        relative = tr->tokens[tr->pc++];
    reg_expr(tr, token, relative, has_relative, dest->name, sizeof dest->name);
    int write_mask = OPERAND_WRITE_MASK(token);
    int length = 0;
    if (!write_mask)
        write_mask = 0xF;
    for (int i = 0; i < 4; i++)
        if (write_mask & (1 << i))
            dest->mask[length++] = "xyzw"[i];
    dest->mask[length] = 0;
    dest->mask_length = length;
    dest->saturate = OPERAND_SATURATE(token);
}

static void line(Translator *tr, const char *fmt, ...) {
    char text[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof text, fmt, args);
    va_end(args);
    append(&tr->body, "%*s%s\n", 4 + 4 * tr->indent, "", text);
}

// predication: the instruction's predicate token comes after its destination and before its sources (SM3 ps/vs)
static int predicate_token(Translator *tr, uint32_t instruction, char *out, size_t out_size) {
    if (!INSTRUCTION_PREDICATED(instruction))
        return 0;
    // the predicate source token follows the destination; caller reads it after dst()
    uint32_t token = tr->tokens[tr->pc++];
    char swizzle[5];
    swizzle_text(OPERAND_SWIZZLE(token), swizzle);
    int negated = OPERAND_MODIFIER(token) == SRCMOD_NOT;
    snprintf(out, out_size, "%sp0.%s", negated ? "!" : "", swizzle);
    tr->uses_p0 = 1;
    return 1;
}

// write `expr` (a float4 expression) to the destination, honouring mask, saturate and predication
static void assign(Translator *tr, Dst *dest, const char *expr, const char *predicate) {
    char value[2400];
    if (dest->saturate)
        snprintf(value, sizeof value, "saturate(float4(%s))", expr);
    else
        snprintf(value, sizeof value, "float4(%s)", expr);
    if (predicate && *predicate) {
        line(tr, "{ float4 t_ = %s; bool4 pr_ = bool4(%s); %s.%s = select(%s.%s, t_.%s, pr_.%s); }", value, predicate,
             dest->name, dest->mask, dest->name, dest->mask, dest->mask, dest->mask);
        return;
    }
    if (dest->mask_length == 4)
        line(tr, "%s = %s;", dest->name, value);
    else
        line(tr, "%s.%s = (%s).%s;", dest->name, dest->mask, value, dest->mask);
}

static const char *cmp_op(int comparison) {
    switch (comparison) {
    case CMP_GT:
        return ">";
    case CMP_EQ:
        return "==";
    case CMP_GE:
        return ">=";
    case CMP_LT:
        return "<";
    case CMP_NE:
        return "!=";
    case CMP_LE:
        return "<=";
    default:
        return "==";
    }
}

static void decl(Translator *tr) {
    uint32_t usage_token = tr->tokens[tr->pc++];
    uint32_t register_token = tr->tokens[tr->pc];
    int type = reg_type(register_token);
    int number = reg_num(register_token);
    int usage = (int)(usage_token & 0x1F);
    int index = (int)((usage_token >> 16) & 0xF);
    if (type == T_SAMPLER) {
        int texture_type = (int)((usage_token >> 27) & 0xF);
        tr->info->samplers |= 1u << number;
        tr->info->sampler_type[number & 15] = (uint8_t)(texture_type ? texture_type : SAMPLER_2D);
    } else if (type == T_INPUT) {
        if (tr->pixel_shader) {
            tr->pin[number & 15].used = 1;
            tr->pin[number & 15].usage = usage;
            tr->pin[number & 15].index = index;
        } else {
            tr->vin[number & 15].used = 1;
            tr->vin[number & 15].usage = usage;
            tr->vin[number & 15].index = index;
            tr->info->in[number & 15].used = 1;
            tr->info->in[number & 15].usage = (uint8_t)usage;
            tr->info->in[number & 15].index = (uint8_t)index;
        }
    } else if (type == T_OUTPUT && !tr->pixel_shader) {
        tr->vout[number & 15].used = 1;
        tr->vout[number & 15].usage = usage;
        tr->vout[number & 15].index = index;
        tr->info->out[number & 15].used = 1;
        tr->info->out[number & 15].usage = (uint8_t)usage;
        tr->info->out[number & 15].index = (uint8_t)index;
    } else if (type == T_TEXTURE && tr->pixel_shader) {
        tr->ps_t_used |= 1 << number;
    }
    tr->pc++;
}

// first pass: declarations and defs, which register names depend on (outputs are declared before the code that
// writes them, but every one of them is needed before any code is written)
static void prepass(Translator *tr) {
    size_t pc = 1;
    while (pc < tr->token_count) {
        uint32_t instruction = tr->tokens[pc];
        uint32_t opcode = instruction & OPCODE_MASK;
        if (opcode == OP_END)
            break;
        if (opcode == OP_COMMENT) {
            pc += 1 + COMMENT_LENGTH(instruction);
            continue;
        }
        size_t length = INSTRUCTION_LENGTH(instruction);
        size_t save = tr->pc;
        tr->pc = pc + 1;
        if (opcode == OP_DCL)
            decl(tr);
        else if (opcode == OP_DEF) {   // def c#, f, f, f, f
            int number = reg_num(tr->tokens[pc + 1]);
            if (number < 256) {
                tr->def_f[number] = 1;
                memcpy(tr->def_fv[number], &tr->tokens[pc + 2], 16);
            }
        } else if (opcode == OP_DEFI) {
            int number = reg_num(tr->tokens[pc + 1]);
            if (number < 16) {
                tr->def_i[number] = 1;
                memcpy(tr->def_iv[number], &tr->tokens[pc + 2], 16);
            }
        } else if (opcode == OP_DEFB) {
            int number = reg_num(tr->tokens[pc + 1]);
            if (number < 16) {
                tr->def_b[number] = 1;
                tr->def_bv[number] = tr->tokens[pc + 2];
            }
        }
        tr->pc = save;
        pc += 1 + length;
    }
}

static void emit(Translator *tr) {
    tr->pc = 1;
    while (tr->pc < tr->token_count && !tr->failed) {
        uint32_t instruction = tr->tokens[tr->pc];
        uint32_t opcode = instruction & OPCODE_MASK;
        if (opcode == OP_END)
            break;
        if (opcode == OP_COMMENT) {
            tr->pc += 1 + COMMENT_LENGTH(instruction);
            continue;
        }
        size_t length = INSTRUCTION_LENGTH(instruction);
        size_t next = tr->pc + 1 + length;
        uint32_t control = INSTRUCTION_CONTROL(instruction);
        tr->pc++;
        Dst dest;
        char src0[400];
        char src1[400];
        char src2[400];
        char predicate[64] = "";
        char value[1400];
        switch (opcode) {
        case OP_NOP:
            break;
        case OP_DCL:
        case OP_DEF:
        case OP_DEFI:
        case OP_DEFB:
            break;   // dcl / def*: handled in the prepass
        case OP_MOV:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            assign(tr, &dest, src0, predicate);
            break;
        case OP_ADD:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            src(tr, src1, sizeof src1);
            snprintf(value, sizeof value, "%s + %s", src0, src1);
            assign(tr, &dest, value, predicate);
            break;
        case OP_SUB:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            src(tr, src1, sizeof src1);
            snprintf(value, sizeof value, "%s - %s", src0, src1);
            assign(tr, &dest, value, predicate);
            break;
        case OP_MAD:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            src(tr, src1, sizeof src1);
            src(tr, src2, sizeof src2);
            snprintf(value, sizeof value, "fma(%s, %s, %s)", src0, src1, src2);
            assign(tr, &dest, value, predicate);
            break;
        case OP_MUL:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            src(tr, src1, sizeof src1);
            snprintf(value, sizeof value, "%s * %s", src0, src1);
            assign(tr, &dest, value, predicate);
            break;
        case OP_RCP:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            snprintf(value, sizeof value, "d3d_rcp((%s).x)", src0);
            assign(tr, &dest, value, predicate);
            break;
        case OP_RSQ:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            snprintf(value, sizeof value, "d3d_rsq((%s).x)", src0);
            assign(tr, &dest, value, predicate);
            break;
        case OP_DP3:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            src(tr, src1, sizeof src1);
            snprintf(value, sizeof value, "dot((%s).xyz, (%s).xyz)", src0, src1);
            assign(tr, &dest, value, predicate);
            break;
        case OP_DP4:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            src(tr, src1, sizeof src1);
            snprintf(value, sizeof value, "dot(%s, %s)", src0, src1);
            assign(tr, &dest, value, predicate);
            break;
        case OP_MIN:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            src(tr, src1, sizeof src1);
            snprintf(value, sizeof value, "min(%s, %s)", src0, src1);
            assign(tr, &dest, value, predicate);
            break;
        case OP_MAX:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            src(tr, src1, sizeof src1);
            snprintf(value, sizeof value, "max(%s, %s)", src0, src1);
            assign(tr, &dest, value, predicate);
            break;
        case OP_SLT:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            src(tr, src1, sizeof src1);
            snprintf(value, sizeof value, "float4(%s < %s)", src0, src1);
            assign(tr, &dest, value, predicate);
            break;
        case OP_SGE:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            src(tr, src1, sizeof src1);
            snprintf(value, sizeof value, "float4(%s >= %s)", src0, src1);
            assign(tr, &dest, value, predicate);
            break;
        case OP_EXP:
        case OP_EXPP:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            snprintf(value, sizeof value, "exp2((%s).x)", src0);
            assign(tr, &dest, value, predicate);
            break;
        case OP_LOG:
        case OP_LOGP:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            snprintf(value, sizeof value, "d3d_log((%s).x)", src0);
            assign(tr, &dest, value, predicate);
            break;
        case OP_LIT:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            snprintf(value, sizeof value, "d3d_lit(%s)", src0);
            assign(tr, &dest, value, predicate);
            break;
        case OP_DST:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            src(tr, src1, sizeof src1);
            snprintf(value, sizeof value, "float4(1.0, (%s).y * (%s).y, (%s).z, (%s).w)", src0, src1, src0, src1);
            assign(tr, &dest, value, predicate);
            break;
        case OP_LRP:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            src(tr, src1, sizeof src1);
            src(tr, src2, sizeof src2);
            snprintf(value, sizeof value, "mix(%s, %s, %s)", src2, src1, src0);
            assign(tr, &dest, value, predicate);
            break;
        case OP_FRC:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            snprintf(value, sizeof value, "fract(%s)", src0);
            assign(tr, &dest, value, predicate);
            break;
        case OP_M4x4:
        case OP_M4x3:
        case OP_M3x4:
        case OP_M3x3:
        case OP_M3x2: {   // m4x4 m4x3 m3x4 m3x3 m3x2: rows are consecutive registers
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            int rows = opcode == OP_M4x4   ? 4
                       : opcode == OP_M4x3 ? 3
                       : opcode == OP_M3x4 ? 4
                       : opcode == OP_M3x3 ? 3
                                           : 2;
            int dim = (opcode == OP_M4x4 || opcode == OP_M4x3) ? 4 : 3;
            uint32_t matrix_token = tr->tokens[tr->pc];
            uint32_t matrix_relative = OPERAND_RELATIVE(matrix_token) ? tr->tokens[tr->pc + 1] : 0;
            char components[4][420];
            for (int row_index = 0; row_index < 4; row_index++) {
                char row[400];
                if (row_index < rows) {
                    src_from(tr, matrix_token, matrix_relative, row_index, row, sizeof row);
                    snprintf(components[row_index], sizeof components[row_index],
                             dim == 4 ? "dot(%s, %s)" : "dot((%s).xyz, (%s).xyz)", src0, row);
                } else
                    snprintf(components[row_index], sizeof components[row_index], "0.0");
            }
            snprintf(value, sizeof value, "float4(%s, %s, %s, %s)", components[0], components[1], components[2],
                     components[3]);
            assign(tr, &dest, value, predicate);
            break;
        }
        case OP_POW:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            src(tr, src1, sizeof src1);
            snprintf(value, sizeof value, "d3d_pow((%s).x, (%s).x)", src0, src1);
            assign(tr, &dest, value, predicate);
            break;
        case OP_CRS:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            src(tr, src1, sizeof src1);
            snprintf(value, sizeof value, "float4(cross((%s).xyz, (%s).xyz), 0.0)", src0, src1);
            assign(tr, &dest, value, predicate);
            break;
        case OP_SGN:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            if (tr->major < 3) {
                src(tr, src1, sizeof src1);
                src(tr, src2, sizeof src2);
            }
            snprintf(value, sizeof value, "sign(%s)", src0);
            assign(tr, &dest, value, predicate);
            break;
        case OP_ABS:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            snprintf(value, sizeof value, "abs(%s)", src0);
            assign(tr, &dest, value, predicate);
            break;
        case OP_NRM:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            snprintf(value, sizeof value, "d3d_nrm(%s)", src0);
            assign(tr, &dest, value, predicate);
            break;
        case OP_SINCOS:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            if (tr->major < 3) {
                src(tr, src1, sizeof src1);
                src(tr, src2, sizeof src2);
            }
            snprintf(value, sizeof value, "float4(cos((%s).x), sin((%s).x), 0.0, 0.0)", src0, src0);
            assign(tr, &dest, value, predicate);
            break;
        case OP_MOVA:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            tr->uses_a0 = 1;
            line(tr, "{ int4 t_ = int4(floor(%s + 0.5)); a0.%s = t_.%s; }", src0, dest.mask, dest.mask);
            break;
        case OP_CMP:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            src(tr, src1, sizeof src1);
            src(tr, src2, sizeof src2);
            snprintf(value, sizeof value, "select(%s, %s, %s >= 0.0)", src2, src1, src0);
            assign(tr, &dest, value, predicate);
            break;
        case OP_CND:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            src(tr, src1, sizeof src1);
            src(tr, src2, sizeof src2);
            snprintf(value, sizeof value, "select(%s, %s, %s > 0.5)", src2, src1, src0);
            assign(tr, &dest, value, predicate);
            break;
        case OP_DP2ADD:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            src(tr, src1, sizeof src1);
            src(tr, src2, sizeof src2);
            snprintf(value, sizeof value, "dot((%s).xy, (%s).xy) + (%s).x", src0, src1, src2);
            assign(tr, &dest, value, predicate);
            break;
        case OP_DSX:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            snprintf(value, sizeof value, "dfdx(%s)", src0);
            assign(tr, &dest, value, predicate);
            break;
        case OP_DSY:
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            snprintf(value, sizeof value, "dfdy(%s)", src0);
            assign(tr, &dest, value, predicate);
            break;
        case OP_TEXKILL: {   // texkill: the operand is encoded as a destination; any masked component < 0 discards
            Dst killed;
            dst(tr, &killed);
            line(tr, "if (any((%s).%s < 0.0)) discard_fragment();", killed.name, killed.mask);
            break;
        }
        case OP_TEX:
        case OP_TEXLDD:
        case OP_TEXLDL: {   // texld / texldp / texldb, texldd, texldl
            dst(tr, &dest);
            predicate_token(tr, instruction, predicate, sizeof predicate);
            src(tr, src0, sizeof src0);
            uint32_t sampler_token = tr->tokens[tr->pc];
            int sampler = reg_num(sampler_token);
            src(tr, src1, sizeof src1);
            char gradient_x[400] = "";
            char gradient_y[400] = "";
            if (opcode == OP_TEXLDD) {
                src(tr, gradient_x, sizeof gradient_x);
                src(tr, gradient_y, sizeof gradient_y);
            }
            int texture_type = tr->info->sampler_type[sampler & 15];
            if (!texture_type)
                texture_type = SAMPLER_2D;
            tr->info->samplers |= 1u << sampler;
            const char *coordinate_components = texture_type == SAMPLER_2D ? "xy" : "xyz";
            char coord[500];
            if (opcode == OP_TEX && control == TEXLD_PROJECTED)
                snprintf(coord, sizeof coord, "((%s).%s / (%s).w)", src0, coordinate_components, src0);
            else
                snprintf(coord, sizeof coord, "(%s).%s", src0, coordinate_components);
            if (opcode == OP_TEXLDL)
                snprintf(value, sizeof value, "t%d.sample(z%d, %s, level((%s).w))", sampler, sampler, coord, src0);
            else if (opcode == OP_TEX && control == TEXLD_BIASED)
                snprintf(value, sizeof value, "t%d.sample(z%d, %s, bias((%s).w))", sampler, sampler, coord, src0);
            else if (opcode == OP_TEXLDD)
                snprintf(value, sizeof value,
                         texture_type == SAMPLER_2D ? "t%d.sample(z%d, %s, gradient2d((%s).xy, (%s).xy))"
                                                    : "t%d.sample(z%d, %s, gradientcube((%s).xyz, (%s).xyz))",
                         sampler, sampler, coord, gradient_x, gradient_y);
            else if (!tr->pixel_shader)
                snprintf(value, sizeof value, "t%d.sample(z%d, %s, level(0.0))", sampler, sampler, coord);
            else
                snprintf(value, sizeof value, "t%d.sample(z%d, %s)", sampler, sampler, coord);
            assign(tr, &dest, value, predicate);
            break;
        }
        case OP_SETP: {   // setp_comp dst, src0, src1
            dst(tr, &dest);
            src(tr, src0, sizeof src0);
            src(tr, src1, sizeof src1);
            tr->uses_p0 = 1;
            line(tr, "{ bool4 t_ = (%s %s %s); p0.%s = t_.%s; }", src0, cmp_op((int)control), src1, dest.mask,
                 dest.mask);
            break;
        }
        // flow control
        case OP_IF:
            src(tr, src0, sizeof src0);
            line(tr, "if (bool((%s).x)) {", src0);
            tr->indent++;
            break;
        case OP_IFC:
            src(tr, src0, sizeof src0);
            src(tr, src1, sizeof src1);
            line(tr, "if ((%s).x %s (%s).x) {", src0, cmp_op((int)control), src1);
            tr->indent++;
            break;
        case OP_ELSE:
            tr->indent--;
            line(tr, "} else {");
            tr->indent++;
            break;
        case OP_ENDIF:
            tr->indent--;
            line(tr, "}");
            break;
        case OP_LOOP: {   // loop aL, i#
            tr->pc++;   // aL
            uint32_t count_token = tr->tokens[tr->pc++];
            int number = reg_num(count_token);
            char counts[32];
            snprintf(counts, sizeof counts, (number < 16 && tr->def_i[number]) ? "di%d" : "k.i[%d]", number);
            tr->uses_loop = 1;
            line(tr, "{ int aL_save_ = aL; aL = %s.y; for (int it_ = 0; it_ < min(%s.x, 255); it_++, aL += %s.z) {",
                 counts, counts, counts);
            tr->indent++;
            break;
        }
        case OP_ENDLOOP:
            tr->indent--;
            line(tr, "} aL = aL_save_; }");
            break;
        case OP_REP: {   // rep i#
            uint32_t count_token = tr->tokens[tr->pc++];
            int number = reg_num(count_token);
            char counts[32];
            snprintf(counts, sizeof counts, (number < 16 && tr->def_i[number]) ? "di%d" : "k.i[%d]", number);
            line(tr, "for (int rp_%zu = 0; rp_%zu < min(%s.x, 255); rp_%zu++) {", tr->pc, tr->pc, counts, tr->pc);
            tr->indent++;
            break;
        }
        case OP_ENDREP:
            tr->indent--;
            line(tr, "}");
            break;
        case OP_BREAK:
            line(tr, "break;");
            break;
        case OP_BREAKC:
            src(tr, src0, sizeof src0);
            src(tr, src1, sizeof src1);
            line(tr, "if ((%s).x %s (%s).x) break;", src0, cmp_op((int)control), src1);
            break;
        case OP_BREAKP:
            src(tr, src0, sizeof src0);
            line(tr, "if (bool((%s).x)) break;", src0);
            break;
        case OP_RET:
            line(tr, "return;");
            break;
        case OP_CALL:
        case OP_CALLNZ:
        case OP_LABEL:
            fail(tr, "subroutines (call/label) are not supported yet");
            break;
        default:
            fail(tr, "opcode %u", opcode);
            break;
        }
        tr->pc = next;
    }
}

int d3d9_translate_shader(const uint32_t *tokens, size_t token_count, ShaderInfo *info) {
    memset(info, 0, sizeof *info);
    Translator tr = { 0 };
    tr.tokens = tokens;
    tr.token_count = token_count;
    tr.info = info;
    uint32_t version = tokens[0];
    info->version = version;
    tr.pixel_shader = (version >> 16) == SHADER_VERSION_PIXEL;
    tr.major = (int)((version >> 8) & 0xFF);
    tr.minor = (int)(version & 0xFF);
    info->stage = tr.pixel_shader;
    uint32_t hash = FNV1A_OFFSET_BASIS;   // FNV-1a over the tokens
    for (size_t i = 0; i < token_count; i++) {
        hash ^= tokens[i];
        hash *= FNV1A_PRIME;
    }
    info->hash = hash;
    if ((version >> 16) != SHADER_VERSION_VERTEX && (version >> 16) != SHADER_VERSION_PIXEL) {
        snprintf(info->error, sizeof info->error, "not a shader (0x%08x)", version);
        return 0;
    }
    if (tr.major < 2) {
        snprintf(info->error, sizeof info->error, "shader model %d.%d is not supported", tr.major, tr.minor);
        return 0;
    }
    // SM2 vertex shaders have fixed outputs; SM2 pixel shaders fixed inputs (v0/v1 = COLOR0/1, t# = TEXCOORD#)
    prepass(&tr);
    emit(&tr);
    if (tr.failed)
        return 0;
    info->color_mask = (uint8_t)tr.color_outputs;
    info->writes_depth = (uint8_t)tr.writes_depth;
    // assemble the body function
    TextBuffer out = { 0 };
    if (tr.pixel_shader)
        append(&out, "static void ps_%08x(thread PSRegs &in, thread PSORegs &o, constant PSConsts &k", hash);
    else
        append(&out, "static void vs_%08x(thread float4 *v, thread VSRegs &o, constant VSConsts &k", hash);
    for (int sampler = 0; sampler < 16; sampler++)
        if (info->samplers & (1u << sampler)) {
            int texture_type = info->sampler_type[sampler] ? info->sampler_type[sampler] : SAMPLER_2D;
            append(&out, ", %s<float> t%d, sampler z%d",
                   texture_type == SAMPLER_CUBE     ? "texturecube"
                   : texture_type == SAMPLER_VOLUME ? "texture3d"
                                                    : "texture2d",
                   sampler, sampler);
        }
    append(&out, ") {\n");
    for (int number = 0; number < tr.temps; number++)
        append(&out, "    float4 r%d = float4(0.0);\n", number);
    for (int number = 0; number < 256; number++)
        if (tr.def_f[number])
            append(&out, "    const float4 d%d = float4(%.9g, %.9g, %.9g, %.9g);\n", number, tr.def_fv[number][0],
                   tr.def_fv[number][1], tr.def_fv[number][2], tr.def_fv[number][3]);
    for (int number = 0; number < 16; number++)
        if (tr.def_i[number])
            append(&out, "    const int4 di%d = int4(%d, %d, %d, %d);\n", number, tr.def_iv[number][0],
                   tr.def_iv[number][1], tr.def_iv[number][2], tr.def_iv[number][3]);
    for (int number = 0; number < 16; number++)
        if (tr.def_b[number])
            append(&out, "    const bool db%d = %s;\n", number, tr.def_bv[number] ? "true" : "false");
    if (tr.uses_a0)
        append(&out, "    int4 a0 = int4(0);\n");
    if (tr.uses_p0)
        append(&out, "    bool4 p0 = bool4(false);\n");
    append(&out, "    int aL = 0; (void)aL;\n");
    append(&out, "%s}\n", tr.body.text ? tr.body.text : "");
    free(tr.body.text);
    info->msl = out.text;
    return 1;
}

size_t d3d9_shader_length(const uint32_t *tokens, size_t max_tokens) {
    size_t pc = 1;
    while (pc < max_tokens) {
        uint32_t instruction = tokens[pc];
        uint32_t opcode = instruction & OPCODE_MASK;
        if (opcode == OP_END)
            return pc + 1;
        if (opcode == OP_COMMENT)
            pc += 1 + COMMENT_LENGTH(instruction);
        else
            pc += 1 + INSTRUCTION_LENGTH(instruction);
    }
    return 0;
}

static void texture_parameters(TextBuffer *out, const ShaderInfo *shader, int call) {
    for (int i = 0; i < 16; i++)
        if (shader->samplers & (1u << i)) {
            int texture_type = shader->sampler_type[i] ? shader->sampler_type[i] : SAMPLER_2D;
            if (call)
                append(out, ", t%d, z%d", i, i);
            else
                append(out, ", %s<float> t%d [[texture(%d)]], sampler z%d [[sampler(%d)]]",
                       texture_type == SAMPLER_CUBE     ? "texturecube"
                       : texture_type == SAMPLER_VOLUME ? "texture3d"
                                                        : "texture2d",
                       i, i, i, i);
        }
}

char *d3d9_vs_source(const ShaderInfo *vs, const char *vertex_input, const char *fetch) {
    TextBuffer out = { 0 };
    append(&out, "%s", d3d9_msl_prelude);
    out.length += 0;
    // the body can be long: copy it in directly
    size_t body_length = strlen(vs->msl);
    if (out.length + body_length + 1 > out.capacity) {
        out.capacity = out.length + body_length + 4096;
        out.text = realloc(out.text, out.capacity);
    }
    memcpy(out.text + out.length, vs->msl, body_length + 1);
    out.length += body_length;
    append(&out, "%s\n", vertex_input ? vertex_input : "struct VSIn { float4 dummy [[attribute(0)]]; };");
    append(&out, "vertex VSOut vs_main(VSIn in [[stage_in]], constant VSConsts &k [[buffer(0)]]");
    texture_parameters(&out, vs, 0);
    append(&out, ") {\n    float4 v[16];\n    for (int i = 0; i < 16; i++) v[i] = float4(0.0, 0.0, 0.0, 1.0);\n");
    append(&out, "%s\n", fetch ? fetch : "    (void)in;");
    append(&out, "    VSRegs o = {};\n    o.COLOR0 = float4(1.0); o.COLOR1 = float4(0.0);\n    vs_%08x(v, o, k",
           vs->hash);
    texture_parameters(&out, vs, 1);
    append(&out, ");\n    return vs_out_from(o, k);\n}\n");
    return out.text;
}

char *d3d9_ps_source(const ShaderInfo *ps) {
    TextBuffer out = { 0 };
    append(&out, "%s", d3d9_msl_prelude);
    size_t body_length = strlen(ps->msl);
    if (out.length + body_length + 1 > out.capacity) {
        out.capacity = out.length + body_length + 4096;
        out.text = realloc(out.text, out.capacity);
    }
    memcpy(out.text + out.length, ps->msl, body_length + 1);
    out.length += body_length;
    append(&out, "struct PSOutC {");
    for (int i = 0; i < 4; i++)
        if (ps->color_mask & (1 << i))
            append(&out, " float4 c%d [[color(%d)]];", i, i);
    if (ps->writes_depth)
        append(&out, " float depth [[depth(any)]];");
    if (!ps->color_mask && !ps->writes_depth)
        append(&out, " float4 c0 [[color(0)]];");
    append(&out, " };\n");
    append(
        &out,
        "fragment PSOutC ps_main(PSIn in [[stage_in]], bool face [[front_facing]], constant PSConsts &k [[buffer(0)]]");
    texture_parameters(&out, ps, 0);
    append(&out, ") {\n    PSRegs r; ps_regs_from(r, in, face);\n    PSORegs o = {};\n    ps_%08x(r, o, k", ps->hash);
    texture_parameters(&out, ps, 1);
    append(&out, ");\n");
    // alpha test (D3DRS_ALPHATESTENABLE): alpha_ref = (ref, enabled, D3DCMPFUNC)
    append(&out,
           "    if (k.alpha_ref.y != 0.0) { float a = o.color0.w, ref = k.alpha_ref.x; int f = int(k.alpha_ref.z); "
           "bool pass =\n"
           "        f == 1 ? false : f == 2 ? a < ref : f == 3 ? a == ref : f == 4 ? a <= ref : f == 5 ? a > ref : f "
           "== 6 ? a != ref : f == 7 ? a >= ref : true;\n"
           "        if (!pass) discard_fragment(); }\n");
    append(&out, "    PSOutC res;\n");
    for (int i = 0; i < 4; i++)
        if (ps->color_mask & (1 << i))
            append(&out, "    res.c%d = o.color%d;\n", i, i);
    if (ps->writes_depth)
        append(&out, "    res.depth = o.depth4.x;\n");
    if (!ps->color_mask && !ps->writes_depth)
        append(&out, "    res.c0 = float4(0.0);\n");
    append(&out, "    return res;\n}\n");
    return out.text;
}
