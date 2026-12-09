// D3DReflect (d3dcompiler_47.dll), for a game that reads its compiled shaders' layout (FW_OPTIONAL +=
// d3dcompiler_reflect; Makefiles with D3D11_BACKEND = dxmt get it).
//
// An engine that ships compiled DXBC shaders asks D3DReflect what each one uses: its constant buffers and their
// variables, the textures, samplers and buffers it binds, and its input and output parameters. The answer is an
// ID3D11ShaderReflection object. Here the DXBC container is read on the Mac (its RDEF, ISGN/ISG1, OSGN/OSG1/OSG5
// and PCSG parts) and the objects the game calls are built from runtime functions, as DirectInput's are (dinput.c).
//
// What it doesn't do:
// - The instruction statistics (InstructionCount, TempRegisterCount... in D3D11_SHADER_DESC, GetMovInstructionCount
//   and the like): they come from the STAT part, which isn't read. They are reported as 0.
// - Interfaces (dynamic shader linkage): GetNumInterfaceSlots reports 0 and a variable's GetInterfaceSlot fails.
// - Type comparison and classes (IsEqual, GetSubType, GetBaseClass, IsOfType, ImplementsInterface).
// D3DCompile isn't here: a game that compiles HLSL at run time needs a compiler.
#include "rt.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define S_OK 0
#define S_FALSE 1
#define E_FAIL 0x80004005u
#define E_NOINTERFACE 0x80004002u
#define E_INVALIDARG 0x80070057u
#define E_OUTOFMEMORY 0x8007000Eu

// ---------------- the shader's layout, read from its DXBC container ----------------

// A type of a constant buffer variable (D3D11_SHADER_TYPE_DESC), and the members of a struct.
typedef struct ShaderType {
    uint64_t vtable;   // first, as the game's ID3D11ShaderReflectionType points at it
    uint32_t class_;   // D3D_SHADER_VARIABLE_CLASS
    uint32_t type;   // D3D_SHADER_VARIABLE_TYPE
    uint32_t rows;
    uint32_t columns;
    uint32_t elements;
    uint32_t member_count;
    uint32_t offset;   // a member's offset in its struct; 0 for a variable's own type
    const char *name;   // NULL before shader model 5
    struct ShaderType *members;
    const char **member_names;
} ShaderType;

struct ConstantBuffer;

// A variable of a constant buffer (D3D11_SHADER_VARIABLE_DESC).
typedef struct {
    uint64_t vtable;
    const char *name;
    uint32_t start_offset;
    uint32_t size;
    uint32_t flags;
    const void *default_value;   // NULL when the shader has none
    uint32_t start_texture;
    uint32_t texture_size;
    uint32_t start_sampler;
    uint32_t sampler_size;
    ShaderType *type;
    struct ConstantBuffer *buffer;
} Variable;

// A constant buffer, or a texture buffer or structured buffer's layout (D3D11_SHADER_BUFFER_DESC).
typedef struct ConstantBuffer {
    uint64_t vtable;
    const char *name;
    uint32_t type;   // D3D_CBUFFER_TYPE
    uint32_t size;
    uint32_t flags;
    uint32_t variable_count;
    Variable *variables;
} ConstantBuffer;

// A resource the shader binds (D3D11_SHADER_INPUT_BIND_DESC).
typedef struct {
    const char *name;
    uint32_t type;   // D3D_SHADER_INPUT_TYPE
    uint32_t bind_point;
    uint32_t bind_count;
    uint32_t flags;
    uint32_t return_type;
    uint32_t dimension;
    uint32_t samples;
} Binding;

// An input, output or patch constant parameter (D3D11_SIGNATURE_PARAMETER_DESC).
typedef struct {
    const char *semantic_name;
    uint32_t semantic_index;
    uint32_t register_index;
    uint32_t system_value;
    uint32_t component_type;
    uint8_t mask;
    uint8_t read_write_mask;
    uint32_t stream;
    uint32_t min_precision;
} Parameter;

typedef struct {
    Parameter *parameters;
    uint32_t count;
} Signature;

// The ID3D11ShaderReflection object: the shader's layout, pointing into its own copy of the DXBC container.
typedef struct {
    uint64_t vtable;
    atomic_uint references;
    uint8_t *container;
    uint32_t version;   // D3D11_SHADER_DESC.Version: program type << 16 | major << 4 | minor
    const char *creator;
    uint32_t flags;
    uint32_t buffer_count;
    ConstantBuffer *buffers;
    uint32_t binding_count;
    Binding *bindings;
    Signature inputs;
    Signature outputs;
    Signature patch_constants;
} Reflection;

