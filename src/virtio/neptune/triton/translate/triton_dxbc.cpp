/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Reconstruct DXBC containers from the token stream and unnamed signatures
 * supplied by the DDI. Use consistent semantic names across stages so shader
 * outputs match the next stage's inputs.
 */

#include "triton_core.h"
#include "triton_dxbc.h"
#include "triton_log.h"

#include <algorithm>
#include <array>
#include <tuple>
#include <vector>

#include "dxbc/dxbc_container.h"
#include "dxbc/dxbc_parser.h"
#include "dxbc/dxbc_signature.h"
#include "dxbc/dxbc_types.h"

#include "util/util_log.h"

using namespace dxbc_spv;

using dxbc::ComponentType;
using dxbc::MinPrecision;
using dxbc::OpCode;
using dxbc::RegisterType;
using dxbc::ShaderType;
using dxbc::SignatureEntry;
using dxbc::SignatureSysval;

/* What the DDI's system names (D3D10_SB_NAME) are in a signature: the
 * semantic, its index where the name says which, and the system value. */
static const std::array<std::tuple<const char *, int, ComponentType, SignatureSysval>, 23> semantic_info = {{
    /* [UNDEFINED]                 = */ { "ATTRIB",                   -1, ComponentType::eFloat, SignatureSysval::eNone                   },
    /* [POSITION]                  = */ { "SV_Position",               0, ComponentType::eFloat, SignatureSysval::ePosition               },
    /* [CLIP_DISTANCE]             = */ { "SV_ClipDistance",          -1, ComponentType::eFloat, SignatureSysval::eClipDistance           },
    /* [CULL_DISTANCE]             = */ { "SV_CullDistance",          -1, ComponentType::eFloat, SignatureSysval::eCullDistance           },
    /* [RENDER_TARGET_ARRAY_INDEX] = */ { "SV_RenderTargetArrayIndex", 0, ComponentType::eUint,  SignatureSysval::eRenderTargetArrayIndex },
    /* [VIEWPORT_ARRAY_INDEX]      = */ { "SV_ViewportArrayIndex",     0, ComponentType::eUint,  SignatureSysval::eViewportIndex          },
    /* [VERTEX_ID]                 = */ { "SV_VertexID",               0, ComponentType::eUint,  SignatureSysval::eVertexId               },
    /* [PRIMITIVE_ID]              = */ { "SV_PrimitiveID",            0, ComponentType::eUint,  SignatureSysval::ePrimitiveId            },
    /* [INSTANCE_ID]               = */ { "SV_InstanceID",             0, ComponentType::eUint,  SignatureSysval::eInstanceId             },
    /* [IS_FRONT_FACE]             = */ { "SV_IsFrontFace",            0, ComponentType::eUint,  SignatureSysval::eIsFrontFace            },
    /* [SAMPLE_INDEX]              = */ { "SV_SampleIndex",            0, ComponentType::eUint,  SignatureSysval::eSampleIndex            },

    /* [QUAD_U_EQ_0_EDGE_TESSFACTOR] = */ { "SV_TessFactor", 0, ComponentType::eFloat, SignatureSysval::eQuadEdgeTessFactor },
    /* [QUAD_V_EQ_0_EDGE_TESSFACTOR] = */ { "SV_TessFactor", 1, ComponentType::eFloat, SignatureSysval::eQuadEdgeTessFactor },
    /* [QUAD_U_EQ_1_EDGE_TESSFACTOR] = */ { "SV_TessFactor", 2, ComponentType::eFloat, SignatureSysval::eQuadEdgeTessFactor },
    /* [QUAD_V_EQ_1_EDGE_TESSFACTOR] = */ { "SV_TessFactor", 3, ComponentType::eFloat, SignatureSysval::eQuadEdgeTessFactor },

    /* [QUAD_U_INSIDE_TESSFACTOR] = */ { "SV_InsideTessFactor", 0, ComponentType::eFloat, SignatureSysval::eQuadInsideTessFactor },
    /* [QUAD_V_INSIDE_TESSFACTOR] = */ { "SV_InsideTessFactor", 1, ComponentType::eFloat, SignatureSysval::eQuadInsideTessFactor },

    /* [TRI_U_EQ_0_EDGE_TESSFACTOR] = */ { "SV_TessFactor", 0, ComponentType::eFloat, SignatureSysval::eTriEdgeTessFactor },
    /* [TRI_V_EQ_0_EDGE_TESSFACTOR] = */ { "SV_TessFactor", 1, ComponentType::eFloat, SignatureSysval::eTriEdgeTessFactor },
    /* [TRI_W_EQ_0_EDGE_TESSFACTOR] = */ { "SV_TessFactor", 2, ComponentType::eFloat, SignatureSysval::eTriEdgeTessFactor },

    /* [TRI_INSIDE_TESSFACTOR] = */ { "SV_InsideTessFactor", 0, ComponentType::eFloat, SignatureSysval::eTriInsideTessFactor },

    /* HLSL has the density first. */
    /* [LINE_DETAIL_TESSFACTOR]  = */ { "SV_TessFactor", 1, ComponentType::eFloat, SignatureSysval::eLineDetailTessFactor  },
    /* [LINE_DENSITY_TESSFACTOR] = */ { "SV_TessFactor", 0, ComponentType::eFloat, SignatureSysval::eLineDensityTessFactor },
}};

