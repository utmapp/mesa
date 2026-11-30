/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Resource lifecycle, Map/Unmap, UpdateSubresource, copies, hazards,
 * constant-buffer binds, and the various
 * unimplementable WDDM 2.0+ stubs.
 */

#include "triton.h"
#include "tritonDdiMacros.h"
#include "tritonConvert.h"
#include "triton_log.h"
#include "tritonPresent.h"
#include "tritonSharedBridge.h"
#include "npt_shared_texture.h"          /* shared format + export helpers */


/* tritonQuery.c; the DDI table in tritonDDI.c carries the same prototype. */
void APIENTRY tritonCheckFormatSupport(D3D10DDI_HDEVICE, DXGI_FORMAT, UINT *);
BOOL tritonFormatCreatable(TRITON_DEVICE_CORE *pD, DXGI_FORMAT Format);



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
    TRITON_KM_SHARED_DESC d;
    memset(&d, 0, sizeof(d));
    d.Width          = r->core.Width;
    d.Height         = r->core.Height;
    d.Format         = hostFmt;
    if (pTex == r->core.pResource) {
        d.MipLevels   = r->core.MipLevels;
        d.ArraySize   = r->core.ArraySize;
        d.SampleCount = r->core.SampleDesc.Count;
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
    cb.hResource        = r->core.hRTResource.handle;
    cb.NumAllocations   = 1;
    cb.pAllocationInfo2 = &ai;

    HRESULT hr = pD->km.KTCallbacks.pfnAllocateCb(pD->core.hRTDevice.handle, &cb);
    if (FAILED(hr) || !ai.hAllocation) {
        TR_LOG("shared: pfnAllocateCb failed hr=0x%08lx", hr);
        return FALSE;
    }
    r->km.hKMAllocation = ai.hAllocation;
    r->km.AllocMinted   = TRUE;
    r->km.IsShared      = pTex == r->core.pResource;
    tritonKmRequestResidency(&pD->km.Km, ai.hAllocation);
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

    r->core.hRTResource = hRTResource;
    r->core.Format      = pArgs->Format;
    r->core.MipLevels   = pArgs->MipLevels;
    r->core.ArraySize   = pArgs->ArraySize;
    r->core.BindFlags   = pArgs->BindFlags;
    r->core.MiscFlags   = pArgs->MiscFlags;
    r->core.MapFlags    = pArgs->MapFlags;
    r->core.Usage       = pArgs->Usage;
    r->core.SampleDesc  = pArgs->SampleDesc;
    r->core.ByteStride  = pArgs->ByteStride;
    r->core.pResource        = NULL;
    r->km.pPresentCompanion = NULL;
    r->core.pViewList        = NULL;
    /* A resource is a display primary only when the runtime supplies
     * pPrimaryDesc (d3d10umddi.h: "If pPrimaryDesc absent, blt/copy style
     * is implied when used with Present").  BIND_PRESENT alone marks any
     * swapchain back buffer, including windowed ones that DWM composites
     * as ordinary shared textures and that must never claim the scanout. */
    r->km.IsPresentable    = !!(pArgs->BindFlags & D3D10_DDI_BIND_PRESENT) &&
                          pArgs->pPrimaryDesc != NULL;
    r->km.hKMAllocation    = 0;
    r->km.AllocMinted      = FALSE;
    r->km.IsShared         = FALSE;
    r->km.IsOpened         = FALSE;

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
    const BOOL is2D = !r->km.IsPresentable &&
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
        r->core.Width  = pArgs->pMipInfoList[0].TexelWidth;
        r->core.Height = pArgs->pMipInfoList[0].TexelHeight;
        r->core.Depth  = pArgs->pMipInfoList[0].TexelDepth;
    } else {
        r->core.Width = r->core.Height = r->core.Depth = 0;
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
        if (!tritonFormatCreatable(&pD->core, pArgs->Format)) {
            TR_LOG("CreateResource: format %u has no host support; refused",
                   (UINT)pArgs->Format);
            tritonSetError(&pD->core, E_OUTOFMEMORY);
            return;
        }
    }

    /* Display primaries are ordinary host textures with a linear dmabuf
     * export, bound to a virtio-gpu blob the KMD scans out directly. */
    if (r->km.IsPresentable && pArgs->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) {
        if (r->core.Width == 0 || r->core.Height == 0) {
            tritonSetCreateError(&pD->core, E_INVALIDARG);
            return;
        }
        /* Shared textures reject *_SRGB and TYPELESS formats; primaries
         * for SRGB backbuffers must be created with the UNORM base
         * (gamma is applied through SRGB views, which dxvk permits on
         * UNORM textures via its mutable view-format list). */
        DXGI_FORMAT scFmt = (DXGI_FORMAT)npt_shared_texture_host_format(r->core.Format);

        /* MISC_SHARED gives the texture exportable dedicated storage;
         * the vendor LINEAR_EXPORT bit forces DRM_FORMAT_MOD_LINEAR so
         * the scanout consumer (QEMU, no modifier plumbing) can import
         * it.  SHADER_RESOURCE lets copy/composite paths sample it. */
        D3D11_TEXTURE2D_DESC d = {};
        d.Width            = r->core.Width;
        d.Height           = r->core.Height;
        d.MipLevels        = 1;
        d.ArraySize        = 1;
        d.Format           = scFmt;
        d.SampleDesc.Count = 1;
        d.Usage            = D3D11_USAGE_DEFAULT;
        d.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        d.MiscFlags        = D3D11_RESOURCE_MISC_SHARED |
                             TRITON_D3D11_MISC_LINEAR_EXPORT;
        ID3D11Texture2D *tex = NULL;
        HRESULT phr = ID3D11Device5_CreateTexture2D(pD->core.pDev, &d, NULL, &tex);
        if (FAILED(phr) || !tex) {
            TR_LOG("present: primary CreateTexture2D failed hr=0x%08lx", phr);
            tritonSetCreateError(&pD->core, FAILED(phr) ? phr : E_FAIL);
            return;
        }
        r->core.pResource = (ID3D11Resource *)tex;

        if (!tritonRegisterSharedBlob(pD, r, r->core.pResource, D3D11_USAGE_DEFAULT,
                                      D3D11_BIND_RENDER_TARGET |
                                      D3D11_BIND_SHADER_RESOURCE,
                                      0, D3D11_RESOURCE_MISC_SHARED,
                                      scFmt, pArgs->pPrimaryDesc)) {
            ID3D11Resource_Release(r->core.pResource);
            r->core.pResource = NULL;
            tritonSetCreateError(&pD->core, E_FAIL);
        }
        return;
    }

    /* Cross-process sharing is carried by the virtio res_id bound to the KM
     * allocation, not by Win32 shared handles: keep MISC_SHARED so the host
     * backs the texture with exportable memory, and guarantee consumers (DWM
     * samples every composited surface) can create SRVs against it.
     *
     * A back buffer that reaches here only for BIND_PRESENT never asked for
     * MISC_SHARED, so its host storage would not be exportable and the
     * export below would fail; force it on as the primary path above does. */
    D3D11_TEXTURE2D_DESC tex2d = {};

    BOOL initOom;
    D3D11_SUBRESOURCE_DATA *initData = tritonBuildInitData(pArgs, &initOom);
    if (initOom) {
        tritonSetCreateError(&pD->core, E_OUTOFMEMORY);
        return;
    }
    HRESULT hr = E_NOTIMPL;

    switch (pArgs->ResourceDimension) {
    case D3D10DDIRESOURCE_TEXTURE2D: {
        CONVERT_DISPATCH(TEXTURE2D_DESC, D3D11DDIARG, D3D11, pArgs, &tex2d);
        if (isShared) {
            if (tex2d.Usage != D3D11_USAGE_STAGING)
                tex2d.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
            tex2d.MiscFlags |= D3D11_RESOURCE_MISC_SHARED;
        }
        ID3D11Texture2D *tex = NULL;
        hr = ID3D11Device5_CreateTexture2D(pD->core.pDev, &tex2d, initData, &tex);
        if (SUCCEEDED(hr) && tex)
            r->core.pResource = (ID3D11Resource *)tex;
        break;
    }
    case D3D10DDIRESOURCE_BUFFER:
    case D3D11DDIRESOURCE_BUFFEREX: {
        CONVERT(BUFFER_DESC, D3D11DDIARG, D3D11, pArgs, d);
        ID3D11Buffer *buf = NULL;
        hr = ID3D11Device5_CreateBuffer(pD->core.pDev, &d, initData, &buf);
        if (SUCCEEDED(hr) && buf)
            r->core.pResource = (ID3D11Resource *)buf;
        break;
    }
    case D3D10DDIRESOURCE_TEXTURE1D: {
        CONVERT(TEXTURE1D_DESC, D3D11DDIARG, D3D11, pArgs, d);
        ID3D11Texture1D *tex = NULL;
        hr = ID3D11Device5_CreateTexture1D(pD->core.pDev, &d, initData, &tex);
        if (SUCCEEDED(hr) && tex) r->core.pResource = (ID3D11Resource *)tex;
        break;
    }
    case D3D10DDIRESOURCE_TEXTURE3D: {
        CONVERT(TEXTURE3D_DESC, D3D11DDIARG, D3D11, pArgs, d);
        ID3D11Texture3D *tex = NULL;
        hr = ID3D11Device5_CreateTexture3D(pD->core.pDev, &d, initData, &tex);
        if (SUCCEEDED(hr) && tex) r->core.pResource = (ID3D11Resource *)tex;
        break;
    }
    case D3D10DDIRESOURCE_TEXTURECUBE: {
        D3D11_TEXTURE2D_DESC d = {};
        CONVERT_DISPATCH(TEXTURECUBE_DESC, D3D11DDIARG, D3D11, pArgs, &d);
        ID3D11Texture2D *tex = NULL;
        hr = ID3D11Device5_CreateTexture2D(pD->core.pDev, &d, initData, &tex);
        if (SUCCEEDED(hr) && tex) r->core.pResource = (ID3D11Resource *)tex;
        break;
    }
    default:
        TR_LOG("CreateResource: unsupported resource dimension");
        hr = E_INVALIDARG;
        break;
    }

    if (initData) HeapFree(GetProcessHeap(), 0, initData);

    if (FAILED(hr) || !r->core.pResource) {
        TR_LOG("CreateResource: failed dim=%d hr=0x%08lx", pArgs->ResourceDimension, hr);
        tritonSetCreateError(&pD->core, FAILED(hr) ? hr : E_OUTOFMEMORY);
        return;
    }

    if (isShared) {
        if (!tritonRegisterSharedBlob(pD, r, r->core.pResource, (UINT)tex2d.Usage,
                                      tex2d.BindFlags, tex2d.CPUAccessFlags,
                                      tex2d.MiscFlags, r->core.Format, NULL))
            TR_LOG("shared: registration failed; texture stays process-local");
    } else if (needCompanion) {
        D3D11_TEXTURE2D_DESC cd = {};
        cd.Width            = r->core.Width;
        cd.Height           = r->core.Height;
        cd.MipLevels        = 1;
        cd.ArraySize        = 1;
        cd.Format           = r->core.Format;
        cd.SampleDesc.Count = 1;
        cd.Usage            = D3D11_USAGE_DEFAULT;
        cd.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        cd.MiscFlags        = D3D11_RESOURCE_MISC_SHARED;
        ID3D11Texture2D *comp = NULL;
        if (SUCCEEDED(ID3D11Device5_CreateTexture2D(pD->core.pDev, &cd, NULL, &comp)) &&
            comp) {
            r->km.pPresentCompanion = (ID3D11Resource *)comp;
            if (!tritonRegisterSharedBlob(pD, r, r->km.pPresentCompanion,
                                          D3D11_USAGE_DEFAULT, cd.BindFlags, 0,
                                          cd.MiscFlags, r->core.Format, NULL)) {
                ID3D11Resource_Release(r->km.pPresentCompanion);
                r->km.pPresentCompanion = NULL;
            }
        }
        if (!r->km.pPresentCompanion)
            TR_LOG("shared: present companion failed; back buffer cannot present");
    }
}

