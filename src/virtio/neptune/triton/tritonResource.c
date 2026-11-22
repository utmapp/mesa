/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Resource lifecycle, Map/Unmap, UpdateSubresource, copies, hazards,
 * constant-buffer binds, and the various
 * unimplementable WDDM 2.0+ stubs.
 */

#include "triton.h"
#include "triton_log.h"
#include "tritonPresent.h"
#include "tritonSharedBridge.h"
#include "npt_shared_texture.h"          /* shared format + export helpers */


/* tritonQuery.c; the DDI table in tritonDDI.c carries the same prototype. */
void APIENTRY tritonCheckFormatSupport(D3D10DDI_HDEVICE, DXGI_FORMAT, UINT *);
BOOL tritonFormatCreatable(PTRITON_DEVICE pD, DXGI_FORMAT Format);

TR_CALC_PRIVATE_SIZE(tritonCalcPrivateResourceSize, TRITON_RESOURCE,
                     const D3D11DDIARG_CREATERESOURCE *pArgs)

TR_CALC_PRIVATE_SIZE(tritonCalcPrivateOpenedResourceSize, TRITON_RESOURCE,
                     const D3D10DDIARG_OPENRESOURCE *pArgs)

/* Translate the DDI's combined Usage/CpuAccess/Bind flag salad into the
 * corresponding D3D11 enums.
 *
 * BindFlags bit layout is NOT 1:1 between the DDI and D3D11:
 *   - DDI 0x080 = D3D10_DDI_BIND_PRESENT (no D3D11 BindFlag equivalent)
 *   - DDI 0x100 = D3D11_DDI_BIND_UNORDERED_ACCESS, but D3D11_BIND_UNORDERED_ACCESS
 *     is at 0x080. A verbatim copy would (a) drop the UAV bit and (b)
 *     spuriously enable UAV for any present-bound texture.
 *
 * MiscFlags has its own DDI-only bits (DISCARD_ON_PRESENT 0x08, REMOTE
 * 0x400, ...) that have no D3D11 meaning; we drop them. TEXTURECUBE
 * (0x4) is signaled via ResourceDimension, not MiscFlags, so it is
 * re-added in the cube create path. */
static void tritonTranslateUsage(const D3D11DDIARG_CREATERESOURCE *a,
                                 D3D11_USAGE *pUsage,
                                 UINT *pCPUAccessFlags,
                                 UINT *pBindFlags,
                                 UINT *pMiscFlags)
{
    switch (a->Usage) {
    case D3D10_DDI_USAGE_DEFAULT:    *pUsage = D3D11_USAGE_DEFAULT;   break;
    case D3D10_DDI_USAGE_IMMUTABLE:  *pUsage = D3D11_USAGE_IMMUTABLE; break;
    case D3D10_DDI_USAGE_DYNAMIC:    *pUsage = D3D11_USAGE_DYNAMIC;   break;
    case D3D10_DDI_USAGE_STAGING:    *pUsage = D3D11_USAGE_STAGING;   break;
    default:                          *pUsage = D3D11_USAGE_DEFAULT;   break;
    }

    *pCPUAccessFlags = 0;
    if (a->MapFlags & D3D10_DDI_CPU_ACCESS_READ)  *pCPUAccessFlags |= D3D11_CPU_ACCESS_READ;
    if (a->MapFlags & D3D10_DDI_CPU_ACCESS_WRITE) *pCPUAccessFlags |= D3D11_CPU_ACCESS_WRITE;

    UINT bf = 0;
    const UINT dbf = a->BindFlags;
    if (dbf & D3D10_DDI_BIND_VERTEX_BUFFER)        bf |= D3D11_BIND_VERTEX_BUFFER;
    if (dbf & D3D10_DDI_BIND_INDEX_BUFFER)         bf |= D3D11_BIND_INDEX_BUFFER;
    if (dbf & D3D10_DDI_BIND_CONSTANT_BUFFER)      bf |= D3D11_BIND_CONSTANT_BUFFER;
    if (dbf & D3D10_DDI_BIND_SHADER_RESOURCE)      bf |= D3D11_BIND_SHADER_RESOURCE;
    if (dbf & D3D10_DDI_BIND_STREAM_OUTPUT)        bf |= D3D11_BIND_STREAM_OUTPUT;
    if (dbf & D3D10_DDI_BIND_RENDER_TARGET)        bf |= D3D11_BIND_RENDER_TARGET;
    if (dbf & D3D10_DDI_BIND_DEPTH_STENCIL)        bf |= D3D11_BIND_DEPTH_STENCIL;
    if (dbf & D3D11_DDI_BIND_UNORDERED_ACCESS)     bf |= D3D11_BIND_UNORDERED_ACCESS;
    if (dbf & D3D11_DDI_BIND_DECODER)              bf |= D3D11_BIND_DECODER;
    if (dbf & D3D11_DDI_BIND_VIDEO_ENCODER)        bf |= D3D11_BIND_VIDEO_ENCODER;
    /* BIND_PRESENT (0x80) for swap-chain back buffers has no D3D11
     * equivalent; RENDER_TARGET covers the only access we need. */
    *pBindFlags = bf;

    UINT mf = 0;
    const UINT dmf = a->MiscFlags;
    if (dmf & D3D10_DDI_RESOURCE_AUTO_GEN_MIP_MAP)         mf |= D3D11_RESOURCE_MISC_GENERATE_MIPS;
    if (dmf & D3D10_DDI_RESOURCE_MISC_SHARED)              mf |= D3D11_RESOURCE_MISC_SHARED;
    if (dmf & D3D11_DDI_RESOURCE_MISC_DRAWINDIRECT_ARGS)   mf |= D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
    if (dmf & D3D11_DDI_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS) mf |= D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    if (dmf & D3D11_DDI_RESOURCE_MISC_BUFFER_STRUCTURED)   mf |= D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    if (dmf & D3D11_DDI_RESOURCE_MISC_RESOURCE_CLAMP)      mf |= D3D11_RESOURCE_MISC_RESOURCE_CLAMP;
    *pMiscFlags = mf;
}

/* Assemble D3D11_SUBRESOURCE_DATA[] from pInitialDataUP for the
 * CreateBuffer/CreateTexture* initial-data forms. The caller owns the
 * returned heap buffer. NULL when there is no initial data, and also when
 * the allocation failed, which *pOom reports. */
