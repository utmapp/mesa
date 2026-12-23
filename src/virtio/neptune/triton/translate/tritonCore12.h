/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The D3D12 driver's objects as translating a DDI call sees them: the
 * device's core and the cores of its objects, which the runtime's handles
 * point at.  Nothing here is of the kernel side.  The runtime allocates
 * each object's storage (pfnCalcPrivate*Size) and the kernel side's object
 * places its core first in it, so a handle's pDrvPrivate is its core.
 */

#ifndef TRITON_CORE12_H
#define TRITON_CORE12_H

#include "tritonCore.h"

#include <d3d12.h>
#include <d3d12umddi.h>

#include "tritonDxbc.h"
#include "tritonDxil.h"
#include "tritonWaConfig.h"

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
 * list's own stream (the view shadow, TRITON12_DEVICE_CORE.pListViews). */
struct triton12_list_views {
    void (*pfnCreateRtv)(ID3D12GraphicsCommandList10 *pList,
                         ID3D12Device14 *pDev, ID3D12Resource *pResource,
                         const D3D12_RENDER_TARGET_VIEW_DESC *pDesc,
                         D3D12_CPU_DESCRIPTOR_HANDLE Dest);
    void (*pfnCreateDsv)(ID3D12GraphicsCommandList10 *pList,
                         ID3D12Device14 *pDev, ID3D12Resource *pResource,
                         const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc,
                         D3D12_CPU_DESCRIPTOR_HANDLE Dest);
    void (*pfnCreateUav)(ID3D12GraphicsCommandList10 *pList,
                         ID3D12Device14 *pDev, ID3D12Resource *pResource,
                         ID3D12Resource *pCounterResource,
                         const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc,
                         D3D12_CPU_DESCRIPTOR_HANDLE Dest);
};

struct TRITON12_HEAP_RANGE;

/* TRITON12_DEVICE: what translating a DDI call needs. */
typedef struct TRITON12_DEVICE_CORE {
    D3D12DDI_HRTDEVICE           hRTDevice;
    CONST D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 *pUMCallbacks;
    /* Called before an object a command list may name is released on the
     * host: returns when no queue's work can still reach it other than by
     * the application's own fault (triton12SettleUngated).  Set by the
     * layer which owns the queues. */
    void                        (*pfnSettle)(struct TRITON12_DEVICE_CORE *pCore);
    /* The same table at 0050, which adds pfnCreateHwQueueCb: the runtime
     * speaks 0082, the one version offered (triton12GetSupportedVersions),
     * so it is always there. */
    CONST D3D12DDI_CORELAYER_DEVICECALLBACKS_0050 *pUMCallbacks50;

    /* The D3D12 device under the driver, made by the winsys
     * (triton12CreateDevice). */
    ID3D12Device14                *pDev;

    /* What only the winsys can do for the translation, filled when it makes
     * the device. */
    /* D3D12SerializeVersionedRootSignature of the implementation the device
     * is of: the root signature it is given is one its own serializer
     * wrote.  Required. */
    HRESULT (WINAPI *pfnSerializeVersionedRootSignature)(
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *pDesc, ID3DBlob **ppBlob,
        ID3DBlob **ppErrorBlob);
    /* The view shadow (tritonDescriptor12.c), for an implementation which
     * runs a list later than it was recorded: the views written to its
     * slots are created again in the list's own stream by these.  NULL: no
     * shadow, which is right for an implementation which reads a list's
     * CPU descriptors when the list is recorded. */
    const struct triton12_list_views *pListViews;
    /* Host TiledResourcesTier (D3D12_OPTIONS on the inner device),
     * probed once at device create.  >= 1 means the host backs reserved
     * resources sparsely and honours UpdateTileMappings, so
     * t12CreateHeapAndResource forwards CreateReservedResource; 0 takes
     * the committed backing instead. */
    UINT                         HostTiledTier;
    /* The runtime's handles of the command list tables, direct and bundle,
     * which a new list is given one of (the adapter's, filled in
     * pfnFillDDITable). */
    const D3D12DDI_HRTTABLE     *phRTTableCmdList;
    /* What the back end asks for, as the device found it when it was
     * created. */
    struct triton_wa_config      Wa;
    /* What the back end does with a ROW_MAJOR texture (the snapshot's
     * rowMajorOnCpuHeap and rowMajorTightRows, tritonHostCaps.h), set by
     * the winsys when it makes the device: whether a texture on a
     * CPU-visible heap is created ROW_MAJOR, the one layout with a CPU
     * address, and whether its rows are packed at the size of a row. */
    BOOL                         RowMajorOnCpuHeap;
    BOOL                         RowMajorTightRows;
    /* R4 (_0040+) creates command lists with no allocator; the host API
     * needs one at create, so each list type gets a device-level scratch
     * allocator that only ever backs the empty create-then-close.
     * ScratchLock holds across that create and Close, which are host
     * calls; it is separate from QueueLock so submissions never wait on
     * a list create. */
    ID3D12CommandAllocator      *pScratchAlloc[TRITON12_POOL_TYPES];
    CRITICAL_SECTION             ScratchLock;
    /* Under ScratchLock: the lists whose empty recording is still in a
     * scratch allocator (created, not yet rebound by their reset or
     * destroyed), and the lists created on it since its last Reset.  The
     * allocator is Reset once nothing references it and
     * TRITON12_SCRATCH_RESET_EVERY lists have gone through it, so its
     * memory does not grow with every list the application makes. */
    UINT                         ScratchUsers[TRITON12_POOL_TYPES];
    UINT                         ScratchCreated[TRITON12_POOL_TYPES];

    /* The resources a shadow or a list's record of what it wrote names, by
     * address, with the serial each was given (a chained table), and, for
     * the view shadow, the descriptor sets of lists which are gone, for the
     * next list.  Under ShadowLock. */
    SRWLOCK                      ShadowLock;
    struct TRITON12_LIVE        *apLive[TRITON12_LIVE_BUCKETS];
    UINT64                       NextShadowSerial;
    struct TRITON12_SCRATCH     *pScratchFree;
    /* The shadowed descriptor heaps by the CPU handles they hold, sorted by
     * the first: the translation creates every heap, so it knows each
     * handle's.  Under HeapRangeLock. */
    SRWLOCK                      HeapRangeLock;
    struct TRITON12_HEAP_RANGE  *pHeapRanges;
    UINT                         cHeapRanges;
    UINT                         capHeapRanges;
    /* CBV/SRV/UAV heaps holding the shadow of an unordered access view:
     * while there is none, copies of that heap type carry nothing. */
    LONG                         UavShadowHeaps;
} TRITON12_DEVICE_CORE;

