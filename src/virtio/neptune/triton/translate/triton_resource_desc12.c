/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Translate DDI heap and resource descriptions and answer allocation queries.
 */

#include "triton_core12.h"
#include "triton_ddi_macros.h"
#include "triton_convert12.h"
#include "triton_log.h"

#include "util/simple_mtx.h"

/* ---------- DDI -> API translation helpers ---------- */

/* A heap's properties (generated, gen/triton_ddi_gen.py); zeroed first,
 * padding included. */
void
t12_heap_props(const D3D12DDIARG_CREATEHEAP_0001 *args,
               D3D12_HEAP_PROPERTIES *props)
{
    memset(props, 0, sizeof(*props));
    CONVERT_DISPATCH(HEAP_PROPERTIES, D3D12DDIARG, D3D12, args, props);
}

/* The DDI lists permitted resource classes. The API flags exclude classes.
 * Translate each class explicitly. */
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
t12_resource_desc(const D3D12DDIARG_CREATERESOURCE_0003 *args,
                  D3D12_RESOURCE_DESC *desc)
{
    memset(desc, 0, sizeof(*desc));
    CONVERT_DISPATCH(RESOURCE_DESC, D3D12DDIARG, D3D12, args, desc);
}

/* ---------- tiled resources: mip packing ---------- */

/* Extent of mip `level`, floored at one texel. */
static UINT64
t12_mip_extent(UINT64 base, UINT level)
{
    const UINT64 v = base >> level;
    return v ? v : 1;
}

/* A mip narrower or shorter than one tile shares a run of tiles with the
 * remaining mips. Report that tail as a single region so the runtime never
 * maps a fraction of a tile or allocates a tile per mip. Count tiles per
 * array slice. For a volume the packed run repeats per depth slice. */
VOID APIENTRY
t12_get_mip_packing(D3D12DDI_HDEVICE device, D3D12DDI_HRESOURCE resource,
                      UINT *num_packed_mips, UINT *num_tiles_for_packed_mips)
{
    TRITON12_RESOURCE_CORE *r = (TRITON12_RESOURCE_CORE *)resource.pDrvPrivate;
    (void)device;
    UINT packed = 0, tiles = 0;
    if (r && r->desc.ResourceType != D3D12DDI_RT_BUFFER) {
        TRITON12_TILE_SHAPE tile;
        t12_tile_shape((DXGI_FORMAT)r->desc.Format, &tile);
        const UINT mips = r->desc.MipLevels ? r->desc.MipLevels : 1;

        UINT standard = 0;
        while (standard < mips &&
               t12_mip_extent(r->desc.Width, standard) >= tile.texel_w &&
               t12_mip_extent(r->desc.Height, standard) >= tile.texel_h)
            standard++;
        packed = mips - standard;

        if (packed) {
            UINT64 bytes = 0;
            for (UINT m = standard; m < mips; m++) {
                const UINT64 w = t12_mip_extent(r->desc.Width, m);
                const UINT64 h = t12_mip_extent(r->desc.Height, m);
                bytes += ((w + tile.block_edge - 1) / tile.block_edge) *
                         ((h + tile.block_edge - 1) / tile.block_edge) *
                         tile.elem_bytes;
            }
            const UINT64 tile_bytes = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
            tiles = (UINT)((bytes + tile_bytes - 1) / tile_bytes);
            if (!tiles)
                tiles = 1;
            if (r->desc.ResourceType == D3D12DDI_RT_TEXTURE3D)
                tiles *= r->desc.DepthOrArraySize ? r->desc.DepthOrArraySize : 1;
        }
    }
    if (num_packed_mips) *num_packed_mips = packed;
    if (num_tiles_for_packed_mips) *num_tiles_for_packed_mips = tiles;
    TR_LOG_HOT("12.GetMipPacking: res=%p mips=%u -> packed=%u tiles=%u",
               (void *)r, r ? (unsigned)r->desc.MipLevels : 0u, packed, tiles);
}

/* ---------- map ---------- */

HRESULT APIENTRY
t12_map_heap(D3D12DDI_HDEVICE device, D3D12DDI_HHEAP heap, VOID **data)
{
    TRITON12_HEAP_CORE *h = (TRITON12_HEAP_CORE *)heap.pDrvPrivate;
    (void)device;
    if (!data)
        return E_INVALIDARG;
    *data = NULL;
    if (h && h->resource) {
        /* Committed resource's implicit heap: map the whole resource
         * (engages the shmem zero-wire Map path of npt_d3d12_heap.c). */
        return ID3D12Resource_Map(h->resource, 0, NULL, data);
    }
    TR_LOG("12.MapHeap: standalone heap -- NOTIMPL");
    return E_NOTIMPL;
}

VOID APIENTRY
t12_unmap_heap(D3D12DDI_HDEVICE device, D3D12DDI_HHEAP heap)
{
    TRITON12_HEAP_CORE *h = (TRITON12_HEAP_CORE *)heap.pDrvPrivate;
    (void)device;
    if (h && h->resource)
        ID3D12Resource_Unmap(h->resource, 0, NULL);
}

