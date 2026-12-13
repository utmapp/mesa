/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The API's descriptions of the heaps and resources the D3D12 DDI describes,
 * and what the runtime asks about a resource: its allocation size, its
 * subresources' placement, its mip packing; mapping a heap.
 */

#include "triton12.h"
#include "tritonDdiMacros.h"
#include "tritonConvert12.h"
#include "triton_log.h"

/* ---------- DDI -> API translation helpers ---------- */

/* A heap's properties (generated, gen/triton_ddi_gen.py); zeroed first,
 * padding included. */
void
t12HeapProps(const D3D12DDIARG_CREATEHEAP_0001 *pH,
             D3D12_HEAP_PROPERTIES *pProps)
{
    memset(pProps, 0, sizeof(*pProps));
    CONVERT_DISPATCH(HEAP_PROPERTIES, D3D12DDIARG, D3D12, pH, pProps);
}

/* The DDI says which kinds of resource a heap may hold and the API which it
 * may not, so no flag of one is a flag of the other: by hand. */
void
convert_D3D12DDI_HEAP_FLAGS_D3D12_HEAP_FLAGS(const D3D12DDI_HEAP_FLAGS *in,
                                             D3D12_HEAP_FLAGS *out)
{
    D3D12_HEAP_FLAGS f = D3D12_HEAP_FLAG_NONE;
    const BOOL bufs    = !!(*in & D3D12DDI_HEAP_FLAG_BUFFERS);
    const BOOL rtds    = !!(*in & D3D12DDI_HEAP_FLAG_RT_DS_TEXTURES);
    const BOOL nonrtds = !!(*in & D3D12DDI_HEAP_FLAG_NON_RT_DS_TEXTURES);
    if (bufs || rtds || nonrtds) {
        if (!bufs)    f |= D3D12_HEAP_FLAG_DENY_BUFFERS;
        if (!rtds)    f |= D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES;
        if (!nonrtds) f |= D3D12_HEAP_FLAG_DENY_NON_RT_DS_TEXTURES;
    }
    if (*in & D3D12DDI_HEAP_FLAG_PRIMARY)
        f |= D3D12_HEAP_FLAG_ALLOW_DISPLAY;
    *out = f;
}

/* The API's description of a resource (the conversion is generated,
 * gen/triton_ddi_gen.py).  Zeroed first, its padding with it: the memos
 * below compare descriptions byte for byte. */
void
t12ResourceDesc(const D3D12DDIARG_CREATERESOURCE_0003 *pR,
                D3D12_RESOURCE_DESC *pDesc)
{
    memset(pDesc, 0, sizeof(*pDesc));
    CONVERT_DISPATCH(RESOURCE_DESC, D3D12DDIARG, D3D12, pR, pDesc);
}

/* ---------- tiled resources: mip packing ---------- */

/* Extent of mip `level`, floored at one texel. */
static UINT64
t12MipExtent(UINT64 base, UINT level)
{
    const UINT64 v = base >> level;
    return v ? v : 1;
}

/* pfnGetMipPacking: which trailing mips of a tiled resource share one
 * tile run, and how many tiles that run costs.  A mip at least one tile
 * wide and one tile tall is "standard" and owns whole tiles; everything
 * below that is packed together, because a tile is the smallest unit
 * either side can map.  Reporting the tail as packed lets the runtime
 * address it as one region -- per-mip addressing of a sub-tile mip is
 * not something the host's sparse translation can honour, and it charges
 * a whole tile per mip for a tail that fits in one.
 *
 * D3D12 defines packed mips per array slice, so the count is not scaled
 * by the array size; a volume texture's packed run does repeat per depth
 * slice. */
