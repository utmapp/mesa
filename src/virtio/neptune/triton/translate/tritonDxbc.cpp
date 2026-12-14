/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * DXBC containers for the D3D10/11 and D3D12 UMDs.
 *
 * The D3D11 DDI hands shader create handlers a raw tokenized program:
 *   pTokens[0]      = version token (version + program type)
 *   pTokens[1]      = total length in DWORDs
 *   pTokens[2..N-1] = instruction tokens
 * plus separately-passed signature arrays.
 *
 * ID3D11Device1::CreateXxxShader wants a DXBC container (the binary
 * blob fxc/dxc produces): magic + hash + version + size + chunk offsets,
 * followed by input / output / (HS/DS) patch-constant signature chunks and
 * the code chunk.  Chunk variants match fxc: SHEX for SM5 code (SHDR for
 * SM4), OSG5 for an SM5 GS output signature, ISG1/OSG1/PSG1 when the shader
 * uses minimum precision.
 *
 * The formats themselves (code tokens, signature chunks, the container and
 * its hash) are read and written by dxbc-spirv.  What is here is the
 * driver's part: which signature elements a shader gets and how they are
 * named, and the edits a back end may ask to have made to a shader, which
 * its caller passes in (TRITON_DXBC_EDIT_*; the workaround code decides
 * which, tritonWaDxbcEdits).
 */

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include <memory>
#include <new>
#include <vector>

#include "dxbc/dxbc_container.h"
#include "dxbc/dxbc_parser.h"
#include "dxbc/dxbc_signature.h"
#include "dxbc/dxbc_types.h"
#include "util/util_log.h"

extern "C" {
#include "triton_log.h"
#include "tritonDxbc.h"
}

using namespace dxbc_spv;

/* The C entry points catch what the library or the standard containers
 * throw where exceptions are on; built without them, nothing throws. */
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
#define TRITON_TRY       try
#define TRITON_CATCH_ALL catch (...)
#else
#define TRITON_TRY       if (true)
#define TRITON_CATCH_ALL else
#endif

namespace {

/* The library's messages (a malformed shader, mostly) in the driver log, for
 * the duration of one entry point. */
class LibraryLog final : public util::Logger {
public:
    void message(util::LogLevel, const char *message) override {
        TR_LOG("dxbc: %s", message);
    }

    util::LogLevel getMinimumSeverity() override {
        return util::LogLevel::eWarn;
    }
};

/* A buffer the caller frees with HeapFree. */
void *heapCopy(const std::vector<unsigned char>& bytes, SIZE_T *pcbOut)
{
    void *p = HeapAlloc(GetProcessHeap(), 0, bytes.size());
    if (!p)
        return nullptr;
    memcpy(p, bytes.data(), bytes.size());
    *pcbOut = (SIZE_T)bytes.size();
    return p;
}

const util::FourCC kIsgn("ISGN"), kIsg1("ISG1"), kOsgn("OSGN"), kOsg5("OSG5"),
                   kOsg1("OSG1"), kPcsg("PCSG"), kPsg1("PSG1"),
                   kShdr("SHDR"), kShex("SHEX");

/* ---------- Semantic table ----------
 *
 * The DDI's D3D10_SB_NAME values (0..22) index this table to recover the
 * name and the signature's system value (D3D_NAME).  Tess factor entries
 * collapse multiple D3D10_SB_NAME enum values onto a single D3D_NAME. */

struct SemanticInfo {
    const char *name;
    dxbc::ComponentType compType;
    dxbc::SignatureSysval sysval;
};

using CT = dxbc::ComponentType;
using SV = dxbc::SignatureSysval;

const SemanticInfo g_semInfo[] = {
    /*  0 UNDEFINED          */ { "ATTRIB",                    CT::eFloat, SV::eNone                   },
    /*  1 POSITION           */ { "SV_Position",               CT::eFloat, SV::ePosition               },
    /*  2 CLIP_DISTANCE      */ { "SV_ClipDistance",           CT::eFloat, SV::eClipDistance           },
    /*  3 CULL_DISTANCE      */ { "SV_CullDistance",           CT::eFloat, SV::eCullDistance           },
    /*  4 RT_ARRAY_INDEX     */ { "SV_RenderTargetArrayIndex", CT::eUint,  SV::eRenderTargetArrayIndex },
    /*  5 VP_ARRAY_INDEX     */ { "SV_ViewportArrayIndex",     CT::eUint,  SV::eViewportIndex          },
    /*  6 VERTEX_ID          */ { "SV_VertexID",               CT::eUint,  SV::eVertexId               },
    /*  7 PRIMITIVE_ID       */ { "SV_PrimitiveID",            CT::eUint,  SV::ePrimitiveId            },
    /*  8 INSTANCE_ID        */ { "SV_InstanceID",             CT::eUint,  SV::eInstanceId             },
    /*  9 IS_FRONT_FACE      */ { "SV_IsFrontFace",            CT::eUint,  SV::eIsFrontFace            },
    /* 10 SAMPLE_INDEX       */ { "SV_SampleIndex",            CT::eUint,  SV::eSampleIndex            },
    /* 11 QUAD_U0_EDGE_TESS  */ { "SV_TessFactor",             CT::eFloat, SV::eQuadEdgeTessFactor     },
    /* 12 QUAD_V0_EDGE_TESS  */ { "SV_TessFactor",             CT::eFloat, SV::eQuadEdgeTessFactor     },
    /* 13 QUAD_U1_EDGE_TESS  */ { "SV_TessFactor",             CT::eFloat, SV::eQuadEdgeTessFactor     },
    /* 14 QUAD_V1_EDGE_TESS  */ { "SV_TessFactor",             CT::eFloat, SV::eQuadEdgeTessFactor     },
    /* 15 QUAD_U_INSIDE_TESS */ { "SV_InsideTessFactor",       CT::eFloat, SV::eQuadInsideTessFactor   },
    /* 16 QUAD_V_INSIDE_TESS */ { "SV_InsideTessFactor",       CT::eFloat, SV::eQuadInsideTessFactor   },
    /* 17 TRI_U0_EDGE_TESS   */ { "SV_TessFactor",             CT::eFloat, SV::eTriEdgeTessFactor      },
    /* 18 TRI_V0_EDGE_TESS   */ { "SV_TessFactor",             CT::eFloat, SV::eTriEdgeTessFactor      },
    /* 19 TRI_W0_EDGE_TESS   */ { "SV_TessFactor",             CT::eFloat, SV::eTriEdgeTessFactor      },
    /* 20 TRI_INSIDE_TESS    */ { "SV_InsideTessFactor",       CT::eFloat, SV::eTriInsideTessFactor    },
    /* 21 LINE_DETAIL_TESS   */ { "SV_TessFactor",             CT::eFloat, SV::eLineDetailTessFactor   },
    /* 22 LINE_DENSITY_TESS  */ { "SV_TessFactor",             CT::eFloat, SV::eLineDensityTessFactor  },
};

/* PS-output UNDEFINED -> "SV_Target". */
const SemanticInfo g_semPSOutput = { "SV_Target", CT::eFloat, SV::eNone };

/* The class of a signature chunk, whichever variant is emitted for it. */
enum class SigClass { eInput, eOutput, ePatch };

const SemanticInfo *pickSemanticInfo(UINT systemValue, SigClass cls,
                                     dxbc::ShaderType stage)
{
    if (systemValue == 0 && cls == SigClass::eOutput
        && stage == dxbc::ShaderType::ePixel)
        return &g_semPSOutput;

    if (systemValue < sizeof(g_semInfo) / sizeof(g_semInfo[0]))
        return &g_semInfo[systemValue];

    return &g_semInfo[0]; /* unknown SystemValue -> ATTRIB */
}

/* ---------- DDI signature entry reader ----------
 *
 * D3D10DDIARG_SIGNATURE_ENTRY (12 B) and D3D11_1DDIARG_SIGNATURE_ENTRY
 * (20 B) start with the same 12-byte head: SystemValue (4), Register
 * (4), Mask (1 + 3 B pad).  The 20-byte form appends
 * RegisterComponentType (4) and MinPrecision (4);
 * D3D11_1DDIARG_SIGNATURE_ENTRY2 additionally carries a Stream byte in
 * the padding after Mask.  One reader handles all of them via raw
 * offsets. */

struct DdiSig {
    UINT systemValue;     /* D3D10_SB_NAME */
    UINT registerIdx;
    BYTE mask;            /* lower 4 bits = xyzw */
    BYTE stream;          /* ENTRY2 only; possibly stale pad bytes on
                           * runtimes predating it, validate before use */
    UINT componentType;   /* 0 if not provided (10.x DDI) */
    UINT minPrecision;    /* D3D11_SB_OPERAND_MIN_PRECISION; 0 = full */
};

DdiSig readDdiSig(const void *base, UINT stride, UINT i)
{
    const BYTE *p = (const BYTE *)base + (size_t)i * stride;
    DdiSig out;
    memcpy(&out.systemValue, p + 0, 4);
    memcpy(&out.registerIdx, p + 4, 4);
    out.mask = p[8];
    out.stream = 0;
    out.componentType = 0;
    out.minPrecision = 0;
    if (stride >= 20) {
        out.stream = p[9];
        memcpy(&out.componentType, p + 12, 4);
        memcpy(&out.minPrecision, p + 16, 4);
    }
    return out;
}

/* Per-chunk entry cap.  Signature ELEMENTS can outnumber the 32 registers of
 * a register class: packing places up to 4 scalar semantics in one register,
 * so a fully packed class is 128 elements. */
constexpr UINT kMaxSigEntries = 128u;

/* ---------- Declaration scan ----------
 *
 * Collects every input/output/patch-constant register the shader declares,
 * plus the pixel-shader system outputs that occupy no o# register
 * (depth/coverage/stencil).  This drives two things:
 *   - signature completeness: the runtime can hand the DDI FEWER signature
 *     entries than the shader declares (a stream-output GS reports none at
 *     all), and a signature element missing for a live register makes
 *     D3DMetal's libdxilconv NULL-deref while resolving the operand
 *     (LoadOperand / StoreOperand -> DxilSignatureElement::GetCompType);
 *   - naming the register-less PS system outputs, whose DDI entries carry
 *     SystemValue 0 and would otherwise be mislabeled "SV_Target".
 */

struct DeclSig {
    UINT reg;
    UINT mask;
    UINT sysval;    /* D3D10_SB_NAME from _SGV/_SIV declarations, else 0 */
    UINT stream;    /* GS output stream, else 0 */
};

struct DeclList {
    DeclSig a[kMaxSigEntries];
    UINT c = 0;

