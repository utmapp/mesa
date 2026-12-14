/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * What the back end under the driver asks it to work around, and the
 * registry of what the driver can: every workaround has an identity here,
 * and the flag which turns it on.  A workaround runs only where
 * triton_wa_enabled() says so; what the back end can do is its own answers
 * (the snapshots, tritonHostCaps.h), not a workaround.  The translation and
 * workaround code asks no one for the flags (gen/check_layers.py): it is
 * given this.
 */

#ifndef TRITON_WA_CONFIG_H
#define TRITON_WA_CONFIG_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The workarounds, each by its identity: what the registry keys, names and
 * logs.  The order is Triton's own; nothing else numbers them. */
enum triton_wa_id {
    /* Shader patches. */
    TRITON_WA_ID_WIDEN_SCALAR_VS_INPUT_MASK,
    TRITON_WA_ID_TYPE_VS_INPUT_FROM_VERTEX_FORMAT,
    TRITON_WA_ID_LINEARIZE_NOPERSPECTIVE_PS_INPUT,
    TRITON_WA_ID_TIR_FIXED_COVERAGE_PS,
    /* Binds. */
    TRITON_WA_ID_OM_SAMPLE_MASK_WITHOUT_TARGETS,
    /* Creation. */
    TRITON_WA_ID_STREAM_OUTPUT_GAPS,
    /* Capabilities. */
    TRITON_WA_ID_LIFT_MSAA_FAMILY,
    TRITON_WA_ID_CONSERVATIVE_RASTER_TIER1_LABEL,
    TRITON_WA_ID_COUNT
};

/* What the back end under the driver asks it to work around, as a flags
 * word: a bit per workaround, the one of its identity.  Triton's own keys:
 * whoever provides the back end says which it wants in them, a Neptune
 * winsys from its host's protocol bits (tritonNeptune.c maps them), another
 * from what it knows of its own back end.  A word of 0 asks for nothing,
 * which is right for a back end which does what the API says. */
#define TRITON_WA_BIT(id) (1u << (id))
#define TRITON_WA_WIDEN_SCALAR_VS_INPUT_MASK \
    TRITON_WA_BIT(TRITON_WA_ID_WIDEN_SCALAR_VS_INPUT_MASK)
#define TRITON_WA_TYPE_VS_INPUT_FROM_VERTEX_FORMAT \
    TRITON_WA_BIT(TRITON_WA_ID_TYPE_VS_INPUT_FROM_VERTEX_FORMAT)
#define TRITON_WA_LINEARIZE_NOPERSPECTIVE_PS_INPUT \
    TRITON_WA_BIT(TRITON_WA_ID_LINEARIZE_NOPERSPECTIVE_PS_INPUT)
#define TRITON_WA_FILL_PS_INPUT_COVERAGE_UNDER_TIR \
    TRITON_WA_BIT(TRITON_WA_ID_TIR_FIXED_COVERAGE_PS)
#define TRITON_WA_OM_SAMPLE_MASK_WITHOUT_TARGETS \
    TRITON_WA_BIT(TRITON_WA_ID_OM_SAMPLE_MASK_WITHOUT_TARGETS)
#define TRITON_WA_STREAM_OUTPUT_GAPS \
    TRITON_WA_BIT(TRITON_WA_ID_STREAM_OUTPUT_GAPS)
#define TRITON_WA_LIFT_MSAA_FAMILY \
    TRITON_WA_BIT(TRITON_WA_ID_LIFT_MSAA_FAMILY)
#define TRITON_WA_CONSERVATIVE_RASTER_TIER1_LABEL \
    TRITON_WA_BIT(TRITON_WA_ID_CONSERVATIVE_RASTER_TIER1_LABEL)

/* The flags as a device (or an adapter, before there is one) found them:
 * the registry's one input. */
struct triton_wa_config {
    uint32_t flags;             /* TRITON_WA_* */
};

void triton_wa_init(struct triton_wa_config *cfg, uint32_t flags);

/* Whether the workaround is on.  A NULL config (a device of a winsys which
 * keeps none) asks for nothing. */
bool triton_wa_enabled(const struct triton_wa_config *cfg, enum triton_wa_id id);

/* The keyed decisions the translation's shader code takes, which it is not
 * to make itself (tritonWaShader.c): whether a stream-output declaration
 * entry no output matches is refused (STREAM_OUTPUT_GAPS) rather than sent
 * as a gap; and a vertex shader's container with its integer inputs typed
 * from the vertex formats bound (compReg, one tritonDxbcFormatCompType per
 * input register) where the back end asks for that
 * (TYPE_VS_INPUT_FROM_VERTEX_FORMAT), else NULL: the caller frees it. */
bool tritonWaRefusesSoGap(const struct triton_wa_config *cfg);
/* The edits the container builder makes for the back end
 * (TRITON_DXBC_EDIT_*, tritonDxbc.h): widen-scalar-vs-input-mask and
 * linearize-noperspective-ps-input. */
unsigned tritonWaDxbcEdits(const struct triton_wa_config *cfg);
void *tritonWaVsForLayout(const struct triton_wa_config *cfg, const void *pDxbc,
                          size_t cbDxbc, const unsigned char compReg[32],
                          size_t *pcbOut);

/* The keyed decisions of the capability answers (tritonWaCaps.c): the
 * translation reports what the back end answered unless its provider asks
 * for one of these.
 *  - tritonWaLiftsMsaaFamily: the render targets of a typeless family
 *    report the family's highest multisample quality, for a back end whose
 *    answers split a family (an integer target which cannot be
 *    multisampled) where the runtime requires them to agree.
 *  - tritonWaLabelsConservativeRaster: D3D12 reports conservative
 *    rasterization tier 1 whatever the back end answers, for a back end
 *    whose 12_1 label requires it; a pipeline which enables it fails at
 *    create on one which has none. */
bool tritonWaLiftsMsaaFamily(const struct triton_wa_config *cfg);
bool tritonWaLabelsConservativeRaster(const struct triton_wa_config *cfg);

/* For a log line. */
const char *triton_wa_name(enum triton_wa_id id);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_WA_CONFIG_H */
