/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Adjust sample masks and pixel shader coverage for the current draw without
 * changing the application's bindings.
 */

#include "triton_wa.h"

/* The forced sample count of target-independent rasterization, on a host
 * which rasterizes such a draw at one sample; 0 when neither is the case.
 * Without targets it is UAV-only rendering, which D3D11 does at that count. */
static UINT
get_forced_samples(const TRITON_DEVICE_CORE *dev)
{
    const UINT count = dev->state.forced_sample_count;
    if (count < 2 || count > 16 || (count & (count - 1)) || !dev->state.has_targets ||
        !triton_wa_enabled(&dev->wa, TRITON_WA_ID_TIR_FIXED_COVERAGE_PS))
        return 0;
    return count;
}

bool
triton_wa_fixed_coverage(const TRITON_DEVICE_CORE *dev, uint32_t *coverage)
{
    const UINT count = get_forced_samples(dev);
    *coverage = ((1u << count) - 1) & dev->state.sample_mask;
    return count != 0;
}

UINT
triton_wa_sample_mask(const TRITON_DEVICE_CORE *dev)
{
    /* D3D11 ignores the mask while no target is bound. */
    if (!dev->state.has_targets && triton_wa_enabled(&dev->wa, TRITON_WA_ID_OM_SAMPLE_MASK_WITHOUT_TARGETS))
        return UINT_MAX;

    /* The host tests mask bit zero. D3D11 keeps the pixel if any forced
     * sample survives. */
    const UINT count = get_forced_samples(dev);
    if (count)
        return dev->state.sample_mask & ((1u << count) - 1) ? UINT_MAX : 0;
    return dev->state.sample_mask;
}
