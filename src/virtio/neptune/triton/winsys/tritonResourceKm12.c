/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D12 DDI heaps + resources.  pfnCreateHeapAndResource triple-
 * dispatches to the inner device (CreateHeap / CreateCommittedResource /
 * CreatePlacedResource).  Residency DDIs are no-ops because the memory is
 * host-managed; presentable resources get a shared-blob KM allocation and
 * every other heap or committed resource a memory-less placeholder, so
 * runtime-serviced residency calls have an allocation to name.
 *
 * pfnCalcPrivate{,Opened}HeapAndResourceSizes return a 16-byte struct by
 * value, so their ABI passes a hidden return-buffer pointer ahead of the
 * declared arguments.  They must never be left to a generic stub.
 */

#include "tritonDevice12.h"
#include "tritonDdiMacros.h"
#include "tritonConvert12.h"
#include "triton_log.h"

/* ---------- sizes (STRUCT RETURN -- never stub) ---------- */

D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY
t12CalcPrivateHeapAndResourceSizes(D3D12DDI_HDEVICE hDevice,
                                   const D3D12DDIARG_CREATEHEAP_0001 *pHeap,
                                   const D3D12DDIARG_CREATERESOURCE_0003 *pRes)
{
    D3D12DDI_HEAP_AND_RESOURCE_SIZES s;
    (void)hDevice;
    s.Heap     = pHeap ? sizeof(TRITON12_HEAP)     : 0;
    s.Resource = pRes  ? sizeof(TRITON12_RESOURCE) : 0;
    /* Committed creates (both descs) still get heap private storage for
     * the implicit heap -- pfnMapHeap arrives on that handle. */
    if (!pHeap && pRes)
        s.Heap = 0;
    return s;
}

D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY
t12CalcPrivateOpenedHeapAndResourceSizes(D3D12DDI_HDEVICE hDevice,
                                         const D3D12DDIARG_OPENHEAP_0003 *pOpen)
{
    D3D12DDI_HEAP_AND_RESOURCE_SIZES s;
    (void)hDevice; (void)pOpen;
    s.Heap     = sizeof(TRITON12_HEAP);
    s.Resource = sizeof(TRITON12_RESOURCE);
    return s;
}

/* ---------- create / destroy ---------- */


/* Create the present-copy companion for a native simple-2D texture (a
 * render target at create, a plain texture at its first present): a second
 * committed resource with the same desc but the shared/display/
 * linear-export heap flags (so the host substitutes its linear shm surface
 * for it), whose blob then backs the KM allocation registered against the
 * GAME resource's runtime handle.  Its layout is always UNKNOWN: a
 * ROW_MAJOR texture is legal only on a cross-adapter heap.  The companion
 * is created in COMMON and its only writer is the present's CopyResource
 * (t12Present), which relies on implicit state promotion: the first copy
 * promotes it to COPY_DEST, and it stays there, since a texture written on
 * a direct queue does not decay back to COMMON. */
HRESULT
triton12CreateCompanion(PTRITON12_DEVICE p, PTRITON12_RESOURCE r,
                        const D3D12_HEAP_PROPERTIES *props,
                        const D3D12_RESOURCE_DESC *desc)
{
    const D3D12_HEAP_FLAGS hf =
        D3D12_HEAP_FLAG_ALLOW_DISPLAY | D3D12_HEAP_FLAG_SHARED |
        (D3D12_HEAP_FLAGS)0x40000000u;
    D3D12_RESOURCE_DESC cd = *desc;
    cd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    cd.SampleDesc.Count = 1;
    cd.SampleDesc.Quality = 0;
    HRESULT hr = ID3D12Device14_CreateCommittedResource(
        p->core.pDev, props, hf, &cd, D3D12_RESOURCE_STATE_COMMON, NULL,
        &IID_ID3D12Resource, (void **)&r->km.pCompanion);
    if (FAILED(hr) || !r->km.pCompanion) {
        TR_LOG("12.CreateCompanion: create FAILED 0x%08lx %llux%u fmt=%d",
               (unsigned long)hr, (unsigned long long)desc->Width,
               desc->Height, (int)desc->Format);
        r->km.pCompanion = NULL;
        return FAILED(hr) ? hr : E_FAIL;
    }
    if (!triton12RegisterSharedBlob(p, r, FALSE, r->km.pCompanion)) {
        ID3D12Resource_Release(r->km.pCompanion);
        r->km.pCompanion = NULL;
        return E_FAIL;
    }
    TR_LOG_HOT("12.CreateCompanion: %llux%u fmt=%d alloc=0x%x",
           (unsigned long long)desc->Width, desc->Height, (int)desc->Format,
           r->hKMAllocation);
    return S_OK;
}

