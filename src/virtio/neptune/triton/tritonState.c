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
#include "triton_log.h"

/* D3D10/11_1 DDI enums share the underlying integer values with their
 * D3D11 counterparts where d3d10umddi.h says "HW consumes values
 * directly". Casts make the intent visible. */

static D3D11_BLEND tritonBlend(D3D10_DDI_BLEND b)        { return (D3D11_BLEND)b; }
static D3D11_BLEND_OP tritonBlendOp(D3D10_DDI_BLEND_OP o){ return (D3D11_BLEND_OP)o; }

/* ---------- Blend (D3D11_1 layout) ---------- */

TR_CALC_PRIVATE_SIZE(tritonCalcPrivateBlendStateSize, TRITON_BLENDSTATE,
                     const D3D11_1_DDI_BLEND_DESC *pArgs)

void APIENTRY
tritonCreateBlendState(D3D10DDI_HDEVICE hDevice,
                       const D3D11_1_DDI_BLEND_DESC *pArgs,
                       D3D10DDI_HBLENDSTATE hState,
                       D3D10DDI_HRTBLENDSTATE hRTState)
{
    PTRITON_DEVICE     pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_BLENDSTATE s  = (PTRITON_BLENDSTATE)(hState.pDrvPrivate);
    if (!pD || !s) return;
    s->pState = NULL;

    D3D11_BLEND_DESC1 d = {};
    d.AlphaToCoverageEnable  = pArgs->AlphaToCoverageEnable;
    d.IndependentBlendEnable = pArgs->IndependentBlendEnable;
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        const D3D11_1_DDI_RENDER_TARGET_BLEND_DESC *src = &pArgs->RenderTarget[i];
        D3D11_RENDER_TARGET_BLEND_DESC1            *dst = &d.RenderTarget[i];
        dst->BlendEnable           = src->BlendEnable;
        dst->LogicOpEnable         = src->LogicOpEnable;
        dst->SrcBlend              = tritonBlend(src->SrcBlend);
        dst->DestBlend             = tritonBlend(src->DestBlend);
        dst->BlendOp               = tritonBlendOp(src->BlendOp);
        dst->SrcBlendAlpha         = tritonBlend(src->SrcBlendAlpha);
        dst->DestBlendAlpha        = tritonBlend(src->DestBlendAlpha);
        dst->BlendOpAlpha          = tritonBlendOp(src->BlendOpAlpha);
        dst->LogicOp               = (D3D11_LOGIC_OP)src->LogicOp;
        dst->RenderTargetWriteMask = src->RenderTargetWriteMask;
    }
    HRESULT hr = ID3D11Device1_CreateBlendState1(pD->pDev1, &d, &s->pState);
    if (FAILED(hr)) {
        TR_LOG("CreateBlendState: failed 0x%08lx", hr);
        s->pState = NULL;
        tritonSetCreateError(pD, hr);
    }
}

void APIENTRY
tritonDestroyBlendState(D3D10DDI_HDEVICE hDev, D3D10DDI_HBLENDSTATE hState)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDev.pDrvPrivate);
    PTRITON_BLENDSTATE s = (PTRITON_BLENDSTATE)(hState.pDrvPrivate);
    if (pD && s && pD->pOmBlend == (ID3D11BlendState *)s->pState) pD->pOmBlend = NULL;
    if (s && s->pState) { ID3D11BlendState1_Release(s->pState); s->pState = NULL; }
}

/* ---------- Blend (11.0 device table — D3D10.1 desc) ----------
 * The D3D11DDI_DEVICEFUNCS table installs a PFND3D10_1DDI_CREATEBLENDSTATE
 * slot, so the desc handed in here is D3D10_1_DDI_BLEND_DESC (per-RT
 * entries minus LogicOp/LogicOpEnable). Upgrade to the 11.1 form and
 * delegate. */

TR_CALC_PRIVATE_SIZE(tritonCalcPrivateBlendStateSize_10, TRITON_BLENDSTATE,
                     const D3D10_1_DDI_BLEND_DESC *pArgs)

