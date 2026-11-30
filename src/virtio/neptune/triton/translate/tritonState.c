/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Blend / depth-stencil / rasterizer / sampler / element-layout
 * create+destroy+set handlers, viewports / scissors / topology,
 * IA vertex/index buffers, draw/dispatch/stream-output entry points.
 *
 * Element-layout creation is lazy: the DDI passes the input element
 * list but no VS bytecode, and CreateInputLayout needs a VS to validate
 * against. We stash the elements at create time and create the
 * ID3D11InputLayout on the first IaSetInputLayout once a VS is bound.
 */

#include "tritonCore.h"
#include "tritonDdiMacros.h"
#include "tritonConvert.h"
#include "triton_log.h"

/* The creation of blend, depth stencil, rasterizer and sampler states, their
 * sizes and what of their destruction is only a release are generated:
 * gen/triton_ddi_gen.py. */

/* ---------- Blend ---------- */

void APIENTRY
tritonSetBlendState(D3D10DDI_HDEVICE hDevice, D3D10DDI_HBLENDSTATE hState,
                    const FLOAT BlendFactor[4], UINT SampleMask)
{
    TRITON_DEVICE_CORE *pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    PTRITON_BLENDSTATE s = (PTRITON_BLENDSTATE)(hState.pDrvPrivate);
    ID3D11DeviceContext4_OMSetBlendState(
        pD->pCtx, s ? (ID3D11BlendState *)s->pState : NULL, BlendFactor, SampleMask);
}

void APIENTRY
tritonDestroyBlendState(D3D10DDI_HDEVICE hDevice, D3D10DDI_HBLENDSTATE hState)
{
    (void)hDevice;
    PTRITON_BLENDSTATE s = (PTRITON_BLENDSTATE)(hState.pDrvPrivate);
    if (s && s->pState) { ID3D11BlendState1_Release(s->pState); s->pState = NULL; }
}

/* ---------- Rasterizer ---------- */

void APIENTRY
tritonSetRasterizerState(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRASTERIZERSTATE hState)
{
    TRITON_DEVICE_CORE *pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    PTRITON_RASTERIZERSTATE s = (PTRITON_RASTERIZERSTATE)(hState.pDrvPrivate);
    ID3D11DeviceContext4_RSSetState(
        pD->pCtx, s ? (ID3D11RasterizerState *)s->pState : NULL);
}

/* ---------- Element layout (lazy ID3D11InputLayout creation) ---------- */




/* Viewports, scissor rectangles, the input assembler's buffers and topology,
 * the draws, the dispatches, stream output targets and SetResourceMinLOD are
 * generated: gen/triton_ddi_gen.py. */
