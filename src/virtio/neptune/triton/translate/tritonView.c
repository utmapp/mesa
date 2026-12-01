/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * SRV / RTV / DSV / UAV create + destroy, clear handlers, flush,
 * SetRenderTargets, and per-stage SRV/UAV binding.
 *
 * View dimensions are picked from the RESOURCE, not from the view: a
 * single-slice view (ArraySize=1) of an array resource still needs an
 * *ARRAY dimension to expose FirstArraySlice, and a cube resource is a
 * cube array iff ArraySize > 6 (a cube is 6 faces). D3D11 has no cube
 * RTV/DSV dimension, so cubes bind as TEXTURE2DARRAY with the faces as
 * array slices.
 */

#include "tritonCore.h"
#include "tritonDdiMacros.h"
#include "tritonConvert.h"
#include "triton_log.h"

/* ---------- per-resource view list + rotation support ---------- */

void
tritonResourceLinkView(TRITON_RESOURCE_CORE *r, TRITON_VIEWLINK *l,
                       TRITON_VIEW_KIND kind)
{
    l->kind   = kind;
    l->pNext  = r->pViewList;
    l->ppPrev = &r->pViewList;
    if (r->pViewList)
        r->pViewList->ppPrev = &l->pNext;
    r->pViewList = l;
}

void
tritonViewUnlink(TRITON_VIEWLINK *l)
{
    if (!l->ppPrev)
        return;
    *l->ppPrev = l->pNext;
    if (l->pNext)
        l->pNext->ppPrev = l->ppPrev;
    l->pNext  = NULL;
    l->ppPrev = NULL;
}

/* Recreate every host view of r against its (rotated) host resource.
 * The wrapper objects and their DDI handles stay put; only the wrapped
 * host COM view is replaced, from the desc each view stored at create time
 * (recovering it with GetDesc would be a synchronous host round trip per
 * view on every flip-model present).  Views created through the WDDM 2.0
 * *View1 paths are recreated the same way, keeping PlaneSlice. */
HRESULT
tritonResourceRecreateViews(TRITON_DEVICE_CORE *pD, TRITON_RESOURCE_CORE *r)
{
    HRESULT worst = S_OK;
    TRITON_VIEWLINK *l;
    for (l = r->pViewList; l; l = l->pNext) {
        HRESULT hr = S_OK;
        switch (l->kind) {
        case TRITON_VIEW_RTV: {
            PTRITON_RTVIEW v = CONTAINING_RECORD(l, TRITON_RTVIEW, link);
            if (v->pRTV)
                ID3D11RenderTargetView_Release(v->pRTV);
            v->pRTV = NULL;
            ID3D11RenderTargetView1 *p1 = NULL;
            hr = ID3D11Device5_CreateRenderTargetView1(pD->pDev, r->pResource, &v->Desc1, &p1);
            v->pRTV = (ID3D11RenderTargetView *)p1;
            break;
        }
        case TRITON_VIEW_SRV: {
            PTRITON_SRVIEW v = CONTAINING_RECORD(l, TRITON_SRVIEW, link);
            if (v->pSRV)
                ID3D11ShaderResourceView_Release(v->pSRV);
            v->pSRV = NULL;
            ID3D11ShaderResourceView1 *p1 = NULL;
            hr = ID3D11Device5_CreateShaderResourceView1(pD->pDev, r->pResource, &v->Desc1, &p1);
            v->pSRV = (ID3D11ShaderResourceView *)p1;
            break;
        }
        case TRITON_VIEW_DSV: {
            PTRITON_DSVIEW v = CONTAINING_RECORD(l, TRITON_DSVIEW, link);
            if (v->pDSV)
                ID3D11DepthStencilView_Release(v->pDSV);
            v->pDSV = NULL;
            hr = ID3D11Device5_CreateDepthStencilView(pD->pDev, r->pResource,
                                                      &v->Desc, &v->pDSV);
            break;
        }
        case TRITON_VIEW_UAV: {
            PTRITON_UAVIEW v = CONTAINING_RECORD(l, TRITON_UAVIEW, link);
            if (v->pUAV)
                ID3D11UnorderedAccessView_Release(v->pUAV);
            v->pUAV = NULL;
            ID3D11UnorderedAccessView1 *p1 = NULL;
            hr = ID3D11Device5_CreateUnorderedAccessView1(pD->pDev, r->pResource, &v->Desc1, &p1);
            v->pUAV = (ID3D11UnorderedAccessView *)p1;
            break;
        }
        }
        if (FAILED(hr)) {
            TR_LOG("RecreateViews: kind=%d hr=0x%08lx", l->kind, hr);
            worst = hr;
        }
    }
    return worst;
}

