/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Manage kernel allocations and shared resource acquisition for D3D10 and
 * D3D11.
 */

#include "triton_device.h"
#include "triton_ddi_macros.h"
#include "triton_convert.h"
#include "triton_log.h"
#include "triton_present.h"
#include "triton_shared_bridge.h"
#include "triton_resource_npt.h"
#include "triton_neptune_km.h"


/* triton_format.c */
void APIENTRY triton_check_format_support(D3D10DDI_HDEVICE, DXGI_FORMAT, UINT *);


/* Exporter side of the shared/presentable texture plumbing.  The host
 * texture r->core.resource was created with exportable (dmabuf) storage; stage
 * its export as this context's pending blob and create the shared KM
 * allocation whose private data round-trips the texture description to an
 * opening process, and whose KMD-side blob create binds a VM-global res_id
 * to the dmabuf.  primary_desc marks a flippable scanout primary (segment-1
 * residency + scanout promotion in the KMD) of the video present source it
 * names; NULL for any other texture. */
static BOOL
triton_register_shared_blob(PTRITON_DEVICE dev, PTRITON_RESOURCE r,
                            ID3D11Resource *tex,
                            UINT d3d11_usage, UINT d3d11_bind, UINT d3d11_cpu,
                            UINT d3d11_misc, BOOL app_shared, DXGI_FORMAT host_fmt,
                            const DXGI_DDI_PRIMARY_DESC *primary_desc)
{
    const BOOL primary = primary_desc != NULL;
    TRITON_KM_SHARED_DESC d;
    memset(&d, 0, sizeof(d));
    d.width          = r->core.width;
    d.height         = r->core.height;
    d.format         = host_fmt;
    if (tex == r->core.resource) {
        d.mip_levels   = r->core.mip_levels;
        d.array_size   = r->core.array_size;
        d.sample_count = r->core.sample_desc.Count;
    }
    d.is_2d            = TRUE;
    d.usage            = d3d11_usage;
    d.bind_flags       = d3d11_bind;
    d.cpu_access_flags = d3d11_cpu;
    d.misc_flags       = d3d11_misc;
    d.app_shared       = app_shared;

    TRITON_ALLOC_PRIVATE ap;
    if (!triton_npt_fill_shared_alloc(&ap, tex, &d, primary))
        return FALSE;

    const VIRTIO_WDDM_CreateResource res_priv = {
        .tag = VIRTIO_WDDM_CREATE_RESOURCE_TAG,
    };

    D3DDDI_ALLOCATIONINFO2 ai;
    memset(&ai, 0, sizeof(ai));
    ai.pPrivateDriverData    = &ap;
    ai.PrivateDriverDataSize = sizeof(ap);
    if (primary) {
        ai.Flags.Primary = 1;
        ai.VidPnSourceId = primary_desc->VidPnSourceId;
    }

    D3DDDICB_ALLOCATE cb;
    memset(&cb, 0, sizeof(cb));
    cb.pPrivateDriverData    = &res_priv;
    cb.PrivateDriverDataSize = sizeof(res_priv);
    cb.hResource        = r->core.rt_resource.handle;
    cb.NumAllocations   = 1;
    cb.pAllocationInfo2 = &ai;

    /* By the callback itself and not wddm_allocate_bo, which takes a
     * primary's source from a D3D11 create's description: the primary here
     * is the one the driver chose.  Residency is asked for after (and may
     * wait for the paging queue). */
    HRESULT hr = dev->km.kt_callbacks.pfnAllocateCb(dev->core.rt_device.handle, &cb);
    if (FAILED(hr) || !ai.hAllocation) {
        TR_LOG("shared: pfnAllocateCb failed hr=0x%08lx", hr);
        return FALSE;
    }
    r->km.km_allocation = ai.hAllocation;
    r->km.alloc_minted  = TRUE;
    r->core.host_mutable = tex == r->core.resource;
    triton_km_request_residency(&dev->km.km, ai.hAllocation);
    TR_LOG_HOT("shared: exporter blob_id=0x%llx res_id=%u alloc=0x%x %ux%u primary=%d",
               (unsigned long long)ap.kmd.base.blob.id, ap.kmd.res_id,
               ai.hAllocation, r->core.width, r->core.height, primary);
    return TRUE;
}

