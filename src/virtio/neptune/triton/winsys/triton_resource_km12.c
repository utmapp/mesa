/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Select CreateHeap, CreateCommittedResource or CreatePlacedResource from the
 * DDI arguments. Export presentable resources as shared blobs. Other heaps
 * and committed resources need kernel allocations for residency tracking even
 * when all memory lives on the host.
 *
 * The private size callbacks return a 16-byte structure by value. Their ABI
 * includes a hidden return pointer, so a generic stub cannot implement them.
 */

#include "triton_device12.h"
#include "triton_shared_bridge.h"
#include "triton_resource_npt.h"
#include "triton_ddi_macros.h"
#include "triton_convert12.h"
#include "triton_log.h"

/* Private sizes are returned by value and require the correct ABI. */

D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY
t12_calc_private_heap_and_resource_sizes_impl(D3D12DDI_HDEVICE device,
                                   const D3D12DDIARG_CREATEHEAP_0001 *heap,
                                   const D3D12DDIARG_CREATERESOURCE_0003 *res)
{
    D3D12DDI_HEAP_AND_RESOURCE_SIZES s;
    (void)device;
    s.Heap     = heap  ? sizeof(TRITON12_HEAP)     : 0;
    s.Resource = res   ? sizeof(TRITON12_RESOURCE) : 0;
    /* Committed creates (both descs) still get heap private storage for
     * the implicit heap -- pfnMapHeap arrives on that handle. */
    if (!heap && res)
        s.Heap = 0;
    return s;
}

D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY
t12_calc_private_opened_heap_and_resource_sizes_impl(D3D12DDI_HDEVICE device,
                                         const D3D12DDIARG_OPENHEAP_0003 *open)
{
    D3D12DDI_HEAP_AND_RESOURCE_SIZES s;
    (void)device; (void)open;
    s.Heap     = sizeof(TRITON12_HEAP);
    s.Resource = sizeof(TRITON12_RESOURCE);
    return s;
}

/* ---------- create / destroy ---------- */


/* Pair the native texture with a shared linear surface registered against the
 * application's runtime handle. Use UNKNOWN layout because ROW_MAJOR would
 * require a cross-adapter heap. The first copy promotes the companion from
 * COMMON to COPY_DEST. Writes on a direct queue leave it in that state. */
HRESULT
triton12_create_companion(PTRITON12_DEVICE p, PTRITON12_RESOURCE r,
                          const D3D12_HEAP_PROPERTIES *props,
                          const D3D12_RESOURCE_DESC *desc)
{
    const D3D12_HEAP_FLAGS hf = t12_npt_export_heap_flags();
    D3D12_RESOURCE_DESC cd = *desc;
    cd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    cd.SampleDesc.Count = 1;
    cd.SampleDesc.Quality = 0;
    HRESULT hr = ID3D12Device14_CreateCommittedResource(
        p->core.device, props, hf, &cd, D3D12_RESOURCE_STATE_COMMON, NULL,
        &IID_ID3D12Resource, (void **)&r->km.companion);
    if (FAILED(hr) || !r->km.companion) {
        TR_LOG("12.CreateCompanion: create FAILED 0x%08lx %llux%u fmt=%d",
               (unsigned long)hr, (unsigned long long)desc->Width,
               desc->Height, (int)desc->Format);
        r->km.companion = NULL;
        return FAILED(hr) ? hr : E_FAIL;
    }
    if (!triton12_register_shared_blob(p, r, FALSE, r->km.companion)) {
        ID3D12Resource_Release(r->km.companion);
        r->km.companion = NULL;
        return E_FAIL;
    }
    TR_LOG_HOT("12.CreateCompanion: %llux%u fmt=%d alloc=0x%x",
           (unsigned long long)desc->Width, desc->Height, (int)desc->Format,
           r->km.km_allocation);
    return S_OK;
}