    void add(UINT reg, UINT mask, UINT sysval, UINT stream)
    {
        /* Merge only overlapping-component redeclarations (HS phases
         * redeclare the same components).  Disjoint declarations sharing a
         * register are SEPARATE packed signature elements (fxc emits one dcl
         * per element, e.g. dcl o2.xyz + dcl o2.w) and must stay split: the
         * converter links inter-stage attributes per element (register +
         * start component), so a merged producer element never matches the
         * consumer's split ones. */
        for (UINT i = 0; i < c; ++i) {
            if (a[i].reg == reg && a[i].stream == stream
                && ((a[i].mask & mask) || !mask || !a[i].mask)) {
                a[i].mask |= mask;
                if (sysval && !a[i].sysval)
                    a[i].sysval = sysval;
                return;
            }
        }
        if (c < kMaxSigEntries)
            a[c++] = { reg, mask, sysval, stream };
    }
};

struct ShaderScan {
    DeclList in, out, patch;
    dxbc::RegisterType sysOut[4];   /* PS o#-less outputs, decl order */
    UINT cSysOut = 0;
    UINT cStream = 1;               /* 1 + highest declared GS stream */
};

/* The register (its last index) and the component mask of the operand of a
 * declaration; false with a relative index, which a plain declaration never
 * has. */
bool declOperand(const dxbc::Operand& op, UINT *pReg, UINT *pMask)
{
    UINT reg = 0;
    for (uint32_t d = 0; d < op.getIndexDimensions(); ++d) {
        if (dxbc::hasRelativeIndexing(op.getIndexType(d)))
            return false;
        reg = op.getIndex(d);
    }
    /* Four-component operands in mask mode carry a mask; anything else
     * counts as all components. */
    UINT mask = 0xFu;
    if (op.getComponentCount() == dxbc::ComponentCount::e4Component
        && op.getSelectionMode() == dxbc::SelectionMode::eMask)
        mask = uint8_t(op.getWriteMask());
    *pReg = reg;
    *pMask = mask;
    return true;
}

bool isPsSystemOutput(dxbc::RegisterType type)
{
    return type == dxbc::RegisterType::eDepth
        || type == dxbc::RegisterType::eCoverageOut
        || type == dxbc::RegisterType::eDepthGe
        || type == dxbc::RegisterType::eDepthLe
        || type == dxbc::RegisterType::eStencilRef;
}

class DeclScanner {
public:
    DeclScanner(ShaderScan *scan, dxbc::ShaderType stage)
        : m_scan(scan), m_stage(stage) { }