/* Views are created through the 11.3 *View1 call, so PlaneSlice reaches the
 * host. */
static void
tritonCreateRtvCommon(TRITON_DEVICE_CORE *pD, TRITON_RTVIEW *v, const D3DWDDM2_0DDIARG_CREATERENDERTARGETVIEW *a)
{
    TRITON_RESOURCE_CORE *r = (TRITON_RESOURCE_CORE *)(a->hDrvResource.pDrvPrivate);
    v->pResource = r;
    v->pRTV = NULL;

    D3D11_RENDER_TARGET_VIEW_DESC1 d;
    if (!convert_RENDER_TARGET_VIEW_DESC1(a, r->ArraySize, r->SampleDesc.Count, &d)) {
        TR_LOG("CreateRenderTargetView: unknown dimension %d", a->ResourceDimension);
        tritonSetCreateError(pD, E_INVALIDARG);
        return;
    }
    ID3D11RenderTargetView1 *p1 = NULL;
    v->Desc1 = d;
    HRESULT hr = ID3D11Device5_CreateRenderTargetView1(pD->pDev, r->pResource, &d, &p1);
    v->pRTV = (ID3D11RenderTargetView *)p1;
    if (FAILED(hr) || !v->pRTV) {
        TR_LOG("CreateRenderTargetView: 0x%08lx", hr);
        v->pRTV = NULL;
        tritonSetCreateError(pD, hr);
        return;
    }
    tritonResourceLinkView(r, &v->link, TRITON_VIEW_RTV);
}

void APIENTRY
tritonCreateRenderTargetView_WDDM2_0(D3D10DDI_HDEVICE hDevice, const D3DWDDM2_0DDIARG_CREATERENDERTARGETVIEW *pArgs,
                                     D3D10DDI_HRENDERTARGETVIEW hView, D3D10DDI_HRTRENDERTARGETVIEW hRTView)
{
    (void)hRTView;
    tritonCreateRtvCommon((TRITON_DEVICE_CORE *)hDevice.pDrvPrivate,
                          (TRITON_RTVIEW *)hView.pDrvPrivate, pArgs);
}

void APIENTRY
tritonDestroyRenderTargetView(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRENDERTARGETVIEW hRTV)
{
    (void)hDevice;
    PTRITON_RTVIEW v = (PTRITON_RTVIEW)(hRTV.pDrvPrivate);
    if (!v) return;
    tritonViewUnlink(&v->link);
    if (v->pRTV) { ID3D11RenderTargetView_Release(v->pRTV); v->pRTV = NULL; }
    v->pResource = NULL;
}

/* Bind the output merger's targets and unordered access views.  FALSE when
 * the arguments name more slots than there are, and nothing was bound;
 * *pHasTargets is whether a render target or the depth stencil view is. */