enum class SignatureKind : uint32_t {
    eInput,
    eOutput,
    ePatch,
};

using SignatureEntries = std::vector<D3D11_1DDIARG_SIGNATURE_ENTRY2>;

/* Check instruction declarations as well as DDI signatures. A signature can
 * omit a register that the shader uses, and D3DMetal expects a signature
 * entry for every such register. */
struct ShaderParseInfo {
    std::array<SignatureEntries, 3> declared;

    /* A pixel shader's outputs without a register: their entries do not say
     * which they are. */
    bool has_stencil_ref = false;
    bool has_coverage_out = false;
    RegisterType depth_register = RegisterType::eNull;
};

/* Merge overlapping declarations across hull shader phases. Disjoint
 * components can represent distinct elements packed into one register.
 * Preserve the declared masks of system values. */
static void
add_declaration(SignatureEntries &entries, D3D11_1DDIARG_SIGNATURE_ENTRY2 entry)
{
    auto is_same_register = [&entry] (const auto &other) {
        return other.Register == entry.Register && other.Stream == entry.Stream;
    };

    for (auto &other : entries) {
        if (is_same_register(other) && other.SystemValue)
            entry.Mask &= ~other.Mask;
        else if (is_same_register(other) && entry.SystemValue)
            other.Mask &= ~entry.Mask;
    }
    for (auto &other : entries) {
        if (is_same_register(other) && !other.SystemValue && (other.Mask & entry.Mask)) {
            entry.Mask |= other.Mask;
            other.Mask = 0;
        }
    }

    entries.erase(std::remove_if(entries.begin(), entries.end(), [] (const auto &e) { return !e.Mask; }), entries.end());
    if (entry.Mask)
        entries.push_back(entry);
}