static HRESULT APIENTRY
t12CreateHeapAndResourceCore(D3D12DDI_HDEVICE hDevice,
                         const D3D12DDIARG_CREATEHEAP_0001 *pHeapDesc,
                         D3D12DDI_HHEAP hHeap,
                         D3D12DDI_HRTRESOURCE hRTResource,
                         const D3D12DDIARG_CREATERESOURCE_0003 *pResDesc,
                         const D3D12DDI_CLEAR_VALUES *pClearValues,
                         D3D12DDI_HRESOURCE hResource,
                         const TRITON12_SHARE_REF *pShare)
{
    PTRITON12_DEVICE p = triton12Device(hDevice);
    PTRITON12_HEAP h = (PTRITON12_HEAP)hHeap.pDrvPrivate;
    PTRITON12_RESOURCE r = (PTRITON12_RESOURCE)hResource.pDrvPrivate;
    if (h) {
        memset(h, 0, sizeof(*h));
        h->km.Share = *pShare;
    }
    if (r) {
        memset(r, 0, sizeof(*r));
        if (pResDesc)
            r->core.Desc = *pResDesc;
        r->core.hRTResource = hRTResource;
        /* The allocations made for it below carry the key of this entry. */
        r->km.Share = *pShare;
    }

    /* Layout-compatible: DXGI_FORMAT + union{FLOAT[4], {FLOAT,UINT8}}. */
    const D3D12_CLEAR_VALUE *pClear = (const D3D12_CLEAR_VALUE *)pClearValues;

    if (pHeapDesc && pResDesc) {
        /* Committed resource: implicit heap + resource in one call. */
        D3D12_HEAP_PROPERTIES props;
        D3D12_RESOURCE_DESC desc;
        t12HeapProps(pHeapDesc, &props);
        t12ResourceDesc(pResDesc, &desc);
        t12ResourceLayout(&p->core, r ? &r->core : NULL, pResDesc, &props,
                          &desc);
        const BOOL primary = !!(pHeapDesc->Flags & D3D12DDI_HEAP_FLAG_PRIMARY);
        /* PRIMARY or RT texture.  COHERENT_SYSTEMWIDE (0x8) is NOT a
         * sharing flag: it marks CPU-coherent (UPLOAD/READBACK) memory
         * and rides along on every upload-heap committed create
         * (heapFlags 0xc), so treating it as shared would put SHARED|
         * ALLOW_DISPLAY on plain upload buffers, whose exports then
         * fail.  The rtTex term is required: windowed swapchain back
         * buffers carry no distinguishing DDI flag, and DXGI's
         * CreateSwapChainForHwnd needs their KM allocation to exist or
         * every swapchain create fails with 0x80070057.
         *
         * rtTex matches only what the share path can represent: the host
         * shares through IOSurface, which is one linear plane -- no volume,
         * no array slices, no mip chain, one sample.  A resource outside
         * that shape cannot be substituted (a view naming slice or level
         * > 0 has nothing to address, and the host refuses to share one),
         * and sharing it also stamps SHARED|
         * ALLOW_DISPLAY and the host's EXPORT_LINEAR_DMABUF onto a resource
         * that wants optimal tiling.  Swapchain back buffers, the only thing
         * this term must catch, always have the simple shape, and
         * t12CheckResourceAllocationHandle still registers a blob lazily for
         * anything that needs one later. */
        const BOOL rtTex =
            t12IsSimpleTexture2D(pResDesc) &&
            pResDesc->SampleDesc.Count <= 1 &&
            !!(pResDesc->Flags & D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET);
        const BOOL shared = primary || rtTex;
        /* Companion mode: an rtTex resource is created NATIVE -- optimally
         * tiled, never substituted with a linear shm impostor -- and the
         * KM allocation the swapchain machinery needs is carried by a
         * same-desc SHARED companion surface created beside it
         * (triton12CreateCompanion).  t12Present copies the frame into the
         * companion, so what DXGI/DWM consume is unchanged while the
         * game's ~hundreds of render targets per level load stay native.
         * Primaries (fullscreen scanout) keep the direct-shared shape: the
         * scanout consumes their allocation every frame, and their create
         * already means "this IS the displayed surface". */
        const BOOL companion = rtTex && !primary;
        D3D12_HEAP_FLAGS hf = D3D12_HEAP_FLAG_NONE;
        if (shared && !companion) {
            /* Presentable: SHARED so the host can CreateSharedHandle the
             * resource for the blob export, plus the host's private
             * EXPORT_LINEAR_DMABUF flag -- without it the native shared
             * descriptor build E_NOTIMPLs on OPTIMAL tiling. */
            hf = D3D12_HEAP_FLAG_ALLOW_DISPLAY | D3D12_HEAP_FLAG_SHARED |
                 (D3D12_HEAP_FLAGS)0x40000000u;
        }

        /* ByteSize is not trustworthy in either direction: the runtime's
         * implicit-heap creates leave it ~0, and real API CreateHeap does
         * not reliably carry the size either.  Passing it through builds
         * a UINT64_MAX host heap and kills the render worker.  The
         * covering buffer's Width is the one reliable size, since API
         * CreateHeap always arrives as a BUFFER of exactly the heap
         * size.  Route every
         * buffer create through heap+placed with a Width-derived size;
         * a committed buffer this way is just a dedicated heap, which
         * is what committed means. */
        const UINT64 hbytes = (desc.Width + 0xFFFFull) & ~0xFFFFull;
        const BOOL heapLike = desc.Width && desc.Width <= (64ull << 30);
        if (pResDesc->ResourceType == D3D12DDI_RT_BUFFER && !shared &&
            heapLike && r && h) {
            /* BUFFER + heap desc: this is how API CreateHeap arrives --
             * a covering whole-heap BUFFER rides along regardless of the
             * heap's ALLOW class, texture heaps included.  Build a real
             * inner heap + a placed buffer at 0 so later placed creates
             * (which reference THIS buffer via ReuseBufferGPUVA) can
             * alias into the same inner heap.  Committed buffers take the
             * same shape; a dedicated heap is what committed means.
             * The inner heap drops the tier-1 ALLOW segregation (host is
             * heap tier 2): placed textures must land in heaps whose
             * covering buffer lives there too. */
            D3D12_HEAP_DESC hd;
            memset(&hd, 0, sizeof(hd));
            hd.SizeInBytes = hbytes;
            hd.Properties = props;
            /* Alignment: only the two API-legal values pass through. */
            hd.Alignment = (pHeapDesc->Alignment == 0x10000ull ||
                            pHeapDesc->Alignment == 0x400000ull)
                               ? pHeapDesc->Alignment : 0;
            hd.Flags = D3D12_HEAP_FLAG_NONE;
            HRESULT hhr = ID3D12Device14_CreateHeap(
                p->core.pDev, &hd, &IID_ID3D12Heap, (void **)&h->core.pHeap);
            if (SUCCEEDED(hhr)) {
                hhr = ID3D12Device14_CreatePlacedResource(
                    p->core.pDev, h->core.pHeap, 0, &desc,
                    (D3D12_RESOURCE_STATES)pResDesc->InitialResourceState,
                    pClear, &IID_ID3D12Resource, (void **)&r->core.pResource);
                if (SUCCEEDED(hhr)) {
                    h->core.pResource = r->core.pResource;
                    h->core.Desc = hd;
                    r->core.pPlaceHeap = h->core.pHeap;
                    r->core.PlaceProps = hd.Properties;
                    TR_LOG_HOT("12.CreateHeapAndResource(heap+buf): heap=%p size=%llu "
                           "heapFlags=0x%x state=0x%x -> 0x%08lx", (void *)h,
                           (unsigned long long)hd.SizeInBytes,
                           (unsigned)pHeapDesc->Flags,
                           (unsigned)pResDesc->InitialResourceState,
                           (unsigned long)hhr);
                    return hhr;
                }
                ID3D12Heap_Release(h->core.pHeap);
                h->core.pHeap = NULL;
            }
            TR_LOG("12.CreateHeapAndResource(heap+buf): inner heap path "
                   "failed 0x%08lx; falling back to committed",
                   (unsigned long)hhr);
        }

        HRESULT hr = ID3D12Device14_CreateCommittedResource(
            p->core.pDev, &props, hf, &desc,
            (D3D12_RESOURCE_STATES)pResDesc->InitialResourceState,
            pClear, &IID_ID3D12Resource, (void **)&r->core.pResource);
        TR_LOG_HR(hr, "12.CreateHeapAndResource(committed): type=%d w=%llu fmt=%d "
               "state=0x%x heapFlags=0x%x heapBytes=0x%llx heapAlign=0x%llx "
               "resFlags=0x%x primary=%d shared=%d -> 0x%08lx",
               (int)pResDesc->ResourceType,
               (unsigned long long)pResDesc->Width, (int)pResDesc->Format,
               (unsigned)pResDesc->InitialResourceState,
               (unsigned)pHeapDesc->Flags,
               (unsigned long long)pHeapDesc->ByteSize,
               (unsigned long long)pHeapDesc->Alignment,
               (unsigned)pResDesc->Flags,
               primary, shared, (unsigned long)hr);
        if (SUCCEEDED(hr) && h) {
            /* pfnMapHeap arrives on the implicit heap's handle. */
            h->core.pResource = r->core.pResource;
        }
        if (SUCCEEDED(hr) && shared) {
            if (companion) {
                if (FAILED(triton12CreateCompanion(p, r, &props, &desc))) {
                    /* Companion build failed: fall back to an eager
                     * direct share so the swapchain still works -- the
                     * resource becomes an impostor, which renders. */
                    TR_LOG("12.CreateHeapAndResource: companion FAILED for "
                           "%llux%u fmt=%d; falling back to direct share",
                           (unsigned long long)desc.Width, desc.Height,
                           (int)desc.Format);
                    ID3D12Resource_Release(r->core.pResource);
                    r->core.pResource = NULL;
                    hf = D3D12_HEAP_FLAG_ALLOW_DISPLAY |
                         D3D12_HEAP_FLAG_SHARED |
                         (D3D12_HEAP_FLAGS)0x40000000u;
                    hr = ID3D12Device14_CreateCommittedResource(
                        p->core.pDev, &props, hf, &desc,
                        (D3D12_RESOURCE_STATES)pResDesc->InitialResourceState,
                        pClear, &IID_ID3D12Resource, (void **)&r->core.pResource);
                    if (h)
                        h->core.pResource = r->core.pResource;
                    if (SUCCEEDED(hr))
                        triton12RegisterSharedBlob(p, r, primary, NULL);
                }
            } else {
                triton12RegisterSharedBlob(p, r, primary, NULL);
            }
        }
        return hr;
    }

    if (pHeapDesc) {
        /* Standalone heap.  The same untrusted ByteSize and Alignment as
         * the heap+buffer shape above, with no covering buffer to size it
         * from: refuse a size that cannot be a heap rather than build one
         * on the host. */
        if (!h)
            return E_INVALIDARG;
        if (!pHeapDesc->ByteSize || pHeapDesc->ByteSize > (64ull << 30)) {
            TR_LOG("12.CreateHeapAndResource(heap): implausible size %llu "
                   "refused", (unsigned long long)pHeapDesc->ByteSize);
            return E_INVALIDARG;
        }
        D3D12_HEAP_DESC desc;
        memset(&desc, 0, sizeof(desc));
        desc.SizeInBytes = (pHeapDesc->ByteSize + 0xFFFFull) & ~0xFFFFull;
        t12HeapProps(pHeapDesc, &desc.Properties);
        desc.Alignment = (pHeapDesc->Alignment == 0x10000ull ||
                          pHeapDesc->Alignment == 0x400000ull)
                             ? pHeapDesc->Alignment : 0;
        CONVERT_INDIRECT(D3D12DDI_HEAP_FLAGS, D3D12_HEAP_FLAGS, &pHeapDesc->Flags,
                         &desc.Flags);
        HRESULT hr = ID3D12Device14_CreateHeap(
            p->core.pDev, &desc, &IID_ID3D12Heap, (void **)&h->core.pHeap);
        if (SUCCEEDED(hr))
            h->core.Desc = desc;
        TR_LOG_HR(hr, "12.CreateHeapAndResource(heap): heap=%p size=%llu flags=0x%x -> 0x%08lx",
               (void *)h, (unsigned long long)pHeapDesc->ByteSize,
               (unsigned)pHeapDesc->Flags, (unsigned long)hr);
        return hr;
    }

    if (pResDesc) {
        /* Placed resource.  The runtime passes no heap handle here
         * (hHeap is NULL); the placement arrives as
         * ReuseBufferGPUVA.BaseAddress.UMD = {the heap's covering
         * whole-heap BUFFER resource, byte offset}.  Resolve that buffer
         * to its inner heap and place for real, so aliasing semantics
         * and VA = heap base + offset both come from the host. */
        if (!r)
            return E_INVALIDARG;
        PTRITON12_RESOURCE base = (PTRITON12_RESOURCE)
            pResDesc->ReuseBufferGPUVA.BaseAddress.UMD.hResource.pDrvPrivate;
        const UINT64 off =
            pResDesc->ReuseBufferGPUVA.BaseAddress.UMD.Offset;
        /* A 64 KB tiled layout does not by itself mean a reserved
         * resource: a PLACED resource may ask for
         * 64KB_UNDEFINED_SWIZZLE too -- aliasing transient render
         * targets in one heap is the common case -- and it arrives with
         * the same NULL heap desc.  What separates them is the
         * placement base: a reserved resource has no heap behind it
         * (hResource NULL) and gets its memory only through
         * UpdateTileMappings; a placed one is backed by its heap and is
         * never mapped, so treating it as reserved leaves it unmapped
         * and reading zero. */
        const BOOL tiled =
            (pResDesc->Layout == D3D12DDI_TL_64KB_TILE_UNDEFINED_SWIZZLE ||
             pResDesc->Layout == D3D12DDI_TL_64KB_TILE_STANDARD_SWIZZLE) &&
            base == NULL;
        D3D12_RESOURCE_DESC desc;
        t12ResourceDesc(pResDesc, &desc);
        HRESULT hr;
        if (tiled && p->core.HostTiledTier >= 1) {
            /* Reserved (tiled) resource, host has sparse backing: forward
             * the reserved create as-is.  Only the tiles the app maps
             * (t12UpdateTileMappings -> host) get memory; unmapped tiles
             * read zero.  Host RAM is then the app's tile-pool budget
             * instead of the textures' virtual size. */
            D3D12_RESOURCE_DESC rdesc = desc;
            rdesc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
            hr = ID3D12Device14_CreateReservedResource(
                p->core.pDev, &rdesc,
                (D3D12_RESOURCE_STATES)pResDesc->InitialResourceState,
                pClear, &IID_ID3D12Resource, (void **)&r->core.pResource);
            if (SUCCEEDED(hr) && r->core.pResource) {
                r->core.TiledHost = TRUE;
                TR_LOG_HOT("12.CreateHeapAndResource(reserved): res=%p type=%d "
                       "w=%llu h=%u fmt=%d mips=%u arr=%u state=0x%x -> 0x%08lx",
                       (void *)r, (int)pResDesc->ResourceType,
                       (unsigned long long)pResDesc->Width,
                       (unsigned)pResDesc->Height, (int)pResDesc->Format,
                       (unsigned)pResDesc->MipLevels,
                       (unsigned)pResDesc->DepthOrArraySize,
                       (unsigned)pResDesc->InitialResourceState,
                       (unsigned long)hr);
                return hr;
            }
            TR_LOG("12.CreateHeapAndResource(reserved): host create failed "
                   "0x%08lx; committed-backing fallback", (unsigned long)hr);
            r->core.pResource = NULL;
        }
        if (tiled) {
            /* Reserved (tiled) resource: committed-backing shim.  The
             * whole resource is backed by a zero-initialized committed
             * allocation, so tier-2 semantics hold trivially
             * ("everything is mapped", unmapped reads never happen);
             * UpdateTileMappings/CopyTileMappings are queue-side no-ops
             * and CopyTiles becomes region copies.  Cost: full physical
             * backing up front -- the opposite of the feature's purpose,
             * and the only shape a host without sparse backing supports. */
            D3D12_HEAP_PROPERTIES props;
            memset(&props, 0, sizeof(props));
            props.Type = D3D12_HEAP_TYPE_DEFAULT;
            hr = ID3D12Device14_CreateCommittedResource(
                p->core.pDev, &props, D3D12_HEAP_FLAG_NONE, &desc,
                (D3D12_RESOURCE_STATES)pResDesc->InitialResourceState,
                pClear, &IID_ID3D12Resource, (void **)&r->core.pResource);
            TR_LOG_HR(hr, "12.CreateHeapAndResource(reserved->committed): res=%p type=%d "
                   "w=%llu h=%u fmt=%d mips=%u state=0x%x -> 0x%08lx",
                   (void *)r, (int)pResDesc->ResourceType,
                   (unsigned long long)pResDesc->Width,
                   (unsigned)pResDesc->Height, (int)pResDesc->Format,
                   (unsigned)pResDesc->MipLevels,
                   (unsigned)pResDesc->InitialResourceState,
                   (unsigned long)hr);
            return hr;
        }
        if (base && base->core.pPlaceHeap) {
            t12ResourceLayout(&p->core, r ? &r->core : NULL, pResDesc,
                              &base->core.PlaceProps, &desc);
            hr = ID3D12Device14_CreatePlacedResource(
                p->core.pDev, base->core.pPlaceHeap, off, &desc,
                (D3D12_RESOURCE_STATES)pResDesc->InitialResourceState,
                pClear, &IID_ID3D12Resource, (void **)&r->core.pResource);
            TR_LOG_HR(hr, "12.CreateHeapAndResource(placed): type=%d w=%llu fmt=%d "
                   "off=%llu state=0x%x -> 0x%08lx",
                   (int)pResDesc->ResourceType,
                   (unsigned long long)pResDesc->Width,
                   (int)pResDesc->Format, (unsigned long long)off,
                   (unsigned)pResDesc->InitialResourceState,
                   (unsigned long)hr);
            return hr;
        }
        /* No placeable backing (heap-only create, or an unexpected
         * runtime shape): committed fallback.  NEVER E_NOTIMPL here --
         * a failed create makes the runtime REMOVE THE DEVICE
         * with 0x887A0020. */
        D3D12_HEAP_PROPERTIES props;
        memset(&props, 0, sizeof(props));
        props.Type = D3D12_HEAP_TYPE_DEFAULT;
        hr = ID3D12Device14_CreateCommittedResource(
            p->core.pDev, &props, D3D12_HEAP_FLAG_NONE, &desc,
            (D3D12_RESOURCE_STATES)pResDesc->InitialResourceState,
            pClear, &IID_ID3D12Resource, (void **)&r->core.pResource);
        TR_LOG("12.CreateHeapAndResource(placed): NO BACKING (base=%p "
               "heap=%p off=%llu) -- committed fallback, aliasing LOST "
               "-> 0x%08lx",
               (void *)base, base ? (void *)base->core.pPlaceHeap : NULL,
               (unsigned long long)off, (unsigned long)hr);
        return hr;
    }

    return E_INVALIDARG;
}