// A part of the container: its four-letter tag and its bytes.
typedef struct {
    const uint8_t *data;
    uint32_t size;
} Part;

static uint32_t read_u32(const uint8_t *bytes) {
    uint32_t value;
    memcpy(&value, bytes, 4);
    return value;
}
static uint16_t read_u16(const uint8_t *bytes) {
    uint16_t value;
    memcpy(&value, bytes, 2);
    return value;
}
static uint32_t fourcc(const char *tag) {
    return read_u32((const uint8_t *)tag);
}

// The DXBC container: "DXBC", a 16-byte checksum, a version, its size, the number of parts and each one's offset.
// A part is its tag, its size and its bytes.
enum { CONTAINER_SIZE = 24, CONTAINER_PART_COUNT = 28, CONTAINER_PART_OFFSETS = 32, PART_HEADER = 8 };

static int find_part(const uint8_t *container, uint32_t size, const char *tag, Part *part) {
    if (size < CONTAINER_PART_OFFSETS || read_u32(container) != fourcc("DXBC"))
        return 0;
    uint32_t part_count = read_u32(container + CONTAINER_PART_COUNT);
    for (uint32_t i = 0; i < part_count; i++) {
        uint32_t offset_position = CONTAINER_PART_OFFSETS + 4 * i;
        if (offset_position + 4 > size)
            return 0;
        uint32_t offset = read_u32(container + offset_position);
        if (offset > size - PART_HEADER)
            return 0;
        uint32_t part_size = read_u32(container + offset + 4);
        if (part_size > size - offset - PART_HEADER)
            return 0;
        if (read_u32(container + offset) == fourcc(tag)) {
            part->data = container + offset + PART_HEADER;
            part->size = part_size;
            return 1;
        }
    }
    return 0;
}

// A string at an offset in a part, or NULL where it doesn't fit (the strings end with a zero byte).
static const char *string_at(const Part *part, uint32_t offset) {
    if (offset >= part->size || !memchr(part->data + offset, 0, part->size - offset))
        return NULL;
    return (const char *)part->data + offset;
}
static int fits(const Part *part, uint32_t offset, uint32_t length) {
    return offset <= part->size && length <= part->size - offset;
}

// ---- RDEF: constant buffers, their variables and types, and bindings ----
// Header: buffer count and offset, binding count and offset, target (program type << 16 | major << 8 | minor << 0
// in the low half as 0x0500), flags, creator string; shader model 5 adds "RD11" and the record sizes.
enum {
    RDEF_BUFFER_COUNT = 0,
    RDEF_BUFFERS = 4,
    RDEF_BINDING_COUNT = 8,
    RDEF_BINDINGS = 12,
    RDEF_TARGET = 16,
    RDEF_FLAGS = 20,
    RDEF_CREATOR = 24,
    RDEF_HEADER_SIZE = 28,
};
enum { BUFFER_RECORD = 24, BINDING_RECORD = 32, MEMBER_RECORD = 12 };
enum { VARIABLE_RECORD_SM4 = 24, VARIABLE_RECORD_SM5 = 40, TYPE_RECORD_SM4 = 16, TYPE_RECORD_SM5 = 36 };
enum { TYPE_NAME_SM5 = 32, MAX_TYPE_DEPTH = 32 };

static int read_type(const Part *rdef, uint32_t offset, int shader_model_5, int depth, ShaderType *type);

static int read_members(const Part *rdef, uint32_t offset, int shader_model_5, int depth, ShaderType *type) {
    if (!type->member_count)
        return 1;
    if (!fits(rdef, offset, type->member_count * MEMBER_RECORD))
        return 0;
    type->members = calloc(type->member_count, sizeof *type->members);
    type->member_names = calloc(type->member_count, sizeof *type->member_names);
    if (!type->members || !type->member_names)
        return 0;
    for (uint32_t i = 0; i < type->member_count; i++) {
        const uint8_t *record = rdef->data + offset + i * MEMBER_RECORD;
        type->member_names[i] = string_at(rdef, read_u32(record));
        if (!read_type(rdef, read_u32(record + 4), shader_model_5, depth + 1, &type->members[i]))
            return 0;
        type->members[i].offset = read_u32(record + 8);
    }
    return 1;
}