/* False when the code can not be read to its end. */
static bool analyze_shader(dxbc::Parser &parser, ShaderParseInfo &info)
{
    const ShaderType stage = parser.getShaderInfo().getType();
    uint32_t stream = 0;
    bool is_patch_phase = false;

    while (parser) {
        const dxbc::Instruction instruction = parser.parseInstruction();
        if (!instruction)
            return false;

        const OpCode opcode = instruction.getOpToken().getOpCode();
        if (opcode == OpCode::eHsControlPointPhase)
            is_patch_phase = false;
        else if (opcode == OpCode::eHsForkPhase || opcode == OpCode::eHsJoinPhase)
            is_patch_phase = true;
        else if (opcode == OpCode::eDclStream && instruction.getDstCount())
            stream = instruction.getDst(0).getIndex(0);

        if (opcode < OpCode::eDclInput || opcode > OpCode::eDclOutputSiv || !instruction.getDstCount())
            continue;

        const dxbc::Operand &operand = instruction.getDst(0);
        const RegisterType type = operand.getRegisterType();

        D3D11_1DDIARG_SIGNATURE_ENTRY2 entry = { };
        if (instruction.getImmCount())
            entry.SystemValue = D3D10_SB_NAME(instruction.getImm(0).getImmediate<uint32_t>(0));
        /* The index of a control point comes before that of the register. */
        if (operand.getIndexDimensions())
            entry.Register = operand.getIndex(operand.getIndexDimensions() - 1);
        entry.Mask = uint8_t(operand.getWriteMask());

        switch (type) {
            case RegisterType::eInput:
            case RegisterType::eControlPointIn:
                add_declaration(info.declared[uint32_t(SignatureKind::eInput)], entry);
                break;
            case RegisterType::ePrimitiveId:
                /* In the signature of a geometry shader only */
                if (stage == ShaderType::eGeometry) {
                    entry.SystemValue = D3D10_SB_NAME_PRIMITIVE_ID;
                    entry.Register = UINT_MAX;
                    entry.Mask = 0x1;
                    add_declaration(info.declared[uint32_t(SignatureKind::eInput)], entry);
                }
                break;
            case RegisterType::ePatchConstant:
                add_declaration(info.declared[uint32_t(SignatureKind::ePatch)], entry);
                break;
            case RegisterType::eOutput:
                entry.Stream = stream;
                add_declaration(info.declared[uint32_t(is_patch_phase ? SignatureKind::ePatch : SignatureKind::eOutput)], entry);
                break;
            case RegisterType::eStencilRef:
                info.has_stencil_ref = true;
                break;
            case RegisterType::eCoverageOut:
                info.has_coverage_out = true;
                break;
            case RegisterType::eDepth:
            case RegisterType::eDepthGe:
            case RegisterType::eDepthLe:
                info.depth_register = type;
                break;
            default:
                break;
        }
    }

    return true;
}

/* The output without a register of a float is the depth, others are the
 * stencil reference and the coverage. */
static bool is_float(const D3D11_1DDIARG_SIGNATURE_ENTRY2 &entry)
{
    return entry.RegisterComponentType == D3D10_SB_REGISTER_COMPONENT_FLOAT32 ||
           entry.RegisterComponentType == D3D10_SB_REGISTER_COMPONENT_UNKNOWN;
}

/* Include declared registers missing from the DDI signatures. */
static SignatureEntries
complete_entries(const D3D11_1DDIARG_SIGNATURE_ENTRY2 *entries, uint32_t num_entries, SignatureKind kind,
                 ShaderType stage, const ShaderParseInfo &info)
{
    SignatureEntries result(entries, entries + num_entries);
    const bool has_streams = stage == ShaderType::eGeometry && kind == SignatureKind::eOutput;
    /* These are named by their register alone, so it has one element. */
    const bool is_whole_register = (stage == ShaderType::eVertex && kind == SignatureKind::eInput) ||
                                   (stage == ShaderType::ePixel && kind == SignatureKind::eOutput);

    for (D3D11_1DDIARG_SIGNATURE_ENTRY2 declared : info.declared[uint32_t(kind)]) {
        D3D11_1DDIARG_SIGNATURE_ENTRY2 *existing = nullptr;
        for (uint32_t i = 0; i < num_entries; i++) {
            if (result[i].Register == declared.Register && (!has_streams || result[i].Stream == declared.Stream)) {
                declared.Mask &= ~result[i].Mask;
                existing = &result[i];
            }
        }
        if (existing && is_whole_register)
            existing->Mask |= declared.Mask;
        else if (declared.Mask)
            result.push_back(declared);
    }

    if (stage == ShaderType::ePixel && kind == SignatureKind::eOutput) {
        bool has_depth = info.depth_register == RegisterType::eNull;
        uint32_t integer_count = info.has_stencil_ref + info.has_coverage_out;
        for (uint32_t i = 0; i < num_entries; i++) {
            if (entries[i].Register != UINT_MAX)
                continue;
            if (is_float(entries[i]))
                has_depth = true;
            else if (integer_count)
                integer_count--;
        }

        D3D11_1DDIARG_SIGNATURE_ENTRY2 entry = { };
        entry.Register = UINT_MAX;
        entry.Mask = 0x1;
        entry.RegisterComponentType = D3D10_SB_REGISTER_COMPONENT_FLOAT32;
        if (!has_depth)
            result.push_back(entry);
        entry.RegisterComponentType = D3D10_SB_REGISTER_COMPONENT_UINT32;
        result.insert(result.end(), integer_count, entry);
    }

    /* In the order fxc writes them; those without a register come last. */
    if (result.size() > num_entries) {
        std::stable_sort(result.begin(), result.end(), [] (const auto &a, const auto &b) {
            return std::make_tuple(a.Stream, a.Register, util::tzcnt(uint32_t(a.Mask))) <
                   std::make_tuple(b.Stream, b.Register, util::tzcnt(uint32_t(b.Mask)));
        });
    }
    return result;
}