void APIENTRY
triton_create_resource(D3D10DDI_HDEVICE device,
                       const D3D11DDIARG_CREATERESOURCE *args,
                       D3D10DDI_HRESOURCE resource,
                       D3D10DDI_HRTRESOURCE rt_resource)
{
    PTRITON_DEVICE   dev = (PTRITON_DEVICE)(device.pDrvPrivate);
    PTRITON_RESOURCE r   = (PTRITON_RESOURCE)(resource.pDrvPrivate);
    triton_resource_core_init(&r->core, args, rt_resource);
    r->km.present_companion = NULL;
    /* A resource is a display primary only when the runtime supplies
     * pPrimaryDesc (d3d10umddi.h: "If pPrimaryDesc absent, blt/copy style
     * is implied when used with Present").  BIND_PRESENT alone marks any
     * swapchain back buffer, including windowed ones that DWM composites
     * as ordinary shared textures and that must never claim the scanout. */
    r->km.is_presentable    = !!(args->BindFlags & D3D10_DDI_BIND_PRESENT) &&
                           args->pPrimaryDesc != NULL;
    r->km.km_allocation    = 0;
    r->km.alloc_minted     = FALSE;
    r->km.is_opened        = FALSE;

    /* A non-primary TEXTURE2D with MISC_SHARED gets a kernel allocation
     * backed by the host texture's memory: the shared handle the system
     * makes for the resource leads an opener to that allocation.  Display
     * primaries take the host-swapchain route below.
     *
     * BIND_PRESENT joins them even without MISC_SHARED.  A windowed
     * blt-model swapchain (DXGI_SWAP_EFFECT_DISCARD) creates a plain back
     * buffer and presents it with Flags.Blt and hDstResource 0, so the only
     * handle dxgkrnl ever receives is the source allocation; with no KM
     * allocation triton_dxgi_present has nothing to submit and the window is
     * never composed.  Blob-backed shared storage supplies that allocation;
     * primary=FALSE keeps it off the scanout, exactly like a flip-model back
     * buffer.
     *
     * The host exports only single-sample, single-mip, single-slice
     * textures.  A back buffer of any other shape keeps its own storage and
     * presents through a shared companion of that shape instead, filled at
     * present time (triton_resource_sync_present_companion). */
    const BOOL is_2d = !r->km.is_presentable &&
                       args->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D;
    const BOOL present_only = is_2d &&
        (args->MiscFlags & D3D10_DDI_RESOURCE_MISC_SHARED) == 0 &&
        (args->BindFlags & D3D10_DDI_BIND_PRESENT) != 0;
    const BOOL exportable_shape = args->MipLevels <= 1 &&
                                  args->ArraySize <= 1 &&
                                  args->SampleDesc.Count <= 1;
    BOOL is_shared = is_2d &&
                     ((args->MiscFlags & D3D10_DDI_RESOURCE_MISC_SHARED) != 0 ||
                      (present_only && exportable_shape));
    /* Shared with another device, whose keyed mutex, if it has one, the
     * runtime acquires by holding this device's kernel queues, which the
     * driver does not see: once it is made, every segment of the device's
     * stream waits for those queues (npt_device_order_shared), and so does
     * every one of a device which opens it (TRITON_ALLOC_APP_SHARED).  Not
     * a buffer made to be presented: the kernel's present orders those, and
     * no keyed mutex goes with one. */
    const BOOL app_shared =
        (args->MiscFlags & D3D10_DDI_RESOURCE_MISC_SHARED) &&
        !(args->BindFlags & D3D10_DDI_BIND_PRESENT);
    const BOOL need_companion = present_only && !exportable_shape;


    /* Reject unsupported texture formats before asynchronous creation.
     * E_OUTOFMEMORY is the creation failure that the runtime forwards to the
     * application. */
    if (args->ResourceDimension != D3D10DDIRESOURCE_BUFFER &&
        args->Format != DXGI_FORMAT_UNKNOWN) {
        if (triton_npt_refuses_format(dev, args->Format)) {
            TR_LOG("CreateResource: format %u has no host support; refused",
                   (UINT)args->Format);
            triton_set_error(&dev->core, E_OUTOFMEMORY);
            return;
        }
    }

    /* Display primaries are ordinary host textures with a linear dmabuf
     * export, bound to a virtio-gpu blob the KMD scans out directly. */
    if (r->km.is_presentable && args->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) {
        if (r->core.width == 0 || r->core.height == 0) {
            triton_set_create_error(&dev->core, E_INVALIDARG);
            return;
        }
        /* The host texture the primary is made of is the Neptune half's to
         * describe (its format and export flags, triton_npt_primary_desc). */
        D3D11_TEXTURE2D_DESC d;
        triton_npt_primary_desc(&r->core, &d);
        const DXGI_FORMAT sc_fmt = d.Format;
        ID3D11Texture2D *tex = NULL;
        HRESULT phr = ID3D11Device5_CreateTexture2D(dev->core.device, &d, NULL, &tex);
        if (FAILED(phr) || !tex) {
            TR_LOG("present: primary CreateTexture2D failed hr=0x%08lx", phr);
            triton_set_create_error(&dev->core, FAILED(phr) ? phr : E_FAIL);
            return;
        }
        r->core.resource = (ID3D11Resource *)tex;
        r->core.host_format = sc_fmt;
        r->core.host_render_target = true;

        if (!triton_register_shared_blob(dev, r, r->core.resource, D3D11_USAGE_DEFAULT,
                                         D3D11_BIND_RENDER_TARGET |
                                         D3D11_BIND_SHADER_RESOURCE,
                                         0, D3D11_RESOURCE_MISC_SHARED, FALSE,
                                         sc_fmt, args->pPrimaryDesc)) {
            ID3D11Resource_Release(r->core.resource);
            r->core.resource = NULL;
            triton_set_create_error(&dev->core, E_FAIL);
        }
        return;
    }

    /* Importers find the host texture through the virtio resource ID in
     * allocation private data. Force MISC_SHARED even for a BIND_PRESENT
     * buffer so the host can export it. Allow shader resource views because
     * DWM samples the texture. */
    const UINT extra_bind = is_shared && args->Usage != D3D10_DDI_USAGE_STAGING
                               ? D3D11_BIND_SHADER_RESOURCE : 0;
    const UINT extra_misc = is_shared ? D3D11_RESOURCE_MISC_SHARED : 0;
    const HRESULT hr = triton_resource_create_host(&dev->core, &r->core, args,
                                                   extra_bind, extra_misc);
    if (FAILED(hr)) {
        TR_LOG("CreateResource: failed dim=%d hr=0x%08lx", args->ResourceDimension, hr);
        triton_set_create_error(&dev->core, hr);
        return;
    }
    if (app_shared)
        npt_device_order_shared(dev->km.npt_device);

    D3D11_TEXTURE2D_DESC tex2d = {};
    if (is_shared) {
        CONVERT_DISPATCH(TEXTURE2D_DESC, D3D11DDIARG, D3D11, args, &tex2d);
        tex2d.BindFlags |= extra_bind;
        tex2d.MiscFlags |= extra_misc;
    }
    if (is_shared) {
        if (!triton_register_shared_blob(dev, r, r->core.resource, (UINT)tex2d.Usage,
                                         tex2d.BindFlags, tex2d.CPUAccessFlags,
                                         tex2d.MiscFlags, app_shared,
                                         r->core.format, NULL))
            TR_LOG("shared: registration failed; texture stays process-local");
    } else if (need_companion) {
        D3D11_TEXTURE2D_DESC cd = {};
        cd.Width            = r->core.width;
        cd.Height           = r->core.height;
        cd.MipLevels        = 1;
        cd.ArraySize        = 1;
        cd.Format           = r->core.format;
        cd.SampleDesc.Count = 1;
        cd.Usage            = D3D11_USAGE_DEFAULT;
        cd.BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        cd.MiscFlags        = D3D11_RESOURCE_MISC_SHARED;
        ID3D11Texture2D *comp = NULL;
        if (SUCCEEDED(ID3D11Device5_CreateTexture2D(dev->core.device, &cd, NULL, &comp)) &&
            comp) {
            r->km.present_companion = (ID3D11Resource *)comp;
            if (!triton_register_shared_blob(dev, r, r->km.present_companion,
                                             D3D11_USAGE_DEFAULT, cd.BindFlags, 0,
                                             cd.MiscFlags, FALSE, r->core.format,
                                             NULL)) {
                ID3D11Resource_Release(r->km.present_companion);
                r->km.present_companion = NULL;
            }
        }
        if (!r->km.present_companion)
            TR_LOG("shared: present companion failed; back buffer cannot present");
    }
}