VOID APIENTRY
triton12GetMipPacking(D3D12DDI_HDEVICE hDevice, D3D12DDI_HRESOURCE hRes,
                      UINT *pNumPackedMips, UINT *pNumTilesForPackedMips)
{
    PTRITON12_RESOURCE r = (PTRITON12_RESOURCE)hRes.pDrvPrivate;
    (void)hDevice;
    UINT packed = 0, tiles = 0;
    if (r && r->core.Desc.ResourceType != D3D12DDI_RT_BUFFER) {
        TRITON12_TILE_SHAPE tile;
        t12TileShape((DXGI_FORMAT)r->core.Desc.Format, &tile);
        const UINT mips = r->core.Desc.MipLevels ? r->core.Desc.MipLevels : 1;

        UINT standard = 0;
        while (standard < mips &&
               t12MipExtent(r->core.Desc.Width, standard) >= tile.TexelW &&
               t12MipExtent(r->core.Desc.Height, standard) >= tile.TexelH)
            standard++;
        packed = mips - standard;

        if (packed) {
            UINT64 bytes = 0;
            for (UINT m = standard; m < mips; m++) {
                const UINT64 w = t12MipExtent(r->core.Desc.Width, m);
                const UINT64 h = t12MipExtent(r->core.Desc.Height, m);
                bytes += ((w + tile.BlockEdge - 1) / tile.BlockEdge) *
                         ((h + tile.BlockEdge - 1) / tile.BlockEdge) *
                         tile.ElemBytes;
            }
            const UINT64 tileBytes = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
            tiles = (UINT)((bytes + tileBytes - 1) / tileBytes);
            if (!tiles)
                tiles = 1;
            if (r->core.Desc.ResourceType == D3D12DDI_RT_TEXTURE3D)
                tiles *= r->core.Desc.DepthOrArraySize ? r->core.Desc.DepthOrArraySize : 1;
        }
    }
    if (pNumPackedMips) *pNumPackedMips = packed;
    if (pNumTilesForPackedMips) *pNumTilesForPackedMips = tiles;
    TR_LOG_HOT("12.GetMipPacking: res=%p mips=%u -> packed=%u tiles=%u",
               (void *)r, r ? (unsigned)r->Desc.MipLevels : 0u, packed, tiles);
}

/* ---------- map ---------- */

HRESULT APIENTRY
t12MapHeap(D3D12DDI_HDEVICE hDevice, D3D12DDI_HHEAP hHeap, VOID **ppData)
{
    PTRITON12_HEAP h = (PTRITON12_HEAP)hHeap.pDrvPrivate;
    (void)hDevice;
    if (!ppData)
        return E_INVALIDARG;
    *ppData = NULL;
    if (h && h->core.pResource) {
        /* Committed resource's implicit heap: map the whole resource
         * (engages the shmem zero-wire Map path of npt_d3d12_heap.c). */
        return ID3D12Resource_Map(h->core.pResource, 0, NULL, ppData);
    }
    TR_LOG("12.MapHeap: standalone heap -- NOTIMPL");
    return E_NOTIMPL;
}

VOID APIENTRY
t12UnmapHeap(D3D12DDI_HDEVICE hDevice, D3D12DDI_HHEAP hHeap)
{
    PTRITON12_HEAP h = (PTRITON12_HEAP)hHeap.pDrvPrivate;
    (void)hDevice;
    if (h && h->core.pResource)
        ID3D12Resource_Unmap(h->core.pResource, 0, NULL);
}

/* ---------- allocation info ---------- */

/* Host-info memo.  t12CheckResourceAllocationInfo and
 * t12CheckSubresourceInfo each cost one synchronous host round trip, and
 * the runtime asks on every placed create, so a streaming-heavy title
 * serializes its loader threads on them.  Both host answers are pure
 * functions of the zero-initialized D3D12_RESOURCE_DESC that
 * t12ResourceDesc builds (plus the subresource index), so the host's
 * answer is memoised byte-keyed on the desc; the local adjustments
 * (alignment restriction, layout choice, tight row size) still run on
 * every call.  Direct-mapped, overwrite on conflict -- a miss pays the
 * round trip it would have paid anyway.
 *
 * A hit skips the reply wait that otherwise paces the caller behind
 * the host's decode.  That is safe only because the host create path
 * touches no memory a create merely aliases (CREATE_NOT_ZEROED at
 * every such create): no host-side work depends on the spacing these
 * replies would have imposed, so the memo runs unconditionally. */