static D3D11_SUBRESOURCE_DATA *
tritonBuildInitData(const D3D11DDIARG_CREATERESOURCE *a, BOOL *pOom)
{
    *pOom = FALSE;
    if (!a->pInitialDataUP) return NULL;
    /* Subresource count is MipLevels * ArraySize. A cube may arrive with
     * ArraySize==0 meaning one 6-face cube; the create path below
     * substitutes 6 for the desc, so mirror that here or the faces would
     * be created without their supplied initial data. */
    UINT arraySize = a->ArraySize;
    if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE && arraySize == 0)
        arraySize = 6;
    const UINT count = a->MipLevels * arraySize;
    if (count == 0) return NULL;
    D3D11_SUBRESOURCE_DATA *p = (D3D11_SUBRESOURCE_DATA *)(
        HeapAlloc(GetProcessHeap(), 0, count * sizeof(D3D11_SUBRESOURCE_DATA)));
    if (!p) { *pOom = TRUE; return NULL; }
    for (UINT i = 0; i < count; ++i) {
        p[i].pSysMem          = a->pInitialDataUP[i].pSysMem;
        p[i].SysMemPitch      = a->pInitialDataUP[i].SysMemPitch;
        p[i].SysMemSlicePitch = a->pInitialDataUP[i].SysMemSlicePitch;
    }
    return p;
}

/* Exporter side of the shared/presentable texture plumbing.  The host
 * texture r->pResource was created with exportable (dmabuf) storage; stage
 * its export as this context's pending blob and create the shared KM
 * allocation whose private data round-trips the texture description to an
 * opening process, and whose KMD-side blob create binds a VM-global res_id
 * to the dmabuf.  pPrimary marks a flippable scanout primary (segment-1
 * residency + scanout promotion in the KMD) of the video present source it
 * names; NULL for any other texture. */
static BOOL
tritonRegisterSharedBlob(PTRITON_DEVICE pD, PTRITON_RESOURCE r,
                         ID3D11Resource *pTex,
                         UINT d3d11Usage, UINT d3d11Bind, UINT d3d11Cpu,
                         UINT d3d11Misc, DXGI_FORMAT hostFmt,
                         const DXGI_DDI_PRIMARY_DESC *pPrimary)
{
    const BOOL primary = pPrimary != NULL;
    if (!pD->KTCallbacks.pfnAllocateCb)
        return FALSE;

    TRITON_KM_SHARED_DESC d;
    memset(&d, 0, sizeof(d));
    d.Width          = r->Width;
    d.Height         = r->Height;
    d.Format         = hostFmt;
    if (pTex == r->pResource) {
        d.MipLevels   = r->MipLevels;
        d.ArraySize   = r->ArraySize;
        d.SampleCount = r->SampleDesc.Count;
    }
    d.Is2D           = TRUE;
    d.Usage          = d3d11Usage;
    d.BindFlags      = d3d11Bind;
    d.CpuAccessFlags = d3d11Cpu;
    d.MiscFlags      = d3d11Misc;

    TRITON_ALLOC_PRIVATE ap;
    if (!tritonKmFillSharedAlloc(&ap, pTex, &d, primary))
        return FALSE;

    const VIRTIO_WDDM_CreateResource resPriv = {
        .tag = VIRTIO_WDDM_CREATE_RESOURCE_TAG,
    };

    D3DDDI_ALLOCATIONINFO2 ai;
    memset(&ai, 0, sizeof(ai));
    ai.pPrivateDriverData    = &ap;
    ai.PrivateDriverDataSize = sizeof(ap);
    if (primary) {
        ai.Flags.Primary = 1;
        ai.VidPnSourceId = pPrimary->VidPnSourceId;
    }

    D3DDDICB_ALLOCATE cb;
    memset(&cb, 0, sizeof(cb));
    cb.pPrivateDriverData    = &resPriv;
    cb.PrivateDriverDataSize = sizeof(resPriv);
    cb.hResource        = r->hRTResource.handle;
    cb.NumAllocations   = 1;
    cb.pAllocationInfo2 = &ai;

    HRESULT hr = pD->KTCallbacks.pfnAllocateCb(pD->hRTDevice.handle, &cb);
    if (FAILED(hr) || !ai.hAllocation) {
        TR_LOG("shared: pfnAllocateCb failed hr=0x%08lx", hr);
        return FALSE;
    }
    r->hKMAllocation = ai.hAllocation;
    r->AllocMinted   = TRUE;
    r->IsShared      = pTex == r->pResource;
    tritonKmRequestResidency(&pD->Km, ai.hAllocation);
    TR_LOG_HOT("shared: exporter blob_id=0x%llx res_id=%u alloc=0x%x %ux%u primary=%d",
               (unsigned long long)ap.Kmd.base.blob.id, ap.Kmd.res_id,
               ai.hAllocation, r->Width, r->Height, primary);
    return TRUE;
}

