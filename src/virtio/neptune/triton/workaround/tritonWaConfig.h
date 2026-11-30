/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * What the host asks the driver to work around, and the registry of what
 * the driver can: every workaround has an identity here, and the host's
 * workaround flag which turns it on.  A workaround runs only where
 * triton_wa_enabled() says so; what follows from a capability of the host
 * is not one, and reads the capset here itself.  The translation and
 * workaround code does not ask the Neptune client for the host's flags,
 * capset or back ends (gen/check_layers.py): it is given this.
 */

#ifndef TRITON_WA_CONFIG_H
#define TRITON_WA_CONFIG_H

#include <stdbool.h>
#include <stdint.h>

#include "tritonNeptune.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The host as a device (or an adapter, before there is one) found it. */
struct triton_wa_config {
    uint32_t flags;             /* TRITON_WA_* */
    uint32_t capset;            /* TRITON_HOSTCAP_* */
};

void triton_wa_init(struct triton_wa_config *cfg, uint32_t flags, uint32_t capset);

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
    TRITON_WA_ID_COUNT
};

bool triton_wa_enabled(const struct triton_wa_config *cfg, enum triton_wa_id id);

/* For a log line. */
const char *triton_wa_name(enum triton_wa_id id);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_WA_CONFIG_H */
