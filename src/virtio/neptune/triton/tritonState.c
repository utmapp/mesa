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

#include "triton.h"
#include "tritonDdiMacros.h"
#include "tritonConvert.h"
#include "triton_log.h"

/* The creation of blend, depth stencil, rasterizer and sampler states, their
 * sizes and what of their destruction is only a release are generated:
 * gen/triton_ddi_gen.py. */

/* ---------- Blend ---------- */

void APIENTRY
tritonDestroyBlendState(D3D10DDI_HDEVICE hDev, D3D10DDI_HBLENDSTATE hState)
{
    TRITON_DEVICE_CORE *pD = (TRITON_DEVICE_CORE *)(hDev.pDrvPrivate);
    PTRITON_BLENDSTATE s = (PTRITON_BLENDSTATE)(hState.pDrvPrivate);
    if (pD && s && pD->pWa->pOmBlend == (ID3D11BlendState *)s->pState) pD->pWa->pOmBlend = NULL;
    if (s && s->pState) { ID3D11BlendState1_Release(s->pState); s->pState = NULL; }
}

void APIENTRY
tritonSetBlendState(D3D10DDI_HDEVICE hDevice,
                    D3D10DDI_HBLENDSTATE hState,
                    const FLOAT BlendFactor[4],
                    UINT SampleMask)
{
    TRITON_DEVICE_CORE *pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    PTRITON_BLENDSTATE s = (PTRITON_BLENDSTATE)(hState.pDrvPrivate);
    pD->pWa->pOmBlend = s ? (ID3D11BlendState *)s->pState : NULL;
    memcpy(pD->pWa->omBlendFactor, BlendFactor, sizeof(pD->pWa->omBlendFactor));
    pD->pWa->omSampleMask = SampleMask;
    pD->pWa->omBlendSet = TRUE;
    tritonApplyBlendState(pD);
}

void
tritonApplyBlendState(TRITON_DEVICE_CORE *pD)
{
    ID3D11DeviceContext4_OMSetBlendState(
        pD->pCtx, pD->pWa->pOmBlend, pD->pWa->omBlendFactor,
        pD->pWa->omHasTargets ? pD->pWa->omSampleMask : 0xFFFFFFFFu);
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

void APIENTRY
tritonCreateElementLayout(D3D10DDI_HDEVICE hDevice,
                          const D3D10DDIARG_CREATEELEMENTLAYOUT *pArgs,
                          D3D10DDI_HELEMENTLAYOUT hLayout,
                          D3D10DDI_HRTELEMENTLAYOUT hRTLayout)
{
    TRITON_DEVICE_CORE *       pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    PTRITON_ELEMENTLAYOUT e  = (PTRITON_ELEMENTLAYOUT)(hLayout.pDrvPrivate);
    if (!e) return;
    e->NumElements     = pArgs->NumElements;
    memset(e->aIl, 0, sizeof(e->aIl));
    e->IlClock         = 0;
    /* The runtime may free pArgs->pVertexElements after this returns. */
    const SIZE_T cb = pArgs->NumElements * sizeof(D3D10DDIARG_INPUT_ELEMENT_DESC);
    e->pElements = (D3D10DDIARG_INPUT_ELEMENT_DESC *)(
        HeapAlloc(GetProcessHeap(), 0, cb));
    if (e->pElements) {
        memcpy(e->pElements, pArgs->pVertexElements, cb);
    } else {
        e->NumElements = 0;
        tritonSetCreateError(pD, E_OUTOFMEMORY);
    }
}

BOOL tritonResolveInputLayout(TRITON_DEVICE_CORE *pD);
void tritonUnbindReconVs(TRITON_DEVICE_CORE *pD);

void APIENTRY
tritonDestroyElementLayout(D3D10DDI_HDEVICE hDevice, D3D10DDI_HELEMENTLAYOUT hLayout)
{
    TRITON_DEVICE_CORE *       pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    PTRITON_ELEMENTLAYOUT e  = (PTRITON_ELEMENTLAYOUT)(hLayout.pDrvPrivate);
    if (!e) return;
    if (pD && pD->pCurrentLayout == e) pD->pCurrentLayout = NULL;
    for (UINT i = 0; i < TRITON_IL_CACHE_SIZE; ++i) {
        TRITON_IL_ENTRY *ent = &e->aIl[i];
        if (ent->pLayout)  { ID3D11InputLayout_Release(ent->pLayout); ent->pLayout = NULL; }
        if (ent->pReconVS) { ID3D11VertexShader_Release(ent->pReconVS); ent->pReconVS = NULL; }
        ent->VsCookie = 0;
    }
    if (e->pElements) { HeapFree(GetProcessHeap(), 0, e->pElements); e->pElements = NULL; }
    e->NumElements      = 0;
}

void APIENTRY
tritonIaSetInputLayout(D3D10DDI_HDEVICE hDevice, D3D10DDI_HELEMENTLAYOUT hLayout)
{
    TRITON_DEVICE_CORE *       pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    PTRITON_ELEMENTLAYOUT e  = (PTRITON_ELEMENTLAYOUT)(hLayout.pDrvPrivate);
    pD->pCurrentLayout = e;
    /* Layout unbound: propagate immediately so a previous layout stays
     * unbound; the resolver below early-returns on NULL. */
    if (!e) {
        ID3D11DeviceContext4_IASetInputLayout(pD->pCtx, NULL);
        tritonUnbindReconVs(pD);
        return;
    }
    /* Resolve eagerly if a VS is already bound; otherwise the next
     * tritonVsSetShader will trigger the resolver. */
    if (pD->pCurrentVS) {
        tritonResolveInputLayout(pD);
    } else {
        ID3D11DeviceContext4_IASetInputLayout(pD->pCtx, NULL);
        tritonUnbindReconVs(pD);
    }
}

/* Viewports, scissor rectangles, the input assembler's buffers and topology,
 * the draws, the dispatches, stream output targets and SetResourceMinLOD are
 * generated: gen/triton_ddi_gen.py. */