/* Fill a back buffer's present companion from its first subresource: a
 * resolve for a multisampled back buffer, a copy of mip 0 / slice 0
 * otherwise. */
void
triton_resource_sync_present_companion(TRITON_DEVICE_CORE *dev, PTRITON_RESOURCE r)
{
    if (!r->km.present_companion || !r->core.resource)
        return;
    if (r->core.sample_desc.Count > 1)
        ID3D11DeviceContext4_ResolveSubresource(dev->context, r->km.present_companion, 0,
                                                r->core.resource, 0, r->core.format);
    else
        ID3D11DeviceContext4_CopySubresourceRegion(dev->context, r->km.present_companion,
                                                   0, 0, 0, 0, r->core.resource, 0,
                                                   NULL);
    /* The companion's allocation is the one the present names. */
    r->km.companion_written = TRUE;
    triton_mark_written(dev, &r->core);
}

void APIENTRY
triton_destroy_resource(D3D10DDI_HDEVICE device, D3D10DDI_HRESOURCE resource)
{
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)(resource.pDrvPrivate);
    if (!r) return;
    PTRITON_DEVICE dev = (PTRITON_DEVICE)(device.pDrvPrivate);

    /* Stop including this allocation in future flushes before releasing it.
     */
    triton_forget_written(&dev->core, &r->core);

    if (r->core.resource) {
        ID3D11Resource_Release(r->core.resource);
        r->core.resource = NULL;
    }
    if (r->km.present_companion) {
        ID3D11Resource_Release(r->km.present_companion);
        r->km.present_companion = NULL;
    }

    /* Exporter: the KM allocation owns the virtio blob; deallocating it
     * unrefs the host resource once every opener has closed. */
    if (r->km.alloc_minted) {
        /* The runtime frees allocations created with hResource by resource
         * handle and ignores HandleList. Rotation can move the texture and
         * allocation to another back buffer, whose handle may already be
         * invalid during teardown. Keep alloc_minted with the original
         * runtime resource and deallocate through its own handle. DXGI
         * destroys the complete rotated set, so each allocation is released
         * once. */
        struct wddm_bo bo = {
            .resource.d3d = (uintptr_t)r->core.rt_resource.handle,
            .allocation = r->km.km_allocation,
        };
        const NTSTATUS status = wddm_destroy_bo(dev->km.km.wddm, &bo);
        if (!NT_SUCCESS(status))
            TR_LOG("dealloc: allocations of resource %p: 0x%08lx",
                   (void *)r->core.rt_resource.handle, (unsigned long)status);
        r->km.alloc_minted = FALSE;
    }
    r->km.km_allocation = 0;

    /* Consumer: the open put the exporter's allocation on this runtime
     * device (DxgkDdiOpenAllocation, which attaches the blob to the
     * device's virtio context).  Close it by the runtime resource it was
     * opened as, so the attach and the creator's blob go when the last
     * opener lets go, not when this process exits.
     * D3DDDICB_DEALLOCATE: a non-NULL resource releases the resource's
     * associated allocations; NumAllocations and HandleList are ignored. */
    if (r->km.is_opened) {
        struct wddm_bo bo = {
            .resource.d3d = (uintptr_t)r->core.rt_resource.handle,
        };
        const NTSTATUS status = wddm_destroy_bo(dev->km.km.wddm, &bo);
        if (!NT_SUCCESS(status))
            TR_LOG("dealloc: opened resource %p: 0x%08lx",
                   (void *)r->core.rt_resource.handle, (unsigned long)status);
        r->km.is_opened = FALSE;
    }
}