void APIENTRY
tritonCreateBlendState_10(D3D10DDI_HDEVICE hDevice,
                          const D3D10_1_DDI_BLEND_DESC *pArgs,
                          D3D10DDI_HBLENDSTATE hState,
                          D3D10DDI_HRTBLENDSTATE hRTState)
{
    D3D11_1_DDI_BLEND_DESC up = {};
    up.AlphaToCoverageEnable  = pArgs->AlphaToCoverageEnable;
    up.IndependentBlendEnable = pArgs->IndependentBlendEnable;
    for (UINT i = 0; i < D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        const D3D10_DDI_RENDER_TARGET_BLEND_DESC1 *src = &pArgs->RenderTarget[i];
        D3D11_1_DDI_RENDER_TARGET_BLEND_DESC      *dst = &up.RenderTarget[i];
        dst->BlendEnable           = src->BlendEnable;
        dst->LogicOpEnable         = FALSE;
        dst->SrcBlend              = src->SrcBlend;
        dst->DestBlend             = src->DestBlend;
        dst->BlendOp               = src->BlendOp;
        dst->SrcBlendAlpha         = src->SrcBlendAlpha;
        dst->DestBlendAlpha        = src->DestBlendAlpha;
        dst->BlendOpAlpha          = src->BlendOpAlpha;
        dst->LogicOp               = D3D11_1_DDI_LOGIC_OP_CLEAR;
        dst->RenderTargetWriteMask = src->RenderTargetWriteMask;
    }
    tritonCreateBlendState(hDevice, &up, hState, hRTState);
}

void APIENTRY
tritonSetBlendState(D3D10DDI_HDEVICE hDevice,
                    D3D10DDI_HBLENDSTATE hState,
                    const FLOAT BlendFactor[4],
                    UINT SampleMask)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    if (!pD) return;
    PTRITON_BLENDSTATE s = (PTRITON_BLENDSTATE)(hState.pDrvPrivate);
    pD->pOmBlend = s ? (ID3D11BlendState *)s->pState : NULL;
    memcpy(pD->omBlendFactor, BlendFactor, sizeof(pD->omBlendFactor));
    pD->omSampleMask = SampleMask;
    pD->omBlendSet = TRUE;
    tritonApplyBlendState(pD);
}

void
tritonApplyBlendState(PTRITON_DEVICE pD)
{
    ID3D11DeviceContext1_OMSetBlendState(
        pD->pCtx1, pD->pOmBlend, pD->omBlendFactor,
        pD->omHasTargets ? pD->omSampleMask : 0xFFFFFFFFu);
}

/* ---------- Depth-stencil ---------- */

TR_CALC_PRIVATE_SIZE(tritonCalcPrivateDepthStencilStateSize, TRITON_DEPTHSTENCILSTATE,
                     const D3D10_DDI_DEPTH_STENCIL_DESC *pArgs)

