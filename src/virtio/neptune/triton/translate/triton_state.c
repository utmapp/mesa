/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Translate blend and rasterizer state. Draw-time overrides also depend on
 * the currently bound targets and shaders.
 */

#include "triton_core.h"

void APIENTRY
triton_set_blend_state(D3D10DDI_HDEVICE device, D3D10DDI_HBLENDSTATE state, const FLOAT blend_factor[4], UINT sample_mask)
{
    TRITON_DEVICE_CORE *dev = device.pDrvPrivate;

    dev->state.blend = state.pDrvPrivate;
    memcpy(dev->state.blend_factor, blend_factor, sizeof(dev->state.blend_factor));
    dev->state.dirty |= TRITON_DIRTY_BLEND;
    if (dev->state.sample_mask != sample_mask) {
        dev->state.sample_mask = sample_mask;
        dev->state.dirty |= TRITON_DIRTY_PS;
    }
}

void APIENTRY
triton_destroy_blend_state(D3D10DDI_HDEVICE device, D3D10DDI_HBLENDSTATE state_handle)
{
    TRITON_DEVICE_CORE *dev = device.pDrvPrivate;
    TRITON_BLENDSTATE *state = state_handle.pDrvPrivate;

    if (dev->state.blend == state)
        dev->state.blend = NULL;
    if (state->state)
        ID3D11BlendState1_Release(state->state);
    state->state = NULL;
}

void APIENTRY
triton_set_rasterizer_state(D3D10DDI_HDEVICE device, D3D10DDI_HRASTERIZERSTATE state_handle)
{
    TRITON_DEVICE_CORE *dev = device.pDrvPrivate;
    TRITON_RASTERIZERSTATE *state = state_handle.pDrvPrivate;
    const UINT forced_sample_count = state ? state->forced_sample_count : 0;

    ID3D11DeviceContext4_RSSetState(dev->context, state ? (ID3D11RasterizerState *)state->state : NULL);
    if (dev->state.forced_sample_count != forced_sample_count) {
        dev->state.forced_sample_count = forced_sample_count;
        dev->state.dirty |= TRITON_DIRTY_PS | TRITON_DIRTY_BLEND;
    }
}