void APIENTRY
tritonCreateResource(D3D10DDI_HDEVICE hDevice,
                     const D3D11DDIARG_CREATERESOURCE *pArgs,
                     D3D10DDI_HRESOURCE hResource,
                     D3D10DDI_HRTRESOURCE hRTResource)
{
    PTRITON_DEVICE   pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_RESOURCE r  = (PTRITON_RESOURCE)(hResource.pDrvPrivate);
    if (!pD || !r) {
        TR_LOG("CreateResource: missing pDrvPrivate");
        return;
    }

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
    r->pResource        = NULL;
    r->pPresentCompanion = NULL;
    r->pViewList        = NULL;
    /* A resource is a display primary only when the runtime supplies
     * pPrimaryDesc (d3d10umddi.h: "If pPrimaryDesc absent, blt/copy style
     * is implied when used with Present").  BIND_PRESENT alone marks any
     * swapchain back buffer, including windowed ones that DWM composites
     * as ordinary shared textures and that must never claim the scanout. */
    r->IsPresentable    = !!(pArgs->BindFlags & D3D10_DDI_BIND_PRESENT) &&
                          pArgs->pPrimaryDesc != NULL;
    r->hKMAllocation    = 0;
    r->AllocMinted      = FALSE;
    r->IsShared         = FALSE;
    r->IsOpened         = FALSE;

    /* Non-primary TEXTURE2D with MISC_SHARED: emulate the shared handle.
     * Display primaries take the host-swapchain route below.
     *
     * BIND_PRESENT joins them even without MISC_SHARED.  A windowed
     * blt-model swapchain (DXGI_SWAP_EFFECT_DISCARD) creates a plain back
     * buffer and presents it with Flags.Blt and hDstResource 0, so the only
     * handle dxgkrnl ever receives is the source allocation; with no KM
     * allocation tritonDxgiPresent has nothing to submit and the window is
     * never composed.  Blob-backed shared storage supplies that allocation;
     * primary=FALSE keeps it off the scanout, exactly like a flip-model back
     * buffer.
     *
     * The host exports only single-sample, single-mip, single-slice
     * textures.  A back buffer of any other shape keeps its own storage and
     * presents through a shared companion of that shape instead, filled at
     * present time (tritonResourceSyncPresentCompanion). */
    const BOOL is2D = !r->IsPresentable &&
                      pArgs->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D;
    const BOOL presentOnly = is2D &&
        (pArgs->MiscFlags & D3D10_DDI_RESOURCE_MISC_SHARED) == 0 &&
        (pArgs->BindFlags & D3D10_DDI_BIND_PRESENT) != 0;
    const BOOL exportableShape = pArgs->MipLevels <= 1 &&
                                 pArgs->ArraySize <= 1 &&
                                 pArgs->SampleDesc.Count <= 1;
    BOOL isShared = is2D &&
                    ((pArgs->MiscFlags & D3D10_DDI_RESOURCE_MISC_SHARED) != 0 ||
                     (presentOnly && exportableShape));
    const BOOL needCompanion = presentOnly && !exportableShape;


    /* Top-level dimensions come from the mip-0 entry of pMipInfoList. */
    if (pArgs->pMipInfoList) {
        r->Width  = pArgs->pMipInfoList[0].TexelWidth;
        r->Height = pArgs->pMipInfoList[0].TexelHeight;
        r->Depth  = pArgs->pMipInfoList[0].TexelDepth;
    } else {
        r->Width = r->Height = r->Depth = 0;
    }

    /* A host create is asynchronous and reports nothing back, so a texture
     * whose format the host cannot make must be refused here: forwarded, the
     * app holds a texture that never existed, its first Map comes back
     * DEVICE_REMOVED, and a test then recreates its device per case until
     * the host GPU runs out of memory. The video, palettized and R1 formats
     * have no Metal pixel format and report no support bits at all.
     * E_OUTOFMEMORY is the create error the runtime hands back to the app. */
    if (pArgs->ResourceDimension != D3D10DDIRESOURCE_BUFFER &&
        pArgs->Format != DXGI_FORMAT_UNKNOWN) {
        if (!tritonFormatCreatable(pD, pArgs->Format)) {
            TR_LOG("CreateResource: format %u has no host support; refused",
                   (UINT)pArgs->Format);
            tritonSetError(pD, E_OUTOFMEMORY);
            return;
        }
    }

    /* Display primaries are ordinary host textures with a linear dmabuf
     * export, bound to a virtio-gpu blob the KMD scans out directly. */
    if (r->IsPresentable && pArgs->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) {
        if (r->Width == 0 || r->Height == 0) {
            tritonSetCreateError(pD, E_INVALIDARG);
            return;
        }
        tritonPresentEnsureKernelContext(pD);

        /* Shared textures reject *_SRGB and TYPELESS formats; primaries
         * for SRGB backbuffers must be created with the UNORM base
         * (gamma is applied through SRGB views, which dxvk permits on
         * UNORM textures via its mutable view-format list). */
        DXGI_FORMAT scFmt = (DXGI_FORMAT)npt_shared_texture_host_format(r->Format);

        /* MISC_SHARED gives the texture exportable dedicated storage;
         * the vendor LINEAR_EXPORT bit forces DRM_FORMAT_MOD_LINEAR so
         * the scanout consumer (QEMU, no modifier plumbing) can import
         * it.  SHADER_RESOURCE lets copy/composite paths sample it. */
        D3D11_TEXTURE2D_DESC d = {};
        d.Width            = r->Width;
        d.Height           = r->Height;
        d.MipLevels        = 1;
        d.ArraySize        = 1;
        d.Format           = scFmt;
        d.SampleDesc.Count = 1;
        d.Usage            = D3D11_USAGE_DEFAULT;
        d.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        d.MiscFlags        = D3D11_RESOURCE_MISC_SHARED |
                             TRITON_D3D11_MISC_LINEAR_EXPORT;
        ID3D11Texture2D *tex = NULL;
        HRESULT phr = ID3D11Device1_CreateTexture2D(pD->pDev1, &d, NULL, &tex);
        if (FAILED(phr) || !tex) {
            TR_LOG("present: primary CreateTexture2D failed hr=0x%08lx", phr);
            tritonSetCreateError(pD, FAILED(phr) ? phr : E_FAIL);
            return;
        }
        r->pResource = (ID3D11Resource *)tex;

        if (!tritonRegisterSharedBlob(pD, r, r->pResource, D3D11_USAGE_DEFAULT,
                                      D3D11_BIND_RENDER_TARGET |
                                      D3D11_BIND_SHADER_RESOURCE,
                                      0, D3D11_RESOURCE_MISC_SHARED,
                                      scFmt, pArgs->pPrimaryDesc)) {
            ID3D11Resource_Release(r->pResource);
            r->pResource = NULL;
            tritonSetCreateError(pD, E_FAIL);
        }
        return;
    }

    D3D11_USAGE usage;
    UINT cpuAccess, bind, misc;
    tritonTranslateUsage(pArgs, &usage, &cpuAccess, &bind, &misc);

    /* Cross-process sharing is carried by the virtio res_id bound to the KM
     * allocation, not by Win32 shared handles: keep MISC_SHARED so the host
     * backs the texture with exportable memory, and guarantee consumers (DWM
     * samples every composited surface) can create SRVs against it. */
    if (isShared) {
        if (usage != D3D11_USAGE_STAGING)
            bind |= D3D11_BIND_SHADER_RESOURCE;
        /* A back buffer that reaches here only for BIND_PRESENT never asked
         * for MISC_SHARED, so its host storage would not be exportable and
         * the export below would fail; force it on as the primary path
         * above does. */
        misc |= D3D11_RESOURCE_MISC_SHARED;
    }

    BOOL initOom;
    D3D11_SUBRESOURCE_DATA *initData = tritonBuildInitData(pArgs, &initOom);
    if (initOom) {
        tritonSetCreateError(pD, E_OUTOFMEMORY);
        return;
    }
    HRESULT hr = E_NOTIMPL;

    switch (pArgs->ResourceDimension) {
    case D3D10DDIRESOURCE_TEXTURE2D: {
        D3D11_TEXTURE2D_DESC d = {};
        d.Width            = r->Width;
        d.Height           = r->Height;
        d.MipLevels        = r->MipLevels;
        d.ArraySize        = r->ArraySize;
        d.Format           = r->Format;
        d.SampleDesc       = r->SampleDesc;
        d.Usage            = usage;
        d.BindFlags        = bind;
        d.CPUAccessFlags   = cpuAccess;
        d.MiscFlags        = misc;
        ID3D11Texture2D *tex = NULL;
        hr = ID3D11Device1_CreateTexture2D(pD->pDev1, &d, initData, &tex);
        if (SUCCEEDED(hr) && tex)
            r->pResource = (ID3D11Resource *)tex;
        break;
    }
    case D3D10DDIRESOURCE_BUFFER:
    case D3D11DDIRESOURCE_BUFFEREX: {
        D3D11_BUFFER_DESC d = {};
        /* Buffer size: pMipInfoList[0].TexelWidth is bytes for buffers. */
        d.ByteWidth           = r->Width;
        d.Usage               = usage;
        d.BindFlags           = bind;
        d.CPUAccessFlags      = cpuAccess;
        d.MiscFlags           = misc;
        d.StructureByteStride = r->ByteStride;
        ID3D11Buffer *buf = NULL;
        hr = ID3D11Device1_CreateBuffer(pD->pDev1, &d, initData, &buf);
        if (SUCCEEDED(hr) && buf)
            r->pResource = (ID3D11Resource *)buf;
        break;
    }
    case D3D10DDIRESOURCE_TEXTURE1D: {
        D3D11_TEXTURE1D_DESC d = {};
        d.Width          = r->Width;
        d.MipLevels      = r->MipLevels;
        d.ArraySize      = r->ArraySize;
        d.Format         = r->Format;
        d.Usage          = usage;
        d.BindFlags      = bind;
        d.CPUAccessFlags = cpuAccess;
        d.MiscFlags      = misc;
        ID3D11Texture1D *tex = NULL;
        hr = ID3D11Device1_CreateTexture1D(pD->pDev1, &d, initData, &tex);
        if (SUCCEEDED(hr) && tex) r->pResource = (ID3D11Resource *)tex;
        break;
    }
    case D3D10DDIRESOURCE_TEXTURE3D: {
        D3D11_TEXTURE3D_DESC d = {};
        d.Width          = r->Width;
        d.Height         = r->Height;
        d.Depth          = r->Depth;
        d.MipLevels      = r->MipLevels;
        d.Format         = r->Format;
        d.Usage          = usage;
        d.BindFlags      = bind;
        d.CPUAccessFlags = cpuAccess;
        d.MiscFlags      = misc;
        ID3D11Texture3D *tex = NULL;
        hr = ID3D11Device1_CreateTexture3D(pD->pDev1, &d, initData, &tex);
        if (SUCCEEDED(hr) && tex) r->pResource = (ID3D11Resource *)tex;
        break;
    }
    case D3D10DDIRESOURCE_TEXTURECUBE: {
        /* Cubes are tex2d arrays with MiscFlags |= TEXTURECUBE. */
        D3D11_TEXTURE2D_DESC d = {};
        d.Width            = r->Width;
        d.Height           = r->Height;
        d.MipLevels        = r->MipLevels;
        d.ArraySize        = r->ArraySize ? r->ArraySize : 6;
        d.Format           = r->Format;
        d.SampleDesc       = r->SampleDesc;
        d.Usage            = usage;
        d.BindFlags        = bind;
        d.CPUAccessFlags   = cpuAccess;
        d.MiscFlags        = misc | D3D11_RESOURCE_MISC_TEXTURECUBE;
        ID3D11Texture2D *tex = NULL;
        hr = ID3D11Device1_CreateTexture2D(pD->pDev1, &d, initData, &tex);
        if (SUCCEEDED(hr) && tex) r->pResource = (ID3D11Resource *)tex;
        break;
    }
    default:
        TR_LOG("CreateResource: unsupported resource dimension");
        hr = E_INVALIDARG;
        break;
    }

    if (initData) HeapFree(GetProcessHeap(), 0, initData);

    if (FAILED(hr) || !r->pResource) {
        TR_LOG("CreateResource: failed dim=%d hr=0x%08lx", pArgs->ResourceDimension, hr);
        tritonSetCreateError(pD, FAILED(hr) ? hr : E_OUTOFMEMORY);
        return;
    }

    if (isShared) {
        if (!tritonRegisterSharedBlob(pD, r, r->pResource, (UINT)usage, bind,
                                      cpuAccess, misc, r->Format, NULL))
            TR_LOG("shared: registration failed; texture stays process-local");
    } else if (needCompanion) {
        D3D11_TEXTURE2D_DESC cd = {};
        cd.Width            = r->Width;
        cd.Height           = r->Height;
        cd.MipLevels        = 1;
        cd.ArraySize        = 1;
        cd.Format           = r->Format;
        cd.SampleDesc.Count = 1;
        cd.Usage            = D3D11_USAGE_DEFAULT;
        cd.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        cd.MiscFlags        = D3D11_RESOURCE_MISC_SHARED;
        ID3D11Texture2D *comp = NULL;
        if (SUCCEEDED(ID3D11Device1_CreateTexture2D(pD->pDev1, &cd, NULL, &comp)) &&
            comp) {
            r->pPresentCompanion = (ID3D11Resource *)comp;
            if (!tritonRegisterSharedBlob(pD, r, r->pPresentCompanion,
                                          D3D11_USAGE_DEFAULT, cd.BindFlags, 0,
                                          cd.MiscFlags, r->Format, NULL)) {
                ID3D11Resource_Release(r->pPresentCompanion);
                r->pPresentCompanion = NULL;
            }
        }
        if (!r->pPresentCompanion)
            TR_LOG("shared: present companion failed; back buffer cannot present");
    }
}

