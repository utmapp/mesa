/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Apply independent transformations to DXBC instructions and signatures. The
 * backend consumes DXBC directly, so the passes must preserve that
 * representation.
 */

#include "triton_wa.h"
#include "triton_dxbc.h"
#include "triton_log.h"

#include <vector>

#include "dxbc/dxbc_container.h"
#include "dxbc/dxbc_parser.h"
#include "dxbc/dxbc_signature.h"
#include "dxbc/dxbc_types.h"

using namespace dxbc_spv;

using dxbc::OpCode;
using dxbc::RegisterType;
using dxbc::ShaderType;
using dxbc::SignatureEntry;

/* A container taken apart, and put together again when a pass changed it. */
class ShaderModule {

public:

    ShaderModule(const void *data, size_t size)
    : m_container(util::ByteReader(data, size))
    {
        if (!m_container)
            return;

        const util::ByteReader input = m_container.getInputSignatureChunk();
        if (input)
            m_input = dxbc::Signature(input);

        const util::ByteReader code = m_container.getCodeChunk();
        const unsigned char *tokens = (const unsigned char *)code.getData(sizeof(dxbc::ChunkHeader));
        m_code.assign(tokens, tokens + code.getSize() - sizeof(dxbc::ChunkHeader));
        m_info = parser().getShaderInfo();
    }

    explicit operator bool () const { return bool(m_container) && bool(m_info); }

    dxbc::ShaderInfo info() const { return m_info; }

    const dxbc::Signature &input() const { return m_input; }

    void set_input(dxbc::Signature &&signature)
    {
        m_input = std::move(signature);
        m_changed = true;
    }

    /** Apply the editor to each instruction and re-encode only modified
     * instructions. */
    template<typename Edit>
    bool editCode(Edit &&edit)
    {
        util::ByteWriter writer;
        dxbc::Parser code = parser();
        size_t copied = 0;
        bool changed = false;

        while (code) {
            const size_t start = m_code.size() - code.getRemainingByteCount();
            dxbc::Instruction instruction = code.parseInstruction();
            if (!instruction) {
                m_info = { };
                return false;
            }
            if (!edit(instruction))
                continue;

            writer.write(start - copied, m_code.data() + copied);
            instruction.write(writer, m_info);
            copied = m_code.size() - code.getRemainingByteCount();
            changed = true;
        }
        if (!changed)
            return false;

        writer.write(m_code.size() - copied, m_code.data() + copied);
        m_info.setDwordCount(writer.getSize() / sizeof(uint32_t));
        writer.moveTo(0);
        m_info.write(writer);
        m_code = std::move(writer).extract();
        m_changed = true;
        return true;
    }

    dxbc::Parser parser() const
    {
        return dxbc::Parser::fromTokens(util::ByteReader(m_code.data(), m_code.size()));
    }

    bool changed() const { return m_changed; }

    std::vector<unsigned char> build() const
    {
        util::ByteWriter input_writer;
        m_input.write(input_writer);
        const std::vector<unsigned char> input = std::move(input_writer).extract();

        std::vector<dxbc::RawChunk> chunks;
        for (uint32_t i = 0; i < m_container.getChunkCount(); i++) {
            const util::ByteReader reader = m_container.getChunk(i);
            dxbc::RawChunk chunk;
            chunk.tag = m_container.getChunkTag(i);
            chunk.data = reader.getData(sizeof(dxbc::ChunkHeader));
            chunk.size = reader.getSize() - sizeof(dxbc::ChunkHeader);

            if (chunk.tag == m_input.getTag()) {
                chunk.data = input.data() + sizeof(dxbc::ChunkHeader);
                chunk.size = input.size() - sizeof(dxbc::ChunkHeader);
            } else if (chunk.tag == util::FourCC("SHDR") || chunk.tag == util::FourCC("SHEX")) {
                chunk.data = m_code.data();
                chunk.size = m_code.size();
            }
            chunks.push_back(chunk);
        }

        dxbc::ContainerInfo info = { };
        info.rawChunks = chunks.data();
        info.rawChunkCount = chunks.size();

        util::ByteWriter writer;
        if (!dxbc::buildContainer(writer, info))
            return { };
        return std::move(writer).extract();
    }

private:

    dxbc::Container            m_container;
    dxbc::ShaderInfo           m_info;
    dxbc::Signature            m_input;
    std::vector<unsigned char> m_code;
    bool                       m_changed = false;

};

/** Declares a vertex input of a single component with those before it as
 *  well, two at least.  D3DMetal's shader converter crashes on a scalar
 *  vertex input; the added components read as the input assembler fills
 *  them in, and nothing reads them. */
class WidenScalarInputsPass {

public:

    static bool run_pass(ShaderModule &module)
    {
        if (module.info().getType() != ShaderType::eVertex)
            return false;

        dxbc::Signature signature(module.input().getTag());
        bool changed = false;

        for (const SignatureEntry &entry : module.input()) {
            uint32_t mask = uint8_t(entry.getComponentMask());
            if (entry.getSystemValue() == dxbc::SignatureSysval::eNone && util::popcnt(mask) == 1) {
                mask = ((mask << 1) - 1) | 0x3;
                changed = true;
            }
            signature.add(SignatureEntry(
                entry.getSemanticName(), entry.getSemanticIndex(), entry.getRegisterIndex(), entry.getStreamIndex(),
                mask | mask << 8, entry.getSystemValue(), entry.getComponentType(), entry.getMinPrecision()
            ));
        }

        if (changed)
            module.set_input(std::move(signature));
        return changed;
    }

};

/** Declares noperspective pixel shader inputs linear.  D3DMetal's shader
 *  converter crashes on them.  The two are the same where w is 1. */
class LinearizeNoPerspectivePass {

public:

    static bool run_pass(ShaderModule &module)
    {
        if (module.info().getType() != ShaderType::ePixel)
            return false;

        return module.editCode([] (dxbc::Instruction &instruction) {
            using dxbc::InterpolationMode;

            dxbc::OpToken token = instruction.getOpToken();
            switch (token.getOpCode()) {
                case OpCode::eDclInputPs:
                case OpCode::eDclInputPsSgv:
                case OpCode::eDclInputPsSiv:
                    break;
                default:
                    return false;
            }

            switch (token.getInterpolationMode()) {
                case InterpolationMode::eLinearNoPerspective:
                    token.setInterpolationMode(InterpolationMode::eLinear);
                    break;
                case InterpolationMode::eLinearNoPerspectiveCentroid:
                    token.setInterpolationMode(InterpolationMode::eLinearCentroid);
                    break;
                case InterpolationMode::eLinearNoPerspectiveSample:
                    token.setInterpolationMode(InterpolationMode::eLinearSample);
                    break;
                default:
                    return false;
            }
            instruction.setOpToken(token);
            return true;
        });
    }

};

/** Reads a constant in place of the input coverage (vCoverage).  Under
 *  target-independent rasterization it has a bit for each of the N forced
 *  samples, and a back end which rasterizes such a draw at one sample
 *  gives 1.  The shader runs where that sample is covered, so N samples
 *  are the coverage at the pixel's centre. */
class FixedCoveragePass {

public:

    static bool run_pass(ShaderModule &module, uint32_t coverage)
    {
        return module.editCode([coverage] (dxbc::Instruction &instruction) {
            /* Its declaration stays. */
            if (instruction.getOpToken().getOpCode() == OpCode::eDclInput)
                return false;

            bool changed = false;
            for (uint32_t i = 0; i < instruction.getRawOperandCount(); i++) {
                const dxbc::Operand &operand = instruction.getRawOperand(i);
                if (operand.getRegisterType() != RegisterType::eCoverageIn ||
                    operand.getInfo().kind != dxbc::OperandKind::eSrcReg)
                    continue;

                dxbc::Operand immediate(operand.getInfo(), RegisterType::eImm32, dxbc::ComponentCount::e1Component);
                immediate.setImmediate(0, coverage);
                immediate.setModifiers(operand.getModifiers());
                instruction.setRawOperand(i, immediate);
                changed = true;
            }
            return changed;
        });
    }

};

HRESULT
triton_wa_patch_shader(const struct triton_wa_config *cfg, const uint32_t *coverage, void **container, size_t *size)
{
    const bool widen = triton_wa_enabled(cfg, TRITON_WA_ID_WIDEN_SCALAR_VS_INPUT_MASK);
    const bool linearize = triton_wa_enabled(cfg, TRITON_WA_ID_LINEARIZE_NOPERSPECTIVE_PS_INPUT);
    if (!widen && !linearize && !coverage)
        return S_OK;

    ShaderModule module(*container, *size);
    if (!module)
        return E_INVALIDARG;

    if (widen)
        WidenScalarInputsPass::run_pass(module);
    if (linearize)
        LinearizeNoPerspectivePass::run_pass(module);
    if (!module)
        return E_INVALIDARG;
    if (coverage && !FixedCoveragePass::run_pass(module, *coverage))
        return E_FAIL;
    if (!module.changed())
        return S_OK;

    const std::vector<unsigned char> data = module.build();
    void *copy = data.empty() ? nullptr : malloc(data.size());
    if (!copy)
        return E_OUTOFMEMORY;
    memcpy(copy, data.data(), data.size());

    free(*container);
    *container = copy;
    *size = data.size();
    return S_OK;
}

bool
triton_wa_patches_coverage(const struct triton_wa_config *cfg, const TRITON_SHADER_DESC *desc)
{
    if (!triton_wa_enabled(cfg, TRITON_WA_ID_TIR_FIXED_COVERAGE_PS))
        return false;

    dxbc::Parser parser = dxbc::Parser::fromTokens(util::ByteReader(desc->code, desc->code[1] * sizeof(uint32_t)));
    while (parser) {
        const dxbc::Instruction instruction = parser.parseInstruction();
        if (!instruction)
            break;
        if (instruction.getOpToken().getOpCode() == OpCode::eDclInput && instruction.getDstCount() &&
            instruction.getDst(0).getRegisterType() == RegisterType::eCoverageIn)
            return true;
    }
    return false;
}