static int read_type(const Part *rdef, uint32_t offset, int shader_model_5, int depth, ShaderType *type) {
    uint32_t record_size = shader_model_5 ? TYPE_RECORD_SM5 : TYPE_RECORD_SM4;
    if (depth > MAX_TYPE_DEPTH || !fits(rdef, offset, record_size))
        return 0;
    const uint8_t *record = rdef->data + offset;
    type->class_ = read_u16(record);
    type->type = read_u16(record + 2);
    type->rows = read_u16(record + 4);
    type->columns = read_u16(record + 6);
    type->elements = read_u16(record + 8);
    type->member_count = read_u16(record + 10);
    type->name = shader_model_5 ? string_at(rdef, read_u32(record + TYPE_NAME_SM5)) : NULL;
    return read_members(rdef, read_u32(record + 12), shader_model_5, depth, type);
}

static int read_variable(const Part *rdef, const uint8_t *record, int shader_model_5, Variable *variable) {
    variable->name = string_at(rdef, read_u32(record));
    variable->start_offset = read_u32(record + 4);
    variable->size = read_u32(record + 8);
    variable->flags = read_u32(record + 12);
    uint32_t default_value = read_u32(record + 20);
    if (default_value && fits(rdef, default_value, variable->size))
        variable->default_value = rdef->data + default_value;
    if (shader_model_5) {
        variable->start_texture = read_u32(record + 24);
        variable->texture_size = read_u32(record + 28);
        variable->start_sampler = read_u32(record + 32);
        variable->sampler_size = read_u32(record + 36);
    } else {   // as D3DReflect reports them for older shaders
        variable->start_texture = 0xFFFFFFFFu;
        variable->start_sampler = 0xFFFFFFFFu;
    }
    variable->type = calloc(1, sizeof *variable->type);
    return variable->type && read_type(rdef, read_u32(record + 16), shader_model_5, 0, variable->type);
}

static int read_buffers(const Part *rdef, int shader_model_5, Reflection *reflection) {
    uint32_t count = read_u32(rdef->data + RDEF_BUFFER_COUNT);
    uint32_t offset = read_u32(rdef->data + RDEF_BUFFERS);
    if (!count)
        return 1;
    if (!fits(rdef, offset, count * BUFFER_RECORD))
        return 0;
    reflection->buffers = calloc(count, sizeof *reflection->buffers);
    if (!reflection->buffers)
        return 0;
    reflection->buffer_count = count;
    uint32_t variable_record = shader_model_5 ? VARIABLE_RECORD_SM5 : VARIABLE_RECORD_SM4;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *record = rdef->data + offset + i * BUFFER_RECORD;
        ConstantBuffer *buffer = &reflection->buffers[i];
        buffer->name = string_at(rdef, read_u32(record));
        buffer->variable_count = read_u32(record + 4);
        uint32_t variables = read_u32(record + 8);
        buffer->size = read_u32(record + 12);
        buffer->flags = read_u32(record + 16);
        buffer->type = read_u32(record + 20);
        if (!buffer->variable_count)
            continue;
        if (!fits(rdef, variables, buffer->variable_count * variable_record))
            return 0;
        buffer->variables = calloc(buffer->variable_count, sizeof *buffer->variables);
        if (!buffer->variables)
            return 0;
        for (uint32_t k = 0; k < buffer->variable_count; k++) {
            buffer->variables[k].buffer = buffer;
            if (!read_variable(rdef, rdef->data + variables + k * variable_record, shader_model_5,
                               &buffer->variables[k]))
                return 0;
        }
    }
    return 1;
}

static int read_bindings(const Part *rdef, Reflection *reflection) {
    uint32_t count = read_u32(rdef->data + RDEF_BINDING_COUNT);
    uint32_t offset = read_u32(rdef->data + RDEF_BINDINGS);
    if (!count)
        return 1;
    if (!fits(rdef, offset, count * BINDING_RECORD))
        return 0;
    reflection->bindings = calloc(count, sizeof *reflection->bindings);
    if (!reflection->bindings)
        return 0;
    reflection->binding_count = count;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *record = rdef->data + offset + i * BINDING_RECORD;
        Binding *binding = &reflection->bindings[i];
        binding->name = string_at(rdef, read_u32(record));
        binding->type = read_u32(record + 4);
        binding->return_type = read_u32(record + 8);
        binding->dimension = read_u32(record + 12);
        binding->samples = read_u32(record + 16);
        binding->bind_point = read_u32(record + 20);
        binding->bind_count = read_u32(record + 24);
        binding->flags = read_u32(record + 28);
    }
    return 1;
}