void APIENTRY
tritonCreateDepthStencilState(D3D10DDI_HDEVICE hDevice,
                              const D3D10_DDI_DEPTH_STENCIL_DESC *pArgs,
                              D3D10DDI_HDEPTHSTENCILSTATE hState,
                              D3D10DDI_HRTDEPTHSTENCILSTATE hRTState)
{
    PTRITON_DEVICE             pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_DEPTHSTENCILSTATE  s  = (PTRITON_DEPTHSTENCILSTATE)(hState.pDrvPrivate);
    if (!pD || !s) return;
    s->pState = NULL;

    D3D11_DEPTH_STENCIL_DESC d = {};
    d.DepthEnable    = pArgs->DepthEnable;
    d.DepthWriteMask = (D3D11_DEPTH_WRITE_MASK)pArgs->DepthWriteMask;
    d.DepthFunc      = (D3D11_COMPARISON_FUNC)pArgs->DepthFunc;
    d.StencilEnable  = pArgs->StencilEnable;
    d.StencilReadMask  = pArgs->StencilReadMask;
    d.StencilWriteMask = pArgs->StencilWriteMask;
    d.FrontFace.StencilFailOp      = (D3D11_STENCIL_OP)pArgs->FrontFace.StencilFailOp;
    d.FrontFace.StencilDepthFailOp = (D3D11_STENCIL_OP)pArgs->FrontFace.StencilDepthFailOp;
    d.FrontFace.StencilPassOp      = (D3D11_STENCIL_OP)pArgs->FrontFace.StencilPassOp;
    d.FrontFace.StencilFunc        = (D3D11_COMPARISON_FUNC)pArgs->FrontFace.StencilFunc;
    d.BackFace.StencilFailOp       = (D3D11_STENCIL_OP)pArgs->BackFace.StencilFailOp;
    d.BackFace.StencilDepthFailOp  = (D3D11_STENCIL_OP)pArgs->BackFace.StencilDepthFailOp;
    d.BackFace.StencilPassOp       = (D3D11_STENCIL_OP)pArgs->BackFace.StencilPassOp;
    d.BackFace.StencilFunc         = (D3D11_COMPARISON_FUNC)pArgs->BackFace.StencilFunc;
    /* D3D11_DEPTH_STENCIL_DESC has a single StencilEnable; the DDI adds
     * per-face FrontEnable/BackEnable that can differ. A face that is
     * individually disabled is expressed as the canonical "do nothing"
     * stencil (Func=ALWAYS, all ops=KEEP). */
    if (pArgs->StencilEnable && !pArgs->FrontEnable) {
        d.FrontFace.StencilFailOp = d.FrontFace.StencilDepthFailOp =
            d.FrontFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
        d.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
    }
    if (pArgs->StencilEnable && !pArgs->BackEnable) {
        d.BackFace.StencilFailOp = d.BackFace.StencilDepthFailOp =
            d.BackFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
        d.BackFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
    }
    HRESULT hr = ID3D11Device1_CreateDepthStencilState(pD->pDev1, &d, &s->pState);
    if (FAILED(hr)) {
        TR_LOG("CreateDepthStencilState: failed 0x%08lx", hr);
        s->pState = NULL;
        tritonSetCreateError(pD, hr);
    }
}

void APIENTRY
tritonDestroyDepthStencilState(D3D10DDI_HDEVICE hDev, D3D10DDI_HDEPTHSTENCILSTATE hState)
{
    PTRITON_DEPTHSTENCILSTATE s = (PTRITON_DEPTHSTENCILSTATE)(hState.pDrvPrivate);
    if (s && s->pState) { ID3D11DepthStencilState_Release(s->pState); s->pState = NULL; }
}

void APIENTRY
tritonSetDepthStencilState(D3D10DDI_HDEVICE hDevice,
                           D3D10DDI_HDEPTHSTENCILSTATE hState,
                           UINT StencilRef)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    if (!pD) return;
    PTRITON_DEPTHSTENCILSTATE s = (PTRITON_DEPTHSTENCILSTATE)(hState.pDrvPrivate);
    ID3D11DeviceContext1_OMSetDepthStencilState(
        pD->pCtx1, s ? s->pState : NULL, StencilRef);
}

/* ---------- Rasterizer ----------
 * All three DDI desc generations (10.0 in the 11.0 table, 11.1, WDDM 2.0)
 * are widened to the WDDM 2.0 desc and created through one path:
 * ID3D11Device3::CreateRasterizerState2 when the host exposes it, else
 * CreateRasterizerState1 with conservative rasterization dropped.
 * ID3D11RasterizerState2 derives from RasterizerState1, so either result is
 * stored as the base pointer. */

_Static_assert(offsetof(D3D11_RASTERIZER_DESC2, ConservativeRaster) ==
               sizeof(D3D11_RASTERIZER_DESC1),
               "D3D11_RASTERIZER_DESC1 is not a prefix of DESC2");