    void visit(const dxbc::Instruction& ins)
    {
        using dxbc::OpCode;
        using dxbc::RegisterType;

        const OpCode opcode = ins.getOpToken().getOpCode();

        switch (opcode) {
        case OpCode::eHsControlPointPhase:
            m_patchPhase = false;
            return;
        case OpCode::eHsForkPhase:
        case OpCode::eHsJoinPhase:
            /* HS fork/join dcl_output writes patch constants */
            m_patchPhase = true;
            return;
        case OpCode::eDclStream: {
            UINT reg = 0, mask = 0;
            if (ins.getDstCount()
                && ins.getDst(0).getRegisterType() == RegisterType::eStream
                && declOperand(ins.getDst(0), &reg, &mask) && reg < 4u) {
                m_stream = reg;
                if (m_stream + 1 > m_scan->cStream)
                    m_scan->cStream = m_stream + 1;
            }
            return;
        }
        default:
            break;
        }

        if (opcode < OpCode::eDclInput || opcode > OpCode::eDclOutputSiv
            || !ins.getDstCount())
            return;

        const dxbc::Operand& op = ins.getDst(0);
        UINT reg = 0, mask = 0;
        if (!declOperand(op, &reg, &mask))
            return;

        /* The _SGV/_SIV forms end with a D3D_NAME token */
        const UINT sysval = ins.getImmCount()
            ? (ins.getImm(0).getImmediate<uint32_t>(0) & 0xffffu) : 0u;
        const RegisterType type = op.getRegisterType();

        if (opcode <= OpCode::eDclInputPsSiv) {
            /* v# / vicp# registers form the input signature; vpc# the patch-
             * constant one (DS).  A GS's vPrim carries a register-less ISGN
             * element (SV_PrimitiveID, Register 0xFFFFFFFF).  The remaining
             * system registers (vCoverage, thread IDs, ...) have no signature
             * element and are skipped. */
            if (type == RegisterType::eInput
                || type == RegisterType::eControlPointIn)
                m_scan->in.add(reg, mask, sysval, 0);
            else if (type == RegisterType::ePatchConstant)
                m_scan->patch.add(reg, mask, sysval, 0);
            else if (type == RegisterType::ePrimitiveId
                     && m_stage == dxbc::ShaderType::eGeometry)
                m_scan->in.add(0xFFFFFFFFu, 0x1u,
                               7u /* D3D10_SB_NAME_PRIMITIVE_ID */, 0);
        } else if (type == RegisterType::eOutput) {
            if (m_patchPhase)
                m_scan->patch.add(reg, mask, sysval, 0);
            else
                m_scan->out.add(reg, mask, sysval,
                                m_stage == dxbc::ShaderType::eGeometry ? m_stream : 0);
        } else if (m_stage == dxbc::ShaderType::ePixel && m_scan->cSysOut < 4u
                   && isPsSystemOutput(type)) {
            m_scan->sysOut[m_scan->cSysOut++] = type;
        }
    }

private:
    ShaderScan *m_scan;
    dxbc::ShaderType m_stage;
    UINT m_stream = 0;
    bool m_patchPhase = false;
};

/* ---------- Signature entry collection ----------
 *
 * Internal form each signature chunk is built from: the DDI entries first,
 * then entries synthesised for declared registers the DDI set lacks, the
 * whole set sorted by (stream, register, first component).  The sort keeps
 * packed elements sharing a register in runtime order and matches the
 * register-ascending layout fxc emits, which converters rely on when
 * merging indexed ranges. */

/* SigEntry.semIdx of an entry assignSemantics drops. */
const UINT kDropEntry = 0xFFFFFFFEu;

struct SigEntry {
    UINT sysval;        /* D3D10_SB_NAME */
    UINT reg;
    UINT mask;
    UINT compType;      /* D3D10_SB_REGISTER_COMPONENT_TYPE; 0 = per-semantic */
    UINT minPrec;       /* D3D11_SB_OPERAND_MIN_PRECISION */
    UINT stream;
    const char *name;   /* resolved by assignSemantics */
    SV dxSysValue;      /* resolved D3D_NAME for the chunk */
    UINT semIdx;        /* 0xFFFFFFFF until resolved */
};

UINT firstComp(UINT mask)
{
    for (UINT c = 0; c < 4; ++c)
        if (mask & (1u << c))
            return c;
    return 0;
}

bool sigOrderBefore(const SigEntry& a, const SigEntry& b)
{
    if (a.stream != b.stream)
        return a.stream < b.stream;
    if (a.reg != b.reg)
        return a.reg < b.reg;       /* register-less (0xFFFFFFFF) sorts last */
    return firstComp(a.mask) < firstComp(b.mask);
}

UINT collectSigEntries(const void *pDdi, UINT cDdi, UINT stride,
                       const DeclList& decl, UINT cStream, SigEntry *pOut)
{
    UINT n = 0;

    if (cDdi > kMaxSigEntries) {
        TR_LOG("collectSigEntries: truncating %u DDI entries to %u",
               cDdi, kMaxSigEntries);
        cDdi = kMaxSigEntries;
    }

    for (UINT i = 0; i < cDdi; ++i) {
        const DdiSig d = readDdiSig(pDdi, stride, i);
        SigEntry *e = &pOut[n++];
        e->sysval     = d.systemValue;
        e->reg        = d.registerIdx;
        e->mask       = (UINT)(d.mask & 0x0Fu);
        e->compType   = d.componentType;
        e->minPrec    = d.minPrecision;
        e->stream     = 0;
        e->name       = nullptr;
        e->dxSysValue = SV::eNone;
        e->semIdx     = 0xFFFFFFFFu;
        /* Multi-stream signatures need every entry attributed to a stream,
         * but the ENTRY2 stream byte occupies what older runtimes treated as
         * padding (and the 12-byte form has none at all).  Keep a DDI entry
         * only when the shader's own declarations corroborate the (stream,
         * register) pair; dropped entries are re-synthesised from the
         * declarations below with the correct stream. */
        if (cStream > 1) {
            bool corroborated = false;
            if (d.stream < cStream) {
                for (UINT j = 0; j < decl.c; ++j) {
                    if (decl.a[j].stream == d.stream
                        && decl.a[j].reg == d.registerIdx) {
                        corroborated = true;
                        break;
                    }
                }
            }
            if (!corroborated) {
                --n;
                continue;
            }
            e->stream = d.stream;
            /* A stream-less DDI array reports a register shared by several
             * streams once per stream; after attribution those repeats
             * collide on (stream, register) with overlapping masks (packed
             * pairs stay: their masks are disjoint). */
            bool dup = false;
            for (UINT j = 0; j + 1 < n; ++j) {
                if (pOut[j].stream == e->stream && pOut[j].reg == e->reg
                    && (pOut[j].mask & e->mask)) {
                    dup = true;
                    break;
                }
            }
            if (dup) {
                --n;
                continue;
            }
        }
    }

    /* Synthesise entries for declared elements the DDI set lacks: the DDI
     * hands the signatures apart from the shader and not always whole,
     * and the API takes one container, whose signatures have to name
     * what the shader declares.  This is translation, on every host, and
     * has no entry in the workaround registry.  Match
     * on component overlap, not just register: packed elements share a
     * register (dcl o2.xyz + dcl o2.w are two elements), and an existing
     * entry for one must not suppress synthesis of the other. */
    for (UINT i = 0; i < decl.c && n < kMaxSigEntries; ++i) {
        const DeclSig& dcl = decl.a[i];
        UINT j;
        for (j = 0; j < n; ++j)
            if (pOut[j].reg == dcl.reg && pOut[j].stream == dcl.stream
                && ((pOut[j].mask & dcl.mask) || !dcl.mask || !pOut[j].mask))
                break;
        if (j < n)
            continue;
        /* Recover the component type and min-precision from the DDI entry for
         * this register.  The entry was dropped over a stream disagreement, not
         * a type one, and a stream-less DDI array repeats the register per
         * stream with the same type -- so matching on register (plus component
         * overlap for packed elements) restores what synthesis would otherwise
         * lose.  Without this a uint/int output comes back typed float32 from
         * the semantic table, and the lost min-precision silently demotes the
         * signature to its non-min-precision chunk variant. */
        /* An entry of the declaration's own stream first: streams may type
         * the same register differently. */
        UINT synthCompType = 0, synthMinPrec = 0;
        for (UINT pass = 0; pass < 2; ++pass) {
            UINT k;
            for (k = 0; k < cDdi; ++k) {
                const DdiSig d = readDdiSig(pDdi, stride, k);
                if (d.registerIdx != dcl.reg)
                    continue;
                if (dcl.mask && (d.mask & 0x0Fu) && !((d.mask & 0x0Fu) & dcl.mask))
                    continue;
                if (pass == 0 && d.stream != dcl.stream)
                    continue;
                synthCompType = d.componentType;
                synthMinPrec  = d.minPrecision;
                break;
            }
            if (k < cDdi)
                break;
        }
        SigEntry *e = &pOut[n++];
        e->sysval     = dcl.sysval;
        e->reg        = dcl.reg;
        e->mask       = dcl.mask & 0x0Fu;
        e->compType   = synthCompType;
        e->minPrec    = synthMinPrec;
        e->stream     = dcl.stream;
        e->name       = nullptr;
        e->dxSysValue = SV::eNone;
        e->semIdx     = 0xFFFFFFFFu;
    }

    /* Stable insertion sort by (stream, register, first component). */
    for (UINT i = 1; i < n; ++i) {
        SigEntry key = pOut[i];
        UINT j = i;
        while (j > 0 && sigOrderBefore(key, pOut[j - 1])) {
            pOut[j] = pOut[j - 1];
            --j;
        }
        pOut[j] = key;
    }
    return n;
}

/* ---------- Semantic resolution ---------- */

const char *sysOutName(dxbc::RegisterType type)
{
    switch (type) {
    case dxbc::RegisterType::eDepth:       return "SV_Depth";
    case dxbc::RegisterType::eCoverageOut: return "SV_Coverage";
    case dxbc::RegisterType::eDepthGe:     return "SV_DepthGreaterEqual";
    case dxbc::RegisterType::eDepthLe:     return "SV_DepthLessEqual";
    case dxbc::RegisterType::eStencilRef:  return "SV_StencilRef";
    default:                               return nullptr;
    }
}

UINT sysOutCompType(dxbc::RegisterType type)
{
    return (type == dxbc::RegisterType::eCoverageOut ||
            type == dxbc::RegisterType::eStencilRef) ? (UINT)CT::eUint
                                                     : (UINT)CT::eFloat;
}

/* Resolves name / D3D_NAME / component type / semantic index for every
 * entry, and appends entries for declared PS system outputs the DDI set
 * lacks.  Returns the final entry count. */
UINT assignSemantics(SigEntry *a, UINT n, SigClass cls, dxbc::ShaderType stage,
                     const ShaderScan& scan)
{
    const bool psOut = (cls == SigClass::eOutput && stage == dxbc::ShaderType::ePixel);
    UINT claimed = 0;   /* bitmask over scan.sysOut */

    for (UINT i = 0; i < n; ++i) {
        SigEntry *e = &a[i];
        const SemanticInfo *info = pickSemanticInfo(e->sysval, cls, stage);
        e->name       = info->name;
        e->dxSysValue = info->sysval;

        if (psOut && info == &g_semPSOutput) {
            if (e->reg != 0xFFFFFFFFu) {
                /* SV_Target's semantic index IS the render-target register:
                 * o2 must be SV_Target2 (DXIL validation: "SV_Target semantic
                 * index must match packed row location").  Counting same-named
                 * entries instead misroutes color output for sparse or
                 * reordered MRT sets on hosts that bind targets by index. */
                e->semIdx = e->reg;
            } else {
                /* Depth/coverage/stencil outputs occupy no o# register and
                 * reach the DDI with SystemValue 0; libdxilconv resolves their
                 * stores by NAME, so recover it from the shader's system-
                 * output declarations.  Prefer a component-type match
                 * (coverage/stencil are uint, depth float) so signature order
                 * need not mirror declaration order. */
                int wantUint = -1;
                if (e->compType == (UINT)CT::eUint || e->compType == (UINT)CT::eSint)
                    wantUint = 1;
                else if (e->compType == (UINT)CT::eFloat)
                    wantUint = 0;
                UINT pick = 0xFFFFFFFFu;
                for (UINT j = 0; j < scan.cSysOut; ++j) {
                    if (claimed & (1u << j))
                        continue;
                    const int isUint =
                        (sysOutCompType(scan.sysOut[j]) == (UINT)CT::eUint);
                    if (wantUint < 0 || isUint == wantUint) {
                        pick = j;
                        break;
                    }
                    if (pick == 0xFFFFFFFFu)
                        pick = j;
                }
                if (pick != 0xFFFFFFFFu) {
                    claimed |= 1u << pick;
                    e->name     = sysOutName(scan.sysOut[pick]);
                    e->compType = sysOutCompType(scan.sysOut[pick]);
                    if (!e->mask)
                        e->mask = 0x1u;
                    e->semIdx = 0;
                } else {
                    /* It names no output the shader declares, and as
                     * SV_Target it would take a real target's index. */
                    e->semIdx = kDropEntry;
                }
            }
        }

        if (!e->compType)
            e->compType = (UINT)info->compType;
    }

    /* Declared PS system outputs with no DDI entry at all: append one, or
     * libdxilconv NULL-derefs storing to it. */
    if (psOut) {
        for (UINT j = 0; j < scan.cSysOut && n < kMaxSigEntries; ++j) {
            if (claimed & (1u << j))
                continue;
            SigEntry *e = &a[n++];
            e->sysval     = 0;
            e->reg        = 0xFFFFFFFFu;
            e->mask       = 0x1u;
            e->compType   = sysOutCompType(scan.sysOut[j]);
            e->minPrec    = 0;
            e->stream     = 0;
            e->name       = sysOutName(scan.sysOut[j]);
            e->dxSysValue = SV::eNone;
            e->semIdx     = 0;
        }
    }

    /* Entries dropped above go. */
    UINT kept = 0;
    for (UINT i = 0; i < n; ++i)
        if (a[i].semIdx != kDropEntry)
            a[kept++] = a[i];
    n = kept;

    /* Sequential per-name numbering for everything not fixed above, in
     * signature order: ATTRIB0..N, SV_ClipDistance0/1.
     * Numbering is scoped per stream: each GS stream is its own signature
     * namespace (its SV_Position is SV_Position0 again). */
    for (UINT i = 0; i < n; ++i) {
        if (a[i].semIdx != 0xFFFFFFFFu)
            continue;
        /* Generic inter-stage attributes: derive the index from the packed
         * LOCATION (reg*4 + first component), not per-container sequence.
         * Adjacent stages see different SUBSETS of the same linkage
         * signature (a PS consumes only some DS outputs; packed r1.xy/r1.zw
         * splits differ per stage), so sequential numbering diverges across
         * containers and the host rejects the PSO because name+index
         * linkage no longer matches.  Location-derived indices agree
         * between stages by construction. */
        if (a[i].reg != 0xFFFFFFFFu && strcmp(a[i].name, "ATTRIB") == 0) {
            a[i].semIdx = a[i].reg * 4u + firstComp(a[i].mask);
            continue;
        }
        /* A quad or triangle tess factor is the factor its name says, which
         * a stage holding only some of them must not renumber (the HS's
         * patch constants against a DS which reads a few). */
        if (a[i].sysval >= 11 && a[i].sysval <= 20) {
            static const UINT kTessIdx[10] = { 0, 1, 2, 3, 0, 1, 0, 1, 2, 0 };
            a[i].semIdx = kTessIdx[a[i].sysval - 11];
            continue;
        }
        UINT idx = 0;
        for (UINT j = 0; j < i; ++j)
            if (a[j].stream == a[i].stream && strcmp(a[j].name, a[i].name) == 0)
                ++idx;
        a[i].semIdx = idx;
    }
    return n;
}

dxbc::Signature makeSignature(UINT edits,
                              util::FourCC tag, SigClass cls,
                              dxbc::ShaderType stage,
                              const SigEntry *pEntries, UINT cEntries)
{
    dxbc::Signature sig(tag);

    for (UINT i = 0; i < cEntries; ++i) {
        const SigEntry& s = pEntries[i];

        UINT m = s.mask & 0x0Fu;
        /* D3DMetal's libmetalirconverter SIGSEGVs at pipeline compile (crash in
         * llvm::TypeFinder under the cross-module type linker) on a VS input
         * declared with a single component.  Widen scalar IA-fed inputs so the
         * compile takes the working multi-component fetch path.  The mask here
         * is a USED-component mask whose bits are absolute component indices,
         * so extend from .x up to the declared component rather than shifting
         * it down: .x/.y -> 0x3, .z -> 0x7, .w -> 0xF.  The added components
         * read as zero and are harmless.  System-value inputs (SV_VertexID
         * etc.) are excluded -- widening those corrupts the shader -- and that
         * same guard keeps the widen off packed signatures, so it can never
         * clobber a neighbour: IA inputs occupy one element per register.
         * There is no input layout at VS build time, so this applies to every
         * single-component IA input regardless of the vertex format later
         * bound. */
        if (stage == dxbc::ShaderType::eVertex && cls == SigClass::eInput
            && s.dxSysValue == SV::eNone && m && (m & (m - 1)) == 0
            && (edits & TRITON_DXBC_EDIT_WIDEN_SCALAR_VS_INPUT_MASK))
            m = ((m << 1) - 1u) | 0x3u;
        UINT used;
        if (cls == SigClass::eInput) {
            /* dxvk requires Used == Mask for input layout validation. */
            used = m;
        } else if (cls == SigClass::eOutput) {
            /* NeverWrites: bits set = components NOT written.  We declare
             * "all written" -> NeverWrites = ~Mask & 0xF. */
            used = (~m) & 0x0Fu;
        } else {
            /* Patch constants are outputs of the HS (NeverWrites, declare
             * all written) and inputs of the DS (AlwaysReads, declare all
             * read -- under-declaring invites dead-code elimination of live
             * patch-constant loads). */
            used = (stage == dxbc::ShaderType::eHull) ? ((~m) & 0x0Fu) : m;
        }

        /* Type and precision as the DDI gave them, a pair which does not
         * go together included */
        sig.add(dxbc::SignatureEntry(s.name, s.semIdx, (int32_t)s.reg, s.stream,
                                     m | (used << 8), s.dxSysValue,
                                     CT(s.compType),
                                     dxbc::MinPrecision(s.minPrec)));
    }
    return sig;
}

/* ---------- Code ----------
 *
 * Walks a program one instruction at a time.  An instruction the caller
 * changes is written again by the library; every other one is copied as it
 * came, so a shader which needs no change stays byte for byte what the
 * runtime handed over. */
class CodeEditor {
public:
    /* `tokens` starts at the version token */
    CodeEditor(const void *tokens, size_t size)
        : m_src((const unsigned char *)tokens), m_size(size)
        , m_parser(dxbc::Parser::fromTokens(util::ByteReader(tokens, size)))
    {
        if (m_parser)
            m_end = 2u * sizeof(uint32_t) + m_parser.getRemainingByteCount();
    }

