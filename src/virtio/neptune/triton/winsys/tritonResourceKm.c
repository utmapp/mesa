/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Resource lifecycle, Map/Unmap, UpdateSubresource, copies, hazards,
 * constant-buffer binds, and the various
 * unimplementable WDDM 2.0+ stubs.
 */

#include "tritonDevice.h"
#include "tritonDdiMacros.h"
#include "tritonConvert.h"
#include "triton_log.h"
#include "tritonPresent.h"
#include "tritonSharedBridge.h"
#include "tritonResourceNpt.h"
#include "tritonNeptuneKm.h"


/* tritonQuery.c; the DDI table in tritonAdapter.c carries the same prototype. */
void APIENTRY tritonCheckFormatSupport(D3D10DDI_HDEVICE, DXGI_FORMAT, UINT *);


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
                         UINT d3d11Misc, BOOL appShared, DXGI_FORMAT hostFmt,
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
    d.AppShared      = appShared;

    TRITON_ALLOC_PRIVATE ap;
    if (!tritonNptFillSharedAlloc(&ap, pTex, &d, primary))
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

    /* By the callback itself and not wddm_allocate_bo, which takes a
     * primary's source from a D3D11 create's description: the primary here
     * is the one the driver chose.  Residency is asked for after (and may
     * wait for the paging queue). */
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
               ai.hAllocation, r->core.Width, r->core.Height, primary);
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
    tritonResourceCoreInit(&r->core, pArgs, hRTResource);
    r->km.pPresentCompanion = NULL;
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
    /* Shared with another device, whose keyed mutex, if it has one, the
     * runtime acquires by holding this device's kernel queues, which the
     * driver does not see: once it is made, every segment of the device's
     * stream waits for those queues (npt_device_order_shared), and so does
     * every one of a device which opens it (TRITON_ALLOC_APP_SHARED).  Not
     * a buffer made to be presented: the kernel's present orders those, and
     * no keyed mutex goes with one. */
    const BOOL appShared =
        (pArgs->MiscFlags & D3D10_DDI_RESOURCE_MISC_SHARED) &&
        !(pArgs->BindFlags & D3D10_DDI_BIND_PRESENT);
    const BOOL needCompanion = presentOnly && !exportableShape;


    /* A texture of a format the host cannot make is refused here, the
     * Neptune half says (tritonNptRefusesFormat).  E_OUTOFMEMORY is the
     * create error the runtime hands back to the app. */
    if (pArgs->ResourceDimension != D3D10DDIRESOURCE_BUFFER &&
        pArgs->Format != DXGI_FORMAT_UNKNOWN) {
        if (tritonNptRefusesFormat(pD, pArgs->Format)) {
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
        /* The host texture the primary is made of is the Neptune half's to
         * describe (its format and export flags, tritonNptPrimaryDesc). */
        D3D11_TEXTURE2D_DESC d;
        tritonNptPrimaryDesc(&r->core, &d);
        const DXGI_FORMAT scFmt = d.Format;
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
                                      0, D3D11_RESOURCE_MISC_SHARED, FALSE,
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
    const UINT extraBind = isShared && pArgs->Usage != D3D10_DDI_USAGE_STAGING
                               ? D3D11_BIND_SHADER_RESOURCE : 0;
    const UINT extraMisc = isShared ? D3D11_RESOURCE_MISC_SHARED : 0;
    const HRESULT hr = tritonResourceCreateHost(&pD->core, &r->core, pArgs,
                                                extraBind, extraMisc);
    if (FAILED(hr)) {
        TR_LOG("CreateResource: failed dim=%d hr=0x%08lx", pArgs->ResourceDimension, hr);
        tritonSetCreateError(&pD->core, hr);
        return;
    }
    if (appShared)
        npt_device_order_shared(pD->km.pNptDevice);

    D3D11_TEXTURE2D_DESC tex2d = {};
    if (isShared) {
        CONVERT_DISPATCH(TEXTURE2D_DESC, D3D11DDIARG, D3D11, pArgs, &tex2d);
        tex2d.BindFlags |= extraBind;
        tex2d.MiscFlags |= extraMisc;
    }
    if (isShared) {
        if (!tritonRegisterSharedBlob(pD, r, r->core.pResource, (UINT)tex2d.Usage,
                                      tex2d.BindFlags, tex2d.CPUAccessFlags,
                                      tex2d.MiscFlags, appShared,
                                      r->core.Format, NULL))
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
                                          cd.MiscFlags, FALSE, r->core.Format,
                                          NULL)) {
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
    /* The companion's allocation is the one the present names. */
    r->km.CompanionWritten = TRUE;
    tritonMarkWritten(pD, &r->core);
}

void APIENTRY
tritonDestroyResource(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource)
{
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)(hResource.pDrvPrivate);
    if (!r) return;
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);

    /* Its allocation is going with it: no flush names it any more. */
    tritonForgetWritten(&pD->core, &r->core);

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
         * refuses to free those by HandleList.  D3DDDICB_DEALLOCATE with a
         * non-NULL hResource releases the resource's allocations;
         * NumAllocations and HandleList are ignored.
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
        struct wddm_bo bo = {
            .resource.d3d = (uintptr_t)r->core.hRTResource.handle,
            .allocation = r->km.hKMAllocation,
        };
        const NTSTATUS status = wddm_destroy_bo(pD->km.Km.pWddm, &bo);
        if (!NT_SUCCESS(status))
            TR_LOG("dealloc: allocations of resource %p: 0x%08lx",
                   (void *)r->core.hRTResource.handle, (unsigned long)status);
        r->km.AllocMinted = FALSE;
    }
    r->km.hKMAllocation = 0;

    /* Consumer: the open put the exporter's allocation on this runtime
     * device (DxgkDdiOpenAllocation, which attaches the blob to the
     * device's virtio context).  Close it by the runtime resource it was
     * opened as, so the attach and the creator's blob go when the last
     * opener lets go, not when this process exits.
     * D3DDDICB_DEALLOCATE: a non-NULL hResource releases the resource's
     * associated allocations; NumAllocations and HandleList are ignored. */
    if (r->km.IsOpened) {
        struct wddm_bo bo = {
            .resource.d3d = (uintptr_t)r->core.hRTResource.handle,
        };
        const NTSTATUS status = wddm_destroy_bo(pD->km.Km.pWddm, &bo);
        if (!NT_SUCCESS(status))
            TR_LOG("dealloc: opened resource %p: 0x%08lx",
                   (void *)r->core.hRTResource.handle, (unsigned long)status);
        r->km.IsOpened = FALSE;
    }
}