/* Fill a back buffer's present companion from its first subresource: a
 * resolve for a multisampled back buffer, a copy of mip 0 / slice 0
 * otherwise.  Caller holds presentLock (the immediate context is shared with
 * the present threads). */
void
tritonResourceSyncPresentCompanion(PTRITON_DEVICE pD, PTRITON_RESOURCE r)
{
    if (!r->pPresentCompanion || !r->pResource)
        return;
    if (r->SampleDesc.Count > 1)
        ID3D11DeviceContext1_ResolveSubresource(pD->pCtx1, r->pPresentCompanion, 0,
                                                r->pResource, 0, r->Format);
    else
        ID3D11DeviceContext1_CopySubresourceRegion(pD->pCtx1, r->pPresentCompanion,
                                                   0, 0, 0, 0, r->pResource, 0,
                                                   NULL);
}

void APIENTRY
tritonDestroyResource(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource)
{
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)(hResource.pDrvPrivate);
    if (!r) return;
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);


    if (r->pResource) {
        ID3D11Resource_Release(r->pResource);
        r->pResource = NULL;
    }
    if (r->pPresentCompanion) {
        ID3D11Resource_Release(r->pPresentCompanion);
        r->pPresentCompanion = NULL;
    }

    /* Exporter: the KM allocation owns the virtio blob; deallocating it
     * unrefs the host resource once every opener has closed. */
    if (r->AllocMinted && pD && pD->KTCallbacks.pfnDeallocateCb) {
        /* The allocation was minted against the runtime resource
         * (ALLOCATE.hResource, tritonRegisterSharedBlob), and the runtime
         * refuses to free those by HandleList (E_INVALIDARG; they stayed
         * committed until the process exited).  D3DDDICB_DEALLOCATE: a
         * non-NULL hResource releases the resource's associated
         * allocations; NumAllocations and HandleList are ignored.
         *
         * By this resource's own runtime handle, alive while it is being
         * destroyed, never by another's: identity rotation hands this
         * resource another back buffer's allocation, and DXGI destroys the
         * rotated buffers one after another, so that buffer's runtime
         * resource may be gone already.  Each runtime resource frees the
         * allocations the runtime holds for it, and only one which had one
         * minted on it (AllocMinted, which does not rotate), so a rotated
         * set is freed once over when all of it goes -- the only way DXGI
         * lets one go -- whether or not every member has an allocation. */
        D3DDDICB_DEALLOCATE da;
        memset(&da, 0, sizeof(da));
        da.hResource = r->hRTResource.handle;
        HRESULT hr = pD->KTCallbacks.pfnDeallocateCb(pD->hRTDevice.handle, &da);
        if (FAILED(hr))
            TR_LOG("dealloc: pfnDeallocateCb(alloc=0x%x) failed 0x%08lx",
                   r->hKMAllocation, (unsigned long)hr);
        r->AllocMinted = FALSE;
    }
    r->hKMAllocation = 0;

    /* Consumer: the open put the exporter's allocation on this runtime
     * device (DxgkDdiOpenAllocation, which attaches the blob to the
     * device's virtio context).  Close it by the runtime resource it was
     * opened as, so the attach and the creator's blob go when the last
     * opener lets go instead of when this process exits (#20).
     * D3DDDICB_DEALLOCATE: a non-NULL hResource releases the resource's
     * associated allocations; NumAllocations and HandleList are ignored. */
    if (r->IsOpened && pD && pD->KTCallbacks.pfnDeallocateCb) {
        D3DDDICB_DEALLOCATE da;
        memset(&da, 0, sizeof(da));
        da.hResource = r->hRTResource.handle;
        HRESULT hr = pD->KTCallbacks.pfnDeallocateCb(pD->hRTDevice.handle, &da);
        if (FAILED(hr))
            TR_LOG("dealloc: opened resource %p: pfnDeallocateCb failed 0x%08lx",
                   (void *)r->hRTResource.handle, (unsigned long)hr);
        r->IsOpened = FALSE;
    }
}