    bool valid() const { return m_end != 0; }

    dxbc::ShaderInfo info() const { return m_parser.getShaderInfo(); }

    /* The next instruction; an invalid one at the end of the program or at
     * an instruction the library cannot read (ok() tells which). */
    dxbc::Instruction next()
    {
        flush();
        if (!m_parser)
            return dxbc::Instruction();
        const size_t before = m_parser.getRemainingByteCount();
        dxbc::Instruction ins = m_parser.parseInstruction();
        if (!ins) {
            m_failed = true;
            return ins;
        }
        m_cur = m_end - before;
        m_next = m_end - m_parser.getRemainingByteCount();
        return ins;
    }

    /* Whether every instruction up to the end of the program was read */
    bool ok() const { return valid() && !m_failed && !m_parser; }

    /* Puts `ins` in place of the instruction next() returned last */
    bool replace(const dxbc::Instruction& ins)
    {
        if (!m_changed) {
            m_changed = true;
            if (!m_out.write(m_cur, m_src))
                return false;
        }
        m_cur = m_next;
        return ins.write(m_out, info());
    }

    bool changed() const { return m_changed; }

    /* The program with the changes, its length token included; what follows
     * the last instruction read is copied as it is. */
    bool finish(std::vector<unsigned char> *out)
    {
        flush();
        if (m_size > m_next && !m_out.write(m_size - m_next, m_src + m_next))
            return false;
        /* Only what the length token covered counts as the program */
        const size_t cbProgram = m_out.getSize() - (m_size - m_end);
        dxbc::ShaderInfo header = info();
        header.setDwordCount(uint32_t(cbProgram / sizeof(uint32_t)));
        m_out.moveTo(0);
        if (!header.write(m_out))
            return false;
        *out = std::move(m_out).extract();
        return true;
    }

private:
    /* Copies the instruction next() returned last, unless it was replaced */
    void flush()
    {
        if (m_changed && m_next > m_cur)
            m_out.write(m_next - m_cur, m_src + m_cur);
        m_cur = m_next;
    }