static int read_resource_definitions(const Part *rdef, Reflection *reflection) {
    if (!fits(rdef, 0, RDEF_HEADER_SIZE))
        return 0;
    uint32_t target = read_u32(rdef->data + RDEF_TARGET);
    int shader_model_5 = ((target >> 8) & 0xFF) >= 5;
    reflection->flags = read_u32(rdef->data + RDEF_FLAGS);
    reflection->creator = string_at(rdef, read_u32(rdef->data + RDEF_CREATOR));
    return read_buffers(rdef, shader_model_5, reflection) && read_bindings(rdef, reflection);
}

// ---- signatures: ISGN/OSGN/PCSG (24-byte elements), ISG1/OSG1/PSG1 (32: stream first, minimum precision last),
// OSG5 (28: stream first) ----
enum { SIGNATURE_HEADER = 8 };
typedef enum { ELEMENTS_PLAIN, ELEMENTS_WITH_STREAM, ELEMENTS_WITH_STREAM_AND_PRECISION } ElementForm;

static int read_signature(const Part *part, ElementForm form, Signature *signature) {
    if (!fits(part, 0, SIGNATURE_HEADER))
        return 0;
    uint32_t count = read_u32(part->data);
    uint32_t offset = read_u32(part->data + 4);
    uint32_t element_size = form == ELEMENTS_PLAIN ? 24 : form == ELEMENTS_WITH_STREAM ? 28 : 32;
    if (!count)
        return 1;
    if (!fits(part, offset, count * element_size))
        return 0;
    signature->parameters = calloc(count, sizeof *signature->parameters);
    if (!signature->parameters)
        return 0;
    signature->count = count;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *element = part->data + offset + i * element_size;
        Parameter *parameter = &signature->parameters[i];
        if (form != ELEMENTS_PLAIN) {
            parameter->stream = read_u32(element);
            element += 4;
        }
        parameter->semantic_name = string_at(part, read_u32(element));
        parameter->semantic_index = read_u32(element + 4);
        parameter->system_value = read_u32(element + 8);
        parameter->component_type = read_u32(element + 12);
        parameter->register_index = read_u32(element + 16);
        parameter->mask = element[20];
        parameter->read_write_mask = element[21];
        if (form == ELEMENTS_WITH_STREAM_AND_PRECISION)
            parameter->min_precision = read_u32(element + 24);
    }
    return 1;
}

// The first of the given signature parts the container has (none: an empty signature).
static int read_any_signature(const uint8_t *container, uint32_t size, const char *plain, const char *with_stream,
                              const char *with_precision, Signature *signature) {
    Part part;
    if (with_precision && find_part(container, size, with_precision, &part))
        return read_signature(&part, ELEMENTS_WITH_STREAM_AND_PRECISION, signature);
    if (with_stream && find_part(container, size, with_stream, &part))
        return read_signature(&part, ELEMENTS_WITH_STREAM, signature);
    if (find_part(container, size, plain, &part))
        return read_signature(&part, ELEMENTS_PLAIN, signature);
    return 1;
}

// The program's version token, the first word of its SHEX (shader model 5) or SHDR (4) part.
static uint32_t read_version(const uint8_t *container, uint32_t size) {
    Part part;
    if ((find_part(container, size, "SHEX", &part) || find_part(container, size, "SHDR", &part)) && part.size >= 4)
        return read_u32(part.data);
    return 0;
}

static void free_type(ShaderType *type) {
    for (uint32_t i = 0; type->members && i < type->member_count; i++)
        free_type(&type->members[i]);
    free(type->members);
    free(type->member_names);
}
static void free_reflection(Reflection *reflection) {
    for (uint32_t i = 0; reflection->buffers && i < reflection->buffer_count; i++) {
        ConstantBuffer *buffer = &reflection->buffers[i];
        for (uint32_t k = 0; buffer->variables && k < buffer->variable_count; k++) {
            if (buffer->variables[k].type)
                free_type(buffer->variables[k].type);
            free(buffer->variables[k].type);
        }
        free(buffer->variables);
    }
    free(reflection->buffers);
    free(reflection->bindings);
    free(reflection->inputs.parameters);
    free(reflection->outputs.parameters);
    free(reflection->patch_constants.parameters);
    free(reflection->container);
    free(reflection);
}