/* The semantic of a pixel shader output which has no register. */
static std::pair<const char *, SignatureSysval>
get_pixel_output_semantic(ComponentType type, ShaderParseInfo &info)
{
    if (type == ComponentType::eFloat) {
        switch (info.depth_register) {
            case RegisterType::eDepth:
                return { "SV_Depth", SignatureSysval::eNone };
            case RegisterType::eDepthGe:
                return { "SV_DepthGreaterEqual", SignatureSysval::eNone };
            case RegisterType::eDepthLe:
                return { "SV_DepthLessEqual", SignatureSysval::eNone };
            default:
                return { nullptr, SignatureSysval::eNone };
        }
    }

    /* A shader can write both; each has an entry of its own. */
    if (info.has_stencil_ref) {
        info.has_stencil_ref = false;
        return { "SV_StencilRef", SignatureSysval::eNone };
    }
    if (info.has_coverage_out) {
        info.has_coverage_out = false;
        return { "SV_Coverage", SignatureSysval::eNone };
    }
    return { nullptr, SignatureSysval::eNone };
}

static dxbc::Signature
convert_signature_entries(util::FourCC tag, const D3D11_1DDIARG_SIGNATURE_ENTRY2 *entries, uint32_t num_entries,
                          SignatureKind kind, ShaderType stage, ShaderParseInfo &info)
{
    /* Logic is adapted from DxbcConverter::ExtractSignatureFromDDI */
    dxbc::Signature signature(tag);

    for (uint32_t i = 0; i < num_entries; i++) {
        const D3D11_1DDIARG_SIGNATURE_ENTRY2 &entry = entries[i];
        const uint32_t stream = stage == ShaderType::eGeometry && kind == SignatureKind::eOutput ? entry.Stream : 0;

        if (entry.SystemValue >= semantic_info.size()) {
            TR_LOG("dxbc: signature entry %u has unknown system value %u", i, (unsigned)entry.SystemValue);
            continue;
        }

        auto [semantic_name, semantic_index, component_type, sysval] = semantic_info[entry.SystemValue];
        if (entry.RegisterComponentType != D3D10_SB_REGISTER_COMPONENT_UNKNOWN)
            component_type = ComponentType(entry.RegisterComponentType);

        uint32_t mask = entry.Mask & 0xF;

        if (stage == ShaderType::ePixel && kind == SignatureKind::eOutput) {
            if (entry.Register != UINT_MAX) {
                semantic_name = "SV_Target";
                semantic_index = entry.Register;
            } else {
                std::tie(semantic_name, sysval) = get_pixel_output_semantic(component_type, info);
                if (!semantic_name) {
                    TR_LOG("dxbc: pixel shader output %u is none the shader declares", i);
                    continue;
                }
                semantic_index = 0;
                mask = 0x1;
            }
        } else if (entry.SystemValue == D3D10_SB_NAME_UNDEFINED) {
            /* Derive names from register positions. A later stage may consume
             * only a subset of the preceding stage's outputs. */
            semantic_index = triton_attribute_index(entry.Register);
            if (stage != ShaderType::eVertex || kind != SignatureKind::eInput)
                semantic_index += mask ? util::tzcnt(mask) : 0;
        } else if (semantic_index < 0) {
            /* Clip and cull distances: numbered in the order of the signature */
            semantic_index = 0;
            for (const SignatureEntry &other : signature)
                semantic_index += other.matches(stream, semantic_name);
        }

        /* An input is read whole and an output written whole: the mask of an
         * output's entry names the components which are not. */
        const bool is_input = kind == SignatureKind::eInput || (kind == SignatureKind::ePatch && stage == ShaderType::eDomain);
        const uint32_t used = is_input ? mask : ~mask & 0xF;

        signature.add(SignatureEntry(
            semantic_name, semantic_index, entry.Register, stream,
            mask | used << 8, sysval, component_type, MinPrecision(entry.MinPrecision)
        ));
    }

    return signature;
}