    const unsigned char *m_src;
    size_t m_size;
    dxbc::Parser m_parser;
    size_t m_end = 0;       /* bytes the length token covers */
    size_t m_cur = 2u * sizeof(uint32_t);   /* instruction not yet copied */
    size_t m_next = 2u * sizeof(uint32_t);  /* end of that instruction */
    bool m_failed = false;
    bool m_changed = false;
    util::ByteWriter m_out;
};

/* noperspective interpolation modes in PS input declarations become their
 * perspective-correct (linear) counterparts.  D3DMetal's shader converter
 * (libmetalirconverter) deterministically SIGSEGVs converting dcl_input_ps
 * with LINEAR_NOPERSPECTIVE (crash in DXIL2AIR's cross-module type linker).
 * Where w == 1 the two modes interpolate identically, and for perspective-
 * projected geometry the resulting incorrect interpolation is preferable to
 * losing the device. */
bool linearizeNoPerspective(dxbc::Instruction *ins)
{
    using dxbc::InterpolationMode;
    using dxbc::OpCode;

    dxbc::OpToken token = ins->getOpToken();
    if (token.getOpCode() != OpCode::eDclInputPs &&
        token.getOpCode() != OpCode::eDclInputPsSgv &&
        token.getOpCode() != OpCode::eDclInputPsSiv)
        return false;

    InterpolationMode mode = token.getInterpolationMode();
    switch (mode) {
    case InterpolationMode::eLinearNoPerspective:
        mode = InterpolationMode::eLinear;
        break;
    case InterpolationMode::eLinearNoPerspectiveCentroid:
        mode = InterpolationMode::eLinearCentroid;
        break;
    case InterpolationMode::eLinearNoPerspectiveSample:
        mode = InterpolationMode::eLinearSample;
        break;
    default:
        return false;
    }
    token.setInterpolationMode(mode);
    ins->setOpToken(token);
    return true;
}

/* Declarations carry raw DWORDs after their operand; none of them reads a
 * register.  fcall is grouped here for the same reason (a raw function-table
 * index). */
bool opcodeIsDecl(dxbc::OpCode opcode)
{
    using dxbc::OpCode;
    return (opcode >= OpCode::eDclResource && opcode <= OpCode::eDclGlobalFlags) ||
           (opcode >= OpCode::eHsDecls && opcode <= OpCode::eHsJoinPhase) ||
           (opcode >= OpCode::eDclStream && opcode <= OpCode::eDclResourceStructured) ||
           opcode == OpCode::eDclGsInstanceCount ||
           opcode == OpCode::eCustomData ||
           opcode == OpCode::eInterfaceCall;
}

bool buildContainer(const dxbc::ContainerInfo& info, std::vector<unsigned char> *out)
{
    util::ByteWriter writer;
    if (!dxbc::buildContainer(writer, info))
        return false;
    *out = std::move(writer).extract();
    return true;
}

/* The chunks of a container as raw chunks, for building it again with some
 * of them exchanged. */
std::vector<dxbc::RawChunk> rawChunks(const dxbc::Container& container)
{
    std::vector<dxbc::RawChunk> chunks;
    for (uint32_t i = 0; i < container.getChunkCount(); ++i) {
        util::ByteReader chunk = container.getChunk(i);
        dxbc::RawChunk raw;
        raw.tag = container.getChunkTag(i);
        if (chunk.getSize() >= sizeof(dxbc::ChunkHeader)) {
            raw.data = chunk.getData(sizeof(dxbc::ChunkHeader));
            raw.size = chunk.getSize() - sizeof(dxbc::ChunkHeader);
        }
        chunks.push_back(raw);
    }
    return chunks;
}

bool rebuildContainer(const std::vector<dxbc::RawChunk>& chunks,
                      std::vector<unsigned char> *out)
{
    dxbc::ContainerInfo info = { };
    info.rawChunks = chunks.data();
    info.rawChunkCount = chunks.size();
    return buildContainer(info, out);
}

/* The size the container itself states, when it is one and fits the
 * buffer.  Only the header is read: each caller parses the container
 * once, over this size, and fails on a chunk table which does not fit. */
size_t containerSize(const void *pDxbc, SIZE_T cbDxbc)
{
    dxbc::FileHeader header = { };
    if (!pDxbc || cbDxbc < sizeof(header) ||
        !dxbc::Container::readFileHeader(util::ByteReader(pDxbc, sizeof(header)), header) ||
        header.fileSize < sizeof(header) || header.fileSize > cbDxbc)
        return 0;
    return header.fileSize;
}

} /* namespace */

/* ---------- tritonBuildDxbc ---------- */