// The layout of a compiled shader, or NULL when the container can't be read.
static Reflection *read_shader(const uint8_t *data, uint32_t size) {
    Reflection *reflection = calloc(1, sizeof *reflection);
    if (!reflection)
        return NULL;
    reflection->container = malloc(size);
    if (!reflection->container) {
        free(reflection);
        return NULL;
    }
    memcpy(reflection->container, data, size);
    const uint8_t *container = reflection->container;
    Part rdef;
    int read = read_u32(container) == fourcc("DXBC") && size >= CONTAINER_PART_OFFSETS &&
               read_u32(container + CONTAINER_SIZE) <= size;
    if (read && find_part(container, size, "RDEF", &rdef))
        read = read_resource_definitions(&rdef, reflection);
    read = read && read_any_signature(container, size, "ISGN", NULL, "ISG1", &reflection->inputs);
    read = read && read_any_signature(container, size, "OSGN", "OSG5", "OSG1", &reflection->outputs);
    read = read && read_any_signature(container, size, "PCSG", NULL, "PSG1", &reflection->patch_constants);
    if (!read) {
        free_reflection(reflection);
        return NULL;
    }
    reflection->version = read_version(container, size);
    return reflection;
}

// ---------------- the objects the game calls ----------------
// A method's This is the object, whose first word is its vtable. Out-of-range lookups return an invalid object of
// the right kind, as Direct3D does: its GetDesc fails.

static uint64_t reflection_vtable[22];
static uint64_t buffer_vtable[3];
static uint64_t variable_vtable[4];
static uint64_t type_vtable[11];
static ConstantBuffer invalid_buffer;
static Variable invalid_variable;
static ShaderType invalid_type;

static const uint8_t IID_IUnknown[16] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                          0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 };
// {8d536ca1-0cca-4956-a837-786963755584}
static const uint8_t IID_ID3D11ShaderReflection[16] = { 0xA1, 0x6C, 0x53, 0x8D, 0xCA, 0x0C, 0x56, 0x49,
                                                        0xA8, 0x37, 0x78, 0x69, 0x63, 0x75, 0x55, 0x84 };

static Reflection *reflection_of(CPU *c) {
    return PTR(A0);
}
static int names_match(const char *name, uint64_t wanted) {
    return name && wanted && !strcmp(name, PTR(wanted));
}

// D3D11_SHADER_DESC: Version, Creator (a pointer), Flags, then counts; the rest (statistics) stays 0
enum { SHADER_DESC_SIZE = 160 };
static void reflection_GetDesc(CPU *c) {
    Reflection *reflection = reflection_of(c);
    uint64_t desc = A1;
    if (!desc) {
        RET(E_FAIL);
        return;
    }
    memset(PTR(desc), 0, SHADER_DESC_SIZE);
    wr32(desc + 0, reflection->version);
    wr64(desc + 8, G(reflection->creator));
    wr32(desc + 16, reflection->flags);
    wr32(desc + 20, reflection->buffer_count);
    wr32(desc + 24, reflection->binding_count);
    wr32(desc + 28, reflection->inputs.count);
    wr32(desc + 32, reflection->outputs.count);
    wr32(desc + 124, reflection->patch_constants.count);
    RET(S_OK);
}

static void reflection_QueryInterface(CPU *c) {
    uint64_t interface_id = A1;
    uint64_t out = A2;
    if (!out) {
        RET(E_INVALIDARG);
        return;
    }
    if (!memcmp(PTR(interface_id), IID_ID3D11ShaderReflection, 16) || !memcmp(PTR(interface_id), IID_IUnknown, 16)) {
        atomic_fetch_add(&reflection_of(c)->references, 1);
        wr64(out, A0);
        RET(S_OK);
        return;
    }
    wr64(out, 0);
    RET(E_NOINTERFACE);
}
static void reflection_AddRef(CPU *c) {
    RET(atomic_fetch_add(&reflection_of(c)->references, 1) + 1);
}
static void reflection_Release(CPU *c) {
    Reflection *reflection = reflection_of(c);
    uint32_t left = atomic_fetch_sub(&reflection->references, 1) - 1;
    if (!left)
        free_reflection(reflection);
    RET(left);
}