/* Open the exporter's virtio resource ID from the private allocation data
 * returned by the runtime. The kernel driver populated that ID when creating
 * the shared allocation. */
void APIENTRY
triton_open_resource(D3D10DDI_HDEVICE device, const D3D10DDIARG_OPENRESOURCE *args,
                     D3D10DDI_HRESOURCE resource, D3D10DDI_HRTRESOURCE rt_resource)
{
    PTRITON_DEVICE   dev = (PTRITON_DEVICE)(device.pDrvPrivate);
    PTRITON_RESOURCE r   = (PTRITON_RESOURCE)(resource.pDrvPrivate);
    /* Cleared before any failure return: DestroyResource follows a failed
     * open too, and the runtime's memory for the resource holds whatever
     * was there before (a host texture, an allocation of another
     * resource's). */
    memset(r, 0, sizeof(*r));

    if (args->NumAllocations < 1 || !args->pOpenAllocationInfo) {
        TR_STUB("OpenResource: no allocation info");
        triton_set_create_error(&dev->core, E_NOTIMPL);
        return;
    }
    /* Two kinds of allocation can be opened as a texture: one Triton made
     * for a shared or presentable texture, whose private data describes it,
     * and a standard allocation of the kernel driver (a GDI redirection,
     * shadow or staging surface), which is a virgl 3D resource. */
    const void  *priv      = args->pOpenAllocationInfo[0].pPrivateDriverData;
    const UINT   priv_size = args->pOpenAllocationInfo[0].PrivateDriverDataSize;
    const VIRTIO_WDDM_CreateAllocation *k =
        (const VIRTIO_WDDM_CreateAllocation *)priv;
    const TRITON_ALLOC_PRIVATE *ap = (const TRITON_ALLOC_PRIVATE *)priv;

    struct triton_shared_texture_desc desc;
    memset(&desc, 0, sizeof(desc));
    /* A texture an app made to be shared: its keyed mutex, if it has one,
     * holds this device's kernel queues (as in triton_create_resource).  Not
     * a buffer made to be presented -- DWM opens every swap chain's --
     * nor a standard allocation of the kernel driver. */
    BOOL app_shared = FALSE;
    /* The virtio resource id: the kernel driver minted it when the
     * exporter's allocation bound the blob, and attached the resource to
     * this device's virtio context when the runtime opened the allocation
     * here, which is the context the Neptune transport of this device runs
     * on. */
    uint32_t res_id = 0;

    if (priv && priv_size >= sizeof(*ap) &&
        k->base.tag == VIRTIO_WDDM_ALLOCATE_BLOB_TAG &&
        ap->magic == TRITON_ALLOC_MAGIC && ap->size == sizeof(*ap)) {
        app_shared = (ap->flags & TRITON_ALLOC_APP_SHARED) != 0;
        desc.blob_id          = k->base.blob.id;
        desc.plane_count      = k->num_planes;
        desc.texture_layout   = ap->texture_layout;
        desc.modifier         = k->modifier;
        desc.allocation_size  = ap->export_size;
        for (UINT i = 0; i < k->num_planes && i < TRITON_SHARED_MAX_PLANES; i++) {
            desc.planes[i].offset = k->planes[i].offset;
            desc.planes[i].pitch  = k->planes[i].stride;
        }
        desc.width            = ap->width;
        desc.height           = ap->height;
        desc.mip_levels       = ap->mip_levels;
        desc.array_size       = ap->array_size;
        desc.format           = ap->format;
        desc.sample_count     = ap->sample_count;
        desc.usage            = ap->usage;
        desc.bind_flags       = ap->bind_flags;
        desc.cpu_access_flags = ap->cpu_access_flags;
        desc.misc_flags       = ap->misc_flags;
        /* Written into the private data by the kernel driver when it made
         * the allocation (DxgkDdiCreateAllocation), which is the private
         * data the runtime hands an opener; no exporter chooses it
         * (t12_open_foreign_texture). */
        res_id = k->res_id;
    } else if (priv && priv_size >= sizeof(*k) &&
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
            triton_set_create_error(&dev->core, E_NOTIMPL);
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
               priv_size);
        triton_set_create_error(&dev->core, E_NOTIMPL);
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
        triton_resource_core_init_opened(&r->core, &td, rt_resource);
    }
    r->core.host_mutable     = true;
    /* Consumer: km_allocation stays 0 (the exporter frees the blob's
     * allocation); this device's open of it is closed by resource at
     * DestroyResource once the open has succeeded (is_opened, set below). */

    if (!res_id) {
        TR_LOG("OpenResource: no resource id for allocation 0x%x",
               args->pOpenAllocationInfo[0].hAllocation);
        triton_set_create_error(&dev->core, E_FAIL);
        return;
    }

    void *imported = triton_shared_bridge_open_res(dev->core.device, res_id, &desc);
    if (!imported) {
        TR_LOG("shared: open res_id=%u failed", res_id);
        triton_set_create_error(&dev->core, E_FAIL);
        return;
    }
    r->core.resource = (ID3D11Resource *)imported;
    r->km.is_opened  = TRUE;
    if (app_shared)
        npt_device_order_shared(dev->km.npt_device);
    /* Residency is per device under WDDM 2.0: the creator's does not cover
     * this one. */
    triton_km_request_residency(&dev->km.km, args->pOpenAllocationInfo[0].hAllocation);
    TR_LOG_HOT("shared: consumer opened res_id=%u %ux%u", res_id,
               r->core.width, r->core.height);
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