/* OpenResource imports a cross-process shared resource.  The opening
 * process receives the exporter's per-allocation private data (the
 * VIOGPU_CREATE_ALLOCATION_EXCHANGE it passed to pfnAllocateCb),
 * round-tripped by the runtime, plus the KM allocation handle.  The
 * virtio res_id bound to the exporter's dmabuf, which the KMD wrote into
 * that private data, is attached to this process's transport context and
 * imported on this device -- the imported texture aliases the
 * exporter's memory.  PFND3D10DDI_OPENRESOURCE is VOID, so failure MUST
 * be signalled via pfnSetErrorCb or the runtime leaves a NULL resource
 * that later no-ops. */
void APIENTRY
tritonOpenResource(D3D10DDI_HDEVICE hDevice, const D3D10DDIARG_OPENRESOURCE *pArgs,
                   D3D10DDI_HRESOURCE hResource, D3D10DDI_HRTRESOURCE hRTResource)
{
    PTRITON_DEVICE   pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_RESOURCE r  = (PTRITON_RESOURCE)(hResource.pDrvPrivate);
    if (!pD || !r) {
        tritonSetCreateError(pD, E_INVALIDARG);
        return;
    }
    /* Set before any failure return: DestroyResource keys the close of the
     * opened allocation on it, and the fields below are only cleared once
     * the open has got further. */
    r->IsOpened = FALSE;

    if (pArgs->NumAllocations < 1 || !pArgs->pOpenAllocationInfo) {
        TR_STUB("OpenResource: no allocation info");
        tritonSetCreateError(pD, E_NOTIMPL);
        return;
    }
    /* Two kinds of allocation can be opened as a texture: one Triton made
     * for a shared or presentable texture, whose private data describes it,
     * and a standard allocation of the kernel driver (a GDI redirection,
     * shadow or staging surface), which is a virgl 3D resource. */
    const void  *priv     = pArgs->pOpenAllocationInfo[0].pPrivateDriverData;
    const UINT   privSize = pArgs->pOpenAllocationInfo[0].PrivateDriverDataSize;
    const VIRTIO_WDDM_CreateAllocation *k =
        (const VIRTIO_WDDM_CreateAllocation *)priv;
    const TRITON_ALLOC_PRIVATE *ap = (const TRITON_ALLOC_PRIVATE *)priv;

    struct triton_shared_texture_desc desc;
    memset(&desc, 0, sizeof(desc));
    /* The virtio resource id: the kernel driver minted it when the
     * exporter's allocation bound the blob, and attached the resource to
     * this device's virtio context when the runtime opened the allocation
     * here, which is the context the Neptune transport of this device runs
     * on. */
    uint32_t res_id = 0;

    if (priv && privSize >= sizeof(*ap) &&
        k->base.tag == VIRTIO_WDDM_ALLOCATE_BLOB_TAG &&
        ap->Magic == TRITON_ALLOC_MAGIC && ap->Size == sizeof(*ap)) {
        desc.blob_id          = k->base.blob.id;
        desc.plane_count      = k->num_planes;
        desc.texture_layout   = ap->TextureLayout;
        desc.modifier         = k->modifier;
        desc.allocation_size  = ap->ExportSize;
        for (UINT i = 0; i < k->num_planes && i < TRITON_SHARED_MAX_PLANES; i++) {
            desc.planes[i].offset = k->planes[i].offset;
            desc.planes[i].pitch  = k->planes[i].stride;
        }
        desc.width            = ap->Width;
        desc.height           = ap->Height;
        desc.mip_levels       = ap->MipLevels;
        desc.array_size       = ap->ArraySize;
        desc.format           = ap->Format;
        desc.sample_count     = ap->SampleCount;
        desc.usage            = ap->Usage;
        desc.bind_flags       = ap->BindFlags;
        desc.cpu_access_flags = ap->CpuAccessFlags;
        desc.misc_flags       = ap->MiscFlags;
        /* Written into the private data by the kernel driver when it made
         * the allocation (DxgkDdiCreateAllocation), which is the private
         * data the runtime hands an opener; no exporter chooses it. */
        res_id = k->res_id;
    } else if (priv && privSize >= sizeof(*k) &&
               k->base.tag == VIRTIO_WDDM_ALLOCATE_3D_TAG) {
        /* The host backs the virgl texture of a standard allocation with
         * shared memory laid out with row stride align(width*4, 256).
         * Synthesize the description with the same constants so DWM can
         * sample window content.  Keep the stride rule in lockstep with
         * virglrenderer's VIRGL_METAL_SHM_ROW_ALIGN. */
        UINT32 dxgi3d;
        switch (k->base._3d.format) {
        case 1:   dxgi3d = DXGI_FORMAT_B8G8R8A8_UNORM; break; /* VIRGL B8G8R8A8 */
        case 2:   dxgi3d = DXGI_FORMAT_B8G8R8X8_UNORM; break; /* VIRGL B8G8R8X8 */
        case 67:  dxgi3d = DXGI_FORMAT_R8G8B8A8_UNORM; break; /* VIRGL R8G8B8A8 */
        case 134: dxgi3d = DXGI_FORMAT_R8G8B8A8_UNORM; break; /* VIRGL R8G8B8X8 */
        default:
            TR_LOG("OpenResource: 3D allocation with unmapped virgl format %u",
                   (unsigned)k->base._3d.format);
            tritonSetCreateError(pD, E_NOTIMPL);
            return;
        }
        const UINT64 stride3d =
            (((UINT64)k->base._3d.width * 4ull) + 255ull) & ~255ull;
        desc.width            = k->base._3d.width;
        desc.height           = k->base._3d.height;
        desc.mip_levels       = 1;
        desc.array_size       = 1;
        desc.format           = dxgi3d;
        desc.sample_count     = 1;
        desc.usage            = 0; /* D3D11_USAGE_DEFAULT */
        desc.bind_flags       = 0x28; /* SHADER_RESOURCE | RENDER_TARGET */
        desc.plane_count      = 1;
        desc.allocation_size  = stride3d * k->base._3d.height;
        desc.planes[0].offset = 0;
        desc.planes[0].pitch  = stride3d;
        /* The kernel driver writes the resource id into an allocation's
         * private data at DxgkDdiCreateAllocation whatever its tag: for a
         * standard allocation, into the private data its
         * DxgkDdiGetStandardAllocationDriverData made, which the runtime
         * hands an opener as it does a blob's. */
        res_id = k->res_id;
    } else {
        TR_LOG("OpenResource: not an openable texture (%u bytes of private data)",
               privSize);
        tritonSetCreateError(pD, E_NOTIMPL);
        return;
    }

    memset(r, 0, sizeof(*r));
    r->hRTResource        = hRTResource;
    r->Format             = (DXGI_FORMAT)desc.format;
    r->Width              = desc.width;
    r->Height             = desc.height;
    r->Depth              = 1;
    r->MipLevels          = desc.mip_levels ? desc.mip_levels : 1;
    r->ArraySize          = desc.array_size ? desc.array_size : 1;
    r->BindFlags          = desc.bind_flags;
    r->MiscFlags          = desc.misc_flags;
    r->SampleDesc.Count   = desc.sample_count ? desc.sample_count : 1;
    r->SampleDesc.Quality = 0;
    r->IsShared           = TRUE;
    /* Consumer: hKMAllocation stays 0 (the exporter frees the blob's
     * allocation); this device's open of it is closed by resource at
     * DestroyResource once the open has succeeded (IsOpened, set below). */

    if (!res_id) {
        TR_LOG("OpenResource: no resource id for allocation 0x%x",
               pArgs->pOpenAllocationInfo[0].hAllocation);
        tritonSetCreateError(pD, E_FAIL);
        return;
    }

    void *imported = tritonSharedBridgeOpenRes(pD->pDev1, res_id, &desc);
    if (!imported) {
        TR_LOG("shared: open res_id=%u failed", res_id);
        tritonSetCreateError(pD, E_FAIL);
        return;
    }
    r->pResource = (ID3D11Resource *)imported;
    r->IsOpened  = TRUE;
    /* Residency is per device under WDDM 2.0: the creator's does not cover
     * this one. */
    tritonKmRequestResidency(&pD->Km, pArgs->pOpenAllocationInfo[0].hAllocation);
    TR_LOG_HOT("shared: consumer opened res_id=%u %ux%u", res_id,
               r->Width, r->Height);
}

