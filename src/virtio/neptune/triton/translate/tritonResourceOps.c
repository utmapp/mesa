/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * What the runtime does to a resource which exists: mapping it, and what
 * it asks about one (its layout, its mip packing).
 */

#include "tritonCore.h"
#include "tritonDdiMacros.h"
#include "tritonConvert.h"
#include "triton_log.h"

/* The initial data of a create, as the API takes it.  NULL in *ppData when
 * the create has none; E_OUTOFMEMORY when the array cannot be allocated. */
HRESULT
tritonBuildInitData(const D3D11DDIARG_CREATERESOURCE *a,
                    D3D11_SUBRESOURCE_DATA **ppData)
{
    *ppData = NULL;
    if (!a->pInitialDataUP) return S_OK;
    /* Subresource count is MipLevels * ArraySize. A cube may arrive with
     * ArraySize==0 meaning one 6-face cube; tritonTranslateResourceDesc
     * substitutes 6 for the desc, so mirror that here or the faces would
     * be created without their supplied initial data. */
    UINT arraySize = a->ArraySize;
    if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE && arraySize == 0)
        arraySize = 6;
    const UINT count = a->MipLevels * arraySize;
    if (count == 0) return S_OK;
    D3D11_SUBRESOURCE_DATA *p = (D3D11_SUBRESOURCE_DATA *)(
        HeapAlloc(GetProcessHeap(), 0, count * sizeof(D3D11_SUBRESOURCE_DATA)));
    if (!p) return E_OUTOFMEMORY;
    for (UINT i = 0; i < count; ++i) {
        p[i].pSysMem          = a->pInitialDataUP[i].pSysMem;
        p[i].SysMemPitch      = a->pInitialDataUP[i].SysMemPitch;
        p[i].SysMemSlicePitch = a->pInitialDataUP[i].SysMemSlicePitch;
    }
    *ppData = p;
    return S_OK;
}

void
tritonFreeInitData(D3D11_SUBRESOURCE_DATA *pData)
{
    if (pData)
        HeapFree(GetProcessHeap(), 0, pData);
}

HRESULT
tritonTranslateResourceDesc(const D3D11DDIARG_CREATERESOURCE *pArgs,
                            TRITON_RESOURCE_DESC *pDesc)
{
    memset(pDesc, 0, sizeof(*pDesc));
    switch (pArgs->ResourceDimension) {
    case D3D10DDIRESOURCE_BUFFER:
    case D3D11DDIRESOURCE_BUFFEREX:
        pDesc->Dimension = D3D11_RESOURCE_DIMENSION_BUFFER;
        CONVERT_DISPATCH(BUFFER_DESC, D3D11DDIARG, D3D11, pArgs, &pDesc->Buffer);
        return S_OK;
    case D3D10DDIRESOURCE_TEXTURE1D:
        pDesc->Dimension = D3D11_RESOURCE_DIMENSION_TEXTURE1D;
        CONVERT_DISPATCH(TEXTURE1D_DESC, D3D11DDIARG, D3D11, pArgs, &pDesc->Texture1D);
        return S_OK;
    case D3D10DDIRESOURCE_TEXTURE2D:
        pDesc->Dimension = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
        CONVERT_DISPATCH(TEXTURE2D_DESC, D3D11DDIARG, D3D11, pArgs, &pDesc->Texture2D);
        return S_OK;
    case D3D10DDIRESOURCE_TEXTURECUBE:
        pDesc->Dimension = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
        CONVERT_DISPATCH(TEXTURECUBE_DESC, D3D11DDIARG, D3D11, pArgs, &pDesc->Texture2D);
        return S_OK;
    case D3D10DDIRESOURCE_TEXTURE3D:
        pDesc->Dimension = D3D11_RESOURCE_DIMENSION_TEXTURE3D;
        CONVERT_DISPATCH(TEXTURE3D_DESC, D3D11DDIARG, D3D11, pArgs, &pDesc->Texture3D);
        return S_OK;
    default:
        return E_INVALIDARG;
    }
}

/* The fields of a new resource which its description gives.  The size is
 * that of the first mip. */
