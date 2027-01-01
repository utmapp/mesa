/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D12 state visible to the translation layer. The runtime allocates object
 * storage using pfnCalcPrivate*Size. Each winsys object embeds its core first
 * so pDrvPrivate points directly to the core.
 */

#ifndef TRITON_CORE12_H
#define TRITON_CORE12_H

#include "triton_core.h"

#include <d3d12.h>
#include <d3d12umddi.h>

#include "triton_dxil.h"
#include "triton_wa_config.h"

#include "util/rwlock.h"
#include "util/simple_mtx.h"

#ifdef __cplusplus
extern "C" {
#endif

struct triton_host_caps12;

/* Command-list types a command pool can back: DIRECT, BUNDLE, COMPUTE,
 * COPY (D3D12_COMMAND_LIST_TYPE 0..3). */
#define TRITON12_POOL_TYPES 4

#define TRITON12_LIVE_BUCKETS 256u
struct TRITON12_LIVE;
struct TRITON12_SCRATCH;

/* Create*View for descriptors which belong to one command list, sent in the
 * list's own stream (the view shadow, TRITON12_DEVICE_CORE.list_views). */
struct triton12_list_views {
    void (*create_rtv)(ID3D12GraphicsCommandList10 *list,
                       ID3D12Device14 *device, ID3D12Resource *resource,
                       const D3D12_RENDER_TARGET_VIEW_DESC *desc,
                       D3D12_CPU_DESCRIPTOR_HANDLE dest);
    void (*create_dsv)(ID3D12GraphicsCommandList10 *list,
                       ID3D12Device14 *device, ID3D12Resource *resource,
                       const D3D12_DEPTH_STENCIL_VIEW_DESC *desc,
                       D3D12_CPU_DESCRIPTOR_HANDLE dest);
    void (*create_uav)(ID3D12GraphicsCommandList10 *list,
                       ID3D12Device14 *device, ID3D12Resource *resource,
                       ID3D12Resource *counter_resource,
                       const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc,
                       D3D12_CPU_DESCRIPTOR_HANDLE dest);
};

struct TRITON12_HEAP_RANGE;

/* D3D12 device state shared by the translation routines. */
typedef struct TRITON12_DEVICE_CORE {
    D3D12DDI_HRTDEVICE           rt_device;
    CONST D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 *um_callbacks;
    /* Called before an object a command list may name is released on the
     * host: returns when no queue's work can still reach it other than by
     * the application's own fault (triton12_settle_ungated).  Set by the
     * layer which owns the queues. */
    void                        (*settle)(struct TRITON12_DEVICE_CORE *core);
    /* The runtime uses DDI 0082, so the 0050 callbacks, including
     * pfnCreateHwQueueCb, are always available. */
    CONST D3D12DDI_CORELAYER_DEVICECALLBACKS_0050 *um_callbacks50;

    /* The D3D12 device under the driver, made by the winsys
     * (triton12_create_device). */
    ID3D12Device14                *device;

    /* Winsys callbacks, installed at device creation. */
    /* Use the backend's serializer so the device can read the resulting root
     * signature blob. Required. */
    HRESULT (WINAPI *serialize_versioned_root_signature)(
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *desc, ID3DBlob **blob,
        ID3DBlob **error_blob);
    /* A backend that defers recording must recreate CPU views in the command
     * stream. Backends that consume them immediately can leave these
     * callbacks NULL. */
    const struct triton12_list_views *list_views;
    /* Cache TiledResourcesTier at device creation, or 0 if the host lacks
     * resource heap tier 2. Tier 1 and above support sparse resources and
     * UpdateTileMappings. At tier 0, use committed storage. */
    UINT                         host_tiled_tier;
    /* The runtime supplies separate DDI table handles for direct command
     * lists and bundles. */
    const D3D12DDI_HRTTABLE     *rt_table_cmd_list;
    /* Backend workarounds selected at device creation. */
    struct triton_wa_config      wa;
    /* Whether CPU-visible textures use ROW_MAJOR and whether the host packs
     * rows without padding. See triton_host_caps.h. */
    BOOL                         row_major_on_cpu_heap;
    BOOL                         row_major_tight_rows;
    /* DDI R4 creates lists without an allocator. Use one scratch allocator
     * per list type for the host's initial CreateCommandList and Close. Hold
     * scratch_lock across both calls so only one list records at a time. A
     * separate lock keeps queue submissions independent of list creation. */
    ID3D12CommandAllocator      *scratch_alloc[TRITON12_POOL_TYPES];
    simple_mtx_t                 scratch_lock;
    /* Count lists still referencing the initial recording and lists created
     * since the last allocator reset. Reclaim scratch memory after
     * TRITON12_SCRATCH_RESET_EVERY creations once all users have reset or
     * destroyed their lists. Protected by scratch_lock. */
    UINT                         scratch_users[TRITON12_POOL_TYPES];
    UINT                         scratch_created[TRITON12_POOL_TYPES];

    /* Map resource addresses to serials for validating descriptors and
     * recorded writes. The free list holds descriptor sets for reuse by new
     * command lists. Both structures use shadow_lock. */
    struct u_rwlock              shadow_lock;
    struct TRITON12_LIVE        *live[TRITON12_LIVE_BUCKETS];
    UINT64                       next_shadow_serial;
    struct TRITON12_SCRATCH     *scratch_free;
    /* Shadowed heaps sorted by first CPU descriptor handle. Protected by
     * heap_range_lock. */
    struct u_rwlock              heap_range_lock;
    struct TRITON12_HEAP_RANGE  *heap_ranges;
    UINT                         heap_range_count;
    UINT                         heap_range_capacity;
    /* Skip tracking CBV/SRV/UAV copies until a heap contains a shadowed UAV.
     */
    int                          uav_shadow_heaps;
} TRITON12_DEVICE_CORE;

/* Call the winsys settle hook before releasing a host object that a command
 * list can reference. */
static inline void
t12_settle(D3D12DDI_HDEVICE device)
{
    TRITON12_DEVICE_CORE *p = (TRITON12_DEVICE_CORE *)device.pDrvPrivate;
    if (p && p->settle)
        p->settle(p);
}

/* Recover the enclosing device from its core. */
static inline TRITON12_DEVICE_CORE *
triton12_core(D3D12DDI_HDEVICE device)
{
    return (TRITON12_DEVICE_CORE *)device.pDrvPrivate;
}

/* D3D12 consumes CPU descriptors when recording OMSetRenderTargets and
 * Clear*View. The application can overwrite a descriptor immediately
 * afterwards, before the host replays the call.
 *
 * When the winsys enables list_views, track the resource and description of
 * each RTV, DSV and UAV. Recreate the view in a list-local slot immediately
 * before the recorded call and use that slot during replay. See
 * triton_descriptor12.c. */
#define TRITON12_SHADOW_RTV 1u
#define TRITON12_SHADOW_DSV 2u
#define TRITON12_SHADOW_UAV 3u

struct TRITON12_RESOURCE_CORE;

typedef struct TRITON12_VIEW_SHADOW
{
    UINT                             kind;
    /* Descriptors do not retain resources. Check the serial as well as the
     * address to distinguish a live resource from one allocated at the same
     * address after destruction. */
    struct TRITON12_RESOURCE_CORE   *res;
    UINT64                           serial;
    struct TRITON12_RESOURCE_CORE   *counter;
    UINT64                           counter_serial;
    union {
        D3D12_RENDER_TARGET_VIEW_DESC    rtv;
        D3D12_DEPTH_STENCIL_VIEW_DESC    dsv;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav;
    } desc;
} TRITON12_VIEW_SHADOW;

typedef struct TRITON12_DESCRIPTOR_HEAP
{
    ID3D12DescriptorHeap        *heap;
    UINT                         type;   /* D3D12_DESCRIPTOR_HEAP_TYPE */
    UINT                         count;
    /* Track RTV, DSV and non-shader-visible CBV/SRV/UAV heaps for CPU
     * descriptor lookup. */
    BOOL                         shadowed;
    UINT64                       cpu_start;
    UINT                         increment;
    /* Allocate the array on the first tracked write. The application
     * synchronizes access to each slot as it does for the descriptor heap. */
    TRITON12_VIEW_SHADOW *volatile *slots;
} TRITON12_DESCRIPTOR_HEAP, *PTRITON12_DESCRIPTOR_HEAP;

/* Each list has eight RTV slots, one DSV and one UAV. Track their contents
 * within the current recording to avoid redundant host writes. */
#define TRITON12_SCRATCH_RTVS  8u
#define TRITON12_SCRATCH_SLOTS (TRITON12_SCRATCH_RTVS + 2u)
typedef struct TRITON12_SCRATCH
{
    struct TRITON12_SCRATCH     *next;
    ID3D12DescriptorHeap        *heap[3];   /* RTV, DSV, CBV/SRV/UAV */
    SIZE_T                       start[3];
    UINT                         increment[3];
    BOOL                         valid[TRITON12_SCRATCH_SLOTS];
    TRITON12_VIEW_SHADOW         held[TRITON12_SCRATCH_SLOTS];
} TRITON12_SCRATCH;

/* D3D12 heap state. */
typedef struct TRITON12_HEAP_CORE {
    ID3D12Heap                  *heap;       /* standalone heap, or NULL */
    ID3D12Resource              *resource;   /* committed create: the resource
                                              * owning the implicit heap, so
                                              * pfnMapHeap can Map it */
    /* Standalone-heap create desc (type/flags/size), kept so a later
     * placed-resource create in this heap can rebuild inner-API
     * arguments without a wire GetDesc round-trip. */
    D3D12_HEAP_DESC              desc;
} TRITON12_HEAP_CORE;

/* D3D12 resource state. */
typedef struct TRITON12_RESOURCE_CORE {
    ID3D12Resource              *resource;
    /* Create-time DDI desc, kept for CheckSubresourceInfo /
     * footprint math without a wire GetDesc round-trip. */
    D3D12DDIARG_CREATERESOURCE_0003 desc;
    /* Whole-heap implicit buffer only (API CreateHeap arrives as heap +
     * covering BUFFER): the inner heap placed resources alias into.
     * Borrowed from the owning TRITON12_HEAP (which releases it); placed
     * creates reach it via ReuseBufferGPUVA.BaseAddress.UMD.hResource. */
    ID3D12Heap                  *place_heap;
    /* That inner heap's properties, which decide the layout of a texture
     * placed in it. */
    D3D12_HEAP_PROPERTIES        place_props;
    /* Runtime resource handle + the shared-blob KM allocation the
     * runtime's kernel present flips.  Presentable resources only. */
    D3D12DDI_HRTRESOURCE         rt_resource;
    /* Cached host GPU VA (pfnCheckResourceVirtualAddress). */
    UINT64                       gpu_va;
    /* Nonzero once a view shadow names the resource: its entry in the
     * device's table, which DestroyHeapAndResource takes out
     * (t12_shadow_resource_gone). */
    UINT64                       shadow_serial;
    /* Forward tile mappings, and CopyTiles of textures, only for host reserved
     * resources. Committed resources emulate tiled storage. */
    BOOL                         tiled_host;
    /* Track writes only to primary allocations created by this device,
     * including primary companions. The kernel rejects non-primary
     * allocations. The creating device presents resources opened by other
     * devices. */
    BOOL                         km_surface;
} TRITON12_RESOURCE_CORE;

typedef struct TRITON12_QUERYHEAP
{
    ID3D12QueryHeap             *heap;
} TRITON12_QUERYHEAP, *PTRITON12_QUERYHEAP;

/* The runtime owns the kernel fence. See t12_signal_fence in
 * triton_queue_km12.c. */
typedef struct TRITON12_FENCE
{
    UINT                         reserved;
} TRITON12_FENCE, *PTRITON12_FENCE;

/* DDI R4 (_0040+) replaces command allocators with pools and recorders:
 * a pool owns the command memory, a recorder is the per-thread recording
 * context that targets one pool at a time, and lists reset against a
 * recorder.  The host API still thinks in allocators, so a pool carries
 * one host allocator per command-list type, created on first reset of a
 * list of that type (the pool's own create names no type). */
typedef struct TRITON12_POOL
{
    ID3D12CommandAllocator      *alloc[TRITON12_POOL_TYPES];
} TRITON12_POOL, *PTRITON12_POOL;

typedef struct TRITON12_RECORDER
{
    D3D12DDI_COMMAND_QUEUE_FLAGS queue_flags;
    PTRITON12_POOL               pool;
} TRITON12_RECORDER, *PTRITON12_RECORDER;

/* Record the address and serial of a potential present target. Check both
 * before submission because the list does not retain the resource. */
#define TRITON12_WRITTEN_MAX 16
typedef struct TRITON12_WRITTEN
{
    struct TRITON12_RESOURCE_CORE   *res;
    UINT64                           serial;
    BOOL                             fill;
} TRITON12_WRITTEN;

typedef struct TRITON12_LIST
{
    ID3D12GraphicsCommandList10   *list;
    TRITON12_DEVICE_CORE        *device;
    /* For pfnSetCommandListErrorCb: a failed Reset or Close is the list's
     * error, which the app gets from Close, not the device's. */
    D3D12DDI_HRTCOMMANDLIST      rt_list;
    /* R4: the list's API type, to pick the pool allocator at reset, and
     * whether the create-time close still awaits the runtime's paired
     * reset (a recording call before that reset would hit a closed host
     * list). */
    UINT                         api_type;
    BOOL                         awaiting_reset;
    /* One-based scratch allocator index. Reset clears it after switching the
     * list to the recorder's pool. */
    UINT                         scratch_pool_plus1;
    /* Allocate the list's CPU descriptors on first use and retain them until
     * list destruction. */
    struct TRITON12_SCRATCH     *scratch;
    /* Presentable surfaces written by this recording. Reset clears the set.
     */
    TRITON12_WRITTEN             written[TRITON12_WRITTEN_MAX];
    UINT                         written_count;
    /* The runtime executes the list, then queues a kernel blt present. */
    BOOL                         blt_follows;
} TRITON12_LIST, *PTRITON12_LIST;

/* triton_descriptor12.c */
void t12_shadow_resource_gone(TRITON12_DEVICE_CORE *p, struct TRITON12_RESOURCE_CORE *r);
void t12_shadow_device_fini(TRITON12_DEVICE_CORE *p);
void t12_heap_shadow_init(TRITON12_DEVICE_CORE *p, PTRITON12_DESCRIPTOR_HEAP h,
                          UINT type, UINT count, BOOL shader_visible);
void t12_heap_shadow_fini(TRITON12_DEVICE_CORE *p, PTRITON12_DESCRIPTOR_HEAP h);
void t12_shadow_copy(TRITON12_DEVICE_CORE *p, UINT num_dest, const SIZE_T *dest_starts,
                     const UINT *dest_sizes, UINT num_src, const SIZE_T *src_starts,
                     const UINT *src_sizes, UINT type);
/* Record a write to the view's resource. For a shadowed descriptor, replace
 * *handle with the list-local copy in slot index. Leave unknown handles
 * unchanged. */
void t12_list_view(PTRITON12_LIST l, UINT kind, UINT index,
                   D3D12_CPU_DESCRIPTOR_HANDLE *handle);
void t12_list_scratch_rewind(PTRITON12_LIST l);
/* Record writes to presentable resources, including writes through a
 * companion. */
void t12_list_wrote(PTRITON12_LIST l, struct TRITON12_RESOURCE_CORE *r, BOOL fill);
/* Return the resource for write i, or NULL if the resource has been
 * destroyed. */
struct TRITON12_RESOURCE_CORE *t12_list_written_at(PTRITON12_LIST l, UINT i, BOOL *fill);
void t12_list_scratch_release(PTRITON12_LIST l);

/* ---------- heaps and resources opened again (triton_share12.c) ---------- */

/* ---------- tiled resources: standard tile geometry ---------- */

/* One D3D12 tile of a 2D resource.  An "element" is a texel for an
 * uncompressed format and a 4x4 block for BC, which is the unit the tile
 * shape is defined in. */
typedef struct TRITON12_TILE_SHAPE
{
    UINT elem_bytes;       /* bytes per element */
    UINT block_edge;       /* texels per element edge: 1, or 4 for BC */
    UINT elem_w, elem_h;   /* tile extent in elements */
    UINT texel_w, texel_h; /* the same extent in texels */
    UINT row_bytes;        /* one element row of the tile */
} TRITON12_TILE_SHAPE;

static inline void
t12_tile_shape(DXGI_FORMAT fmt, TRITON12_TILE_SHAPE *out)
{
    UINT elem_bytes, block_edge = 1;
    switch (fmt) {
    case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB: case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM:
        elem_bytes = 8; block_edge = 4; break;
    case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB: case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM: case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        elem_bytes = 16; block_edge = 4; break;
    case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT: case DXGI_FORMAT_A8_UNORM:
        elem_bytes = 1; break;
    case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT: case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_B5G6R5_UNORM: case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
        elem_bytes = 2; break;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        elem_bytes = 16; break;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT: case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
        elem_bytes = 8; break;
    default:
        /* The broad 32-bit class (R8G8B8A8*, B8G8R8A8*, R10G10B10A2*,
         * R11G11B10, R16G16*, R32*, D32_FLOAT, D24S8, ...).  The 96-bit
         * formats land here too and are wrong for them, but D3D12 has no
         * standard tile shape for 96 bpp and forbids tiling them. */
        elem_bytes = 4; break;
    }

    /* A tile holds TILE_SIZE/elem_bytes elements arranged as the squarest
     * power-of-two rectangle, the wider side first.  That reproduces
     * D3D12's standard tile-shape table: 256x256 elements at one byte
     * each, halving alternately down to 64x64 at sixteen. */
    UINT log2_elems = 0;
    while (((UINT)D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES >> log2_elems) >
           elem_bytes)
        log2_elems++;

    out->elem_bytes = elem_bytes;
    out->block_edge = block_edge;
    out->elem_w = 1u << ((log2_elems + 1u) / 2u);
    out->elem_h = 1u << (log2_elems / 2u);
    out->texel_w = out->elem_w * block_edge;
    out->texel_h = out->elem_h * block_edge;
    out->row_bytes = out->elem_w * elem_bytes;
}

/* ---------- shaders and pipeline state (triton_pipeline12.c) ----------
 *
 * The DDI creates the parts of a pipeline one by one and names them when it
 * creates the pipeline, where the API takes them all at once: each is kept
 * as the DDI gave it. */
typedef struct TRITON12_SHADER
{
    void   *container;   /* DXIL; NULL when the DDI's code was not */
    size_t  size;
    /* Vertex shaders: the input signature, read once at create; NULL when
     * the program could not be read. */
    TritonDxilInputSig *inputs;
    /* A geometry shader made with stream output: the DDI's declaration,
     * which names output registers.  The API names semantics, which come
     * from the shader's output signature at pipeline creation
     * (triton12_pso_stream_output). */
    BOOL    has_so;
    D3D12DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *so_decl;
    UINT    so_decl_count;
    UINT    so_strides[D3D12_SO_BUFFER_SLOT_COUNT];
    UINT    so_stride_count;
    UINT    so_rasterized_stream;
} TRITON12_SHADER, *PTRITON12_SHADER;

#define T12_SO_DECL_MAX (D3D12_SO_STREAM_COUNT * D3D12_SO_OUTPUT_COMPONENT_COUNT)

typedef struct TRITON12_BLEND    { D3D12DDI_BLEND_DESC_0010 d; }        TRITON12_BLEND;
/* _0025 layout: the _0010 desc with DepthBoundsTestEnable appended. */
typedef struct TRITON12_DS       { D3D12DDI_DEPTH_STENCIL_DESC_0025 d; } TRITON12_DS;
typedef struct TRITON12_RASTER   { D3D12DDI_RASTERIZER_DESC_0010 d; }   TRITON12_RASTER;
typedef struct TRITON12_ROOTSIG  { ID3D12RootSignature *root_sig; }     TRITON12_ROOTSIG;
typedef struct TRITON12_PSO      { ID3D12PipelineState *pso; }          TRITON12_PSO;
typedef struct TRITON12_ELAYOUT
{
    UINT num_elements;
    D3D12DDIARG_INPUT_ELEMENT_DESC elements[32];
} TRITON12_ELAYOUT;

/* Derive each entry point's prototype from its DDI slot. */
#include "triton_ddi_gen12.h"

/* _0026 keeps _0010's hRootSignature / pShaderCode / IOSignatures prefix
 * (the union gains a Mesh member), so the common store reads it as-is. */
#define T12_SHADER_0010(args) ((const D3D12DDIARG_CREATE_SHADER_0010 *)(args))
C_ASSERT(offsetof(D3D12DDIARG_CREATE_SHADER_0026, pShaderCode) ==
         offsetof(D3D12DDIARG_CREATE_SHADER_0010, pShaderCode));
C_ASSERT(offsetof(D3D12DDIARG_CREATE_SHADER_0026, IOSignatures) ==
         offsetof(D3D12DDIARG_CREATE_SHADER_0010, IOSignatures));

/* Entry points for newer DDI versions. args75 includes mesh and amplification
 * shaders. */
HRESULT t12_create_pipeline_state_impl(D3D12DDI_HDEVICE device,
                                       const D3D12DDIARG_CREATE_PIPELINE_STATE_0010 *args,
                                       const D3D12DDIARG_CREATE_PIPELINE_STATE_0075 *args75,
                                       D3D12DDI_HPIPELINESTATE pipeline_state,
                                       D3D12DDI_HRTPIPELINESTATE rt_pipeline_state);
/* The generated entry point of the _0075 slot calls the one revision of
 * the check the driver has (triton_resource_desc12.c). */
void APIENTRY
t12_check_resource_allocation_info_impl(D3D12DDI_HDEVICE device,
                               const D3D12DDIARG_CREATERESOURCE_0003 *res,
                               D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS flags,
                               UINT32 alignment_restriction, UINT visible_node_mask,
                               D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *out);
void t12_create_gs_with_so_common(D3D12DDI_HDEVICE device,
                                  const D3D12DDIARG_CREATE_SHADER_0010 *shader,
                                  const D3D12DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *decl,
                                  UINT num_entries, const UINT *strides, UINT num_strides,
                                  UINT rasterized_stream, D3D12DDI_HSHADER shader_handle);

/* A single slice of an array still needs an array view, even for slice zero.
 * Derive the view dimension from the resource. For a null descriptor only the
 * view range is available. */
static inline BOOL
triton12_array_view(const TRITON12_RESOURCE_CORE *r, UINT view_array_size, UINT first_slice)
{
    if (r && r->resource)
        return r->desc.DepthOrArraySize > 1;
    return view_array_size > 1 || first_slice;
}

/* A cube resource is a cube array when it holds more than one cube. */
static inline BOOL
triton12_cube_array_view(const TRITON12_RESOURCE_CORE *r, UINT num_cubes, UINT first_face)
{
    if (r && r->resource)
        return r->desc.DepthOrArraySize > 6;
    return num_cubes > 1 || first_face;
}

void t12_heap_props(const D3D12DDIARG_CREATEHEAP_0001 *args, D3D12_HEAP_PROPERTIES *props);
BOOL t12_is_simple_texture2d(const D3D12DDIARG_CREATERESOURCE_0003 *res);
void convert_D3D12DDI_HEAP_FLAGS_D3D12_HEAP_FLAGS(const D3D12DDI_HEAP_FLAGS *in, D3D12_HEAP_FLAGS *out);
BOOL t12_row_major_capable(const D3D12DDIARG_CREATERESOURCE_0003 *res);
/* Select ROW_MAJOR for CPU-visible textures when the backend requires it.
 * Record the layout in r unless the caller only needs a description. */
void t12_resource_layout(TRITON12_DEVICE_CORE *p, TRITON12_RESOURCE_CORE *r,
                         const D3D12DDIARG_CREATERESOURCE_0003 *res,
                         const D3D12_HEAP_PROPERTIES *props,
                         D3D12_RESOURCE_DESC *desc);
void t12_resource_desc(const D3D12DDIARG_CREATERESOURCE_0003 *args, D3D12_RESOURCE_DESC *desc);
VOID t12_create_shader_common(const D3D12DDIARG_CREATE_SHADER_0010 *args,
                              D3D12DDI_HSHADER shader_handle, const char *stage);

/* Return the cached host capability with the optional workarounds in cfg. The
 * winsys handles the memory model, virtual address width and queue
 * capabilities separately. */
struct triton_host_caps12;
HRESULT triton12_get_caps_from_host(const struct triton_wa_config *cfg,
                                    const struct triton_host_caps12 *hc,
                                    const D3D12DDIARG_GETCAPS *args);

/* The host objects of a root signature and of a pipeline state
 * (triton_pipeline12.c). */
ID3D12RootSignature *triton12_root_sig(D3D12DDI_HROOTSIGNATURE h);
ID3D12PipelineState *triton12_pso(D3D12DDI_HPIPELINESTATE h);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TRITON_CORE12_H */