/* Before an object of the device which a command list may name is released
 * on the host (TRITON12_DEVICE_CORE.pfnSettle). */
static inline void
t12Settle(D3D12DDI_HDEVICE hDevice)
{
    TRITON12_DEVICE_CORE *p = (TRITON12_DEVICE_CORE *)hDevice.pDrvPrivate;
    if (p && p->pfnSettle)
        p->pfnSettle(p);
}

/* The same device, for the code which is given its core. */
static inline TRITON12_DEVICE_CORE *
triton12Core(D3D12DDI_HDEVICE hDevice)
{
    return (TRITON12_DEVICE_CORE *)hDevice.pDrvPrivate;
}

/* ---------- the views a command list reads when it is recorded ----------
 *
 * OMSetRenderTargets and the Clear*View calls take CPU descriptors, which
 * D3D12 reads when the call is recorded: the application may write the slot
 * again before the list is executed.  So that an implementation underneath
 * which runs a list's calls later than they were recorded (a Neptune host)
 * may, the driver keeps what each such slot holds -- the resource and the
 * view description of every render target, depth stencil and unordered
 * access view written to a heap a CPU handle can name -- and at those calls
 * writes the view again, into a slot of the list's own, in the list's
 * stream, and records the call with that slot (tritonDescriptor12.c).  The
 * view shadow is the winsys's to ask for (pListViews); without it a call
 * records the application's handle. */
#define TRITON12_SHADOW_RTV 1u
#define TRITON12_SHADOW_DSV 2u
#define TRITON12_SHADOW_UAV 3u

struct TRITON12_RESOURCE_CORE;

