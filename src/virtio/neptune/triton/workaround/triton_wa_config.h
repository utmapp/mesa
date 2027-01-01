/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Map each workaround to its enabling flag. The winsys supplies the
 * configuration. The workaround layer checks it through triton_wa_enabled().
 * Native backend capabilities are recorded separately in triton_host_caps.h.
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

/* Backend-selected workaround flags. */
#define TRITON_WA_BIT(id) (1u << (id))
#define TRITON_WA_WIDEN_SCALAR_VS_INPUT_MASK \
    TRITON_WA_BIT(TRITON_WA_ID_WIDEN_SCALAR_VS_INPUT_MASK)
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

/* A NULL configuration disables backend workarounds. */
bool triton_wa_enabled(const struct triton_wa_config *cfg, enum triton_wa_id id);

/* Reject stream output entries without a matching output when the host cannot
 * accept gaps. */
static inline bool
triton_wa_refuses_so_gap(const struct triton_wa_config *cfg)
{
    return triton_wa_enabled(cfg, TRITON_WA_ID_STREAM_OUTPUT_GAPS);
}

/* Keep the host's answers unless the provider enables an override. A host can
 * report different sample counts for integer and floating-point members of
 * one typeless family. The runtime requires consistent levels. The
 * conservative rasterization override raises the advertised tier for the 12_1
 * feature level. D3DMetal creates a pipeline that enables conservative
 * rasterization and ignores the setting. */
bool triton_wa_lifts_msaa_family(const struct triton_wa_config *cfg);
bool triton_wa_labels_conservative_raster(const struct triton_wa_config *cfg);

/* For a log line. */
const char *triton_wa_name(enum triton_wa_id id);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_WA_CONFIG_H */
