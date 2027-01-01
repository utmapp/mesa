/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Adjust the D3D12 pipeline sample mask for target-independent rasterization.
 */

#include "triton_core12.h"
#include "triton_wa12.h"

/* D3D12 covers a pixel if any of the N forced samples is enabled. A
 * single-sample backend checks only bit zero, so fold the mask before
 * creating the pipeline. */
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