static void
tritonCreateRasterizerCommon(PTRITON_DEVICE pD, PTRITON_RASTERIZERSTATE s,
                             const D3DWDDM2_0DDI_RASTERIZER_DESC *a)
{
    if (!pD || !s) return;
    s->pState = NULL;
    s->ForcedSampleCount = a->ForcedSampleCount;

    D3D11_RASTERIZER_DESC2 d = {};
    d.FillMode              = (D3D11_FILL_MODE)a->FillMode;
    d.CullMode              = (D3D11_CULL_MODE)a->CullMode;
    d.FrontCounterClockwise = a->FrontCounterClockwise;
    d.DepthBias             = a->DepthBias;
    d.DepthBiasClamp        = a->DepthBiasClamp;
    d.SlopeScaledDepthBias  = a->SlopeScaledDepthBias;
    d.DepthClipEnable       = a->DepthClipEnable;
    d.ScissorEnable         = a->ScissorEnable;
    d.MultisampleEnable     = a->MultisampleEnable;
    d.AntialiasedLineEnable = a->AntialiasedLineEnable;
    d.ForcedSampleCount     = a->ForcedSampleCount;
    d.ConservativeRaster    = (D3D11_CONSERVATIVE_RASTERIZATION_MODE)
                              a->ConservativeRasterizationMode;

    HRESULT hr;
    if (pD->pDev3) {
        ID3D11RasterizerState2 *pState2 = NULL;
        hr = ID3D11Device3_CreateRasterizerState2(pD->pDev3, &d, &pState2);
        s->pState = (ID3D11RasterizerState1 *)pState2;
    } else {
        if (d.ConservativeRaster != D3D11_CONSERVATIVE_RASTERIZATION_MODE_OFF)
            TR_LOG("CreateRasterizerState: ConservativeRaster requested but no Device3");
        /* DESC1 is DESC2 without the trailing ConservativeRaster. */
        hr = ID3D11Device1_CreateRasterizerState1(pD->pDev1,
                (const D3D11_RASTERIZER_DESC1 *)&d, &s->pState);
    }
    if (FAILED(hr) || !s->pState) {
        TR_LOG("CreateRasterizerState: failed 0x%08lx", hr);
        s->pState = NULL;
        tritonSetCreateError(pD, hr);
    }
}

TR_CALC_PRIVATE_SIZE(tritonCalcPrivateRasterizerStateSize, TRITON_RASTERIZERSTATE,
                     const D3D11_1_DDI_RASTERIZER_DESC *pArgs)

void APIENTRY
tritonCreateRasterizerState(D3D10DDI_HDEVICE hDevice,
                            const D3D11_1_DDI_RASTERIZER_DESC *pArgs,
                            D3D10DDI_HRASTERIZERSTATE hState,
                            D3D10DDI_HRTRASTERIZERSTATE hRTState)
{
    D3DWDDM2_0DDI_RASTERIZER_DESC up = {};
    up.FillMode              = pArgs->FillMode;
    up.CullMode              = pArgs->CullMode;
    up.FrontCounterClockwise = pArgs->FrontCounterClockwise;
    up.DepthBias             = pArgs->DepthBias;
    up.DepthBiasClamp        = pArgs->DepthBiasClamp;
    up.SlopeScaledDepthBias  = pArgs->SlopeScaledDepthBias;
    up.DepthClipEnable       = pArgs->DepthClipEnable;
    up.ScissorEnable         = pArgs->ScissorEnable;
    up.MultisampleEnable     = pArgs->MultisampleEnable;
    up.AntialiasedLineEnable = pArgs->AntialiasedLineEnable;
    up.ForcedSampleCount     = pArgs->ForcedSampleCount;
    up.ConservativeRasterizationMode = D3DWDDM2_0DDI_CONSERVATIVE_RASTERIZATION_OFF;
    tritonCreateRasterizerCommon((PTRITON_DEVICE)hDevice.pDrvPrivate,
                                 (PTRITON_RASTERIZERSTATE)hState.pDrvPrivate, &up);
}

TR_CALC_PRIVATE_SIZE(tritonCalcPrivateRasterizerStateSize_10, TRITON_RASTERIZERSTATE,
                     const D3D10_DDI_RASTERIZER_DESC *pArgs)