/* ---------- allocation info ---------- */

/* Each placed resource can trigger two synchronous host queries. Cache the
 * raw answers by zero-initialized D3D12_RESOURCE_DESC and subresource index.
 * Reapply the local alignment, layout and row size rules on every lookup. A
 * collision simply replaces an entry.
 *
 * A cache hit also removes a wait for host decoding. This relies on
 * CREATE_NOT_ZEROED for aliased storage so a pending create cannot clear
 * memory already in use. */
#define T12_INFO_CACHE_SIZE 4096u /* power of two */

typedef struct TRITON12_AICACHE_ENTRY {
    D3D12_RESOURCE_DESC desc;
    BOOL valid;
    D3D12_RESOURCE_ALLOCATION_INFO info;
} TRITON12_AICACHE_ENTRY;

typedef struct TRITON12_FPCACHE_ENTRY {
    D3D12_RESOURCE_DESC desc;
    UINT subresource;
    BOOL valid;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed;
    UINT num_rows;
    UINT64 row_size;
    UINT64 total;
} TRITON12_FPCACHE_ENTRY;

/* Process-global: the answers depend only on the desc and the one host
 * backend, so entries are shared across devices (caps probe + real). */
static simple_mtx_t t12_info_cache_lock = SIMPLE_MTX_INITIALIZER;
static TRITON12_AICACHE_ENTRY t12_ai_cache[T12_INFO_CACHE_SIZE];
static TRITON12_FPCACHE_ENTRY t12_fp_cache[T12_INFO_CACHE_SIZE];

static UINT
t12_info_cache_slot(const D3D12_RESOURCE_DESC *desc, UINT extra)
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
t12_host_alloc_info(TRITON12_DEVICE_CORE *p, const D3D12_RESOURCE_DESC *desc,
                    D3D12_RESOURCE_ALLOCATION_INFO *info)
{
    const UINT slot = t12_info_cache_slot(desc, 0);
    BOOL hit = FALSE;
    simple_mtx_lock(&t12_info_cache_lock);
    if (t12_ai_cache[slot].valid &&
        memcmp(&t12_ai_cache[slot].desc, desc, sizeof(*desc)) == 0) {
        *info = t12_ai_cache[slot].info;
        hit = TRUE;
    }
    simple_mtx_unlock(&t12_info_cache_lock);
    if (!hit) {
        memset(info, 0, sizeof(*info));
        p->device->lpVtbl->GetResourceAllocationInfo(p->device, info, 0, 1, desc);
        /* A failed round trip leaves info zeroed; a real answer is
         * never zero-sized (an invalid desc reports UINT64_MAX).
         * Only host answers may enter the memo. */
        if (info->SizeInBytes) {
            simple_mtx_lock(&t12_info_cache_lock);
            t12_ai_cache[slot].desc = *desc;
            t12_ai_cache[slot].info = *info;
            t12_ai_cache[slot].valid = TRUE;
            simple_mtx_unlock(&t12_info_cache_lock);
        }
    }
}

VOID APIENTRY
t12_check_resource_allocation_info_impl(D3D12DDI_HDEVICE device,
                               const D3D12DDIARG_CREATERESOURCE_0003 *res,
                               D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS opt_flags,
                               UINT32 alignment_restriction,
                               UINT visible_node_mask,
                               D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *out)
{
    TRITON12_DEVICE_CORE *p = triton12_core(device);
    (void)opt_flags; (void)visible_node_mask;
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    /* The runtime initializes this structure with invalid values and keeps
     * them if validation fails. Supply a nonzero alignment for every field.
     */
    out->ResourceDataAlignment = 65536;
    out->AdditionalDataHeaderAlignment = 65536;
    out->AdditionalDataAlignment = 65536;
    if (!res)
        return;

    D3D12_RESOURCE_DESC desc;
    t12_resource_desc(res, &desc);
    D3D12_RESOURCE_ALLOCATION_INFO info;
    t12_host_alloc_info(p, &desc, &info);

    out->ResourceDataSize = info.SizeInBytes;
    /* Preserve the initial values if the host query fails. */
    UINT64 align = info.Alignment ? info.Alignment : 65536;
    if (alignment_restriction && alignment_restriction > align)
        align = alignment_restriction;
    out->ResourceDataAlignment = (UINT32)align;
    /* Report the concrete layout even when the application requested
     * UNDEFINED. Otherwise the runtime computes a size near UINT64_MAX and
     * rejects placed textures with E_INVALIDARG. */
    if (res->ResourceType == D3D12DDI_RT_BUFFER) {
        out->Layout = D3D12DDI_TL_ROW_MAJOR;
    } else if (res->Layout != D3D12DDI_TL_UNDEFINED) {
        out->Layout = res->Layout;
    } else {
        /* Match t12_resource_layout for CPU-mappable textures. A swizzled
         * layout makes the runtime reject Map with E_OUTOFMEMORY before the
         * driver can handle Map and WriteToSubresource. DEFAULT-heap textures
         * still use the layout selected at creation and the strides from
         * t12_check_subresource_info. */
        out->Layout = p->row_major_on_cpu_heap &&
                               t12_row_major_capable(res)
                           ? D3D12DDI_TL_ROW_MAJOR
                           : D3D12DDI_TL_64KB_TILE_UNDEFINED_SWIZZLE;
        /* Placement must fit both possible layouts. CPU-visible heaps use
         * ROW_MAJOR and other heaps use the opaque layout. */
        if (out->Layout == D3D12DDI_TL_ROW_MAJOR) {
            D3D12_RESOURCE_DESC rm = desc;
            D3D12_RESOURCE_ALLOCATION_INFO rm_info;
            rm.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            t12_host_alloc_info(p, &rm, &rm_info);
            if (rm_info.SizeInBytes && rm_info.SizeInBytes != ~0ull) {
                if (rm_info.SizeInBytes > out->ResourceDataSize)
                    out->ResourceDataSize = rm_info.SizeInBytes;
                if (rm_info.Alignment > out->ResourceDataAlignment)
                    out->ResourceDataAlignment = (UINT32)rm_info.Alignment;
            }
        }
    }
}