void *tritonBuildDxbc(UINT edits,
                      const UINT *pTokens, SIZE_T cbTokens,
                      const void *pInEntries,    UINT cInSigs,
                      const void *pOutEntries,   UINT cOutSigs,
                      const void *pPatchEntries, UINT cPatchSigs,
                      UINT entryStride,
                      SIZE_T *pcbOut)
{
    /* No exception may leave for the C callers: an allocation which
     * throws is the failure the C version reported. */
    TRITON_TRY {
        if (pcbOut) *pcbOut = 0;

        if (!pTokens || cbTokens < 8 || !pcbOut) {
            TR_LOG("tritonBuildDxbc: invalid args pTokens=%p cbTokens=%zu pcbOut=%p",
                   (const void *)pTokens, (size_t)cbTokens, (const void *)pcbOut);
            return nullptr;
        }
        if (entryStride != 12 && entryStride != 20) {
            TR_LOG("tritonBuildDxbc: bad entryStride=%u (expected 12 or 20)", entryStride);
            return nullptr;
        }

        LibraryLog log;

        util::ByteReader infoReader(pTokens, dxbc::ShaderInfo::DwordCount * sizeof(uint32_t));
        const dxbc::ShaderInfo shaderInfo(infoReader);
        const dxbc::ShaderType stage = shaderInfo.getType();
        const UINT verMajor = shaderInfo.getVersion().first;

        /* Scratch for the scan and the three merged entry sets; ~25 KiB which
         * do not belong on the caller's stack. */
        struct Scratch {
            ShaderScan scan;
            SigEntry in[kMaxSigEntries];
            SigEntry out[kMaxSigEntries];
            SigEntry patch[kMaxSigEntries];
        };
        std::unique_ptr<Scratch> sc(new (std::nothrow) Scratch);
        if (!sc) {
            TR_LOG("tritonBuildDxbc: scratch allocation failed");
            return nullptr;
        }

        /* One pass over the program: collect what it declares, and make the
         * edits the caller asks for. */
        const bool linearize =
            stage == dxbc::ShaderType::ePixel &&
            (edits & TRITON_DXBC_EDIT_LINEARIZE_NOPERSPECTIVE_PS_INPUT) != 0;
        UINT cLinearized = 0;

        CodeEditor code(pTokens, cbTokens);
        DeclScanner scanner(&sc->scan, stage);
        for (dxbc::Instruction ins = code.next(); ins; ins = code.next()) {
            scanner.visit(ins);
            if (linearize && linearizeNoPerspective(&ins)) {
                if (!code.replace(ins)) {
                    TR_LOG("tritonBuildDxbc: rewriting a declaration failed");
                    return nullptr;
                }
                ++cLinearized;
            }
        }
        /* Every declared register must get a signature element (the host's
         * converter crashes on one without), so a program the scan did not
         * read to its end is not built. */
        if (!code.ok()) {
            TR_LOG("tritonBuildDxbc: the program could not be read to its end");
            return nullptr;
        }
        if (cLinearized)
            TR_LOG("dxbc: rewrote %u noperspective PS input decl(s) to linear",
                   cLinearized);

        const void *pCode = pTokens;
        size_t cbCode = cbTokens;
        std::vector<unsigned char> edited;
        if (code.changed()) {
            if (!code.finish(&edited)) {
                TR_LOG("tritonBuildDxbc: rewriting the program failed");
                return nullptr;
            }
            pCode = edited.data();
            cbCode = edited.size();
        }

        /* Chunk plan: ISGN, OSGN, [PCSG for HS/DS], SHDR. */
        const bool hullDomain = (stage == dxbc::ShaderType::eHull ||
                                 stage == dxbc::ShaderType::eDomain);
        const bool geometry = stage == dxbc::ShaderType::eGeometry;

        UINT cIn  = collectSigEntries(pInEntries, cInSigs, entryStride,
                                      sc->scan.in, 1u, sc->in);
        UINT cOut = collectSigEntries(pOutEntries, cOutSigs, entryStride,
                                      sc->scan.out, geometry ? sc->scan.cStream : 1u,
                                      sc->out);
        UINT cPatch = 0;
        if (hullDomain)
            cPatch = collectSigEntries(pPatchEntries, cPatchSigs, entryStride,
                                       sc->scan.patch, 1u, sc->patch);

        cIn  = assignSemantics(sc->in,  cIn,  SigClass::eInput,  stage, sc->scan);
        cOut = assignSemantics(sc->out, cOut, SigClass::eOutput, stage, sc->scan);
        if (hullDomain)
            cPatch = assignSemantics(sc->patch, cPatch, SigClass::ePatch, stage,
                                     sc->scan);

        /* Pick the chunk variants fxc would emit; host translators are built
         * and tested against those forms. */
        bool minPrec = false;
        for (UINT i = 0; i < cIn && !minPrec; ++i)
            minPrec = sc->in[i].minPrec != 0;
        for (UINT i = 0; i < cOut && !minPrec; ++i)
            minPrec = sc->out[i].minPrec != 0;
        for (UINT i = 0; i < cPatch && !minPrec; ++i)
            minPrec = sc->patch[i].minPrec != 0;

        const dxbc::Signature sigIn = makeSignature(
            edits, minPrec ? kIsg1 : kIsgn, SigClass::eInput, stage, sc->in, cIn);
        const dxbc::Signature sigOut = makeSignature(
            edits, minPrec ? kOsg1 : (geometry && verMajor >= 5) ? kOsg5 : kOsgn,
            SigClass::eOutput, stage, sc->out, cOut);
        const dxbc::Signature sigPatch = makeSignature(
            edits, minPrec ? kPsg1 : kPcsg, SigClass::ePatch, stage, sc->patch, cPatch);

        dxbc::RawChunk codeChunk;
        codeChunk.tag = (verMajor >= 5) ? kShex : kShdr;
        codeChunk.data = pCode;
        codeChunk.size = cbCode;

        dxbc::ContainerInfo info = { };
        info.inputSignature = &sigIn;
        info.outputSignature = &sigOut;
        if (hullDomain)
            info.patchSignature = &sigPatch;
        info.rawChunks = &codeChunk;
        info.rawChunkCount = 1;

        std::vector<unsigned char> container;
        if (!buildContainer(info, &container)) {
            TR_LOG("tritonBuildDxbc: assembly failed");
            return nullptr;
        }
        return heapCopy(container, pcbOut);
    } TRITON_CATCH_ALL {
        TR_LOG("%s: exception", __func__);
        return nullptr;
    }
}

/* ---------- tritonBuildInputSigDxbc ----------
 *
 * Builds a minimal DXBC container carrying ONLY an ISGN chunk that describes
 * exactly the supplied (name, semanticIndex, register) entries.  Used by
 * tritonResolveInputLayout: a DDI input layout is elements by register,
 * made without a shader, while D3D11 CreateInputLayout takes an input
 * signature and validates the elements against it.  The signature of a
 * layout is the one of its elements, not the (often larger) one of the
 * VS bound when it is resolved.  This is translation, on every host: it
 * has no entry in the workaround registry, and sits here beside the
 * container builder it uses.  Every entry is declared as a
 * 4-component float32 with Used == Mask, which is what a layout's
 * validation reads. */
void *tritonBuildInputSigDxbc(const char *const *pNames,
                              const UINT *pSemanticIndices,
                              const UINT *pRegisters,
                              UINT cEntries, SIZE_T *pcbOut)
{
    /* No exception may leave for the C callers: an allocation which
     * throws is the failure the C version reported. */
    TRITON_TRY {
        if (pcbOut) *pcbOut = 0;
        if (!pcbOut || !pNames || !pSemanticIndices || !pRegisters
            || cEntries == 0 || cEntries > kMaxSigEntries)
            return nullptr;

        LibraryLog log;

        dxbc::Signature sig(kIsgn);
        for (UINT i = 0; i < cEntries; ++i)
            sig.add(dxbc::SignatureEntry(pNames[i] ? pNames[i] : "ATTRIB",
                                         pSemanticIndices[i], (int32_t)pRegisters[i],
                                         0, 0x0Fu | (0x0Fu << 8), SV::eNone,
                                         ir::ScalarType::eF32));

        dxbc::ContainerInfo info = { };
        info.inputSignature = &sig;

        std::vector<unsigned char> container;
        if (!buildContainer(info, &container)) {
            TR_LOG("tritonBuildInputSigDxbc: assembly failed");
            return nullptr;
        }
        return heapCopy(container, pcbOut);
    } TRITON_CATCH_ALL {
        TR_LOG("%s: exception", __func__);
        return nullptr;
    }
}

BOOL tritonDxbcSign(void *pContainer, SIZE_T cbContainer)
{
    if (!pContainer || cbContainer < sizeof(dxbc::FileHeader))
        return FALSE;
    /* The old digest goes first: a container which cannot be signed keeps
     * a zero one, never another program's. */
    memset((uint8_t *)pContainer + offsetof(dxbc::FileHeader, hash), 0,
           sizeof(dxbc::FileHeader::hash));
    return dxbc::signContainer(pContainer, cbContainer) ? TRUE : FALSE;
}

/* The size a container states in its header, for a caller the DDI hands a
 * pointer and no length: 0 when what is there is no container header.
 * The magic goes first: a bare token stream can be as short as 12 bytes,
 * and only a DXBC magic says the header's 32 bytes are there to read.  The
 * size is the shader's own word and is checked by whoever reads the rest. */
SIZE_T tritonDxbcContainerSizeFromHeader(const void *pContainer)
{
    dxbc::FileHeader header = { };
    if (!pContainer ||
        *(const uint32_t *)pContainer != 0x43425844u /* 'DXBC' */ ||
        !dxbc::Container::readFileHeader(
            util::ByteReader(pContainer, sizeof(dxbc::FileHeader)), header))
        return 0;
    return header.fileSize;
}

