/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The registry of workarounds: the bit of the host's workaround flags
 * each is keyed on.  A workaround is what a host's back end needs done in
 * place of what a DDI call means, and the host says which it needs: a host
 * which did exactly what the API says could clear its bit and the result
 * would still be correct.  Each key, against that rule:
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
 *    the forced sample count; a host which does that reports D3D11_TIR
 *    instead, and with neither the driver offers 11.0, not 11.1
 *    (tritonCaps.c), which is also correct.
 *  - om-sample-mask-without-targets: D3D11 ignores the sample mask with no
 *    target bound; a host which does too is right with the app's mask.
 *  - stream-output-gaps: a declaration entry no output matches travels as
 *    a gap, which the API takes; refusing it is for a host which does not.
 *    Under the same key a D3D12 pipeline whose geometry shader has no
 *    bytecode loses its stream output (triton12_pso_stream_output), which
 *    the API also takes.
 *
 * Not here is what the driver does because of what the DDI calls mean,
 * whatever the host.  Of that, the shader container code keeps three
 * things in this library, beside the container builder they use: the input
 * signature made for a layout's own elements (tritonBuildInputSigDxbc; the
 * DDI hands a layout no shader), the signatures completed from the
 * shader's declarations (tritonBuildDxbc; the DDI hands the signatures
 * apart from the shader and not always whole, and the API takes one
 * container, which has to be), and the digest given to an application's
 * container which comes without one (t12CreateShaderCommon; every host
 * D3D12 is offered on takes DXIL in signed containers only).  The output merger's unordered access views unbound by a
 * call which names none are the translation's (tritonOmBindTargets; the
 * DDI always binds everything).  The DXGI Blt's drawn blit is the
 * winsys's (winsys/tritonBlt.c): a copy cannot stretch or convert on any
 * host.
 * Shader creation and binding (tritonShader.c, tritonShader12.c) is
 * translation kept beside the container code it calls; the keyed pieces
 * in it ask triton_wa_enabled().
 */

#include "tritonWaConfig.h"

static const struct {
    enum triton_wa_id id;
    const char *name;
    uint32_t flag;              /* TRITON_WA_* */
} kRegistry[] = {
    { TRITON_WA_ID_WIDEN_SCALAR_VS_INPUT_MASK, "widen-scalar-vs-input-mask",
      TRITON_WA_WIDEN_SCALAR_VS_INPUT_MASK },
    { TRITON_WA_ID_TYPE_VS_INPUT_FROM_VERTEX_FORMAT, "type-vs-input-from-vertex-format",
      TRITON_WA_TYPE_VS_INPUT_FROM_VERTEX_FORMAT },
    { TRITON_WA_ID_LINEARIZE_NOPERSPECTIVE_PS_INPUT, "linearize-noperspective-ps-input",
      TRITON_WA_LINEARIZE_NOPERSPECTIVE_PS_INPUT },
    { TRITON_WA_ID_TIR_FIXED_COVERAGE_PS, "tir-fixed-coverage-ps",
      TRITON_WA_FILL_PS_INPUT_COVERAGE_UNDER_TIR },
    { TRITON_WA_ID_OM_SAMPLE_MASK_WITHOUT_TARGETS, "om-sample-mask-without-targets",
      TRITON_WA_OM_SAMPLE_MASK_WITHOUT_TARGETS },
    { TRITON_WA_ID_STREAM_OUTPUT_GAPS, "stream-output-gaps",
      TRITON_WA_STREAM_OUTPUT_GAPS },
};
_Static_assert(sizeof(kRegistry) / sizeof(kRegistry[0]) == TRITON_WA_ID_COUNT,
               "a workaround without a registry entry");

void
triton_wa_init(struct triton_wa_config *cfg, uint32_t flags, uint32_t capset)
{
    cfg->flags = flags;
    cfg->capset = capset;
}

bool
triton_wa_enabled(const struct triton_wa_config *cfg, enum triton_wa_id id)
{
    /* The table is in the order of the identities. */
    return (cfg->flags & kRegistry[id].flag) != 0;
}

const char *
triton_wa_name(enum triton_wa_id id)
{
    return kRegistry[id].name;
}