static HRESULT APIENTRY
t12_create_heap_and_resource_core(D3D12DDI_HDEVICE device,
                         const D3D12DDIARG_CREATEHEAP_0001 *heap_desc,
                         D3D12DDI_HHEAP heap,
                         D3D12DDI_HRTRESOURCE rt_resource,
                         const D3D12DDIARG_CREATERESOURCE_0003 *res_desc,
                         const D3D12DDI_CLEAR_VALUES *clear_values,
                         D3D12DDI_HRESOURCE resource,
                         const TRITON12_SHARE_REF *share)
{
    PTRITON12_DEVICE p = triton12_device(device);
    PTRITON12_HEAP h = (PTRITON12_HEAP)heap.pDrvPrivate;
    PTRITON12_RESOURCE r = (PTRITON12_RESOURCE)resource.pDrvPrivate;
    if (h) {
        memset(h, 0, sizeof(*h));
        h->km.share = *share;
    }
    if (r) {
        memset(r, 0, sizeof(*r));
        if (res_desc)
            r->core.desc = *res_desc;
        r->core.rt_resource = rt_resource;
        /* Include this share key in allocation private data. */
        r->km.share = *share;
    }

    /* Layout-compatible: DXGI_FORMAT + union{FLOAT[4], {FLOAT,UINT8}}. */
    const D3D12_CLEAR_VALUE *clear = (const D3D12_CLEAR_VALUE *)clear_values;

    if (heap_desc && res_desc) {
        /* Committed resource: implicit heap + resource in one call. */
        D3D12_HEAP_PROPERTIES props;
        D3D12_RESOURCE_DESC desc;
        t12_heap_props(heap_desc, &props);
        t12_resource_desc(res_desc, &desc);
        t12_resource_layout(&p->core, r ? &r->core : NULL, res_desc, &props,
                            &desc);
        const BOOL primary = !!(heap_desc->Flags & D3D12DDI_HEAP_FLAG_PRIMARY);
        /* Windowed swapchain buffers arrive as ordinary render targets. DXGI
         * requires a kernel allocation during swapchain creation. Limit eager
         * export to shapes representable as one linear IOSurface plane, with
         * one mip, slice and sample. Other resources can request export later
         * through t12_check_resource_allocation_handle.
         *
         * COHERENT_SYSTEMWIDE marks CPU-coherent memory. Treating it as a
         * sharing request would try to export ordinary upload buffers. */
        const BOOL rt_tex =
            t12_is_simple_texture2d(res_desc) &&
            res_desc->SampleDesc.Count <= 1 &&
            !!(res_desc->Flags & D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET);
        const BOOL shared = primary || rt_tex;
        /* Render into an optimally tiled native texture. Keep a separate
         * shared companion for presentation. */
        const BOOL companion = rt_tex && !primary;
        D3D12_HEAP_FLAGS hf = D3D12_HEAP_FLAG_NONE;
        if (shared && !companion) {
            /* Request a host export for this presentable resource. */
            hf = t12_npt_export_heap_flags();
        }

        /* The runtime can leave ByteSize at UINT64_MAX even for a real heap.
         * Use the covering buffer's Width, which spans the heap. Give a
         * committed buffer a dedicated heap. */
        const UINT64 hbytes = (desc.Width + 0xFFFFull) & ~0xFFFFull;
        const BOOL heap_like = desc.Width && desc.Width <= (64ull << 30);
        if (res_desc->ResourceType == D3D12DDI_RT_BUFFER && !shared &&
            heap_like && r && h) {
            /* CreateHeap supplies a covering buffer even for texture heaps.
             * Place it at offset zero so ReuseBufferGPUVA can identify the
             * same host heap for aliases. The host must support tier 2 heaps
             * because this buffer can share a heap with textures. */
            D3D12_HEAP_DESC hd;
            memset(&hd, 0, sizeof(hd));
            hd.SizeInBytes = hbytes;
            hd.Properties = props;
            /* Alignment: only the two API-legal values pass through. */
            hd.Alignment = (heap_desc->Alignment == 0x10000ull ||
                            heap_desc->Alignment == 0x400000ull)
                               ? heap_desc->Alignment : 0;
            hd.Flags = D3D12_HEAP_FLAG_NONE;
            HRESULT hhr = ID3D12Device14_CreateHeap(
                p->core.device, &hd, &IID_ID3D12Heap, (void **)&h->core.heap);
            if (SUCCEEDED(hhr)) {
                hhr = ID3D12Device14_CreatePlacedResource(
                    p->core.device, h->core.heap, 0, &desc,
                    (D3D12_RESOURCE_STATES)res_desc->InitialResourceState,
                    clear, &IID_ID3D12Resource, (void **)&r->core.resource);
                if (SUCCEEDED(hhr)) {
                    h->core.resource = r->core.resource;
                    h->core.desc = hd;
                    r->core.place_heap = h->core.heap;
                    r->core.place_props = hd.Properties;
                    TR_LOG_HOT("12.CreateHeapAndResource(heap+buf): heap=%p size=%llu "
                           "heapFlags=0x%x state=0x%x -> 0x%08lx", (void *)h,
                           (unsigned long long)hd.SizeInBytes,
                           (unsigned)heap_desc->Flags,
                           (unsigned)res_desc->InitialResourceState,
                           (unsigned long)hhr);
                    return hhr;
                }
                ID3D12Heap_Release(h->core.heap);
                h->core.heap = NULL;
            }
            TR_LOG("12.CreateHeapAndResource(heap+buf): inner heap path "
                   "failed 0x%08lx; falling back to committed",
                   (unsigned long)hhr);
        }

        HRESULT hr = ID3D12Device14_CreateCommittedResource(
            p->core.device, &props, hf, &desc,
            (D3D12_RESOURCE_STATES)res_desc->InitialResourceState,
            clear, &IID_ID3D12Resource, (void **)&r->core.resource);
        TR_LOG_HR(hr, "12.CreateHeapAndResource(committed): type=%d w=%llu fmt=%d "
               "state=0x%x heapFlags=0x%x heapBytes=0x%llx heapAlign=0x%llx "
               "resFlags=0x%x primary=%d shared=%d -> 0x%08lx",
               (int)res_desc->ResourceType,
               (unsigned long long)res_desc->Width, (int)res_desc->Format,
               (unsigned)res_desc->InitialResourceState,
               (unsigned)heap_desc->Flags,
               (unsigned long long)heap_desc->ByteSize,
               (unsigned long long)heap_desc->Alignment,
               (unsigned)res_desc->Flags,
               primary, shared, (unsigned long)hr);
        if (SUCCEEDED(hr) && h) {
            /* pfnMapHeap arrives on the implicit heap's handle. */
            h->core.resource = r->core.resource;
        }
        if (SUCCEEDED(hr) && shared) {
            if (companion) {
                if (FAILED(triton12_create_companion(p, r, &props, &desc))) {
                    /* If companion creation fails, share the render target
                     * directly so DXGI can still create the swapchain. */
                    TR_LOG("12.CreateHeapAndResource: companion FAILED for "
                           "%llux%u fmt=%d; falling back to direct share",
                           (unsigned long long)desc.Width, desc.Height,
                           (int)desc.Format);
                    ID3D12Resource_Release(r->core.resource);
                    r->core.resource = NULL;
                    hf = t12_npt_export_heap_flags();
                    hr = ID3D12Device14_CreateCommittedResource(
                        p->core.device, &props, hf, &desc,
                        (D3D12_RESOURCE_STATES)res_desc->InitialResourceState,
                        clear, &IID_ID3D12Resource, (void **)&r->core.resource);
                    if (h)
                        h->core.resource = r->core.resource;
                    if (SUCCEEDED(hr))
                        triton12_register_shared_blob(p, r, primary, NULL);
                }
            } else {
                triton12_register_shared_blob(p, r, primary, NULL);
            }
        }
        return hr;
    }

    if (heap_desc) {
        /* Standalone heap without a covering buffer. Validate ByteSize and
         * Alignment before forwarding them. */
        if (!h)
            return E_INVALIDARG;
        if (!heap_desc->ByteSize || heap_desc->ByteSize > (64ull << 30)) {
            TR_LOG("12.CreateHeapAndResource(heap): implausible size %llu "
                   "refused", (unsigned long long)heap_desc->ByteSize);
            return E_INVALIDARG;
        }
        D3D12_HEAP_DESC desc;
        memset(&desc, 0, sizeof(desc));
        desc.SizeInBytes = (heap_desc->ByteSize + 0xFFFFull) & ~0xFFFFull;
        t12_heap_props(heap_desc, &desc.Properties);
        desc.Alignment = (heap_desc->Alignment == 0x10000ull ||
                          heap_desc->Alignment == 0x400000ull)
                             ? heap_desc->Alignment : 0;
        CONVERT_INDIRECT(D3D12DDI_HEAP_FLAGS, D3D12_HEAP_FLAGS, &heap_desc->Flags,
                         &desc.Flags);
        HRESULT hr = ID3D12Device14_CreateHeap(
            p->core.device, &desc, &IID_ID3D12Heap, (void **)&h->core.heap);
        if (SUCCEEDED(hr))
            h->core.desc = desc;
        TR_LOG_HR(hr, "12.CreateHeapAndResource(heap): heap=%p size=%llu flags=0x%x -> 0x%08lx",
               (void *)h, (unsigned long long)heap_desc->ByteSize,
               (unsigned)heap_desc->Flags, (unsigned long)hr);
        return hr;
    }

    if (res_desc) {
        /* A placed create passes the covering buffer and byte offset in
         * ReuseBufferGPUVA.BaseAddress.UMD. Resolve the host heap through
         * that buffer to preserve aliasing and the GPU address. */
        if (!r)
            return E_INVALIDARG;
        PTRITON12_RESOURCE base = (PTRITON12_RESOURCE)
            res_desc->ReuseBufferGPUVA.BaseAddress.UMD.hResource.pDrvPrivate;
        const UINT64 off =
            res_desc->ReuseBufferGPUVA.BaseAddress.UMD.Offset;
        /* Both placed and reserved resources can specify
         * 64KB_UNDEFINED_SWIZZLE with no heap description. Check the
         * placement base. Only a reserved resource lacks backing and receives
         * it through UpdateTileMappings. Treating a placed resource as
         * reserved would leave it unmapped. The layout does not identify a
         * reserved buffer, because every buffer is row-major. */
        const BOOL tiled =
            base == NULL &&
            (res_desc->ResourceType == D3D12DDI_RT_BUFFER ||
             res_desc->Layout == D3D12DDI_TL_64KB_TILE_UNDEFINED_SWIZZLE ||
             res_desc->Layout == D3D12DDI_TL_64KB_TILE_STANDARD_SWIZZLE);
        D3D12_RESOURCE_DESC desc;
        t12_resource_desc(res_desc, &desc);
        HRESULT hr;
        if (tiled && p->core.host_tiled_tier >= 1) {
            /* Use native sparse storage when available. The application maps
             * tiles on demand. */
            D3D12_RESOURCE_DESC rdesc = desc;
            if (rdesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
                rdesc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
            hr = ID3D12Device14_CreateReservedResource(
                p->core.device, &rdesc,
                (D3D12_RESOURCE_STATES)res_desc->InitialResourceState,
                clear, &IID_ID3D12Resource, (void **)&r->core.resource);
            if (SUCCEEDED(hr) && r->core.resource) {
                r->core.tiled_host = TRUE;
                TR_LOG_HOT("12.CreateHeapAndResource(reserved): res=%p type=%d "
                       "w=%llu h=%u fmt=%d mips=%u arr=%u state=0x%x -> 0x%08lx",
                       (void *)r, (int)res_desc->ResourceType,
                       (unsigned long long)res_desc->Width,
                       (unsigned)res_desc->Height, (int)res_desc->Format,
                       (unsigned)res_desc->MipLevels,
                       (unsigned)res_desc->DepthOrArraySize,
                       (unsigned)res_desc->InitialResourceState,
                       (unsigned long)hr);
                return hr;
            }
            TR_LOG("12.CreateHeapAndResource(reserved): host create failed "
                   "0x%08lx, using committed storage", (unsigned long)hr);
            r->core.resource = NULL;
        }
        if (tiled) {
            /* On hosts without sparse storage, allocate the entire resource
             * up front. UpdateTileMappings and CopyTileMappings have no
             * effect. CopyTiles uses region copies. This fallback cannot
             * reproduce unmapping or tile aliasing. */
            D3D12_HEAP_PROPERTIES props;
            memset(&props, 0, sizeof(props));
            props.Type = D3D12_HEAP_TYPE_DEFAULT;
            hr = ID3D12Device14_CreateCommittedResource(
                p->core.device, &props, D3D12_HEAP_FLAG_NONE, &desc,
                (D3D12_RESOURCE_STATES)res_desc->InitialResourceState,
                clear, &IID_ID3D12Resource, (void **)&r->core.resource);
            TR_LOG_HR(hr, "12.CreateHeapAndResource(reserved->committed): res=%p type=%d "
                   "w=%llu h=%u fmt=%d mips=%u state=0x%x -> 0x%08lx",
                   (void *)r, (int)res_desc->ResourceType,
                   (unsigned long long)res_desc->Width,
                   (unsigned)res_desc->Height, (int)res_desc->Format,
                   (unsigned)res_desc->MipLevels,
                   (unsigned)res_desc->InitialResourceState,
                   (unsigned long)hr);
            return hr;
        }
        if (base && base->core.place_heap) {
            t12_resource_layout(&p->core, r ? &r->core : NULL, res_desc,
                                &base->core.place_props, &desc);
            hr = ID3D12Device14_CreatePlacedResource(
                p->core.device, base->core.place_heap, off, &desc,
                (D3D12_RESOURCE_STATES)res_desc->InitialResourceState,
                clear, &IID_ID3D12Resource, (void **)&r->core.resource);
            TR_LOG_HR(hr, "12.CreateHeapAndResource(placed): type=%d w=%llu fmt=%d "
                   "off=%llu state=0x%x -> 0x%08lx",
                   (int)res_desc->ResourceType,
                   (unsigned long long)res_desc->Width,
                   (int)res_desc->Format, (unsigned long long)off,
                   (unsigned)res_desc->InitialResourceState,
                   (unsigned long)hr);
            return hr;
        }
        /* Use committed storage when placement is unavailable. The runtime
         * treats E_NOTIMPL here as device removal. */
        D3D12_HEAP_PROPERTIES props;
        memset(&props, 0, sizeof(props));
        props.Type = D3D12_HEAP_TYPE_DEFAULT;
        hr = ID3D12Device14_CreateCommittedResource(
            p->core.device, &props, D3D12_HEAP_FLAG_NONE, &desc,
            (D3D12_RESOURCE_STATES)res_desc->InitialResourceState,
            clear, &IID_ID3D12Resource, (void **)&r->core.resource);
        TR_LOG("12.CreateHeapAndResource(placed): NO BACKING (base=%p "
               "heap=%p off=%llu) -- committed fallback, aliasing LOST "
               "-> 0x%08lx",
               (void *)base, base ? (void *)base->core.place_heap : NULL,
               (unsigned long long)off, (unsigned long)hr);
        return hr;
    }

    return E_INVALIDARG;
}

/* SetResidencyPriority rejects heaps and committed resources without a kernel
 * allocation before calling the driver. Use the exported blob for presentable
 * resources and a storage-free placeholder for the others. Placed and
 * reserved resources have no independent allocation. */
HRESULT APIENTRY
t12_create_heap_and_resource_impl(D3D12DDI_HDEVICE device,
                         const D3D12DDIARG_CREATEHEAP_0001 *heap_desc,
                         D3D12DDI_HHEAP heap_handle,
                         D3D12DDI_HRTRESOURCE rt_resource,
                         const D3D12DDIARG_CREATERESOURCE_0003 *res_desc,
                         const D3D12DDI_CLEAR_VALUES *clear_values,
                         D3D12DDI_HRESOURCE resource)
{
    PTRITON12_DEVICE p = triton12_device(device);
    PTRITON12_RESOURCE r = (PTRITON12_RESOURCE)resource.pDrvPrivate;
    PTRITON12_HEAP h = (PTRITON12_HEAP)heap_handle.pDrvPrivate;
    /* Only heaps and committed resources have independent kernel resources to
     * share. */
    TRITON12_SHARE_REF share = { 0, 0 };
    if (p && heap_desc)
        triton12_share_reserve(p, &share);

    const HRESULT hr = t12_create_heap_and_resource_core(
        device, heap_desc, heap_handle, rt_resource, res_desc, clear_values,
        resource, &share);
    if (FAILED(hr)) {
        triton12_share_release(p, &share);
        if (h)
            h->km.share = share;
        if (r)
            r->km.share = share;
        return hr;
    }
    /* Serialize subsequent batches across queues for simultaneous access. */
    if (p && res_desc && res_desc->ResourceType != D3D12DDI_RT_BUFFER &&
        (res_desc->Flags & D3D12DDI_RESOURCE_FLAG_0003_SIMULTANEOUS_ACCESS))
        triton12_serial_batches_on(p);
    if (heap_desc) {
        if (p && r && r->core.resource) {
            if (!r->km.km_allocation)
                triton12_register_residency_alloc(p, r);
        } else if (p && h && h->core.heap && !h->km.km_allocation) {
            /* A standalone heap owns its residency placeholder directly. */
            h->km.km_allocation =
                triton12_alloc_residency_only(p, rt_resource.handle, &h->km.share);
            h->km.rt_alloc_resource = rt_resource.handle;
        }
        triton12_share_publish(p, &share, h, r);
    }
    return hr;
}

VOID APIENTRY
t12_destroy_heap_and_resource(D3D12DDI_HDEVICE device, D3D12DDI_HHEAP heap,
                              D3D12DDI_HRESOURCE resource)
{
    PTRITON12_DEVICE p = triton12_device(device);
    PTRITON12_HEAP h = (PTRITON12_HEAP)heap.pDrvPrivate;
    PTRITON12_RESOURCE r = (PTRITON12_RESOURCE)resource.pDrvPrivate;
    if (p)
        triton12_settle_ungated(&p->core);
    if (r && r->km.companion) {
        ID3D12Resource_Release(r->km.companion);
        r->km.companion = NULL;
    }
    if (r)
        t12_shadow_resource_gone(&p->core, &r->core);
    if (r && r->core.resource) {
        ID3D12Resource_Release(r->core.resource);
        r->core.resource = NULL;
    }
    /* The KM allocation owns the virtio blob; deallocating it unrefs the
     * host resource once every opener has closed.  An opened resource's
     * allocation is the runtime's. */
    if (r && !r->km.opened_alloc)
        triton12_deallocate_km(p, r->core.rt_resource.handle, &r->km.km_allocation);
    /* A heap and its resource share one entry. */
    if (h && r)
        r->km.share.serial = 0;
    if (h)
        triton12_share_release(p, &h->km.share);
    else if (r)
        triton12_share_release(p, &r->km.share);
    if (h) {
        /* The committed heap borrows r->resource. The resource release above
         * drops the reference. */
        if (h->core.heap) {
            ID3D12Heap_Release(h->core.heap);
            h->core.heap = NULL;
        }
        h->core.resource = NULL;
        triton12_deallocate_km(p, h->km.rt_alloc_resource, &h->km.km_allocation);
    }
}

/* The host manages residency on unified memory. Complete these requests
 * synchronously. Eviction here would release no host storage. */

HRESULT APIENTRY
t12_make_resident(D3D12DDI_HDEVICE device, D3D12DDIARG_MAKERESIDENT_0001 *args)
{
    (void)device; (void)args;
    return S_OK; /* synchronous success: paging fence outputs unused */
}

HRESULT APIENTRY
t12_evict(D3D12DDI_HDEVICE device, const D3D12DDIARG_EVICT *args)
{
    (void)device; (void)args;
    return S_OK;
}

HRESULT APIENTRY
t12_offer_resources(D3D12DDI_HDEVICE device, const D3D12DDIARG_OFFERRESOURCES *args)
{
    (void)device; (void)args;
    return S_OK;
}

HRESULT APIENTRY
t12_reclaim_resources(D3D12DDI_HDEVICE device,
                      D3D12DDIARG_RECLAIMRESOURCES_0001 *args)
{
    (void)device;
    if (args && args->pDiscarded) {
        for (UINT i = 0; i < args->NumObjects; i++)
            args->pDiscarded[i] = FALSE; /* content preserved */
    }
    return S_OK;
}

/* Open another device's exported texture by the resource ID the KMD stored in
 * the allocation's private data. The exporter replaces its placeholder before
 * creating the shared handle. */
static BOOL
t12_open_foreign_texture(PTRITON12_DEVICE p, const D3D12DDIARG_OPENHEAP_0003 *open,
                         PTRITON12_HEAP h, PTRITON12_RESOURCE r)
{
    const D3DDDI_OPENALLOCATIONINFO *oa = &open->pOpenAllocationInfo[0];
    const void *priv = oa->pPrivateDriverData;
    const UINT priv_size = oa->PrivateDriverDataSize;
    const VIRTIO_WDDM_CreateAllocation *k = (const VIRTIO_WDDM_CreateAllocation *)priv;
    const TRITON_ALLOC_PRIVATE *ap = (const TRITON_ALLOC_PRIVATE *)priv;
    if (!priv || priv_size < sizeof(*ap) || k->base.tag != VIRTIO_WDDM_ALLOCATE_BLOB_TAG ||
        ap->magic != TRITON_ALLOC_MAGIC || ap->size != sizeof(*ap))
        return FALSE;

    struct triton_shared_texture_desc desc;
    memset(&desc, 0, sizeof(desc));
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

    /* The resource id is the one the kernel driver wrote into the private
     * data when it made the exporter's allocation (DxgkDdiCreateAllocation),
     * which is the private data the runtime hands an opener; it attached the
     * resource to this device's virtio context when the runtime opened the
     * allocation here.
     *
     * No exporter chooses it.  The kernel driver writes it, after the
     * allocation is made, into the private data of every allocation it
     * makes, whatever that held: Adapter::allocate_full (virtio-drivers-
     * windows-rs) refuses any tag but the blob and 3D ones and more than
     * one allocation, so no allocation exists without it -- the runtime's,
     * the kernel's standard allocations and one a process makes itself
     * with D3DKMTCreateAllocation alike.  What dxgkrnl keeps and hands an
     * opener is that private data as the kernel driver left it: exporters
     * pass 0 (triton_npt_fill_shared_alloc), and every open sampled read a
     * nonzero id.  Nothing changes an allocation's private data once it
     * is made. */
    const uint32_t res_id = k->res_id;
    if (!res_id) {
        TR_LOG("12.OpenHeapAndResource: no resource id for allocation 0x%x",
               oa->hAllocation);
        return FALSE;
    }
    ID3D12Resource *res = triton_shared_bridge_open_res12(p->core.device, res_id, &desc);
    if (!res) {
        TR_LOG("12.OpenHeapAndResource: the host did not open resource %u (%ux%u "
               "format %u)", res_id, ap->width, ap->height, ap->format);
        return FALSE;
    }

    r->core.resource = res;
    r->core.desc.ResourceType = D3D12DDI_RT_TEXTURE2D;
    r->core.desc.Width = ap->width;
    r->core.desc.Height = ap->height;
    r->core.desc.DepthOrArraySize = (UINT16)(ap->array_size ? ap->array_size : 1);
    r->core.desc.MipLevels = (UINT16)(ap->mip_levels ? ap->mip_levels : 1);
    r->core.desc.Format = (DXGI_FORMAT)ap->format;
    r->core.desc.SampleDesc.Count = ap->sample_count ? ap->sample_count : 1;
    r->core.desc.Layout = D3D12DDI_TL_UNDEFINED;
    r->core.desc.Flags =
        ((ap->bind_flags & D3D11_BIND_RENDER_TARGET) ? D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET : 0) |
        ((ap->bind_flags & D3D11_BIND_SHADER_RESOURCE) ? D3D12DDI_RESOURCE_FLAG_0003_SHADER_RESOURCE : 0) |
        ((ap->bind_flags & D3D11_BIND_UNORDERED_ACCESS) ? D3D12DDI_RESOURCE_FLAG_0022_UNORDERED_ACCESS : 0) |
        D3D12DDI_RESOURCE_FLAG_0003_SIMULTANEOUS_ACCESS;
    r->core.desc.InitialResourceState = open->InitialResourceState;
    /* pfnMapHeap arrives on the heap's handle. */
    h->core.resource = r->core.resource;
    /* Residency is per device: the exporter's does not cover this one. */
    triton_km_request_residency(&p->km.km, oa->hAllocation);
    /* Serialize batches for a texture opened with simultaneous access, just
     * as for a newly created texture. */
    triton12_serial_batches_on(p);
    TR_LOG("12.OpenHeapAndResource: opened resource %u of another device (%ux%u "
           "format %u)", res_id, ap->width, ap->height, ap->format);
    /* An exported render target can refer to its presentation companion. The
     * opener then sees the last presented frame and writes only to the
     * companion. The original render target remains private to its device. */
    return TRUE;
}

HRESULT APIENTRY
t12_open_heap_and_resource_impl(D3D12DDI_HDEVICE device,
                       const D3D12DDIARG_OPENHEAP_0003 *open,
                       D3D12DDI_HHEAP heap, D3D12DDI_HRTRESOURCE rt_resource,
                       D3D12DDI_HRESOURCE resource)
{
    PTRITON12_DEVICE p = triton12_device(device);
    PTRITON12_HEAP h = (PTRITON12_HEAP)heap.pDrvPrivate;
    PTRITON12_RESOURCE r = (PTRITON12_RESOURCE)resource.pDrvPrivate;
    if (!p || !h || !r)
        return E_INVALIDARG;
    memset(h, 0, sizeof(*h));
    memset(r, 0, sizeof(*r));
    r->core.rt_resource = rt_resource;

    /* Reuse host objects for local opens. Cross-device opens support exported
     * textures only. The runtime treats an open failure as device removal. */
    if (open->NumAllocations < 1 || !open->pOpenAllocationInfo ||
        (!triton12_share_open(p, open->pOpenAllocationInfo[0].pPrivateDriverData,
                              open->pOpenAllocationInfo[0].PrivateDriverDataSize,
                              h, r) &&
         !t12_open_foreign_texture(p, open, h, r))) {
        TR_LOG("12.OpenHeapAndResource: %u allocation(s), neither shared from "
               "this device nor a texture of another -- NOTIMPL",
               open->NumAllocations);
        return E_NOTIMPL;
    }
    if (r->core.resource) {
        r->km.km_allocation = open->pOpenAllocationInfo[0].hAllocation;
        r->km.opened_alloc = TRUE;
    }
    return S_OK;
}
