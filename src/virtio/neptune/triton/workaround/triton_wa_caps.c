/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Adjust capability reports for backend limitations selected by the
 * workaround registry.
 */

#include "triton_wa_config.h"

bool
triton_wa_lifts_msaa_family(const struct triton_wa_config *cfg)
{
    return triton_wa_enabled(cfg, TRITON_WA_ID_LIFT_MSAA_FAMILY);
}

bool
triton_wa_labels_conservative_raster(const struct triton_wa_config *cfg)
{
    return triton_wa_enabled(cfg, TRITON_WA_ID_CONSERVATIVE_RASTER_TIER1_LABEL);
}