/* The name of a signature entry made above, which outlives the entry. */
static const char *get_static_semantic(const SignatureEntry &entry)
{
    for (const auto &info : semantic_info) {
        if (entry.matches(std::get<0>(info)))
            return std::get<0>(info);
    }
    return nullptr;
}

/* Resolve stream output registers to semantic names. A missing output maps to
 * a NULL name, which D3D interprets as a gap. */
static void
convert_so_declaration(const TRITON_SHADER_DESC *desc, const dxbc::Signature &output, D3D11_SO_DECLARATION_ENTRY *entries)
{
    for (uint32_t i = 0; i < desc->so_decl_count; i++) {
        const D3D11DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY &decl = desc->so_decl[i];
        const uint32_t mask = decl.RegisterMask & 0xF;
        const uint32_t first = mask ? util::tzcnt(mask) : 0;

        const SignatureEntry *element = nullptr;
        for (const SignatureEntry &entry : output) {
            if (entry.getStreamIndex() == decl.Stream && entry.getRegisterIndex() == int32_t(decl.RegisterIndex) &&
                (uint8_t(entry.getComponentMask()) & (1u << first))) {
                element = &entry;
                break;
            }
        }

        D3D11_SO_DECLARATION_ENTRY &out = entries[i];
        out = { };
        out.Stream = decl.Stream;
        out.OutputSlot = decl.OutputSlot;
        out.ComponentCount = util::popcnt(mask);
        out.StartComponent = first;
        if (element) {
            out.SemanticName = get_static_semantic(*element);
            out.SemanticIndex = element->getSemanticIndex();
            /* Counted within the element, not the register */
            out.StartComponent = first - element->computeComponentIndex();
        }
    }
}

/* The library's messages, a malformed shader mostly, in the driver's log. */
class DxbcLogger final : public util::Logger {
public:
    void message(util::LogLevel, const char *message) override
    {
        TR_LOG("dxbc: %s", message);
    }

    util::LogLevel getMinimumSeverity() override
    {
        return util::LogLevel::eWarn;
    }
};

static HRESULT
write_container(const dxbc::ContainerInfo &info, void **container, size_t *size)
{
    util::ByteWriter writer;
    if (!dxbc::buildContainer(writer, info))
        return E_FAIL;

    const std::vector<unsigned char> data = std::move(writer).extract();
    void *copy = malloc(data.size());
    if (!copy)
        return E_OUTOFMEMORY;

    memcpy(copy, data.data(), data.size());
    *container = copy;
    *size = data.size();
    return S_OK;
}