typedef struct TRITON12_VIEW_SHADOW
{
    UINT                             Kind;
    /* Not references: a descriptor does not keep its resource.  Serial is
     * the resource's ShadowSerial when the view was written; the resource
     * is the same one, and alive, while the device's table says so
     * (t12ShadowLive). */
    struct TRITON12_RESOURCE_CORE   *pRes;
    UINT64                           Serial;
    struct TRITON12_RESOURCE_CORE   *pCounter;
    UINT64                           CounterSerial;
    union {
        D3D12_RENDER_TARGET_VIEW_DESC    Rtv;
        D3D12_DEPTH_STENCIL_VIEW_DESC    Dsv;
        D3D12_UNORDERED_ACCESS_VIEW_DESC Uav;
    } Desc;
} TRITON12_VIEW_SHADOW;

typedef struct TRITON12_DESCRIPTOR_HEAP
{
    ID3D12DescriptorHeap        *pHeap;
    UINT                         Type;   /* D3D12_DESCRIPTOR_HEAP_TYPE */
    UINT                         Count;
    /* A render target or depth stencil heap, or a CBV/SRV/UAV heap which is
     * not shader visible: what a CPU handle given to a list can name, on a
     * device with the view shadow. */
    BOOL                         Shadowed;
    UINT64                       CpuStart;
    UINT                         Increment;
    /* Count pointers, one per slot which holds a view of the three kinds;
     * allocated when the first is written.  The application orders the
     * writes of a slot with its reads, as it does for the heap itself. */
    TRITON12_VIEW_SHADOW *volatile *ppSlots;
} TRITON12_DESCRIPTOR_HEAP, *PTRITON12_DESCRIPTOR_HEAP;

/* A list's own descriptors: eight render targets, a depth stencil view and
 * an unordered access view.  Held is what each holds on the host as far as
 * this recording goes; a slot is written again only when that changes. */
#define TRITON12_SCRATCH_RTVS  8u
#define TRITON12_SCRATCH_SLOTS (TRITON12_SCRATCH_RTVS + 2u)
typedef struct TRITON12_SCRATCH
{
    struct TRITON12_SCRATCH     *pNext;
    ID3D12DescriptorHeap        *pHeap[3];   /* RTV, DSV, CBV/SRV/UAV */
    SIZE_T                       Start[3];
    UINT                         Inc[3];
    BOOL                         Valid[TRITON12_SCRATCH_SLOTS];
    TRITON12_VIEW_SHADOW         Held[TRITON12_SCRATCH_SLOTS];
} TRITON12_SCRATCH;

/* TRITON12_HEAP: what translating a DDI call needs. */
typedef struct TRITON12_HEAP_CORE {
    ID3D12Heap                  *pHeap;      /* standalone heap, or NULL */
    ID3D12Resource              *pResource;  /* committed create: the resource
                                              * owning the implicit heap, so
                                              * pfnMapHeap can Map it */
    /* Standalone-heap create desc (type/flags/size), kept so a later
     * placed-resource create in this heap can rebuild inner-API
     * arguments without a wire GetDesc round-trip. */
    D3D12_HEAP_DESC              Desc;
} TRITON12_HEAP_CORE;

/* TRITON12_RESOURCE: what translating a DDI call needs. */
typedef struct TRITON12_RESOURCE_CORE {
    ID3D12Resource              *pResource;
    /* Create-time DDI desc, kept for CheckSubresourceInfo /
     * footprint math without a wire GetDesc round-trip. */
    D3D12DDIARG_CREATERESOURCE_0003 Desc;
    /* Whole-heap implicit buffer only (API CreateHeap arrives as heap +
     * covering BUFFER): the inner heap placed resources alias into.
     * Borrowed from the owning TRITON12_HEAP (which releases it); placed
     * creates reach it via ReuseBufferGPUVA.BaseAddress.UMD.hResource. */
    ID3D12Heap                  *pPlaceHeap;
    /* That inner heap's properties, so a placed texture can take the
     * layout its heap's CPU visibility calls for (t12UseCpuLayout). */
    D3D12_HEAP_PROPERTIES        PlaceProps;
    /* Runtime resource handle + the shared-blob KM allocation the
     * runtime's kernel present flips.  Presentable resources only. */
    D3D12DDI_HRTRESOURCE         hRTResource;
    /* Cached host GPU VA (pfnCheckResourceVirtualAddress). */
    UINT64                       GpuVa;
    /* Nonzero once a view shadow names the resource: its entry in the
     * device's table, which DestroyHeapAndResource takes out
     * (t12ShadowResourceGone). */
    UINT64                       ShadowSerial;
    /* Reserved (tiled) resource created on the host with
     * CreateReservedResource: the tile-mapping and CopyTiles DDIs are
     * forwarded for it.  FALSE means committed backing, where the
     * mapping DDIs have nothing to do. */
    BOOL                         TiledHost;
    /* The resource has a primary allocation of its own, made by this
     * device (its own or its companion's): a list which writes it remembers
     * that (t12ListWrote).  No other allocation: the kernel refuses any but
     * a primary as a written primary (STATUS_INVALID_PARAMETER) -- the
     * companion of a back buffer a blt presents, or a resource opened from
     * another device, whose creator shows it. */
    BOOL                         KmSurface;
} TRITON12_RESOURCE_CORE;