/* Heaps and committed resources need a kernel allocation whether or not
 * they are presentable: ID3D12Device1::SetResidencyPriority is serviced
 * inside the D3D12 runtime, which returns E_INVALIDARG for an object that
 * owns none without consulting the driver.  Resources created here live on
 * the host, so only the presentable ones get an allocation from the
 * shared-blob export; every other heap-desc create gets the memory-less
 * placeholder.  Placed and reserved resources are left without one: they
 * own no allocation on any driver -- residency belongs to their heap. */
HRESULT APIENTRY
t12CreateHeapAndResource(D3D12DDI_HDEVICE hDevice,
                         const D3D12DDIARG_CREATEHEAP_0001 *pHeapDesc,
                         D3D12DDI_HHEAP hHeap,
                         D3D12DDI_HRTRESOURCE hRTResource,
                         const D3D12DDIARG_CREATERESOURCE_0003 *pResDesc,
                         const D3D12DDI_CLEAR_VALUES *pClearValues,
                         D3D12DDI_HRESOURCE hResource)
{
    PTRITON12_DEVICE p = triton12Device(hDevice);
    PTRITON12_RESOURCE r = (PTRITON12_RESOURCE)hResource.pDrvPrivate;
    PTRITON12_HEAP h = (PTRITON12_HEAP)hHeap.pDrvPrivate;
    /* What has a heap of its own has a kernel resource which can be shared
     * and opened again (tritonShare12.c); a placed resource has not. */
    TRITON12_SHARE_REF share = { 0, 0 };
    if (p && pHeapDesc)
        triton12ShareReserve(p, &share);

    const HRESULT hr = t12CreateHeapAndResourceCore(
        hDevice, pHeapDesc, hHeap, hRTResource, pResDesc, pClearValues,
        hResource, &share);
    if (FAILED(hr)) {
        triton12ShareRelease(p, &share);
        if (h)
            h->km.Share = share;
        if (r)
            r->km.Share = share;
        return hr;
    }
    /* A texture two command queues may use at once, made: from here on the
     * device's batches run one at a time (triton12SerialBatchesOn). */
    if (p && pResDesc && pResDesc->ResourceType != D3D12DDI_RT_BUFFER &&
        (pResDesc->Flags & D3D12DDI_RESOURCE_FLAG_0003_SIMULTANEOUS_ACCESS))
        triton12SerialBatchesOn(p);
    if (pHeapDesc) {
        if (p && r && r->core.pResource) {
            if (!r->km.hKMAllocation)
                triton12RegisterResidencyAlloc(p, r);
        } else if (p && h && h->core.pHeap && !h->km.hKMAllocation) {
            /* Heap-only create: no covering buffer rode along, so the
             * heap carries the placeholder itself. */
            h->km.hKMAllocation =
                triton12AllocResidencyOnly(p, hRTResource.handle, &h->km.Share);
            h->km.hRTAllocResource = hRTResource.handle;
        }
        triton12SharePublish(p, &share, h, r);
    }
    return hr;
}