static void reflection_GetConstantBufferByIndex(CPU *c) {
    Reflection *reflection = reflection_of(c);
    uint32_t index = (uint32_t)A1;
    RET(G(index < reflection->buffer_count ? &reflection->buffers[index] : &invalid_buffer));
}
static void reflection_GetConstantBufferByName(CPU *c) {
    Reflection *reflection = reflection_of(c);
    for (uint32_t i = 0; i < reflection->buffer_count; i++)
        if (names_match(reflection->buffers[i].name, A1)) {
            RET(G(&reflection->buffers[i]));
            return;
        }
    RET(G(&invalid_buffer));
}

// D3D11_SHADER_INPUT_BIND_DESC
static void write_binding(uint64_t desc, const Binding *binding) {
    wr64(desc + 0, G(binding->name));
    wr32(desc + 8, binding->type);
    wr32(desc + 12, binding->bind_point);
    wr32(desc + 16, binding->bind_count);
    wr32(desc + 20, binding->flags);
    wr32(desc + 24, binding->return_type);
    wr32(desc + 28, binding->dimension);
    wr32(desc + 32, binding->samples);
}
static void reflection_GetResourceBindingDesc(CPU *c) {
    Reflection *reflection = reflection_of(c);
    uint32_t index = (uint32_t)A1;
    if (!A2 || index >= reflection->binding_count) {
        RET(E_INVALIDARG);
        return;
    }
    write_binding(A2, &reflection->bindings[index]);
    RET(S_OK);
}
static void reflection_GetResourceBindingDescByName(CPU *c) {
    Reflection *reflection = reflection_of(c);
    for (uint32_t i = 0; A2 && i < reflection->binding_count; i++)
        if (names_match(reflection->bindings[i].name, A1)) {
            write_binding(A2, &reflection->bindings[i]);
            RET(S_OK);
            return;
        }
    RET(E_INVALIDARG);
}

// D3D11_SIGNATURE_PARAMETER_DESC
static void get_parameter(CPU *c, const Signature *signature) {
    uint32_t index = (uint32_t)A1;
    uint64_t desc = A2;
    if (!desc || index >= signature->count) {
        RET(E_INVALIDARG);
        return;
    }
    const Parameter *parameter = &signature->parameters[index];
    memset(PTR(desc), 0, 40);
    wr64(desc + 0, G(parameter->semantic_name));
    wr32(desc + 8, parameter->semantic_index);
    wr32(desc + 12, parameter->register_index);
    wr32(desc + 16, parameter->system_value);
    wr32(desc + 20, parameter->component_type);
    wr8(desc + 24, parameter->mask);
    wr8(desc + 25, parameter->read_write_mask);
    wr32(desc + 28, parameter->stream);
    wr32(desc + 32, parameter->min_precision);
    RET(S_OK);
}
static void reflection_GetInputParameterDesc(CPU *c) {
    get_parameter(c, &reflection_of(c)->inputs);
}
static void reflection_GetOutputParameterDesc(CPU *c) {
    get_parameter(c, &reflection_of(c)->outputs);
}
static void reflection_GetPatchConstantParameterDesc(CPU *c) {
    get_parameter(c, &reflection_of(c)->patch_constants);
}

static void reflection_GetVariableByName(CPU *c) {
    Reflection *reflection = reflection_of(c);
    for (uint32_t i = 0; i < reflection->buffer_count; i++) {
        ConstantBuffer *buffer = &reflection->buffers[i];
        for (uint32_t k = 0; k < buffer->variable_count; k++)
            if (names_match(buffer->variables[k].name, A1)) {
                RET(G(&buffer->variables[k]));
                return;
            }
    }
    RET(G(&invalid_variable));
}

// the statistics, interface slots and the like that aren't read (see the top of the file)
static void return_zero(CPU *c) {
    RET(0);
}
// GetThreadGroupSize(*x, *y, *z) -> total
static void reflection_GetThreadGroupSize(CPU *c) {
    for (int i = 1; i <= 3; i++) {
        uint64_t out = i == 1 ? A1 : i == 2 ? A2 : A3;
        if (out)
            wr32(out, 0);
    }
    RET(0);
}
// GetMinFeatureLevel(*level): 10_0 for shader model 4, 11_0 for 5
static void reflection_GetMinFeatureLevel(CPU *c) {
    Reflection *reflection = reflection_of(c);
    if (!A1) {
        RET(E_INVALIDARG);
        return;
    }
    uint32_t major = (reflection->version >> 4) & 0xF;
    wr32(A1, major >= 5 ? 0xB000 : 0xA000);
    RET(S_OK);
}