/* D3D10_DDI_MAP enum values match D3D11_MAP (READ=1, WRITE=2,
 * READWRITE=3, WRITE_DISCARD=4, WRITE_NOOVERWRITE=5) and
 * D3D10DDI_MAPPED_SUBRESOURCE has the same layout as
 * D3D11_MAPPED_SUBRESOURCE -- so we forward directly. */

void APIENTRY
tritonResourceMap(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource,
                  UINT Subresource, D3D10_DDI_MAP DDIMap, UINT Flags,
                  D3D10DDI_MAPPED_SUBRESOURCE *pMapped)
{
    PTRITON_DEVICE   pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_RESOURCE r  = (PTRITON_RESOURCE)(hResource.pDrvPrivate);
    if (!pD || !r || !r->pResource || !pMapped) return;

    UINT mapFlags = 0;
    if (Flags & D3D10_DDI_MAP_FLAG_DONOTWAIT) mapFlags |= D3D11_MAP_FLAG_DO_NOT_WAIT;

    D3D11_MAPPED_SUBRESOURCE m = {};
    HRESULT hr = ID3D11DeviceContext1_Map(pD->pCtx1, r->pResource, Subresource,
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
    pMapped->pData      = m.pData;
    pMapped->RowPitch   = m.RowPitch;
    pMapped->DepthPitch = m.DepthPitch;
}

void APIENTRY
tritonResourceUnmap(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource, UINT Subresource)
{
    PTRITON_DEVICE   pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_RESOURCE r  = (PTRITON_RESOURCE)(hResource.pDrvPrivate);
    if (!pD || !r || !r->pResource) return;
    ID3D11DeviceContext1_Unmap(pD->pCtx1, r->pResource, Subresource);
}

/* No side-effect-free busy query reaches the host: probing with a Map/Unmap
 * of a subresource would share the sync map region with the app's own
 * mappings (the DDI allows this call while other subresources are mapped)
 * and replace its map record, and costs a full readback.  "Not busy" is
 * always safe -- the Map that follows still honours DONOTWAIT and reports
 * WASSTILLDRAWING from the host. */
BOOL APIENTRY
tritonResourceIsStagingBusy(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource)
{
    (void)hDevice;
    (void)hResource;
    return FALSE;
}

void APIENTRY
tritonResourceUpdateSubresourceUP(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource,
                                  UINT DstSubresource, const D3D10_DDI_BOX *pDstBox,
                                  const VOID *pSrc, UINT SrcRowPitch, UINT SrcDepthPitch)
{
    PTRITON_DEVICE   pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_RESOURCE r  = (PTRITON_RESOURCE)(hResource.pDrvPrivate);
    if (!pD || !r || !r->pResource) return;
    ID3D11DeviceContext1_UpdateSubresource(
        pD->pCtx1, r->pResource, DstSubresource,
        (const D3D11_BOX *)(pDstBox), pSrc, SrcRowPitch, SrcDepthPitch);
}

void APIENTRY
tritonResourceUpdateSubresourceUP_11_1(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource,
                                       UINT DstSubresource, const D3D10_DDI_BOX *pDstBox,
                                       const VOID *pSrc, UINT SrcRowPitch, UINT SrcDepthPitch,
                                       UINT CopyFlags)
{
    PTRITON_DEVICE   pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_RESOURCE r  = (PTRITON_RESOURCE)(hResource.pDrvPrivate);
    if (!pD || !r || !r->pResource) return;
    ID3D11DeviceContext1_UpdateSubresource1(
        pD->pCtx1, r->pResource, DstSubresource,
        (const D3D11_BOX *)(pDstBox), pSrc, SrcRowPitch, SrcDepthPitch, CopyFlags);
}

void APIENTRY
tritonResourceCopy(D3D10DDI_HDEVICE hDevice,
                   D3D10DDI_HRESOURCE hDst, D3D10DDI_HRESOURCE hSrc)
{
    PTRITON_DEVICE   pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_RESOURCE d  = (PTRITON_RESOURCE)(hDst.pDrvPrivate);
    PTRITON_RESOURCE s  = (PTRITON_RESOURCE)(hSrc.pDrvPrivate);
    if (!pD || !d || !s || !d->pResource || !s->pResource) return;
    ID3D11DeviceContext1_CopyResource(pD->pCtx1, d->pResource, s->pResource);
}

void APIENTRY
tritonResourceCopyRegion(D3D10DDI_HDEVICE hDevice,
                         D3D10DDI_HRESOURCE hDst, UINT DstSubresource,
                         UINT DstX, UINT DstY, UINT DstZ,
                         D3D10DDI_HRESOURCE hSrc, UINT SrcSubresource,
                         const D3D10_DDI_BOX *pSrcBox)
{
    PTRITON_DEVICE   pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_RESOURCE d  = (PTRITON_RESOURCE)(hDst.pDrvPrivate);
    PTRITON_RESOURCE s  = (PTRITON_RESOURCE)(hSrc.pDrvPrivate);
    if (!pD || !d || !s || !d->pResource || !s->pResource) return;
    ID3D11DeviceContext1_CopySubresourceRegion(
        pD->pCtx1, d->pResource, DstSubresource, DstX, DstY, DstZ,
        s->pResource, SrcSubresource, (const D3D11_BOX *)(pSrcBox));
}

void APIENTRY
tritonResourceCopyRegion_11_1(D3D10DDI_HDEVICE hDevice,
                              D3D10DDI_HRESOURCE hDst, UINT DstSubresource,
                              UINT DstX, UINT DstY, UINT DstZ,
                              D3D10DDI_HRESOURCE hSrc, UINT SrcSubresource,
                              const D3D10_DDI_BOX *pSrcBox, UINT CopyFlags)
{
    PTRITON_DEVICE   pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_RESOURCE d  = (PTRITON_RESOURCE)(hDst.pDrvPrivate);
    PTRITON_RESOURCE s  = (PTRITON_RESOURCE)(hSrc.pDrvPrivate);
    if (!pD || !d || !s || !d->pResource || !s->pResource) return;
    ID3D11DeviceContext1_CopySubresourceRegion1(
        pD->pCtx1, d->pResource, DstSubresource, DstX, DstY, DstZ,
        s->pResource, SrcSubresource, (const D3D11_BOX *)(pSrcBox), CopyFlags);
}

void APIENTRY
tritonResourceResolveSubresource(D3D10DDI_HDEVICE hDevice,
                                 D3D10DDI_HRESOURCE hDst, UINT DstSubresource,
                                 D3D10DDI_HRESOURCE hSrc, UINT SrcSubresource,
                                 DXGI_FORMAT Format)
{
    PTRITON_DEVICE   pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_RESOURCE d  = (PTRITON_RESOURCE)(hDst.pDrvPrivate);
    PTRITON_RESOURCE s  = (PTRITON_RESOURCE)(hSrc.pDrvPrivate);
    if (!pD || !d || !s || !d->pResource || !s->pResource) return;
    ID3D11DeviceContext1_ResolveSubresource(
        pD->pCtx1, d->pResource, DstSubresource, s->pResource, SrcSubresource, Format);
}

/* D3D11 tracks hazards on the immediate context; nothing to do here. */

void APIENTRY
tritonResourceReadAfterWriteHazard(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes) {}

void APIENTRY
tritonShaderResourceViewReadAfterWriteHazard(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADERRESOURCEVIEW hSRV, D3D10DDI_HRESOURCE hRes) {}

/* Per-stage constant-buffer setters. D3D11_0 takes only handles
 * (whole-buffer bind); D3D11_1 adds FirstConstant + NumConstants for
 * partial bind. */

/* Fill `out` with at most `cap` entries. Returns FALSE if any slot-range
 * check fails (StartSlot < cap, NumBuffers <= cap, StartSlot + NumBuffers
 * <= cap); callers must NOT issue the D3D11 bind in that case (would
 * OOB-read out). */
static BOOL tritonFillConstantBuffers(UINT Start, UINT N, const D3D10DDI_HRESOURCE *phB,
                                      ID3D11Buffer **out, UINT cap)
{
    if (Start >= cap || N > cap || Start + N > cap) return FALSE;
    for (UINT i = 0; i < N; ++i) {
        PTRITON_RESOURCE r = phB
            ? (PTRITON_RESOURCE)(phB[i].pDrvPrivate)
            : NULL;
        out[i] = r ? (ID3D11Buffer *)r->pResource : NULL;
    }
    return TRUE;
}

#define TR_CB_SETTER_10(stage, ctx_method)                                                  \
void APIENTRY                                                                    \
tritonCs_ ## stage ## _Set10(D3D10DDI_HDEVICE hDevice, UINT Start, UINT N,                  \
                             const D3D10DDI_HRESOURCE *phB)                                 \
{                                                                                           \
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);              \
    if (!pD) return;                                                                        \
    ID3D11Buffer *aB[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT] = {};               \
    if (!tritonFillConstantBuffers(Start, N, phB, aB,                                       \
                       D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT)) {                \
        return;                                                                             \
    }                                                                                       \
    ID3D11DeviceContext1_##ctx_method(pD->pCtx1, Start, N, aB);                             \
}