VOID APIENTRY
t12DestroyHeapAndResource(D3D12DDI_HDEVICE hDevice, D3D12DDI_HHEAP hHeap,
                          D3D12DDI_HRESOURCE hResource)
{
    PTRITON12_DEVICE p = triton12Device(hDevice);
    PTRITON12_HEAP h = (PTRITON12_HEAP)hHeap.pDrvPrivate;
    PTRITON12_RESOURCE r = (PTRITON12_RESOURCE)hResource.pDrvPrivate;
    if (r && r->km.pCompanion) {
        ID3D12Resource_Release(r->km.pCompanion);
        r->km.pCompanion = NULL;
    }
    if (r && r->core.pResource) {
        ID3D12Resource_Release(r->core.pResource);
        r->core.pResource = NULL;
    }
    /* The KM allocation owns the virtio blob; deallocating it unrefs the
     * host resource once every opener has closed.  An opened resource's
     * allocation is the runtime's. */
    if (r && !r->km.OpenedAlloc)
        triton12DeallocateKM(p, r->core.hRTResource.handle, &r->km.hKMAllocation);
    /* A heap and its resource share one entry. */
    if (h && r)
        r->km.Share.Serial = 0;
    if (h)
        triton12ShareRelease(p, &h->km.Share);
    else if (r)
        triton12ShareRelease(p, &r->km.Share);
    if (h) {
        /* h->pResource is a borrow of r->pResource (committed) -- the
         * release above covers it. */
        if (h->core.pHeap) {
            ID3D12Heap_Release(h->core.pHeap);
            h->core.pHeap = NULL;
        }
        h->core.pResource = NULL;
        triton12DeallocateKM(p, h->km.hRTAllocResource, &h->km.hKMAllocation);
    }
}