/* WDDM 2.1 delegates shared surface publication to pfnReleaseResource. Gate
 * the producer's work before releasing the sync token on the present context.
 * Acquire the token on the consumer's ordering contexts so DWM cannot sample
 * a partially rendered surface. The runtime also uses this path for waits on
 * a shared fence. */

void APIENTRY
triton_acquire_resource(D3D10DDI_HDEVICE device, D3D10DDI_HRESOURCE resource, HANDLE h)
{
    PTRITON_DEVICE dev = (PTRITON_DEVICE)(device.pDrvPrivate);
    (void)resource;
    /* Apply the sync token to both the present and ordering contexts. The
     * former orders kernel packets. A signal from the latter releases
     * subsequent host GPU work. Leave transport queues free to service
     * synchronous calls.
     *
     * Release recorded work before acquiring the token. An earlier frame may
     * produce the very signal another device needs before it can release the
     * next frame. */
    if (dev && h && dev->km.km_context && dev->km.km_order_context) {
        npt_device_order_acquire(dev->km.npt_device);
        const struct wddm_exec_context_virtual ctx[2] = {
            { .d3d = (uintptr_t)dev->km.km_context },
            { .d3d = (uintptr_t)dev->km.km_order_context },
        };
        const NTSTATUS status =
            wddm_acquire_sync_token(dev->km.km.wddm, (uintptr_t)h, 2, ctx);
        npt_device_order_acquired(dev->km.npt_device);
        if (!NT_SUCCESS(status) && status != STATUS_NOT_SUPPORTED)
            TR_LOG("AcquireResource: sync token 0x%08lx", (unsigned long)status);
    }
}

void APIENTRY
triton_release_resource(D3D10DDI_HDEVICE device, D3D10DDI_HRESOURCE resource, HANDLE h)
{
    PTRITON_DEVICE dev = (PTRITON_DEVICE)(device.pDrvPrivate);
    (void)resource;
    if (!dev)
        return;
    /* Finish rendering to the shared surface before another device acquires
     * it. */
    if (FAILED(triton_present_sync(&dev->core)))
        triton_report_lost(dev);
    if (h && dev->km.km_context) {
        const struct wddm_exec_context_virtual ctx = {
            .d3d = (uintptr_t)dev->km.km_context,
        };
        const NTSTATUS status =
            wddm_release_sync_token(dev->km.km.wddm, (uintptr_t)h, 1, &ctx);
        if (!NT_SUCCESS(status) && status != STATUS_NOT_SUPPORTED)
            TR_LOG("ReleaseResource: sync token 0x%08lx", (unsigned long)status);
    }
}
