/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The registry of workarounds: the name of each, which is keyed on the bit
 * of its identity in Triton's flags word (tritonWaConfig.h).  A workaround
 * is what a back end needs done in place of what a DDI call means, and its
 * provider says which it needs: a back end which did exactly what the API
 * says could clear its bit and the result would still be correct.  Each key, against that rule:
 *
 *  - widen-scalar-vs-input-mask: the widened input mask is for a shader
 *    converter which misreads a one-component vertex input; the declared
 *    mask is correct as it is.
 *  - type-vs-input-from-vertex-format: the vertex shader copy retyped from
 *    the bound formats is for a back end which types inputs from the
 *    signature; D3D converts by the format.
 *  - linearize-noperspective-ps-input: for a back end which interpolates
 *    noperspective inputs wrongly; the declaration is correct as it is.
 *  - tir-fixed-coverage-ps: the fixed coverage stands in for rasterizing at
 *    the forced sample count; a back end which does that needs no copy.
 *  - om-sample-mask-without-targets: D3D11 ignores the sample mask with no
 *    target bound; a host which does too is right with the app's mask.
 *  - stream-output-gaps: a declaration entry no output matches travels as
 *    a gap, which the API takes; refusing it is for a host which does not.
 *    Under the same key a D3D12 pipeline whose geometry shader has no
 *    bytecode loses its stream output (triton12_pso_stream_output), which
 *    the API also takes.
 *  - lift-msaa-family: a typeless family's render targets report the
 *    family's best multisample quality, for a back end whose answers split
 *    the family; one whose answers agree reports the same without it.
 *  - conservative-raster-tier1-label: D3D12 claims tier 1 for a 12_1
 *    back end which has none; one which has it reports its own tier.
 *
 * Not here is what the driver does whatever the back end, which is the
 * translation's (translate/): shader creation and binding, the
 * stream-output declarations named by semantic and the stream-output-only
 * geometry shader (tritonShader.c, tritonShader12.c), the input layout
 * resolved against the bound vertex shader, the DXGI Blt's drawn blit
 * (tritonBlt.c: a copy cannot stretch, convert or turn on any back end), the
 * 11.0 level of a back end which rasterizes 11.1's forced sample counts
 * neither itself nor through the coverage patch (a capability, which the
 * winsys's caps snapshot carries), and the
 * output merger's unordered access views unbound by a call which
 * names none (tritonOmBindTargets).  The translation asks this library for
 * the keyed decisions in it (tritonWaRefusesSoGap, tritonWaVsForLayout,
 * the D3D12 pipeline hooks of tritonWaShader12.c) and does not make them.
 *
 * The shader container code (tritonDxbc.cpp, tritonDxil.c) is the
 * translation's too: the input signature made for a layout's own elements
 * (tritonBuildInputSigDxbc; the DDI hands a layout no shader), the
 * signatures completed from the shader's declarations (tritonBuildDxbc;
 * the DDI hands them apart from the shader and not always whole, and the
 * API takes one container, which has to be), the DXIL reader and the
 * digest given to an application's container which comes without one.
 * The keyed edits of a container are made by the builder in the same pass
 * over the same token stream and signature parts; the translation passes
 * it the edits this library decides on (tritonWaDxbcEdits), and the
 * container edits this library makes itself (the fixed coverage, the
 * retyped vertex inputs) are the translation's functions, named for what
 * they do.  What a winsys knows of its back end beyond the flags reaches
 * the translation in the snapshots of its answers (tritonHostCaps.h),
 * never through here.
 */

#include "tritonWaConfig.h"

static const char *const kRegistry[] = {
    [TRITON_WA_ID_WIDEN_SCALAR_VS_INPUT_MASK]     = "widen-scalar-vs-input-mask",
    [TRITON_WA_ID_TYPE_VS_INPUT_FROM_VERTEX_FORMAT] = "type-vs-input-from-vertex-format",
    [TRITON_WA_ID_LINEARIZE_NOPERSPECTIVE_PS_INPUT] = "linearize-noperspective-ps-input",
    [TRITON_WA_ID_TIR_FIXED_COVERAGE_PS]          = "tir-fixed-coverage-ps",
    [TRITON_WA_ID_OM_SAMPLE_MASK_WITHOUT_TARGETS] = "om-sample-mask-without-targets",
    [TRITON_WA_ID_STREAM_OUTPUT_GAPS]             = "stream-output-gaps",
    [TRITON_WA_ID_LIFT_MSAA_FAMILY]               = "lift-msaa-family",
    [TRITON_WA_ID_CONSERVATIVE_RASTER_TIER1_LABEL] = "conservative-raster-tier1-label",
};
_Static_assert(sizeof(kRegistry) / sizeof(kRegistry[0]) == TRITON_WA_ID_COUNT,
               "a workaround without a registry entry");
_Static_assert(TRITON_WA_ID_COUNT <= 32, "a workaround without a flag bit");

void
triton_wa_init(struct triton_wa_config *cfg, uint32_t flags)
{
    cfg->flags = flags;
}

bool
triton_wa_enabled(const struct triton_wa_config *cfg, enum triton_wa_id id)
{
    return cfg && (cfg->flags & TRITON_WA_BIT(id)) != 0;
}

const char *
triton_wa_name(enum triton_wa_id id)
{
    return kRegistry[id];
}