#define T12_INFO_CACHE_SIZE 4096u /* power of two */

typedef struct TRITON12_AICACHE_ENTRY {
    D3D12_RESOURCE_DESC desc;
    BOOL valid;
    D3D12_RESOURCE_ALLOCATION_INFO info;
} TRITON12_AICACHE_ENTRY;

typedef struct TRITON12_FPCACHE_ENTRY {
    D3D12_RESOURCE_DESC desc;
    UINT Subresource;
    BOOL valid;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed;
    UINT numRows;
    UINT64 rowSize;
    UINT64 total;
} TRITON12_FPCACHE_ENTRY;

/* Process-global: the answers depend only on the desc and the one host
 * backend, so entries are shared across devices (caps probe + real). */
static SRWLOCK t12InfoCacheLock = SRWLOCK_INIT;
static TRITON12_AICACHE_ENTRY t12AICache[T12_INFO_CACHE_SIZE];
static TRITON12_FPCACHE_ENTRY t12FPCache[T12_INFO_CACHE_SIZE];

static UINT
t12InfoCacheSlot(const D3D12_RESOURCE_DESC *desc, UINT extra)
{
    const unsigned char *b = (const unsigned char *)desc;
    UINT h = 2166136261u ^ extra;
    for (SIZE_T i = 0; i < sizeof(*desc); i++) {
        h ^= b[i];
        h *= 16777619u;
    }
    return h & (T12_INFO_CACHE_SIZE - 1);
}

static void
t12HostAllocInfo(PTRITON12_DEVICE p, const D3D12_RESOURCE_DESC *desc,
                 D3D12_RESOURCE_ALLOCATION_INFO *info)
{
    const UINT slot = t12InfoCacheSlot(desc, 0);
    BOOL hit = FALSE;
    AcquireSRWLockShared(&t12InfoCacheLock);
    if (t12AICache[slot].valid &&
        memcmp(&t12AICache[slot].desc, desc, sizeof(*desc)) == 0) {
        *info = t12AICache[slot].info;
        hit = TRUE;
    }
    ReleaseSRWLockShared(&t12InfoCacheLock);
    if (!hit) {
        memset(info, 0, sizeof(*info));
        p->core.pDev->lpVtbl->GetResourceAllocationInfo(p->core.pDev, info, 0, 1, desc);
        /* A failed round trip leaves info zeroed; a real answer is
         * never zero-sized (an invalid desc reports UINT64_MAX).
         * Only host answers may enter the memo. */
        if (info->SizeInBytes) {
            AcquireSRWLockExclusive(&t12InfoCacheLock);
            t12AICache[slot].desc = *desc;
            t12AICache[slot].info = *info;
            t12AICache[slot].valid = TRUE;
            ReleaseSRWLockExclusive(&t12InfoCacheLock);
        }
    }
}