typedef struct TRITON12_QUERYHEAP
{
    ID3D12QueryHeap             *pHeap;
} TRITON12_QUERYHEAP, *PTRITON12_QUERYHEAP;

/* Nothing: the runtime's fence is a kernel object the driver never sees
 * (tritonQueueKm12.c, t12SignalFence). */
typedef struct TRITON12_FENCE
{
    UINT                         Reserved;
} TRITON12_FENCE, *PTRITON12_FENCE;

/* A 64-bit value another thread updates: a plain load can tear on x86.
 * The x86 path writes (lock cmpxchg8b), so it is for guest-owned writable
 * memory only, never a read-only fence or feedback mapping. */
static __inline UINT64
t12Load64(volatile const UINT64 *p)
{
#ifdef _WIN64
    return *p;
#else
    return (UINT64)InterlockedCompareExchange64((volatile LONG64 *)p, 0, 0);
#endif
}

/* DDI R4 (_0040+) replaces command allocators with pools and recorders:
 * a pool owns the command memory, a recorder is the per-thread recording
 * context that targets one pool at a time, and lists reset against a
 * recorder.  The host API still thinks in allocators, so a pool carries
 * one host allocator per command-list type, created on first reset of a
 * list of that type (the pool's own create names no type). */
typedef struct TRITON12_POOL
{
    ID3D12CommandAllocator      *pAlloc[TRITON12_POOL_TYPES];
} TRITON12_POOL, *PTRITON12_POOL;

typedef struct TRITON12_RECORDER
{
    D3D12DDI_COMMAND_QUEUE_FLAGS QueueFlags;
    PTRITON12_POOL               pPool;
} TRITON12_RECORDER, *PTRITON12_RECORDER;

/* A resource a list wrote which may be shown (TRITON12_LIST.Written).  Not
 * a reference: it is the resource it was while the device's table gives it
 * Serial, as for a view shadow.  Fill: what was written is its companion,
 * by the copy a present records. */
#define TRITON12_WRITTEN_MAX 16
typedef struct TRITON12_WRITTEN
{
    struct TRITON12_RESOURCE_CORE   *pRes;
    UINT64                           Serial;
    BOOL                             Fill;
} TRITON12_WRITTEN;

typedef struct TRITON12_LIST
{
    ID3D12GraphicsCommandList10   *pList;
    TRITON12_DEVICE_CORE        *pDev;
    /* For pfnSetCommandListErrorCb: a failed Reset or Close is the list's
     * error, which the app gets from Close, not the device's. */
    D3D12DDI_HRTCOMMANDLIST      hRTList;
    /* R4: the list's API type, to pick the pool allocator at reset, and
     * whether the create-time close still awaits the runtime's paired
     * reset (a recording call before that reset would hit a closed host
     * list). */
    UINT                         ApiType;
    BOOL                         AwaitingReset;
    /* 1 + the scratch allocator pool whose recording this list still
     * references (ScratchUsers), 0 once its reset rebound it. */
    UINT                         ScratchPoolPlus1;
    /* The list's descriptors for the views it reads when it records, from
     * its first such call until it is destroyed. */
    struct TRITON12_SCRATCH     *pScratch;
    /* What the recording writes of the surfaces the kernel can show, for
     * the submission which executes it; from Reset to the next Reset. */
    TRITON12_WRITTEN             Written[TRITON12_WRITTEN_MAX];
    UINT                         cWritten;
    /* The runtime executes the list, then queues a kernel blt present. */
    BOOL                         BltFollows;
} TRITON12_LIST, *PTRITON12_LIST;