TR_CB_SETTER_10(VS, VSSetConstantBuffers)
TR_CB_SETTER_10(PS, PSSetConstantBuffers)
TR_CB_SETTER_10(GS, GSSetConstantBuffers)
TR_CB_SETTER_10(HS, HSSetConstantBuffers)
TR_CB_SETTER_10(DS, DSSetConstantBuffers)
TR_CB_SETTER_10(CS, CSSetConstantBuffers)

#undef TR_CB_SETTER_10

#define TR_CB_SETTER_11_1(stage, ctx_method)                                                \
void APIENTRY                                                                    \
tritonCs_ ## stage ## _Set11_1(D3D10DDI_HDEVICE hDevice, UINT Start, UINT N,                \
                               const D3D10DDI_HRESOURCE *phB,                               \
                               const UINT *pFirst, const UINT *pNum)                        \
{                                                                                           \
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);              \
    if (!pD) return;                                                                        \
    ID3D11Buffer *aB[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT] = {};               \
    if (!tritonFillConstantBuffers(Start, N, phB, aB,                                       \
                       D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT)) {                \
        return;                                                                             \
    }                                                                                       \
    ID3D11DeviceContext1_##ctx_method(pD->pCtx1, Start, N, aB, pFirst, pNum);               \
}

TR_CB_SETTER_11_1(VS, VSSetConstantBuffers1)
TR_CB_SETTER_11_1(PS, PSSetConstantBuffers1)
TR_CB_SETTER_11_1(GS, GSSetConstantBuffers1)
TR_CB_SETTER_11_1(HS, HSSetConstantBuffers1)
TR_CB_SETTER_11_1(DS, DSSetConstantBuffers1)
TR_CB_SETTER_11_1(CS, CSSetConstantBuffers1)