VOID APIENTRY
t12CheckResourceAllocationInfo(D3D12DDI_HDEVICE hDevice,
                               const D3D12DDIARG_CREATERESOURCE_0003 *pRes,
                               D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS OptFlags,
                               UINT32 AlignmentRestriction,
                               UINT VisibleNodeMask,
                               D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *pOut)
{
    PTRITON12_DEVICE p = triton12Device(hDevice);
    (void)OptFlags; (void)VisibleNodeMask;
    if (!pOut)
        return;
    memset(pOut, 0, sizeof(*pOut));
    /* Alignment fields must never be zero-filled (the 1074/1012 caps
     * trap all over again): the runtime pre-fills the info with an
     * invalid sentinel and keeps it when any field fails validation. */
    pOut->ResourceDataAlignment = 65536;
    pOut->AdditionalDataHeaderAlignment = 65536;
    pOut->AdditionalDataAlignment = 65536;
    if (!pRes)
        return;

    D3D12_RESOURCE_DESC desc;
    t12ResourceDesc(pRes, &desc);
    D3D12_RESOURCE_ALLOCATION_INFO info;
    t12HostAllocInfo(p, &desc, &info);

    pOut->ResourceDataSize = info.SizeInBytes;
    /* A failed round trip answers 0: keep the prefill. */
    UINT64 align = info.Alignment ? info.Alignment : 65536;
    if (AlignmentRestriction && AlignmentRestriction > align)
        align = AlignmentRestriction;
    pOut->ResourceDataAlignment = (UINT32)align;
    /* The answer must be the CONCRETE layout the driver will use --
     * echoing UNDEFINED for an opaque texture makes the runtime treat
     * the info as invalid: it computes the resource size as ~0 aligned
     * down (18446744073709486080 in the debug-layer message) and every
     * placed-texture create then fails E_INVALIDARG. */
    if (pRes->ResourceType == D3D12DDI_RT_BUFFER) {
        pOut->Layout = D3D12DDI_TL_ROW_MAJOR;
    } else if (pRes->Layout != D3D12DDI_TL_UNDEFINED) {
        pOut->Layout = pRes->Layout;
    } else {
        /* Where textures can be CPU-visible, ROW_MAJOR for a CPU-mappable
         * shape and an opaque 64KB swizzle for everything else.  The
         * runtime takes this answer as the concrete layout and refuses CPU
         * access to a resource it believes is swizzled -- Map fails
         * E_OUTOFMEMORY inside the runtime, without ever reaching this
         * driver, which breaks upload by Map + WriteToSubresource, the
         * documented UMA path.  It is what t12UseCpuLayout builds, so the
         * two agree.  Where the host gives a texture no CPU address every
         * texture is opaque, and the refusal is the right answer.  The
         * GPU-side layout of a DEFAULT-heap texture is unaffected: it is
         * chosen at create time and its strides are reported truthfully by
         * t12CheckSubresourceInfo. */
        pOut->Layout = triton12CpuVisibleTextures(p->km.pAdapter) &&
                               t12RowMajorCapable(pRes)
                           ? D3D12DDI_TL_ROW_MAJOR
                           : D3D12DDI_TL_64KB_TILE_UNDEFINED_SWIZZLE;
        /* The texture is created ROW_MAJOR if it lands on a CPU-visible
         * heap and opaque otherwise, and a placement must hold either:
         * report the larger of the two host answers. */
        if (pOut->Layout == D3D12DDI_TL_ROW_MAJOR) {
            D3D12_RESOURCE_DESC rm = desc;
            D3D12_RESOURCE_ALLOCATION_INFO rmInfo;
            rm.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            t12HostAllocInfo(p, &rm, &rmInfo);
            if (rmInfo.SizeInBytes && rmInfo.SizeInBytes != ~0ull) {
                if (rmInfo.SizeInBytes > pOut->ResourceDataSize)
                    pOut->ResourceDataSize = rmInfo.SizeInBytes;
                if (rmInfo.Alignment > pOut->ResourceDataAlignment)
                    pOut->ResourceDataAlignment = (UINT32)rmInfo.Alignment;
            }
        }
    }
}

VOID APIENTRY
t12CheckExistingResourceAllocationInfo(D3D12DDI_HDEVICE hDevice,
                                       D3D12DDI_HRESOURCE hResource,
                                       D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *pOut)
{
    PTRITON12_RESOURCE r = (PTRITON12_RESOURCE)hResource.pDrvPrivate;
    if (!pOut)
        return;
    memset(pOut, 0, sizeof(*pOut));
    if (r)
        t12CheckResourceAllocationInfo(hDevice, &r->core.Desc,
                                       D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE,
                                       0, 0, pOut);
}