/* tritonDescriptor12.c */
void t12ShadowResourceGone(TRITON12_DEVICE_CORE *p, struct TRITON12_RESOURCE_CORE *r);
void t12ShadowDeviceFini(TRITON12_DEVICE_CORE *p);
void t12HeapShadowInit(TRITON12_DEVICE_CORE *p, PTRITON12_DESCRIPTOR_HEAP h,
                       UINT Type, UINT Count, BOOL ShaderVisible);
void t12HeapShadowFini(TRITON12_DEVICE_CORE *p, PTRITON12_DESCRIPTOR_HEAP h);
void t12ShadowCopy(TRITON12_DEVICE_CORE *p, UINT NumDest, const SIZE_T *pDestStarts,
                   const UINT *pDestSizes, UINT NumSrc, const SIZE_T *pSrcStarts,
                   const UINT *pSrcSizes, UINT Type);
/* A call of the list takes the view of kind Kind at *pHandle (a bind for
 * output, a clear): the list writes the view's resource (t12ListWrote),
 * and with the view shadow *pHandle becomes the list's own slot `Index` of
 * that kind, which holds the view the application's descriptor holds now.
 * *pHandle is left as it is when the descriptor is not one the shadow
 * knows. */
void t12ListView(PTRITON12_LIST l, UINT Kind, UINT Index,
                 D3D12_CPU_DESCRIPTOR_HANDLE *pHandle);
void t12ListScratchRewind(PTRITON12_LIST l);
/* The list's recording writes r (Fill: r's companion).  Nothing is kept for
 * a resource the kernel cannot show. */
void t12ListWrote(PTRITON12_LIST l, struct TRITON12_RESOURCE_CORE *r, BOOL Fill);
/* Entry i of what the list wrote: the resource if it is still there, else
 * NULL. */
struct TRITON12_RESOURCE_CORE *t12ListWrittenAt(PTRITON12_LIST l, UINT i, BOOL *pFill);
void t12ListScratchRelease(PTRITON12_LIST l);

/* ---------- heaps and resources opened again (tritonShare12.c) ---------- */

/* ---------- tiled resources: standard tile geometry ---------- */

/* One D3D12 tile of a 2D resource.  An "element" is a texel for an
 * uncompressed format and a 4x4 block for BC, which is the unit the tile
 * shape is defined in. */
typedef struct TRITON12_TILE_SHAPE
{
    UINT ElemBytes;      /* bytes per element */
    UINT BlockEdge;      /* texels per element edge: 1, or 4 for BC */
    UINT ElemW, ElemH;   /* tile extent in elements */
    UINT TexelW, TexelH; /* the same extent in texels */
    UINT RowBytes;       /* one element row of the tile */
} TRITON12_TILE_SHAPE;

static inline void
t12TileShape(DXGI_FORMAT fmt, TRITON12_TILE_SHAPE *out)
{
    UINT elemBytes, blockEdge = 1;
    switch (fmt) {
    case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB: case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM:
        elemBytes = 8; blockEdge = 4; break;
    case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB: case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM: case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        elemBytes = 16; blockEdge = 4; break;
    case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT: case DXGI_FORMAT_A8_UNORM:
        elemBytes = 1; break;
    case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R8G8_SNORM:
    case DXGI_FORMAT_R8G8_SINT: case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16_SNORM:
    case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_B5G6R5_UNORM: case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
        elemBytes = 2; break;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
        elemBytes = 16; break;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_SINT: case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
        elemBytes = 8; break;
    default:
        /* The broad 32-bit class (R8G8B8A8*, B8G8R8A8*, R10G10B10A2*,
         * R11G11B10, R16G16*, R32*, D32_FLOAT, D24S8, ...).  The 96-bit
         * formats land here too and are wrong for them, but D3D12 has no
         * standard tile shape for 96 bpp and forbids tiling them. */
        elemBytes = 4; break;
    }

    /* A tile holds TILE_SIZE/ElemBytes elements arranged as the squarest
     * power-of-two rectangle, the wider side first.  That reproduces
     * D3D12's standard tile-shape table: 256x256 elements at one byte
     * each, halving alternately down to 64x64 at sixteen. */
    UINT log2Elems = 0;
    while (((UINT)D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES >> log2Elems) >
           elemBytes)
        log2Elems++;

    out->ElemBytes = elemBytes;
    out->BlockEdge = blockEdge;
    out->ElemW = 1u << ((log2Elems + 1u) / 2u);
    out->ElemH = 1u << (log2Elems / 2u);
    out->TexelW = out->ElemW * blockEdge;
    out->TexelH = out->ElemH * blockEdge;
    out->RowBytes = out->ElemW * elemBytes;
}