/* Fill a back buffer's present companion from its first subresource: a
 * resolve for a multisampled back buffer, a copy of mip 0 / slice 0
 * otherwise.  Caller holds presentLock (the immediate context is shared with
 * the present threads). */
void
tritonResourceSyncPresentCompanion(TRITON_DEVICE_CORE *pD, PTRITON_RESOURCE r)
{
    if (!r->km.pPresentCompanion || !r->core.pResource)
        return;
    if (r->core.SampleDesc.Count > 1)
        ID3D11DeviceContext4_ResolveSubresource(pD->pCtx, r->km.pPresentCompanion, 0,
                                                r->core.pResource, 0, r->core.Format);
    else
        ID3D11DeviceContext4_CopySubresourceRegion(pD->pCtx, r->km.pPresentCompanion,
                                                   0, 0, 0, 0, r->core.pResource, 0,
                                                   NULL);
}

void APIENTRY
tritonDestroyResource(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource)
{
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)(hResource.pDrvPrivate);
    if (!r) return;
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);


    if (r->core.pResource) {
        ID3D11Resource_Release(r->core.pResource);
        r->core.pResource = NULL;
    }
    if (r->km.pPresentCompanion) {
        ID3D11Resource_Release(r->km.pPresentCompanion);
        r->km.pPresentCompanion = NULL;
    }

    /* Exporter: the KM allocation owns the virtio blob; deallocating it
     * unrefs the host resource once every opener has closed. */
    if (r->km.AllocMinted) {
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
        da.hResource = r->core.hRTResource.handle;
        HRESULT hr = pD->km.KTCallbacks.pfnDeallocateCb(pD->core.hRTDevice.handle, &da);
        if (FAILED(hr))
            TR_LOG("dealloc: pfnDeallocateCb(alloc=0x%x) failed 0x%08lx",
                   r->km.hKMAllocation, (unsigned long)hr);
        r->km.AllocMinted = FALSE;
    }
    r->km.hKMAllocation = 0;

    /* Consumer: the open put the exporter's allocation on this runtime
     * device (DxgkDdiOpenAllocation, which attaches the blob to the
     * device's virtio context).  Close it by the runtime resource it was
     * opened as, so the attach and the creator's blob go when the last
     * opener lets go instead of when this process exits (#20).
     * D3DDDICB_DEALLOCATE: a non-NULL hResource releases the resource's
     * associated allocations; NumAllocations and HandleList are ignored. */
    if (r->km.IsOpened) {
        D3DDDICB_DEALLOCATE da;
        memset(&da, 0, sizeof(da));
        da.hResource = r->core.hRTResource.handle;
        HRESULT hr = pD->km.KTCallbacks.pfnDeallocateCb(pD->core.hRTDevice.handle, &da);
        if (FAILED(hr))
            TR_LOG("dealloc: opened resource %p: pfnDeallocateCb failed 0x%08lx",
                   (void *)r->core.hRTResource.handle, (unsigned long)hr);
        r->km.IsOpened = FALSE;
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
        tritonSetCreateError(&pD->core, E_INVALIDARG);
        return;
    }
    /* Set before any failure return: DestroyResource keys the close of the
     * opened allocation on it, and the fields below are only cleared once
     * the open has got further. */
    r->km.IsOpened = FALSE;

    if (pArgs->NumAllocations < 1 || !pArgs->pOpenAllocationInfo) {
        TR_STUB("OpenResource: no allocation info");
        tritonSetCreateError(&pD->core, E_NOTIMPL);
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
            tritonSetCreateError(&pD->core, E_NOTIMPL);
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
        tritonSetCreateError(&pD->core, E_NOTIMPL);
        return;
    }

    memset(r, 0, sizeof(*r));
    r->core.hRTResource        = hRTResource;
    r->core.Format             = (DXGI_FORMAT)desc.format;
    r->core.Width              = desc.width;
    r->core.Height             = desc.height;
    r->core.Depth              = 1;
    r->core.MipLevels          = desc.mip_levels ? desc.mip_levels : 1;
    r->core.ArraySize          = desc.array_size ? desc.array_size : 1;
    r->core.BindFlags          = desc.bind_flags;
    r->core.MiscFlags          = desc.misc_flags;
    r->core.SampleDesc.Count   = desc.sample_count ? desc.sample_count : 1;
    r->core.SampleDesc.Quality = 0;
    r->km.IsShared           = TRUE;
    /* Consumer: hKMAllocation stays 0 (the exporter frees the blob's
     * allocation); this device's open of it is closed by resource at
     * DestroyResource once the open has succeeded (IsOpened, set below). */

    if (!res_id) {
        TR_LOG("OpenResource: no resource id for allocation 0x%x",
               pArgs->pOpenAllocationInfo[0].hAllocation);
        tritonSetCreateError(&pD->core, E_FAIL);
        return;
    }

    void *imported = tritonSharedBridgeOpenRes(pD->core.pDev, res_id, &desc);
    if (!imported) {
        TR_LOG("shared: open res_id=%u failed", res_id);
        tritonSetCreateError(&pD->core, E_FAIL);
        return;
    }
    r->core.pResource = (ID3D11Resource *)imported;
    r->km.IsOpened  = TRUE;
    /* Residency is per device under WDDM 2.0: the creator's does not cover
     * this one. */
    tritonKmRequestResidency(&pD->km.Km, pArgs->pOpenAllocationInfo[0].hAllocation);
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
    TRITON_DEVICE_CORE *  pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    PTRITON_RESOURCE r  = (PTRITON_RESOURCE)(hResource.pDrvPrivate);
    if (!pD || !r || !r->core.pResource || !pMapped) return;

    UINT mapFlags = 0;
    if (Flags & D3D10_DDI_MAP_FLAG_DONOTWAIT) mapFlags |= D3D11_MAP_FLAG_DO_NOT_WAIT;

    D3D11_MAPPED_SUBRESOURCE m = {};
    HRESULT hr = ID3D11DeviceContext4_Map(pD->pCtx, r->core.pResource, Subresource,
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

/* D3D11 tracks hazards on the immediate context; nothing to do here. */

void APIENTRY
tritonResourceReadAfterWriteHazard(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes) {}

void APIENTRY
tritonShaderResourceViewReadAfterWriteHazard(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADERRESOURCEVIEW hSRV, D3D10DDI_HRESOURCE hRes) {}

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
    TRITON_DEVICE_CORE *pD = (TRITON_DEVICE_CORE *)(hDev.pDrvPrivate);
    (void)hRes;
    (void)h;
    if (pD && pD->pCtx)
        ID3D11DeviceContext4_Flush(pD->pCtx);
}