HRESULT
triton_rebuild_dxbc_container(const TRITON_SHADER_DESC *desc, D3D11_SO_DECLARATION_ENTRY *entries,
                              void **container, size_t *size)
{
    DxbcLogger logger;

    const util::ByteReader code(desc->code, desc->code[1] * sizeof(uint32_t));
    dxbc::Parser parser = dxbc::Parser::fromTokens(code);
    if (!parser) {
        TR_LOG("dxbc: the token stream has no header");
        return E_INVALIDARG;
    }

    const ShaderType stage = parser.getShaderInfo().getType();
    const bool is_sm5 = parser.getShaderInfo().getVersion().first >= 5;
    const bool has_patch = stage == ShaderType::eHull || stage == ShaderType::eDomain;

    ShaderParseInfo info;
    if (stage == ShaderType::ePixel && !analyze_shader(parser, info))
        return E_INVALIDARG;

    /* The chunks fxc writes: precision and streams need newer ones. */
    bool min_precision = false;
    for (uint32_t i = 0; i < desc->input_count; i++)
        min_precision |= desc->input[i].MinPrecision != D3D11_SB_OPERAND_MIN_PRECISION_DEFAULT;
    for (uint32_t i = 0; i < desc->output_count; i++)
        min_precision |= desc->output[i].MinPrecision != D3D11_SB_OPERAND_MIN_PRECISION_DEFAULT;
    for (uint32_t i = 0; i < desc->patch_count; i++)
        min_precision |= desc->patch[i].MinPrecision != D3D11_SB_OPERAND_MIN_PRECISION_DEFAULT;

    const char *input_tag = min_precision ? "ISG1" : "ISGN";
    const char *output_tag = min_precision ? "OSG1" : stage == ShaderType::eGeometry && is_sm5 ? "OSG5" : "OSGN";
    const char *patch_tag = min_precision ? "PSG1" : "PCSG";

    const dxbc::Signature input = convert_signature_entries(
        util::FourCC(input_tag), desc->input, desc->input_count, SignatureKind::eInput, stage, info);
    const dxbc::Signature output = convert_signature_entries(
        util::FourCC(output_tag), desc->output, desc->output_count, SignatureKind::eOutput, stage, info);
    const dxbc::Signature patch = convert_signature_entries(
        util::FourCC(patch_tag), desc->patch, desc->patch_count, SignatureKind::ePatch, stage, info);

    if (entries)
        convert_so_declaration(desc, output, entries);

    dxbc::RawChunk code_chunk;
    code_chunk.tag = util::FourCC(is_sm5 ? "SHEX" : "SHDR");
    code_chunk.data = desc->code;
    code_chunk.size = code.getSize();

    dxbc::ContainerInfo container_info = { };
    container_info.inputSignature = &input;
    container_info.outputSignature = &output;
    if (has_patch)
        container_info.patchSignature = &patch;
    container_info.rawChunks = &code_chunk;
    container_info.rawChunkCount = 1;

    return write_container(container_info, container, size);
}

HRESULT
triton_build_input_signature(const D3D10DDIARG_INPUT_ELEMENT_DESC *elements, uint32_t count,
                             void **container, size_t *size)
{
    DxbcLogger logger;

    dxbc::Signature signature(util::FourCC("ISGN"));
    for (uint32_t i = 0; i < count; i++) {
        signature.add(SignatureEntry(
            "ATTRIB", triton_attribute_index(elements[i].InputRegister), elements[i].InputRegister, 0,
            0xF | 0xF << 8, SignatureSysval::eNone, ComponentType(triton_get_format_type(elements[i].Format)),
            MinPrecision::eNone
        ));
    }

    dxbc::ContainerInfo info = { };
    info.inputSignature = &signature;
    return write_container(info, container, size);
}