void APIENTRY
tritonCreateRasterizerState_10(D3D10DDI_HDEVICE hDevice,
                               const D3D10_DDI_RASTERIZER_DESC *pArgs,
                               D3D10DDI_HRASTERIZERSTATE hState,
                               D3D10DDI_HRTRASTERIZERSTATE hRTState)
{
    D3DWDDM2_0DDI_RASTERIZER_DESC up = {};
    up.FillMode              = pArgs->FillMode;
    up.CullMode              = pArgs->CullMode;
    up.FrontCounterClockwise = pArgs->FrontCounterClockwise;
    up.DepthBias             = pArgs->DepthBias;
    up.DepthBiasClamp        = pArgs->DepthBiasClamp;
    up.SlopeScaledDepthBias  = pArgs->SlopeScaledDepthBias;
    up.DepthClipEnable       = pArgs->DepthClipEnable;
    up.ScissorEnable         = pArgs->ScissorEnable;
    up.MultisampleEnable     = pArgs->MultisampleEnable;
    up.AntialiasedLineEnable = pArgs->AntialiasedLineEnable;
    up.ConservativeRasterizationMode = D3DWDDM2_0DDI_CONSERVATIVE_RASTERIZATION_OFF;
    tritonCreateRasterizerCommon((PTRITON_DEVICE)hDevice.pDrvPrivate,
                                 (PTRITON_RASTERIZERSTATE)hState.pDrvPrivate, &up);
}

TR_CALC_PRIVATE_SIZE(tritonCalcPrivateRasterizerStateSize_WDDM2_0, TRITON_RASTERIZERSTATE,
                     const D3DWDDM2_0DDI_RASTERIZER_DESC *pArgs)

void APIENTRY
tritonCreateRasterizerState_WDDM2_0(D3D10DDI_HDEVICE hDevice,
                                    const D3DWDDM2_0DDI_RASTERIZER_DESC *pArgs,
                                    D3D10DDI_HRASTERIZERSTATE hState,
                                    D3D10DDI_HRTRASTERIZERSTATE hRTState)
{
    tritonCreateRasterizerCommon((PTRITON_DEVICE)hDevice.pDrvPrivate,
                                 (PTRITON_RASTERIZERSTATE)hState.pDrvPrivate, pArgs);
}

void APIENTRY
tritonDestroyRasterizerState(D3D10DDI_HDEVICE hDev, D3D10DDI_HRASTERIZERSTATE hState)
{
    PTRITON_RASTERIZERSTATE s = (PTRITON_RASTERIZERSTATE)(hState.pDrvPrivate);
    if (s && s->pState) { ID3D11RasterizerState1_Release(s->pState); s->pState = NULL; }
}

void APIENTRY
tritonSetRasterizerState(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRASTERIZERSTATE hState)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    if (!pD) return;
    PTRITON_RASTERIZERSTATE s = (PTRITON_RASTERIZERSTATE)(hState.pDrvPrivate);
    ID3D11DeviceContext1_RSSetState(
        pD->pCtx1, s ? (ID3D11RasterizerState *)s->pState : NULL);
    pD->rsForcedSampleCount = s ? s->ForcedSampleCount : 0;
    tritonUpdateTirPixelShader(pD);
}

/* ---------- Sampler ---------- */

TR_CALC_PRIVATE_SIZE(tritonCalcPrivateSamplerSize, TRITON_SAMPLER,
                     const D3D10_DDI_SAMPLER_DESC *pArgs)