VOID APIENTRY
t12CheckSubresourceInfo(D3D12DDI_HDEVICE hDevice, D3D12DDI_HRESOURCE hResource,
                        UINT Subresource, D3D12DDI_SUBRESOURCE_INFO *pOut)
{
    PTRITON12_DEVICE p = triton12Device(hDevice);
    PTRITON12_RESOURCE r = (PTRITON12_RESOURCE)hResource.pDrvPrivate;
    if (!pOut)
        return;
    memset(pOut, 0, sizeof(*pOut));
    if (!r)
        return;

    D3D12_RESOURCE_DESC desc;
    t12ResourceDesc(&r->core.Desc, &desc);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed;
    UINT numRows = 0;
    UINT64 rowSize = 0, total = 0;
    memset(&placed, 0, sizeof(placed));
    const UINT slot = t12InfoCacheSlot(&desc, 0x8000u | Subresource);
    BOOL hit = FALSE;
    AcquireSRWLockShared(&t12InfoCacheLock);
    if (t12FPCache[slot].valid &&
        t12FPCache[slot].Subresource == Subresource &&
        memcmp(&t12FPCache[slot].desc, &desc, sizeof(desc)) == 0) {
        placed = t12FPCache[slot].placed;
        numRows = t12FPCache[slot].numRows;
        rowSize = t12FPCache[slot].rowSize;
        total = t12FPCache[slot].total;
        hit = TRUE;
    }
    ReleaseSRWLockShared(&t12InfoCacheLock);
    if (!hit) {
        p->core.pDev->lpVtbl->GetCopyableFootprints(p->core.pDev, &desc, Subresource,
                                               1, 0, &placed, &numRows,
                                               &rowSize, &total);
        /* A failed round trip leaves the outputs zeroed; a real
         * answer never reports a zero total (an invalid desc or
         * subresource reports UINT64_MAX).  Only host answers may
         * enter the memo. */
        if (total) {
            AcquireSRWLockExclusive(&t12InfoCacheLock);
            t12FPCache[slot].desc = desc;
            t12FPCache[slot].Subresource = Subresource;
            t12FPCache[slot].placed = placed;
            t12FPCache[slot].numRows = numRows;
            t12FPCache[slot].rowSize = rowSize;
            t12FPCache[slot].total = total;
            t12FPCache[slot].valid = TRUE;
            ReleaseSRWLockExclusive(&t12InfoCacheLock);
        }
    }
    pOut->Offset = placed.Offset;
    /* For a row-major resource report the TIGHT row size, not the
     * pitch-aligned footprint.  The backend stores such a texture with its
     * rows packed, while GetCopyableFootprints answers with D3D12's
     * 256-aligned pitch; handing the runtime the aligned value makes it
     * write each row at a stride the texture is not read at, which shifts
     * every row after the first by (pitch - width) bytes.  The two values
     * are equal whenever the tight size is already aligned, so only
     * unaligned widths are affected. */
    if (desc.Layout == D3D12_TEXTURE_LAYOUT_ROW_MAJOR && rowSize) {
        pOut->RowStride = rowSize;
        pOut->DepthStride = (UINT64)rowSize * numRows;
    } else {
        pOut->RowStride = placed.Footprint.RowPitch;
        pOut->DepthStride = (UINT64)placed.Footprint.RowPitch * numRows;
    }
}

VOID APIENTRY
t12CreateSamplerFeedbackUnorderedAccessView(D3D12DDI_HDEVICE hDevice,
                                            D3D12DDI_HRESOURCE hTarget,
                                            D3D12DDI_HRESOURCE hFeedback,
                                            D3D12DDI_CPU_DESCRIPTOR_HANDLE Dest)
{
    (void)hDevice; (void)hTarget; (void)hFeedback; (void)Dest;
}

/* One physical adapter behind the device. */
UINT APIENTRY
t12GetImplicitPhysicalAdapterMask(D3D12DDI_HDEVICE hDevice)
{
    (void)hDevice;
    return 1;
}