#undef TR_CB_SETTER_11_1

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

/* WDDM 2.0: GetResourceLayout returns the kernel allocation handle plus
 * driver-internal texture swizzle / row-major layout metadata. D3D11
 * exposes none of this at the UMD level. */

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

/* WDDM 2.0: hardware content protection. D3D11 exposes this only via
 * the video-DDI surfaces; the non-video pfnSetHardwareProtection{,State}
 * DDI entries have no public Device-level API equivalent. */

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

/* WDDM 2.1: sync-token acquire/release for cross-process shared-resource
 * handoff.  From the 2.1 interface up the runtime stops flushing around
 * shared/redirection surfaces itself and delegates producer-side
 * publication to pfnReleaseResource, so Release must flush the device's
 * pending work: the surface contents have to be submitted (and
 * host-ordered) before the consumer's acquire, or DWM composes whatever
 * bytes the surface happens to hold.
 *
 * Acquire needs no wait of its own: submissions execute in order on the
 * host ring, and dxgkrnl serializes the cross-process handoff on the KM
 * sync token before scheduling the acquirer. */

void APIENTRY
tritonAcquireResource(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes, HANDLE h)
{
    (void)hDev;
    (void)hRes;
    (void)h;
}

void APIENTRY
tritonReleaseResource(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes, HANDLE h)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDev.pDrvPrivate);
    (void)hRes;
    (void)h;
    if (pD && pD->pCtx1)
        ID3D11DeviceContext1_Flush(pD->pCtx1);
}