void APIENTRY
tritonCreateSampler(D3D10DDI_HDEVICE hDevice,
                    const D3D10_DDI_SAMPLER_DESC *pArgs,
                    D3D10DDI_HSAMPLER hState,
                    D3D10DDI_HRTSAMPLER hRTState)
{
    PTRITON_DEVICE  pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_SAMPLER s  = (PTRITON_SAMPLER)(hState.pDrvPrivate);
    if (!pD || !s) return;
    s->pState = NULL;

    D3D11_SAMPLER_DESC d = {};
    d.Filter         = (D3D11_FILTER)pArgs->Filter;
    d.AddressU       = (D3D11_TEXTURE_ADDRESS_MODE)pArgs->AddressU;
    d.AddressV       = (D3D11_TEXTURE_ADDRESS_MODE)pArgs->AddressV;
    d.AddressW       = (D3D11_TEXTURE_ADDRESS_MODE)pArgs->AddressW;
    d.MipLODBias     = pArgs->MipLODBias;
    /* D3D11 spec: MaxAnisotropy valid range is 1..16. */
    d.MaxAnisotropy  = pArgs->MaxAnisotropy < 1  ? 1
                     : pArgs->MaxAnisotropy > 16 ? 16
                     : pArgs->MaxAnisotropy;
    d.ComparisonFunc = (D3D11_COMPARISON_FUNC)pArgs->ComparisonFunc;
    for (int i = 0; i < 4; ++i) d.BorderColor[i] = pArgs->BorderColor[i];
    d.MinLOD         = pArgs->MinLOD;
    d.MaxLOD         = pArgs->MaxLOD;
    HRESULT hr = ID3D11Device1_CreateSamplerState(pD->pDev1, &d, &s->pState);
    if (FAILED(hr)) {
        TR_LOG("CreateSampler: failed 0x%08lx", hr);
        s->pState = NULL;
        tritonSetCreateError(pD, hr);
    }
}

void APIENTRY
tritonDestroySampler(D3D10DDI_HDEVICE hDev, D3D10DDI_HSAMPLER hState)
{
    PTRITON_SAMPLER s = (PTRITON_SAMPLER)(hState.pDrvPrivate);
    if (s && s->pState) { ID3D11SamplerState_Release(s->pState); s->pState = NULL; }
}

/* The binding of samplers is generated: gen/triton_ddi_gen.py. */
/* ---------- Element layout (lazy ID3D11InputLayout creation) ---------- */

TR_CALC_PRIVATE_SIZE(tritonCalcPrivateElementLayoutSize, TRITON_ELEMENTLAYOUT,
                     const D3D10DDIARG_CREATEELEMENTLAYOUT *pArgs)

void APIENTRY
tritonCreateElementLayout(D3D10DDI_HDEVICE hDevice,
                          const D3D10DDIARG_CREATEELEMENTLAYOUT *pArgs,
                          D3D10DDI_HELEMENTLAYOUT hLayout,
                          D3D10DDI_HRTELEMENTLAYOUT hRTLayout)
{
    PTRITON_DEVICE        pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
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

BOOL tritonResolveInputLayout(PTRITON_DEVICE pD);
void tritonUnbindReconVs(PTRITON_DEVICE pD);

void APIENTRY
tritonDestroyElementLayout(D3D10DDI_HDEVICE hDevice, D3D10DDI_HELEMENTLAYOUT hLayout)
{
    PTRITON_DEVICE        pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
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
    PTRITON_DEVICE        pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_ELEMENTLAYOUT e  = (PTRITON_ELEMENTLAYOUT)(hLayout.pDrvPrivate);
    if (!pD) return;
    pD->pCurrentLayout = e;
    /* Layout unbound: propagate immediately so a previous layout stays
     * unbound; the resolver below early-returns on NULL. */
    if (!e) {
        ID3D11DeviceContext1_IASetInputLayout(pD->pCtx1, NULL);
        tritonUnbindReconVs(pD);
        return;
    }
    /* Resolve eagerly if a VS is already bound; otherwise the next
     * tritonVsSetShader will trigger the resolver. */
    if (pD->pCurrentVS) {
        tritonResolveInputLayout(pD);
    } else {
        ID3D11DeviceContext1_IASetInputLayout(pD->pCtx1, NULL);
        tritonUnbindReconVs(pD);
    }
}

/* Viewports, scissor rectangles, the input assembler's buffers and topology,
 * the draws, the dispatches, stream output targets and SetResourceMinLOD are
 * generated: gen/triton_ddi_gen.py. */