/* The length in bytes of the token stream the DDI hands a shader create,
 * which it states in its second token. */
SIZE_T tritonDxbcTokenBytes(const UINT *pTokens)
{
    util::ByteReader reader(pTokens, dxbc::ShaderInfo::DwordCount * sizeof(uint32_t));
    return (SIZE_T)dxbc::ShaderInfo(reader).getDwordCount() * sizeof(uint32_t);
}

void *tritonBuildDxbcFromParts(const TritonDxbcPart *pParts, UINT cParts,
                               SIZE_T *pcbOut)
{
    /* No exception may leave for the C callers: an allocation which
     * throws is the failure the C version reported. */
    TRITON_TRY {
        if (pcbOut) *pcbOut = 0;
        if (!pcbOut || !pParts || !cParts)
            return nullptr;

        LibraryLog log;

        std::vector<dxbc::RawChunk> chunks(cParts);
        for (UINT i = 0; i < cParts; ++i) {
            char tag[4];
            memcpy(tag, &pParts[i].FourCC, sizeof(tag));
            chunks[i].tag = util::FourCC(tag[0], tag[1], tag[2], tag[3]);
            chunks[i].data = pParts[i].pData;
            chunks[i].size = pParts[i].cbData;
        }

        std::vector<unsigned char> container;
        if (!rebuildContainer(chunks, &container))
            return nullptr;
        return heapCopy(container, pcbOut);
    } TRITON_CATCH_ALL {
        TR_LOG("%s: exception", __func__);
        return nullptr;
    }
}

const void *tritonDxbcFindPart(const void *pContainer, SIZE_T cbContainer,
                               UINT fourcc, SIZE_T *pcbPart)
{
    /* No exception may leave for the C callers: an allocation which
     * throws is the failure the C version reported. */
    TRITON_TRY {
        if (pcbPart) *pcbPart = 0;
        if (!pContainer || cbContainer < 32)
            return nullptr;

        LibraryLog log;

        const dxbc::Container container(util::ByteReader(pContainer, cbContainer));
        if (!container)
            return nullptr;

        char tag[4];
        memcpy(tag, &fourcc, sizeof(tag));
        const util::ByteReader chunk =
            container.findChunk(util::FourCC(tag[0], tag[1], tag[2], tag[3]));
        if (!chunk || chunk.getSize() < sizeof(dxbc::ChunkHeader))
            return nullptr;
        if (pcbPart)
            *pcbPart = (SIZE_T)(chunk.getSize() - sizeof(dxbc::ChunkHeader));
        return chunk.getData(sizeof(dxbc::ChunkHeader));
    } TRITON_CATCH_ALL {
        TR_LOG("%s: exception", __func__);
        return nullptr;
    }
}

/* Map a DXGI vertex format to the DXBC input-signature component type its
 * shader register must declare for D3DMetal's shader-side fetch to read it
 * correctly: 2=sint, 1=uint, 0=leave as built (float / unorm / snorm all read
 * as float).  Format numbers are the DXGI_FORMAT enum values. */
unsigned char tritonDxbcFormatCompType(UINT fmt)
{
    switch (fmt) {
    /* signed integer: R32G32B32A32/B32/G32_SINT, R16G16B16A16_SINT,
     * R32G32_SINT, R8G8B8A8_SINT, R16G16_SINT, R32_SINT, R8G8_SINT,
     * R16_SINT, R8_SINT */
    case 4: case 8: case 14: case 18: case 32: case 38:
    case 43: case 52: case 59: case 64:
        return 2;
    /* unsigned integer: R32G32B32A32/B32/G32_UINT, R16G16B16A16_UINT,
     * R32G32_UINT, R10G10B10A2_UINT, R8G8B8A8_UINT, R16G16_UINT,
     * R32_UINT, R8G8_UINT, R16_UINT, R8_UINT */
    case 3: case 7: case 12: case 17: case 25: case 30:
    case 36: case 42: case 50: case 57: case 62:
        return 1;
    default:
        return 0;
    }
}

/* ---------- tritonReconcileVsInputSig ----------
 *
 * D3DMetal derives its shader-side vertex fetch from the vertex shader's input
 * signature (ISGN), not from the input layout, and Triton types a DDI ATTRIB
 * input float32 -- the DDI does not carry the shader's scalar type
 * (RegisterComponentType is UNKNOWN even on the 11.1 signature entry for vertex
 * inputs).  Fed an integer vertex format (e.g. R16G16_SINT) the fetch converts
 * to float and delivers garbage.
 *
 * At input-layout resolve the formats ARE known, so reconcile a copy of the
 * built VS DXBC to them: for each input register r in [0,32), compReg[r] (1=
 * uint, 2=sint, 3=float, 0=leave) overrides the input-signature component
 * type.  Returns a heap copy (caller HeapFree's), or NULL when nothing
 * changed (caller keeps the original bytecode).
 * (The scalar-mask crash workaround is a separate, format-independent widen
 * applied earlier, in makeSignature.) */
void *tritonReconcileVsInputSig(const void *pDxbc, SIZE_T cbDxbc,
                                const unsigned char compReg[32],
                                SIZE_T *pcbOut)
{
    /* No exception may leave for the C callers: an allocation which
     * throws is the failure the C version reported. */
    TRITON_TRY {
        if (pcbOut) *pcbOut = 0;
        const size_t cbTotal = containerSize(pDxbc, cbDxbc);
        if (!cbTotal || !compReg || !pcbOut)
            return nullptr;

        LibraryLog log;

        const dxbc::Container container(util::ByteReader(pDxbc, cbTotal));
        if (!container)
            return nullptr;

        /* The input signature (ISGN, or ISG1 for a min-precision shader). */
        uint32_t iSig = 0;
        for (; iSig < container.getChunkCount(); ++iSig)
            if (container.getChunkTag(iSig) == kIsgn ||
                container.getChunkTag(iSig) == kIsg1)
                break;
        if (iSig == container.getChunkCount())
            return nullptr;

        const dxbc::Signature sig(container.getChunk(iSig));
        if (!sig)
            return nullptr;

        bool changed = false;
        dxbc::Signature recon(sig.getTag());
        for (const dxbc::SignatureEntry& e : sig) {
            CT type = e.getComponentType();
            const uint32_t reg = (uint32_t)e.getRegisterIndex();
            if (reg < 32 && compReg[reg] != 0 && (UINT)type != compReg[reg]) {
                type = CT(compReg[reg]);
                changed = true;
            }
            recon.add(dxbc::SignatureEntry(
                e.getSemanticName(), e.getSemanticIndex(), e.getRegisterIndex(),
                e.getStreamIndex(),
                uint32_t(uint8_t(e.getComponentMask())) |
                    (uint32_t(uint8_t(e.getUsedComponentMask())) << 8),
                e.getSystemValue(), type, e.getMinPrecision()));
        }
        if (!changed)
            return nullptr;

        util::ByteWriter sigWriter;
        if (!recon.write(sigWriter))
            return nullptr;
        const std::vector<unsigned char> sigBytes = std::move(sigWriter).extract();

        std::vector<dxbc::RawChunk> chunks = rawChunks(container);
        chunks[iSig].data = sigBytes.data() + sizeof(dxbc::ChunkHeader);
        chunks[iSig].size = sigBytes.size() - sizeof(dxbc::ChunkHeader);

        std::vector<unsigned char> out;
        if (!rebuildContainer(chunks, &out))
            return nullptr;
        return heapCopy(out, pcbOut);
    } TRITON_CATCH_ALL {
        TR_LOG("%s: exception", __func__);
        return nullptr;
    }
}

/* ---------- Input coverage under target-independent rasterization ----------
 *
 * With a rasterizer ForcedSampleCount of N > 1 and single-sample render
 * targets bound (D3D11.1 target-independent rasterization), a pixel shader's
 * vCoverage is the N-bit coverage of the pixel.  DWM builds the window-shape
 * mask it cuts out of every drop shadow this way: it XORs vCoverage into an
 * R16_UINT target so overlapping fan triangles cancel.  The host backends
 * rasterize such a draw at one sample, so vCoverage arrives as 0x1, the mask
 * comes out set wherever the fan reached, and the cut-out erases the shadow.
 *
 * A pixel shader runs only where that one sample is covered, so the constant
 * (1 << N) - 1 in place of every vCoverage read is the N-sample coverage
 * resolved at the pixel centre: exact inside the shape, empty outside it. */