void
tritonResourceCoreInit(TRITON_RESOURCE_CORE *r,
                       const D3D11DDIARG_CREATERESOURCE *pArgs,
                       D3D10DDI_HRTRESOURCE hRTResource)
{
    r->hRTResource = hRTResource;
    r->Format      = pArgs->Format;
    r->MipLevels   = pArgs->MipLevels;
    r->ArraySize   = pArgs->ArraySize;
    r->BindFlags   = pArgs->BindFlags;
    r->MiscFlags   = pArgs->MiscFlags;
    r->MapFlags    = pArgs->MapFlags;
    r->Usage       = pArgs->Usage;
    r->SampleDesc  = pArgs->SampleDesc;
    r->ByteStride  = pArgs->ByteStride;
    r->pResource   = NULL;
    r->pViewList   = NULL;
    if (pArgs->pMipInfoList) {
        r->Width  = pArgs->pMipInfoList[0].TexelWidth;
        r->Height = pArgs->pMipInfoList[0].TexelHeight;
        r->Depth  = pArgs->pMipInfoList[0].TexelDepth;
    } else {
        r->Width = r->Height = r->Depth = 0;
    }
}

/* The fields of an opened 2D texture which its description gives: the
 * open's counterpart of tritonResourceCoreInit, for a winsys which opens
 * the object itself (a texture another device or process shared) and sets
 * pResource to it. */
void
tritonResourceCoreInitOpened(TRITON_RESOURCE_CORE *r,
                             const D3D11_TEXTURE2D_DESC *desc,
                             D3D10DDI_HRTRESOURCE hRTResource)
{
    r->hRTResource = hRTResource;
    r->Format      = desc->Format;
    r->Width       = desc->Width;
    r->Height      = desc->Height;
    r->Depth       = 1;
    r->MipLevels   = desc->MipLevels ? desc->MipLevels : 1;
    r->ArraySize   = desc->ArraySize ? desc->ArraySize : 1;
    r->BindFlags   = desc->BindFlags;
    r->MiscFlags   = desc->MiscFlags;
    r->MapFlags    = 0;
    r->Usage       = (UINT)desc->Usage; /* the DDI and API values agree */
    r->SampleDesc.Count   = desc->SampleDesc.Count ? desc->SampleDesc.Count : 1;
    r->SampleDesc.Quality = desc->SampleDesc.Quality;
    r->ByteStride  = 0;
    r->pResource   = NULL;
    r->pViewList   = NULL;
}

/* Create the host object of a resource as its description says, a 2D
 * texture with the bind and misc flags the caller adds to it. */
HRESULT
tritonResourceCreateHost(TRITON_DEVICE_CORE *pD, TRITON_RESOURCE_CORE *r,
                         const D3D11DDIARG_CREATERESOURCE *pArgs,
                         UINT extraBind, UINT extraMisc)
{
    TRITON_RESOURCE_DESC desc;
    HRESULT hr = tritonTranslateResourceDesc(pArgs, &desc);
    if (FAILED(hr)) {
        TR_LOG("CreateResource: unsupported resource dimension");
        return hr;
    }
    if (pArgs->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) {
        desc.Texture2D.BindFlags |= extraBind;
        desc.Texture2D.MiscFlags |= extraMisc;
    }
    D3D11_SUBRESOURCE_DATA *initData;
    hr = tritonBuildInitData(pArgs, &initData);
    if (FAILED(hr))
        return hr;

    switch (desc.Dimension) {
    case D3D11_RESOURCE_DIMENSION_BUFFER: {
        ID3D11Buffer *buf = NULL;
        hr = ID3D11Device5_CreateBuffer(pD->pDev, &desc.Buffer, initData, &buf);
        if (SUCCEEDED(hr) && buf) r->pResource = (ID3D11Resource *)buf;
        break;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D: {
        ID3D11Texture1D *tex = NULL;
        hr = ID3D11Device5_CreateTexture1D(pD->pDev, &desc.Texture1D, initData, &tex);
        if (SUCCEEDED(hr) && tex) r->pResource = (ID3D11Resource *)tex;
        break;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
        ID3D11Texture2D *tex = NULL;
        hr = ID3D11Device5_CreateTexture2D(pD->pDev, &desc.Texture2D, initData, &tex);
        if (SUCCEEDED(hr) && tex) r->pResource = (ID3D11Resource *)tex;
        break;
    }
    default: {
        ID3D11Texture3D *tex = NULL;
        hr = ID3D11Device5_CreateTexture3D(pD->pDev, &desc.Texture3D, initData, &tex);
        if (SUCCEEDED(hr) && tex) r->pResource = (ID3D11Resource *)tex;
        break;
    }
    }

    tritonFreeInitData(initData);

    if (SUCCEEDED(hr) && !r->pResource)
        hr = E_OUTOFMEMORY;
    return hr;
}

void APIENTRY
tritonResourceMap(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource,
                  UINT Subresource, D3D10_DDI_MAP DDIMap, UINT Flags,
                  D3D10DDI_MAPPED_SUBRESOURCE *pMapped)
{
    TRITON_DEVICE_CORE *  pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    TRITON_RESOURCE_CORE *r  = (TRITON_RESOURCE_CORE *)(hResource.pDrvPrivate);
    if (!pD || !r || !r->pResource || !pMapped) return;

    UINT mapFlags = 0;
    if (Flags & D3D10_DDI_MAP_FLAG_DONOTWAIT) mapFlags |= D3D11_MAP_FLAG_DO_NOT_WAIT;

    D3D11_MAPPED_SUBRESOURCE m = {};
    HRESULT hr = ID3D11DeviceContext4_Map(pD->pCtx, r->pResource, Subresource,
                                          (D3D11_MAP)DDIMap, mapFlags, &m);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
        /* DO_NOT_WAIT + GPU busy: propagate to runtime so the app gets the
         * DXGI status from the next API call instead of reading garbage. */
        tritonSetError(pD, DXGI_DDI_ERR_WASSTILLDRAWING);
        pMapped->pData = NULL;
        pMapped->RowPitch = pMapped->DepthPitch = 0;
        return;
    }
    if (FAILED(hr)) {
        /* Map may report only WASSTILLDRAWING and DEVICEREMOVED; any other
         * code is taken as a driver bug.  A failed map leaves the app no
         * usable pointer either way, so report the device as removed and
         * record what failed. */
        TR_LOG("Map: sub=%u type=%u flags=0x%x hr=0x%08lx", Subresource,
               (unsigned)DDIMap, Flags, hr);
        tritonSetError(pD, D3DDDIERR_DEVICEREMOVED);
        pMapped->pData = NULL;
        pMapped->RowPitch = pMapped->DepthPitch = 0;
        return;
    }
    if (DDIMap != D3D10_DDI_MAP_READ)
        tritonMarkWritten(pD, r);
    pMapped->pData      = m.pData;
    pMapped->RowPitch   = m.RowPitch;
    pMapped->DepthPitch = m.DepthPitch;
}