/* ---------- shaders and pipeline state (tritonPipeline12.c) ----------
 *
 * The DDI creates the parts of a pipeline one by one and names them when it
 * creates the pipeline, where the API takes them all at once: each is kept
 * as the DDI gave it. */
typedef struct TRITON12_SHADER
{
    void   *pDxbc;   /* full container: rebuilt DXBC, or verbatim DXIL */
    SIZE_T  cbDxbc;
    BOOL    IsDxil;  /* container carries a DXIL part (forwarded verbatim) */
    /* DXIL vertex shaders: the input signature, read once at create; NULL
     * when the program could not be read. */
    TritonDxilInputSig *pDxilInputs;
    /* A geometry shader made with stream output: the DDI's declaration,
     * which names output registers.  The API names semantics, which come
     * from the shader's output signature at pipeline creation
     * (t12StreamOutputDesc). */
    BOOL    HasSo;
    D3D12DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *pSoDecl;
    UINT    cSoDecl;
    UINT    SoStrides[D3D12_SO_BUFFER_SLOT_COUNT];
    UINT    cSoStrides;
    UINT    SoRasterizedStream;
} TRITON12_SHADER, *PTRITON12_SHADER;

#define T12_SO_DECL_MAX (D3D12_SO_STREAM_COUNT * D3D12_SO_OUTPUT_COMPONENT_COUNT)

typedef struct TRITON12_BLEND    { D3D12DDI_BLEND_DESC_0010 d; }        TRITON12_BLEND;
/* _0025 layout: the _0010 desc with DepthBoundsTestEnable appended. */
typedef struct TRITON12_DS       { D3D12DDI_DEPTH_STENCIL_DESC_0025 d; } TRITON12_DS;
typedef struct TRITON12_RASTER   { D3D12DDI_RASTERIZER_DESC_0010 d; }   TRITON12_RASTER;
typedef struct TRITON12_ROOTSIG  { ID3D12RootSignature *pRS; }          TRITON12_ROOTSIG;
typedef struct TRITON12_PSO      { ID3D12PipelineState *pPSO; }         TRITON12_PSO;
typedef struct TRITON12_ELAYOUT
{
    UINT NumElements;
    D3D12DDIARG_INPUT_ELEMENT_DESC Elements[32];
} TRITON12_ELAYOUT;

/* The entry points' prototypes, each from the type of its DDI table slot,
 * and the table fills (generated, gen/triton_ddi_gen.py). */
#include "tritonDdiGen12.h"

/* _0026 keeps _0010's hRootSignature / pShaderCode / IOSignatures prefix
 * (the union gains a Mesh member), so the common store reads it as-is. */
#define T12_SHADER_0010(pArgs) ((const D3D12DDIARG_CREATE_SHADER_0010 *)(pArgs))
C_ASSERT(offsetof(D3D12DDIARG_CREATE_SHADER_0026, pShaderCode) ==
         offsetof(D3D12DDIARG_CREATE_SHADER_0010, pShaderCode));
C_ASSERT(offsetof(D3D12DDIARG_CREATE_SHADER_0026, IOSignatures) ==
         offsetof(D3D12DDIARG_CREATE_SHADER_0010, IOSignatures));

/* What the generated entry points of the later DDI revisions call
 * (tritonPipeline12.c).  pArgs75 names the mesh and amplification stages. */
HRESULT t12CreatePipelineStateImpl(D3D12DDI_HDEVICE hDevice,
                                   const D3D12DDIARG_CREATE_PIPELINE_STATE_0010 *pArgs,
                                   const D3D12DDIARG_CREATE_PIPELINE_STATE_0075 *pArgs75,
                                   D3D12DDI_HPIPELINESTATE hPipelineState,
                                   D3D12DDI_HRTPIPELINESTATE hRTPipelineState);