VOID APIENTRY
t12_check_existing_resource_allocation_info(D3D12DDI_HDEVICE device,
                                            D3D12DDI_HRESOURCE resource,
                                            D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *out)
{
    TRITON12_RESOURCE_CORE *r = (TRITON12_RESOURCE_CORE *)resource.pDrvPrivate;
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    if (r)
        t12_check_resource_allocation_info_impl(device, &r->desc,
                                       D3D12DDI_RESOURCE_OPTIMIZATION_FLAG_NONE,
                                       0, 0, out);
}

VOID APIENTRY
t12_check_subresource_info(D3D12DDI_HDEVICE device, D3D12DDI_HRESOURCE resource,
                           UINT subresource, D3D12DDI_SUBRESOURCE_INFO *out)
{
    TRITON12_DEVICE_CORE *p = triton12_core(device);
    TRITON12_RESOURCE_CORE *r = (TRITON12_RESOURCE_CORE *)resource.pDrvPrivate;
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    if (!r)
        return;

    D3D12_RESOURCE_DESC desc;
    t12_resource_desc(&r->desc, &desc);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed;
    UINT num_rows = 0;
    UINT64 row_size = 0, total = 0;
    memset(&placed, 0, sizeof(placed));
    const UINT slot = t12_info_cache_slot(&desc, 0x8000u | subresource);
    BOOL hit = FALSE;
    simple_mtx_lock(&t12_info_cache_lock);
    if (t12_fp_cache[slot].valid &&
        t12_fp_cache[slot].subresource == subresource &&
        memcmp(&t12_fp_cache[slot].desc, &desc, sizeof(desc)) == 0) {
        placed = t12_fp_cache[slot].placed;
        num_rows = t12_fp_cache[slot].num_rows;
        row_size = t12_fp_cache[slot].row_size;
        total = t12_fp_cache[slot].total;
        hit = TRUE;
    }
    simple_mtx_unlock(&t12_info_cache_lock);
    if (!hit) {
        p->device->lpVtbl->GetCopyableFootprints(p->device, &desc, subresource,
                                                 1, 0, &placed, &num_rows,
                                                 &row_size, &total);
        /* Cache only host responses. A failed call leaves zeroed output. The
         * host returns UINT64_MAX for an invalid description or subresource.
         */
        if (total) {
            simple_mtx_lock(&t12_info_cache_lock);
            t12_fp_cache[slot].desc = desc;
            t12_fp_cache[slot].subresource = subresource;
            t12_fp_cache[slot].placed = placed;
            t12_fp_cache[slot].num_rows = num_rows;
            t12_fp_cache[slot].row_size = row_size;
            t12_fp_cache[slot].total = total;
            t12_fp_cache[slot].valid = TRUE;
            simple_mtx_unlock(&t12_info_cache_lock);
        }
    }
    out->Offset = placed.Offset;
    /* GetCopyableFootprints rounds row pitches up to 256 bytes. When the host
     * stores rows without padding, report the actual row size or the runtime
     * will write every row after the first at the wrong offset. */
    if (desc.Layout == D3D12_TEXTURE_LAYOUT_ROW_MAJOR && p->row_major_tight_rows &&
        row_size) {
        out->RowStride = row_size;
        out->DepthStride = (UINT64)row_size * num_rows;
    } else {
        out->RowStride = placed.Footprint.RowPitch;
        out->DepthStride = (UINT64)placed.Footprint.RowPitch * num_rows;
    }
}

VOID APIENTRY
t12_create_sampler_feedback_unordered_access_view(D3D12DDI_HDEVICE device,
                                                  D3D12DDI_HRESOURCE target,
                                                  D3D12DDI_HRESOURCE feedback,
                                                  D3D12DDI_CPU_DESCRIPTOR_HANDLE dest)
{
    (void)device; (void)target; (void)feedback; (void)dest;
}

/* One physical adapter behind the device. */
UINT APIENTRY
t12_get_implicit_physical_adapter_mask(D3D12DDI_HDEVICE device)
{
    (void)device;
    return 1;
}