/* ---------- residency: UMA no-ops ----------
 *
 * Deliberately not forwarded to the inner device.  The host memory is UMA and
 * host-managed, so residency is the host's to decide; the backend answers
 * MakeResident "Unsupported" and evicting frees nothing.  Reporting
 * synchronous success is both correct and cheaper. */

HRESULT APIENTRY
t12MakeResident(D3D12DDI_HDEVICE hDevice, D3D12DDIARG_MAKERESIDENT_0001 *pArgs)
{
    (void)hDevice; (void)pArgs;
    return S_OK; /* synchronous success: paging fence outputs unused */
}

HRESULT APIENTRY
t12Evict(D3D12DDI_HDEVICE hDevice, const D3D12DDIARG_EVICT *pArgs)
{
    (void)hDevice; (void)pArgs;
    return S_OK;
}

HRESULT APIENTRY
t12OfferResources(D3D12DDI_HDEVICE hDevice, const D3D12DDIARG_OFFERRESOURCES *pArgs)
{
    (void)hDevice; (void)pArgs;
    return S_OK;
}

HRESULT APIENTRY
t12ReclaimResources(D3D12DDI_HDEVICE hDevice,
                    D3D12DDIARG_RECLAIMRESOURCES_0001 *pArgs)
{
    (void)hDevice;
    if (pArgs && pArgs->pDiscarded) {
        for (UINT i = 0; i < pArgs->NumObjects; i++)
            pArgs->pDiscarded[i] = FALSE; /* content preserved */
    }
    return S_OK;
}