HRESULT
triton_copy_shader_desc(const TRITON_SHADER_DESC *desc, TRITON_SHADER_DESC **result)
{
    DxbcLogger logger;

    const size_t code_size = desc->code[1] * sizeof(uint32_t);
    dxbc::Parser parser = dxbc::Parser::fromTokens(util::ByteReader(desc->code, code_size));
    ShaderParseInfo info;
    if (!parser || !analyze_shader(parser, info)) {
        TR_LOG("dxbc: the token stream can not be read to its end");
        return E_INVALIDARG;
    }

    const ShaderType stage = parser.getShaderInfo().getType();
    const SignatureEntries input = complete_entries(desc->input, desc->input_count, SignatureKind::eInput, stage, info);
    const SignatureEntries output = complete_entries(desc->output, desc->output_count, SignatureKind::eOutput, stage, info);
    const SignatureEntries patch = complete_entries(desc->patch, desc->patch_count, SignatureKind::ePatch, stage, info);

    TRITON_SHADER_DESC *copy = (TRITON_SHADER_DESC *)malloc(
        sizeof(*copy) + (input.size() + output.size() + patch.size()) * sizeof(input[0]) + code_size);
    if (!copy)
        return E_OUTOFMEMORY;

    *copy = *desc;
    copy->so_decl = nullptr;
    copy->so_decl_count = 0;

    unsigned char *data = (unsigned char *)(copy + 1);
    auto add = [&data] (const SignatureEntries &entries, const D3D11_1DDIARG_SIGNATURE_ENTRY2 *&array, uint32_t &count) {
        auto *out = (D3D11_1DDIARG_SIGNATURE_ENTRY2 *)data;
        std::copy(entries.begin(), entries.end(), out);
        array = out;
        count = entries.size();
        data += entries.size() * sizeof(*out);
    };
    add(input, copy->input, copy->input_count);
    add(output, copy->output, copy->output_count);
    add(patch, copy->patch, copy->patch_count);
    memcpy(data, desc->code, code_size);
    copy->code = (const UINT *)data;
    *result = copy;
    return S_OK;
}

uint64_t
triton_get_input_types(const TRITON_SHADER_DESC *desc)
{
    uint64_t types = 0;
    for (uint32_t i = 0; i < desc->input_count; i++) {
        const D3D11_1DDIARG_SIGNATURE_ENTRY2 &entry = desc->input[i];
        if (entry.SystemValue != D3D10_SB_NAME_UNDEFINED)
            continue;
        const bool is_known = entry.RegisterComponentType != D3D10_SB_REGISTER_COMPONENT_UNKNOWN;
        types |= triton_input_type(entry.Register, is_known ? entry.RegisterComponentType : D3D10_SB_REGISTER_COMPONENT_FLOAT32);
    }
    return types;
}

void
triton_set_input_types(TRITON_SHADER_DESC *desc, uint64_t types)
{
    /* The copy's own, triton_copy_shader_desc */
    auto *input = const_cast<D3D11_1DDIARG_SIGNATURE_ENTRY2 *>(desc->input);
    for (uint32_t i = 0; i < desc->input_count; i++) {
        if (input[i].SystemValue == D3D10_SB_NAME_UNDEFINED && input[i].Register < 32)
            input[i].RegisterComponentType = D3D10_SB_REGISTER_COMPONENT_TYPE(types >> (input[i].Register * 2) & 3);
    }
}

D3D10_SB_REGISTER_COMPONENT_TYPE
triton_get_format_type(DXGI_FORMAT format)
{
    switch (format) {
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32_UINT:
        case DXGI_FORMAT_R32G32_UINT:
        case DXGI_FORMAT_R32_UINT:
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16_UINT:
        case DXGI_FORMAT_R16_UINT:
        case DXGI_FORMAT_R10G10B10A2_UINT:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8_UINT:
        case DXGI_FORMAT_R8_UINT:
            return D3D10_SB_REGISTER_COMPONENT_UINT32;

        case DXGI_FORMAT_R32G32B32A32_SINT:
        case DXGI_FORMAT_R32G32B32_SINT:
        case DXGI_FORMAT_R32G32_SINT:
        case DXGI_FORMAT_R32_SINT:
        case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R16G16_SINT:
        case DXGI_FORMAT_R16_SINT:
        case DXGI_FORMAT_R8G8B8A8_SINT:
        case DXGI_FORMAT_R8G8_SINT:
        case DXGI_FORMAT_R8_SINT:
            return D3D10_SB_REGISTER_COMPONENT_SINT32;

        default:
            return D3D10_SB_REGISTER_COMPONENT_FLOAT32;
    }
}
