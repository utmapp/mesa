/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The keyed decisions of the capability answers (tritonWaConfig.h): what
 * the translation reports in place of what the back end answered, for a
 * back end whose provider asks for it.
 */

#include "tritonWaConfig.h"

bool
tritonWaLiftsMsaaFamily(const struct triton_wa_config *cfg)
{
    return triton_wa_enabled(cfg, TRITON_WA_ID_LIFT_MSAA_FAMILY);
}

bool
tritonWaLabelsConservativeRaster(const struct triton_wa_config *cfg)
{
    return triton_wa_enabled(cfg, TRITON_WA_ID_CONSERVATIVE_RASTER_TIER1_LABEL);
}