// ---- ID3D11ShaderReflectionConstantBuffer ----
static void buffer_GetDesc(CPU *c) {
    ConstantBuffer *buffer = PTR(A0);
    uint64_t desc = A1;
    if (buffer == &invalid_buffer || !desc) {
        RET(E_FAIL);
        return;
    }
    wr64(desc + 0, G(buffer->name));
    wr32(desc + 8, buffer->type);
    wr32(desc + 12, buffer->variable_count);
    wr32(desc + 16, buffer->size);
    wr32(desc + 20, buffer->flags);
    RET(S_OK);
}
static void buffer_GetVariableByIndex(CPU *c) {
    ConstantBuffer *buffer = PTR(A0);
    uint32_t index = (uint32_t)A1;
    RET(G(index < buffer->variable_count ? &buffer->variables[index] : &invalid_variable));
}
static void buffer_GetVariableByName(CPU *c) {
    ConstantBuffer *buffer = PTR(A0);
    for (uint32_t k = 0; k < buffer->variable_count; k++)
        if (names_match(buffer->variables[k].name, A1)) {
            RET(G(&buffer->variables[k]));
            return;
        }
    RET(G(&invalid_variable));
}

// ---- ID3D11ShaderReflectionVariable ----
static void variable_GetDesc(CPU *c) {
    Variable *variable = PTR(A0);
    uint64_t desc = A1;
    if (variable == &invalid_variable || !desc) {
        RET(E_FAIL);
        return;
    }
    wr64(desc + 0, G(variable->name));
    wr32(desc + 8, variable->start_offset);
    wr32(desc + 12, variable->size);
    wr32(desc + 16, variable->flags);
    wr64(desc + 24, G(variable->default_value));
    wr32(desc + 32, variable->start_texture);
    wr32(desc + 36, variable->texture_size);
    wr32(desc + 40, variable->start_sampler);
    wr32(desc + 44, variable->sampler_size);
    RET(S_OK);
}
static void variable_GetType(CPU *c) {
    Variable *variable = PTR(A0);
    RET(G(variable->type ? variable->type : &invalid_type));
}
static void variable_GetBuffer(CPU *c) {
    Variable *variable = PTR(A0);
    RET(G(variable->buffer ? variable->buffer : &invalid_buffer));
}
static void variable_GetInterfaceSlot(CPU *c) {
    RET(0xFFFFFFFFu);
}

// ---- ID3D11ShaderReflectionType ----
static void type_GetDesc(CPU *c) {
    ShaderType *type = PTR(A0);
    uint64_t desc = A1;
    if (type == &invalid_type || !desc) {
        RET(E_FAIL);
        return;
    }
    wr32(desc + 0, type->class_);
    wr32(desc + 4, type->type);
    wr32(desc + 8, type->rows);
    wr32(desc + 12, type->columns);
    wr32(desc + 16, type->elements);
    wr32(desc + 20, type->member_count);
    wr32(desc + 24, type->offset);
    wr64(desc + 32, G(type->name));
    RET(S_OK);
}
static void type_GetMemberTypeByIndex(CPU *c) {
    ShaderType *type = PTR(A0);
    uint32_t index = (uint32_t)A1;
    RET(G(index < type->member_count ? &type->members[index] : &invalid_type));
}
static void type_GetMemberTypeByName(CPU *c) {
    ShaderType *type = PTR(A0);
    for (uint32_t i = 0; i < type->member_count; i++)
        if (names_match(type->member_names[i], A1)) {
            RET(G(&type->members[i]));
            return;
        }
    RET(G(&invalid_type));
}
static void type_GetMemberTypeName(CPU *c) {
    ShaderType *type = PTR(A0);
    uint32_t index = (uint32_t)A1;
    RET(G(index < type->member_count ? type->member_names[index] : NULL));
}
static void type_GetNull(CPU *c) {
    RET(G(&invalid_type));
}
static void type_NotImplemented(CPU *c) {
    RET(E_FAIL);
}

static void fill_vtable(uint64_t *vtable, const gfn *methods, int count, const char *name) {
    for (int i = 0; i < count; i++)
        vtable[i] = rt_host_fn(methods[i], name);
}