/* The generated entry point of the _0075 slot calls the one revision of
 * the check the driver has (tritonResourceDesc12.c). */
void APIENTRY
t12CheckResourceAllocationInfo(D3D12DDI_HDEVICE hDevice,
                               const D3D12DDIARG_CREATERESOURCE_0003 *pDesc,
                               D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS Flags,
                               UINT32 AlignmentRestriction, UINT VisibleNodeMask,
                               D3D12DDI_RESOURCE_ALLOCATION_INFO_0022 *pInfo);
void t12CreateGsWithSoCommon(D3D12DDI_HDEVICE hDevice,
                             const D3D12DDIARG_CREATE_SHADER_0010 *pShader,
                             const D3D12DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *pDecl,
                             UINT NumEntries, const UINT *pStrides, UINT NumStrides,
                             UINT RasterizedStream, D3D12DDI_HSHADER hShader);

/* The DDI view args carry the RESOURCE dimension only, so whether a view
 * is an *ARRAY view is decided from the resource, as in the D3D11 UMD
 * (tritonView.c): every view of an array resource is an array view, so a
 * shader sees the same view type for slice 0 as for any other slice.  A
 * null view has no resource and falls back to the view's own range. */
static inline BOOL
triton12ArrayView(const TRITON12_RESOURCE_CORE *r, UINT viewArraySize, UINT firstSlice)
{
    if (r && r->pResource)
        return r->Desc.DepthOrArraySize > 1;
    return viewArraySize > 1 || firstSlice;
}

/* A cube resource is a cube array when it holds more than one cube. */
static inline BOOL
triton12CubeArrayView(const TRITON12_RESOURCE_CORE *r, UINT numCubes, UINT firstFace)
{
    if (r && r->pResource)
        return r->Desc.DepthOrArraySize > 6;
    return numCubes > 1 || firstFace;
}

void t12HeapProps(const D3D12DDIARG_CREATEHEAP_0001 *pH, D3D12_HEAP_PROPERTIES *pProps);
BOOL t12IsSimpleTexture2D(const D3D12DDIARG_CREATERESOURCE_0003 *pRes);
void convert_D3D12DDI_HEAP_FLAGS_D3D12_HEAP_FLAGS(const D3D12DDI_HEAP_FLAGS *in, D3D12_HEAP_FLAGS *out);
BOOL t12RowMajorCapable(const D3D12DDIARG_CREATERESOURCE_0003 *pRes);
/* The layout of a texture being created (tritonResourceLayout12.c): on a
 * back end which creates ROW_MAJOR textures on CPU-visible heaps
 * (RowMajorOnCpuHeap), one on such a heap is asked for with that layout,
 * and the resource remembers it for its own description.  r is NULL when
 * only the description is wanted. */
void t12ResourceLayout(TRITON12_DEVICE_CORE *p, TRITON12_RESOURCE_CORE *r,
                       const D3D12DDIARG_CREATERESOURCE_0003 *pRes,
                       const D3D12_HEAP_PROPERTIES *pProps,
                       D3D12_RESOURCE_DESC *pDesc);
void t12ResourceDesc(const D3D12DDIARG_CREATERESOURCE_0003 *pR, D3D12_RESOURCE_DESC *pDesc);
VOID t12CreateShaderCommon(const struct triton_wa_config *cfg,
                           const D3D12DDIARG_CREATE_SHADER_0010 *pArgs, D3D12DDI_HSHADER hShader, const char *tag, int tessellation);

/* A capability of the adapter which is the back end's to answer
 * (tritonCaps12.c): what its snapshot `hc` says, with the workarounds of
 * `cfg` (NULL: none).  The winsys answers what is its own to (the kernel
 * driver's memory model and VA width, its queues) and calls this for the
 * rest. */
struct triton_host_caps12;
HRESULT triton12GetCapsFromHost(const struct triton_wa_config *cfg,
                                const struct triton_host_caps12 *hc,
                                const D3D12DDIARG_GETCAPS *pArgs);

/* The host objects of a root signature and of a pipeline state
 * (tritonPipeline12.c). */
ID3D12RootSignature *triton12RootSig(D3D12DDI_HROOTSIGNATURE h);
ID3D12PipelineState *triton12Pso(D3D12DDI_HPIPELINESTATE h);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TRITON_CORE12_H */
