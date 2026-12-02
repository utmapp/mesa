/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The workarounds of a D3D12 pipeline state: its vertex shader with its
 * inputs typed from the layout's vertex formats, and its pixel shader and
 * sample mask under target-independent rasterization.
 */

#include "tritonCore12.h"
#include "tritonWa12.h"
#include "tritonDdiMacros.h"
#include "tritonConvert12.h"
#include "triton_log.h"
#include "tritonDxbc.h"
#include "tritonDxil.h"
#include "tritonWaConfig.h"

/* The vertex shader of a pipeline with its integer inputs typed from the
 * layout's vertex formats, for a host which asks for that (as the D3D11
 * input-layout path does).  Returns the bytecode *pVS now points to, the
 * caller's to free once the pipeline is created, or NULL when the shader
 * is used as it is. */
void *
triton12_wa_pso_vertex_shader(const struct triton_wa_config *cfg,
                              const TRITON12_SHADER *vs, const TRITON12_ELAYOUT *el,
                              D3D12_SHADER_BYTECODE *pVS)
{
    if (!el || !vs || !vs->pDxbc || vs->IsDxil ||
        !triton_wa_enabled(cfg, TRITON_WA_ID_TYPE_VS_INPUT_FROM_VERTEX_FORMAT))
        return NULL;
    unsigned char compReg[32] = { 0 };
    for (UINT i = 0; i < el->NumElements; i++)
        if (el->Elements[i].InputRegister < 32)
            compReg[el->Elements[i].InputRegister] =
                tritonDxbcFormatCompType((UINT)el->Elements[i].Format);
    SIZE_T cbRecon = 0;
    void *pRecon = tritonReconcileVsInputSig(vs->pDxbc, vs->cbDxbc, compReg, &cbRecon);
    if (pRecon) {
        pVS->pShaderBytecode = pRecon;
        pVS->BytecodeLength  = cbRecon;
    }
    return pRecon;
}

/* The sample mask of a pipeline with target-independent rasterization, for
 * a host which asks for the coverage patch: the host draws at one sample
 * and keeps a pixel on bit 0 of the mask, where D3D12 keeps it when the
 * mask has any of the N forced samples. */
UINT
triton12_wa_pso_sample_mask(const struct triton_wa_config *cfg,
                            const D3D12_GRAPHICS_PIPELINE_STATE_DESC *gd)
{
    const UINT n = gd->RasterizerState.ForcedSampleCount;
    if (n < 2 || n > 16 || (n & (n - 1)) || !gd->NumRenderTargets ||
        gd->SampleDesc.Count > 1 ||
        !triton_wa_enabled(cfg, TRITON_WA_ID_TIR_FIXED_COVERAGE_PS))
        return gd->SampleMask;
    return (gd->SampleMask & ((1u << n) - 1u)) ? 0xFFFFFFFFu : 0u;
}