BOOL tritonDxbcReadsInputCoverage(const UINT *pTokens, SIZE_T cbTokens)
{
    /* No exception may leave for the C callers: an allocation which
     * throws is the failure the C version reported. */
    TRITON_TRY {
        if (!pTokens || cbTokens < 3 * sizeof(UINT))
            return FALSE;

        LibraryLog log;

        dxbc::Parser parser = dxbc::Parser::fromTokens(util::ByteReader(pTokens, cbTokens));
        if (!parser || parser.getShaderInfo().getType() != dxbc::ShaderType::ePixel
            || parser.getShaderInfo().getVersion().first < 5u)
            return FALSE;

        /* The declarations precede the instructions. */
        while (parser) {
            const dxbc::Instruction ins = parser.parseInstruction();
            if (!ins || !opcodeIsDecl(ins.getOpToken().getOpCode()))
                break;
            if (ins.getOpToken().getOpCode() == dxbc::OpCode::eDclInput
                && ins.getDstCount()
                && ins.getDst(0).getRegisterType() == dxbc::RegisterType::eCoverageIn)
                return TRUE;
        }
        return FALSE;
    } TRITON_CATCH_ALL {
        TR_LOG("%s: exception", __func__);
        return FALSE;
    }
}

void *tritonDxbcFixInputCoverage(const void *pDxbc, SIZE_T cbDxbc, UINT value,
                                 SIZE_T *pcbOut)
{
    /* No exception may leave for the C callers: an allocation which
     * throws is the failure the C version reported. */
    TRITON_TRY {
        if (pcbOut) *pcbOut = 0;
        const size_t cbTotal = containerSize(pDxbc, cbDxbc);
        if (!cbTotal || !pcbOut)
            return nullptr;

        LibraryLog log;

        const dxbc::Container container(util::ByteReader(pDxbc, cbTotal));
        if (!container)
            return nullptr;

        uint32_t iCode = 0;
        for (; iCode < container.getChunkCount(); ++iCode)
            if (container.getChunkTag(iCode) == kShdr ||
                container.getChunkTag(iCode) == kShex)
                break;
        if (iCode == container.getChunkCount())
            return nullptr;

        util::ByteReader chunk = container.getChunk(iCode);
        if (chunk.getSize() < sizeof(dxbc::ChunkHeader))
            return nullptr;
        CodeEditor code(chunk.getData(sizeof(dxbc::ChunkHeader)),
                        chunk.getSize() - sizeof(dxbc::ChunkHeader));

        UINT replaced = 0;
        for (dxbc::Instruction ins = code.next(); ins; ins = code.next()) {
            if (opcodeIsDecl(ins.getOpToken().getOpCode()))
                continue;
            bool reads = false;
            for (uint32_t i = 0; i < ins.getRawOperandCount(); ++i) {
                const dxbc::Operand& op = ins.getRawOperand(i);
                if (op.getRegisterType() != dxbc::RegisterType::eCoverageIn)
                    continue;
                /* Inside a relative index no immediate can go */
                if (op.getInfo().kind != dxbc::OperandKind::eSrcReg)
                    return nullptr;
                /* A one-component immediate replicates like the scalar vCoverage
                 * it replaces; operand modifiers stay attached. */
                dxbc::Operand imm(op.getInfo(), dxbc::RegisterType::eImm32,
                                  dxbc::ComponentCount::e1Component);
                imm.setImmediate(0, uint32_t(value));
                imm.setModifiers(op.getModifiers());
                ins.setRawOperand(i, imm);
                reads = true;
                ++replaced;
            }
            if (reads && !code.replace(ins))
                return nullptr;
        }
        if (!replaced || !code.ok())
            return nullptr;

        std::vector<unsigned char> edited;
        if (!code.finish(&edited))
            return nullptr;

        std::vector<dxbc::RawChunk> chunks = rawChunks(container);
        chunks[iCode].data = edited.data();
        chunks[iCode].size = edited.size();

        std::vector<unsigned char> out;
        if (!rebuildContainer(chunks, &out))
            return nullptr;
        return heapCopy(out, pcbOut);
    } TRITON_CATCH_ALL {
        TR_LOG("%s: exception", __func__);
        return nullptr;
    }
}

/* ---------- Signature reader ----------
 *
 * Shared by the D3D11 UMD (input-layout resolution, stream-output decls) and
 * the D3D12 UMD (PSO input layouts, stream output). */

UINT tritonDxbcParseSig(const void *pBytecode, SIZE_T cbBytecode, BOOL fInput,
                        TritonDxbcSig *pOut, UINT maxEntries)
{
    /* No exception may leave for the C callers: an allocation which
     * throws is the failure the C version reported. */
    TRITON_TRY {
        const size_t cbTotal = containerSize(pBytecode, cbBytecode);
        if (!cbTotal || !pOut || !maxEntries)
            return 0;

        LibraryLog log;

        const dxbc::Container container(util::ByteReader(pBytecode, cbTotal));
        if (!container)
            return 0;

        const util::ByteReader chunk = fInput ? container.getInputSignatureChunk()
                                              : container.getOutputSignatureChunk();
        if (!chunk)
            return 0;

        const dxbc::Signature sig(chunk);
        if (!sig)
            return 0;

        UINT n = 0;
        for (const dxbc::SignatureEntry& e : sig) {
            if (n == maxEntries)
                break;
            TritonDxbcSig *out = &pOut[n++];
            out->Stream        = e.getStreamIndex();
            out->Register      = (UINT)e.getRegisterIndex();
            out->SemanticIndex = e.getSemanticIndex();
            out->Mask          = uint8_t(e.getComponentMask());
            strncpy(out->Name, e.getSemanticName(), sizeof(out->Name) - 1);
            out->Name[sizeof(out->Name) - 1] = '\0';
        }
        return n;
    } TRITON_CATCH_ALL {
        TR_LOG("%s: exception", __func__);
        return 0;
    }
}

/* Packing can place several elements in one register (e.g. ATTRIB0 in .xy,
 * ATTRIB1 in .zw), so prefer the element whose mask covers the requested
 * component; fall back to the first element of the register. */
static const TritonDxbcSig *findSig(const TritonDxbcSig *p, UINT cnt,
                                    UINT stream, UINT reg, UINT comp)
{
    const TritonDxbcSig *fallback = nullptr;
    for (UINT i = 0; i < cnt; ++i) {
        if (p[i].Stream != stream || p[i].Register != reg)
            continue;
        if (comp < 4 && (p[i].Mask & (1u << comp)))
            return &p[i];
        if (!fallback)
            fallback = &p[i];
    }
    return fallback;
}

const TritonDxbcSig *tritonSoResolve(const TritonDxbcSig *sigs, UINT cSigs,
                                     UINT stream, UINT reg, BYTE regMask,
                                     BYTE *pStart, BYTE *pCount)
{
    /* The 4-bit register mask as a contiguous (start, count). */
    BYTE m = regMask & 0xF;
    BYTE start = 0;
    while (start < 4 && !(m & (1u << start))) ++start;
    BYTE count = 0;
    for (BYTE b = m; b; b >>= 1) count = (BYTE)(count + (b & 1));

    /* An SM5 GS output signature (OSG5/OSG1) carries per-entry streams;
     * OSGN entries all parse as stream 0, matching SM4's single stream. */
    const TritonDxbcSig *sig = findSig(sigs, cSigs, stream, reg, start);

    /* The register mask is register-relative but StartComponent counts
     * within the named element, so rebase against the element's own first
     * component (differs only for elements packed away from .x). */
    if (sig) {
        BYTE elemBase = 0;
        while (elemBase < 4 && !(sig->Mask & (1u << elemBase)))
            ++elemBase;
        if (elemBase > start)
            elemBase = start;
        start = (BYTE)(start - elemBase);
    }
    *pStart = start;
    *pCount = count;
    return sig;
}