/* UpdateSubresourceUP, the copies, ResolveSubresource and the binding of
 * constant buffers are generated: gen/triton_ddi_gen.py. */
/* Tiled resources are not offered (D3DWDDM1_3DDICAPS_D3D11_OPTIONS1 reports
 * no tier), so the runtime never creates one and the tile DDIs are never
 * reached; GetMipPacking still answers "no packed mips". */
void APIENTRY
tritonGetMipPacking(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hTiledRes,
                    UINT *pNumPackedMips, UINT *pNumTilesForPackedMips)
{
    (void)hDevice; (void)hTiledRes;
    if (pNumPackedMips)         *pNumPackedMips = 0;
    if (pNumTilesForPackedMips) *pNumTilesForPackedMips = 0;
}

void APIENTRY
tritonGetResourceLayout(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes, UINT SubresourceCount,
                        D3DKMT_HANDLE *pAllocation,
                        D3DWDDM2_0DDI_TEXTURE_LAYOUT *pLayout,
                        UINT *pMipLevelSwizzleTransition,
                        D3DWDDM2_0DDI_SUBRESOURCE_LAYOUT *pSubresources)
{
    TR_STUB("GetResourceLayout (no D3D11 equivalent)");
    if (pAllocation)                *pAllocation = 0;
    if (pLayout)                    *pLayout = D3DWDDM2_0DDI_TL_UNDEFINED;
    if (pMipLevelSwizzleTransition) *pMipLevelSwizzleTransition = 0;
    if (pSubresources)
        ZeroMemory(pSubresources, SubresourceCount * sizeof(*pSubresources));
}

void APIENTRY
tritonSetHardwareProtection(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes, BOOL flag)
{
    TR_STUB("SetHardwareProtection (no D3D11 equivalent)");
}

void APIENTRY
tritonSetHardwareProtectionState(D3D10DDI_HDEVICE hDev, BOOL flag)
{
    TR_STUB("SetHardwareProtectionState (no D3D11 equivalent)");
}

/* D3D11 tracks hazards on the immediate context; nothing to do here. */

void APIENTRY
tritonResourceReadAfterWriteHazard(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes)
{
    (void)hDev; (void)hRes;
}

void APIENTRY
tritonShaderResourceViewReadAfterWriteHazard(D3D10DDI_HDEVICE hDev,
                                             D3D10DDI_HSHADERRESOURCEVIEW hSRV,
                                             D3D10DDI_HRESOURCE hRes)
{
    (void)hDev; (void)hSRV; (void)hRes;
}