/* OpenResource imports a cross-process shared resource.  The opening
 * process receives the exporter's per-allocation private data (the
 * VIOGPU_CREATE_ALLOCATION_EXCHANGE it passed to pfnAllocateCb),
 * round-tripped by the runtime, plus the KM allocation handle.  The
 * virtio res_id bound to the exporter's dmabuf, which the KMD wrote into
 * that private data, is opened on this device by a command to the host
 * which names it (tritonSharedBridgeOpenRes) -- the texture it makes
 * aliases the exporter's memory.  The kernel driver attached the resource
 * to this device's virtio context when the runtime opened the allocation;
 * the driver attaches nothing itself.  PFND3D10DDI_OPENRESOURCE is VOID,
 * so failure MUST be signalled via pfnSetErrorCb or the runtime leaves a
 * NULL resource that later no-ops. */
void APIENTRY
tritonOpenResource(D3D10DDI_HDEVICE hDevice, const D3D10DDIARG_OPENRESOURCE *pArgs,
                   D3D10DDI_HRESOURCE hResource, D3D10DDI_HRTRESOURCE hRTResource)
{
    PTRITON_DEVICE   pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    PTRITON_RESOURCE r  = (PTRITON_RESOURCE)(hResource.pDrvPrivate);
    /* Cleared before any failure return: DestroyResource follows a failed
     * open too, and the runtime's memory for the resource holds whatever
     * was there before (a host texture, an allocation of another
     * resource's). */
    memset(r, 0, sizeof(*r));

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
    /* A texture an app made to be shared: its keyed mutex, if it has one,
     * holds this device's kernel queues (as in tritonCreateResource).  Not
     * a buffer made to be presented -- DWM opens every swap chain's --
     * nor a standard allocation of the kernel driver. */
    BOOL appShared = FALSE;
    /* The virtio resource id: the kernel driver minted it when the
     * exporter's allocation bound the blob, and attached the resource to
     * this device's virtio context when the runtime opened the allocation
     * here, which is the context the Neptune transport of this device runs
     * on. */
    uint32_t res_id = 0;

    if (priv && privSize >= sizeof(*ap) &&
        k->base.tag == VIRTIO_WDDM_ALLOCATE_BLOB_TAG &&
        ap->Magic == TRITON_ALLOC_MAGIC && ap->Size == sizeof(*ap)) {
        appShared = (ap->Flags & TRITON_ALLOC_APP_SHARED) != 0;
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
         * data the runtime hands an opener; no exporter chooses it
         * (t12OpenForeignTexture). */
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

    {
        D3D11_TEXTURE2D_DESC td;
        memset(&td, 0, sizeof(td));
        td.Width            = desc.width;
        td.Height           = desc.height;
        td.MipLevels        = desc.mip_levels;
        td.ArraySize        = desc.array_size;
        td.Format           = (DXGI_FORMAT)desc.format;
        td.SampleDesc.Count = desc.sample_count;
        td.Usage            = (D3D11_USAGE)desc.usage;
        td.BindFlags        = desc.bind_flags;
        td.CPUAccessFlags   = desc.cpu_access_flags;
        td.MiscFlags        = desc.misc_flags;
        tritonResourceCoreInitOpened(&r->core, &td, hRTResource);
    }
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
    if (appShared)
        npt_device_order_shared(pD->km.pNptDevice);
    /* Residency is per device under WDDM 2.0: the creator's does not cover
     * this one. */
    tritonKmRequestResidency(&pD->km.Km, pArgs->pOpenAllocationInfo[0].hAllocation);
    TR_LOG_HOT("shared: consumer opened res_id=%u %ux%u", res_id,
               r->core.Width, r->core.Height);
}

/* D3D10_DDI_MAP enum values match D3D11_MAP (READ=1, WRITE=2,
 * READWRITE=3, WRITE_DISCARD=4, WRITE_NOOVERWRITE=5) and
 * D3D10DDI_MAPPED_SUBRESOURCE has the same layout as
 * D3D11_MAPPED_SUBRESOURCE -- so we forward directly. */




/* WDDM 2.0: GetResourceLayout returns the kernel allocation handle plus
 * driver-internal texture swizzle / row-major layout metadata. D3D11
 * exposes none of this at the UMD level. */


/* WDDM 2.0: hardware content protection. D3D11 exposes this only via
 * the video-DDI surfaces; the non-video pfnSetHardwareProtection{,State}
 * DDI entries have no public Device-level API equivalent. */


/* WDDM 2.1: sync-token acquire/release for cross-process shared-resource
 * handoff.  From the 2.1 interface up the runtime stops flushing around
 * shared/redirection surfaces itself and delegates producer-side
 * publication to pfnReleaseResource, or DWM composes whatever bytes the
 * surface happens to hold.
 *
 * Release gates the device's work (tritonPresentSync) and releases the
 * runtime's sync token on the present context; Acquire acquires it on the
 * contexts this device's work follows, so the kernel holds them behind the
 * other devices' releases.  The runtime also makes a Wait on a shared fence
 * (ID3D11DeviceContext4::Wait) one of these acquires. */

void APIENTRY
tritonAcquireResource(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes, HANDLE h)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDev.pDrvPrivate);
    (void)hRes;
    /* The runtime's sync token, on the context this device presents,
     * flushes and hands surfaces on with, and on its order context: the
     * kernel then holds what is queued on either behind what the other
     * devices did before they released.  On the present context that is the
     * kernel's own packets; a signal on the order context is what the raise
     * which lets the GPU run what the device records from now on waits for
     * (hKMOrderContext), so that runs behind the other devices' work too.
     * The transport's queues are not named: holding them would hold the
     * device's waits for the host behind the other devices as well.
     *
     * What was recorded before the acquire is raised past it first: it did
     * not wait for the other devices, and held behind the token it could
     * be what they wait for (the release of a frame recorded before the
     * acquire of the next). */
    if (pD && h && pD->km.hKMContext && pD->km.hKMOrderContext) {
        npt_device_order_acquire(pD->km.pNptDevice);
        const struct wddm_exec_context_virtual ctx[2] = {
            { .d3d = (uintptr_t)pD->km.hKMContext },
            { .d3d = (uintptr_t)pD->km.hKMOrderContext },
        };
        EnterCriticalSection(&pD->km.kmCtxLock);
        const NTSTATUS status =
            wddm_acquire_sync_token(pD->km.Km.pWddm, (uintptr_t)h, 2, ctx);
        LeaveCriticalSection(&pD->km.kmCtxLock);
        npt_device_order_acquired(pD->km.pNptDevice);
        if (!NT_SUCCESS(status) && status != STATUS_NOT_SUPPORTED)
            TR_LOG("AcquireResource: sync token 0x%08lx", (unsigned long)status);
    }
}

void APIENTRY
tritonReleaseResource(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes, HANDLE h)
{
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDev.pDrvPrivate);
    (void)hRes;
    if (!pD)
        return;
    /* The surface goes to another device: this one's rendering to it is
     * flushed and the context ordered behind its completion, and the token
     * released on that context tells the kernel how far the others have to
     * wait.  A device which cannot gate is lost, and its frame no longer
     * matters, but the token still goes back: the device which acquires the
     * surface next waits for it. */
    if (FAILED(tritonPresentSync(pD)))
        tritonReportLost(pD);
    if (h && pD->km.hKMContext) {
        const struct wddm_exec_context_virtual ctx = {
            .d3d = (uintptr_t)pD->km.hKMContext,
        };
        EnterCriticalSection(&pD->km.kmCtxLock);
        const NTSTATUS status =
            wddm_release_sync_token(pD->km.Km.pWddm, (uintptr_t)h, 1, &ctx);
        LeaveCriticalSection(&pD->km.kmCtxLock);
        if (!NT_SUCCESS(status) && status != STATUS_NOT_SUPPORTED)
            TR_LOG("ReleaseResource: sync token 0x%08lx", (unsigned long)status);
    }
}