BOOL
tritonOmBindTargets(D3D10DDI_HDEVICE hDevice,
                    const D3D10DDI_HRENDERTARGETVIEW *phRTVs,
                    UINT NumRTVs,
                    UINT ClearSlots,
                    D3D10DDI_HDEPTHSTENCILVIEW hDSV,
                    const D3D11DDI_HUNORDEREDACCESSVIEW *phUAVs,
                    const UINT *pUAVInitialCounts,
                    UINT UAVStartSlot,
                    UINT NumUAVs,
                    UINT UAVRangeStart,
                    UINT UAVRangeSize,
                    BOOL *pHasTargets)
{
    TRITON_DEVICE_CORE *pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    /* `ClearSlots` (DDI) signals additional slots beyond NumRTVs that
     * were previously bound and should be unbound. D3D11's
     * `OMSetRenderTargets*` already auto-unbinds slots beyond the
     * supplied NumViews, so we pass NumRTVs and let D3D11 handle it.
     * Passing NumRTVs+ClearSlots would conflict with `UAVStartSlot`
     * (defined as >= NumRTVs but may be < NumRTVs+ClearSlots). */
    if (NumRTVs > D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT) {
        TR_LOG("SetRenderTargets: NumRTVs %u exceeds max %u",
               NumRTVs, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
        return FALSE;
    }
    (void)ClearSlots;
    ID3D11RenderTargetView *aRTV[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    for (UINT i = 0; i < NumRTVs; ++i) {
        PTRITON_RTVIEW v = phRTVs
            ? (PTRITON_RTVIEW)(phRTVs[i].pDrvPrivate)
            : NULL;
        aRTV[i] = v ? v->pRTV : NULL;
    }

    PTRITON_DSVIEW dsv = (PTRITON_DSVIEW)(hDSV.pDrvPrivate);
    ID3D11DepthStencilView *pDSV = dsv ? dsv->pDSV : NULL;

    /* The DDI always binds everything ("the Direct3D DDI always binds
     * everything", SetRenderTargets(D3D11)), so NumUAVs == 0 means no OM
     * UAVs, and the call which says that in the API is the one which names
     * the unordered access views, with none: this is the translation of
     * the DDI call, on every host.  UAVRangeStart and UAVRangeSize are
     * change hints only. */
    (void)UAVRangeStart; (void)UAVRangeSize;
    if (NumUAVs == 0)
        UAVStartSlot = NumRTVs;
    if (UAVStartSlot > D3D11_1_UAV_SLOT_COUNT ||
        NumUAVs > D3D11_1_UAV_SLOT_COUNT - UAVStartSlot)
        return FALSE;
    ID3D11UnorderedAccessView *aUAV[D3D11_1_UAV_SLOT_COUNT] = {};
    for (UINT i = 0; i < NumUAVs; ++i) {
        PTRITON_UAVIEW u = phUAVs
            ? (PTRITON_UAVIEW)(phUAVs[i].pDrvPrivate)
            : NULL;
        aUAV[i] = u ? u->pUAV : NULL;
    }
    ID3D11DeviceContext4_OMSetRenderTargetsAndUnorderedAccessViews(
        pD->pCtx, NumRTVs, aRTV, pDSV,
        UAVStartSlot, NumUAVs, aUAV, NumUAVs ? pUAVInitialCounts : NULL);
    /* What the draws from here on write, of what can be a primary; what was
     * bound until now may have been drawn to. */
    TRITON_RESOURCE_CORE *apOutput[TRITON_BOUND_OUTPUT_MAX];
    UINT cOutput = 0;
    for (UINT i = 0; i < NumRTVs + NumUAVs; ++i) {
        TRITON_RESOURCE_CORE *r = NULL;
        if (i < NumRTVs) {
            PTRITON_RTVIEW v = phRTVs ? (PTRITON_RTVIEW)(phRTVs[i].pDrvPrivate) : NULL;
            r = v ? v->pResource : NULL;
        } else {
            PTRITON_UAVIEW u = phUAVs
                ? (PTRITON_UAVIEW)(phUAVs[i - NumRTVs].pDrvPrivate) : NULL;
            r = u ? u->pResource : NULL;
        }
        if (r && (r->BindFlags & D3D10_DDI_BIND_PRESENT) &&
            cOutput < TRITON_BOUND_OUTPUT_MAX)
            apOutput[cOutput++] = r;
    }
    /* Nearly every bind names nothing which can be presented and replaces
     * none which does: only the others take the lock. */
    if (cOutput || pD->cBoundOutput) {
        tritonContextLock(pD);
        for (UINT i = 0; i < pD->cBoundOutput; ++i)
            tritonMarkWritten(pD, pD->apBoundOutput[i]);
        for (UINT i = 0; i < cOutput; ++i)
            pD->apBoundOutput[i] = apOutput[i];
        pD->cBoundOutput = cOutput;
        tritonContextUnlock(pD);
    }
    *pHasTargets = pDSV != NULL;
    for (UINT i = 0; i < NumRTVs && !*pHasTargets; ++i)
        *pHasTargets = aRTV[i] != NULL;
    return TRUE;
}

void APIENTRY
tritonSetRenderTargets(D3D10DDI_HDEVICE hDevice,
                       const D3D10DDI_HRENDERTARGETVIEW *phRTVs,
                       UINT NumRTVs, UINT ClearSlots,
                       D3D10DDI_HDEPTHSTENCILVIEW hDSV,
                       const D3D11DDI_HUNORDEREDACCESSVIEW *phUAVs,
                       const UINT *pUAVInitialCounts, UINT UAVStartSlot,
                       UINT NumUAVs, UINT UAVRangeStart, UINT UAVRangeSize)
{
    BOOL hasTargets;
    (void)tritonOmBindTargets(hDevice, phRTVs, NumRTVs, ClearSlots, hDSV, phUAVs,
                              pUAVInitialCounts, UAVStartSlot, NumUAVs,
                              UAVRangeStart, UAVRangeSize, &hasTargets);
}

/* ---------- ShaderResourceView ---------- */

/* Views are created through the 11.3 *View1 call, so PlaneSlice reaches the
 * host. */
static void
tritonCreateSrvCommon(TRITON_DEVICE_CORE *pD, TRITON_SRVIEW *v, const D3DWDDM2_0DDIARG_CREATESHADERRESOURCEVIEW *a)
{
    TRITON_RESOURCE_CORE *r = (TRITON_RESOURCE_CORE *)(a->hDrvResource.pDrvPrivate);
    v->pResource = r;
    v->pSRV = NULL;

    D3D11_SHADER_RESOURCE_VIEW_DESC1 d;
    if (!convert_SHADER_RESOURCE_VIEW_DESC1(a, r->ArraySize, r->SampleDesc.Count, &d)) {
        TR_LOG("CreateSRV: unknown dimension %d", a->ResourceDimension);
        tritonSetCreateError(pD, E_INVALIDARG);
        return;
    }
    ID3D11ShaderResourceView1 *p1 = NULL;
    v->Desc1 = d;
    HRESULT hr = ID3D11Device5_CreateShaderResourceView1(pD->pDev, r->pResource, &d, &p1);
    v->pSRV = (ID3D11ShaderResourceView *)p1;
    if (FAILED(hr) || !v->pSRV) {
        TR_LOG("CreateSRV: 0x%08lx", hr);
        v->pSRV = NULL;
        tritonSetCreateError(pD, hr);
        return;
    }
    tritonResourceLinkView(r, &v->link, TRITON_VIEW_SRV);
}

void APIENTRY
tritonCreateSRV_WDDM2_0(D3D10DDI_HDEVICE hDevice, const D3DWDDM2_0DDIARG_CREATESHADERRESOURCEVIEW *pArgs,
                        D3D10DDI_HSHADERRESOURCEVIEW hView, D3D10DDI_HRTSHADERRESOURCEVIEW hRTView)
{
    (void)hRTView;
    tritonCreateSrvCommon((TRITON_DEVICE_CORE *)hDevice.pDrvPrivate,
                          (TRITON_SRVIEW *)hView.pDrvPrivate, pArgs);
}

void APIENTRY
tritonDestroySRV(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADERRESOURCEVIEW hSRV)
{
    PTRITON_SRVIEW v = (PTRITON_SRVIEW)(hSRV.pDrvPrivate);
    if (!v) return;
    tritonViewUnlink(&v->link);
    if (v->pSRV) { ID3D11ShaderResourceView_Release(v->pSRV); v->pSRV = NULL; }
    v->pResource = NULL;
}

/* ---------- DepthStencilView ---------- */


void APIENTRY
tritonCreateDSV(D3D10DDI_HDEVICE hDevice,
                const D3D11DDIARG_CREATEDEPTHSTENCILVIEW *pArgs,
                D3D10DDI_HDEPTHSTENCILVIEW hDSV,
                D3D10DDI_HRTDEPTHSTENCILVIEW hRTDSV)
{
    TRITON_DEVICE_CORE *  pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    PTRITON_DSVIEW   v  = (PTRITON_DSVIEW)(hDSV.pDrvPrivate);
    TRITON_RESOURCE_CORE *r  = (TRITON_RESOURCE_CORE *)(pArgs->hDrvResource.pDrvPrivate);
    v->pResource = r;
    v->pDSV      = NULL;

    D3D11_DEPTH_STENCIL_VIEW_DESC d;
    if (!convert_DEPTH_STENCIL_VIEW_DESC(pArgs, r->ArraySize, r->SampleDesc.Count, &d)) {
        TR_LOG("CreateDSV: unknown dimension %d", pArgs->ResourceDimension);
        tritonSetCreateError(pD, E_INVALIDARG);
        return;
    }
    v->Desc = d;
    HRESULT hr = ID3D11Device5_CreateDepthStencilView(pD->pDev, r->pResource, &d, &v->pDSV);
    if (FAILED(hr)) { TR_LOG("CreateDSV: 0x%08lx", hr); v->pDSV = NULL; tritonSetCreateError(pD, hr); return; }
    tritonResourceLinkView(r, &v->link, TRITON_VIEW_DSV);
}

void APIENTRY
tritonDestroyDSV(D3D10DDI_HDEVICE hDev, D3D10DDI_HDEPTHSTENCILVIEW hDSV)
{
    PTRITON_DSVIEW v = (PTRITON_DSVIEW)(hDSV.pDrvPrivate);
    if (!v) return;
    tritonViewUnlink(&v->link);
    if (v->pDSV) { ID3D11DepthStencilView_Release(v->pDSV); v->pDSV = NULL; }
    v->pResource = NULL;
}

/* ---------- UnorderedAccessView ---------- */

/* Views are created through the 11.3 *View1 call, so PlaneSlice reaches the
 * host. */
static void
tritonCreateUavCommon(TRITON_DEVICE_CORE *pD, TRITON_UAVIEW *v, const D3DWDDM2_0DDIARG_CREATEUNORDEREDACCESSVIEW *a)
{
    TRITON_RESOURCE_CORE *r = (TRITON_RESOURCE_CORE *)(a->hDrvResource.pDrvPrivate);
    v->pResource = r;
    v->pUAV = NULL;

    D3D11_UNORDERED_ACCESS_VIEW_DESC1 d;
    if (!convert_UNORDERED_ACCESS_VIEW_DESC1(a, r->ArraySize, r->SampleDesc.Count, &d)) {
        TR_LOG("CreateUAV: unknown dimension %d", a->ResourceDimension);
        tritonSetCreateError(pD, E_INVALIDARG);
        return;
    }
    ID3D11UnorderedAccessView1 *p1 = NULL;
    v->Desc1 = d;
    HRESULT hr = ID3D11Device5_CreateUnorderedAccessView1(pD->pDev, r->pResource, &d, &p1);
    v->pUAV = (ID3D11UnorderedAccessView *)p1;
    if (FAILED(hr) || !v->pUAV) {
        TR_LOG("CreateUAV: 0x%08lx", hr);
        v->pUAV = NULL;
        tritonSetCreateError(pD, hr);
        return;
    }
    tritonResourceLinkView(r, &v->link, TRITON_VIEW_UAV);
}

void APIENTRY
tritonCreateUAV_WDDM2_0(D3D10DDI_HDEVICE hDevice, const D3DWDDM2_0DDIARG_CREATEUNORDEREDACCESSVIEW *pArgs,
                        D3D11DDI_HUNORDEREDACCESSVIEW hView, D3D11DDI_HRTUNORDEREDACCESSVIEW hRTView)
{
    (void)hRTView;
    tritonCreateUavCommon((TRITON_DEVICE_CORE *)hDevice.pDrvPrivate,
                          (TRITON_UAVIEW *)hView.pDrvPrivate, pArgs);
}

void APIENTRY
tritonDestroyUAV(D3D10DDI_HDEVICE hDev, D3D11DDI_HUNORDEREDACCESSVIEW hUAV)
{
    PTRITON_UAVIEW v = (PTRITON_UAVIEW)(hUAV.pDrvPrivate);
    if (!v) return;
    tritonViewUnlink(&v->link);
    if (v->pUAV) { ID3D11UnorderedAccessView_Release(v->pUAV); v->pUAV = NULL; }
    v->pResource = NULL;
}