HRESULT APIENTRY
t12OpenHeapAndResource(D3D12DDI_HDEVICE hDevice,
                       const D3D12DDIARG_OPENHEAP_0003 *pOpen,
                       D3D12DDI_HHEAP hHeap, D3D12DDI_HRTRESOURCE hRTResource,
                       D3D12DDI_HRESOURCE hResource)
{
    PTRITON12_DEVICE p = triton12Device(hDevice);
    PTRITON12_HEAP h = (PTRITON12_HEAP)hHeap.pDrvPrivate;
    PTRITON12_RESOURCE r = (PTRITON12_RESOURCE)hResource.pDrvPrivate;
    if (!p || !h || !r)
        return E_INVALIDARG;
    memset(h, 0, sizeof(*h));
    memset(r, 0, sizeof(*r));
    r->core.hRTResource = hRTResource;

    /* A heap or resource of this device, opened on it again: the same host
     * objects.  Anything else would have to be imported on the host, which
     * can not be done yet; the runtime removes the device for any failure
     * here. */
    if (pOpen->NumAllocations < 1 || !pOpen->pOpenAllocationInfo ||
        !triton12ShareOpen(p, pOpen->pOpenAllocationInfo[0].pPrivateDriverData,
                           pOpen->pOpenAllocationInfo[0].PrivateDriverDataSize,
                           h, r)) {
        TR_LOG("12.OpenHeapAndResource: %u allocation(s), not shared from "
               "this device -- NOTIMPL", pOpen->NumAllocations);
        return E_NOTIMPL;
    }
    if (r->core.pResource) {
        r->km.hKMAllocation = pOpen->pOpenAllocationInfo[0].hAllocation;
        r->km.OpenedAlloc = TRUE;
    }
    return S_OK;
}