static pthread_once_t vtables_once = PTHREAD_ONCE_INIT;
static void build_vtables(void) {
    static const gfn reflection_methods[22] = {
        reflection_QueryInterface,
        reflection_AddRef,
        reflection_Release,
        reflection_GetDesc,
        reflection_GetConstantBufferByIndex,
        reflection_GetConstantBufferByName,
        reflection_GetResourceBindingDesc,
        reflection_GetInputParameterDesc,
        reflection_GetOutputParameterDesc,
        reflection_GetPatchConstantParameterDesc,
        reflection_GetVariableByName,
        reflection_GetResourceBindingDescByName,
        return_zero,   // GetMovInstructionCount
        return_zero,   // GetMovcInstructionCount
        return_zero,   // GetConversionInstructionCount
        return_zero,   // GetBitwiseInstructionCount
        return_zero,   // GetGSInputPrimitive
        return_zero,   // IsSampleFrequencyShader
        return_zero,   // GetNumInterfaceSlots
        reflection_GetMinFeatureLevel,
        reflection_GetThreadGroupSize,
        return_zero,   // GetRequiresFlags
    };
    static const gfn buffer_methods[3] = { buffer_GetDesc, buffer_GetVariableByIndex, buffer_GetVariableByName };
    static const gfn variable_methods[4] = { variable_GetDesc, variable_GetType, variable_GetBuffer,
                                             variable_GetInterfaceSlot };
    static const gfn type_methods[11] = {
        type_GetDesc,
        type_GetMemberTypeByIndex,
        type_GetMemberTypeByName,
        type_GetMemberTypeName,
        type_NotImplemented,   // IsEqual
        type_GetNull,   // GetSubType
        type_GetNull,   // GetBaseClass
        return_zero,   // GetNumInterfaces
        type_GetNull,   // GetInterfaceByIndex
        type_NotImplemented,   // IsOfType
        type_NotImplemented,   // ImplementsInterface
    };
    fill_vtable(reflection_vtable, reflection_methods, 22, "ID3D11ShaderReflection");
    fill_vtable(buffer_vtable, buffer_methods, 3, "ID3D11ShaderReflectionConstantBuffer");
    fill_vtable(variable_vtable, variable_methods, 4, "ID3D11ShaderReflectionVariable");
    fill_vtable(type_vtable, type_methods, 11, "ID3D11ShaderReflectionType");
    invalid_buffer.vtable = G(buffer_vtable);
    invalid_variable.vtable = G(variable_vtable);
    invalid_type.vtable = G(type_vtable);
}

static void set_type_vtables(ShaderType *type) {
    type->vtable = G(type_vtable);
    for (uint32_t i = 0; type->members && i < type->member_count; i++)
        set_type_vtables(&type->members[i]);
}
static void set_vtables(Reflection *reflection) {
    reflection->vtable = G(reflection_vtable);
    for (uint32_t i = 0; i < reflection->buffer_count; i++) {
        ConstantBuffer *buffer = &reflection->buffers[i];
        buffer->vtable = G(buffer_vtable);
        for (uint32_t k = 0; k < buffer->variable_count; k++) {
            buffer->variables[k].vtable = G(variable_vtable);
            set_type_vtables(buffer->variables[k].type);
        }
    }
}

// D3DReflect(data, size, interface id, **reflector)
void I_d3dcompiler_47_dll_D3DReflect(CPU *c) {
    uint64_t data = A0;
    uint64_t size = A1;
    uint64_t interface_id = A2;
    uint64_t out = A3;
    pthread_once(&vtables_once, build_vtables);
    if (!out || !data || !size || size > UINT32_MAX) {
        RET(E_INVALIDARG);
        return;
    }
    wr64(out, 0);
    if (!interface_id || memcmp(PTR(interface_id), IID_ID3D11ShaderReflection, 16)) {
        rt_log("[d3dcompiler] D3DReflect: only ID3D11ShaderReflection is implemented\n");
        RET(E_NOINTERFACE);
        return;
    }
    Reflection *reflection = read_shader(PTR(data), (uint32_t)size);
    if (!reflection) {
        rt_log("[d3dcompiler] D3DReflect: a shader container that can't be read (%llu bytes)\n",
               (unsigned long long)size);
        RET(E_FAIL);
        return;
    }
    set_vtables(reflection);
    atomic_init(&reflection->references, 1);
    wr64(out, G(reflection));
    RET(S_OK);
}
