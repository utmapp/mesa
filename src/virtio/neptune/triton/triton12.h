/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Triton D3D12 DDI: private handle structs behind the D3D12DDI_H*
 * handles.  As in triton.h for D3D11, the runtime allocates
 * the private storage (pfnCalcPrivate*Size), we place our struct in it,
 * and every wrapped Neptune COM pointer is a HOST pointer forwarded
 * verbatim through the wrapper vtbl layer.
 */

#ifndef TRITON12_H
#define TRITON12_H

#include "triton.h"   /* windows.h, d3dkmthk.h, TR_LOG plumbing */

#include <d3d12.h>
#include <d3d12umddi.h>

#include "tritonDxbc.h"
#include "tritonDxil.h"

struct triton_host_caps12;

/* Command-list types a command pool can back: DIRECT, BUNDLE, COMPUTE,
 * COPY (D3D12_COMMAND_LIST_TYPE 0..3). */
#define TRITON12_POOL_TYPES 4

typedef struct TRITON12_ADAPTER
{
    D3D12DDI_HRTADAPTER     hRTAdapter;
    /* A copy: OpenAdapter's argument block is only an input. */
    D3DDDI_ADAPTERCALLBACKS AdapterCallbacks;
    CONST D3DDDI_ADAPTERCALLBACKS *pAdapterCallbacks;
    /* Runtime handles of the filled COMMAND_LIST_3D tables (num=0
     * direct, num=1 bundle), captured in pfnFillDDITable.
     * pfnCreateCommandList must hand the right one back through
     * pfnSetCommandListDDITableCb or the runtime dispatches through a
     * NULL table. */
    D3D12DDI_HRTTABLE       hRTTableCmdList[2];
    /* Host capset TRITON_HOSTCAP_* bits (tritonSharedBridgeAdapterProbe),
     * latched at OpenAdapter12.  Gates every capability whose backing
     * varies by host backend (DXIL/SM6, FL 12_0). */
    UINT32                  HostCaps;
    /* Host feature snapshot (tritonHostCaps.h), taken on the first
     * GetCaps; every host-backed cap answer translates out of it. */
    INIT_ONCE               HostCapsOnce;
    struct triton_host_caps12 *pHostCaps12;
    /* The device the snapshot stood up.  No device adopts it, but it keeps
     * the process's own transport up until CloseAdapter, which a later
     * adapter's snapshot reuses: releasing it at once made each D3D12
     * device creation ~85 ms slower (D3DMetal). */
    ID3D12Device14           *pCapsDev;
    /* Whether a texture on a CPU-visible custom heap can be given a CPU
     * address: the host backend takes the ROW_MAJOR layout, the only one
     * with one (npt_d3d12_host_takes_row_major_texture).  Probed with the
     * caps snapshot, before GetCaps answers UMA: D3DMetal reports a
     * discrete adapter but takes the layout on Apple's unified memory, and
     * the caps report UMA where either holds. */
    BOOL                    CpuVisibleTextures;
} TRITON12_ADAPTER, *PTRITON12_ADAPTER;

/* Command queues per device tracked for cross-queue ordering.  The cap only
 * bounds the registry walk; overflow degrades to "not ordered against the
 * extras", never to incorrect behaviour. */
#define TRITON12_MAX_QUEUES 16
/* At most this many of the device's event rings are its gate rings. */
#define TRITON12_MAX_GATE_RINGS 32

struct npt_ring;

/* TRITON12_DEVICE: what translating a DDI call needs. */
typedef struct TRITON12_DEVICE_CORE {
    D3D12DDI_HRTDEVICE           hRTDevice;
    CONST D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 *pUMCallbacks;
    /* The same table when the runtime speaks 0050 or later, which adds
     * pfnCreateHwQueueCb; NULL below that version, which a host without
     * DXIL gets (triton12GetSupportedVersions). */
    CONST D3D12DDI_CORELAYER_DEVICECALLBACKS_0050 *pUMCallbacks50;

    /* Neptune COM wrappers (host-side ID3D12Device behind the wrapper
     * vtbl layer).  Populated by tritonCreateDevice12 via
     * npt_d3d12_create_device_internal. */
    ID3D12Device14                *pDev;
    /* Host TiledResourcesTier (D3D12_OPTIONS on the inner device),
     * probed once at device create.  >= 1 means the host backs reserved
     * resources sparsely and honours UpdateTileMappings, so
     * t12CreateHeapAndResource forwards CreateReservedResource; 0 takes
     * the committed backing instead. */
    UINT                         HostTiledTier;
    /* The host maps a texture's memory in rows and takes that layout
     * (the adapter's probe, read when the device is created). */
    BOOL                         CpuVisibleTextures;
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
} TRITON12_DEVICE_CORE;

/* TRITON12_DEVICE: the kernel side. */
typedef struct TRITON12_DEVICE_KM {
    PTRITON12_ADAPTER            pAdapter;
    D3DDDI_DEVICECALLBACKS       KTCallbacks;
    /* Rings set aside for hardware-queue submissions: 0 not asked yet,
     * 1 yes, -1 the host has none to spare (t12HwQueueEnabled). */
    int                          HwQueueRings;
    /* The host queue which lets the batches of every command queue start,
     * one after the other has ended (npt_d3d12_queue_gate_submit).  Made
     * with the first texture made for simultaneous access, under QueueLock
     * (triton12SerialBatchesOn). */
    ID3D12CommandQueue          *pSerialQueue;
    /* Set once pSerialQueue exists, for good (read with ReadAcquire): from
     * then on the batches go through it. */
    BOOL                         SerialBatches;
    /* As TRITON_DEVICE.pNptDevice. */
    struct npt_device           *pNptDevice;
    /* Serialises triton12RegisterSharedBlob: the present thread and the
     * runtime's CheckResourceAllocationHandle can both replace the same
     * resource's placeholder, and the replacement frees by resource, so
     * an unserialised second caller would free the export the first one
     * just minted. */
    SRWLOCK                      KmAllocLock;
    /* What the allocations of this device's heaps and committed resources
     * name, for pfnOpenHeapAndResource (tritonShare12.c). */
    SRWLOCK                      ShareLock;
    struct TRITON12_SHARE_ENTRY *Share;
    UINT                         ShareCap;
    UINT                         ShareFree;   /* index + 1 */
    UINT64                       ShareSerial;
    UINT64                       ShareId;
    /* Escapes, runtime virtio context and residency requests on the
     * runtime's kernel device (tritonKm.h); its lock is QueueLock. */
    TRITON_KM                    Km;

    /* ---- cross-queue submission ordering (see t12OrderAgainstSiblings) ----
     *
     * Registry of this device's command queues.  Needed because the app's
     * cross-queue GPU waits never reach the host: the D3D12 runtime services
     * fences through dxgkrnl monitored-fence packets and never calls
     * pfnWaitForFence, while t12ExecuteCommandLists forwards the real work to
     * the host over the ring in user mode.  dxgkrnl parks only the kernel
     * packets, so the host sees two independent Vulkan queues with no
     * ordering at all.
     *
     * Guarded by QueueLock, which is only ever taken around the (tiny)
     * registry walk -- never while calling into the inner device. */
    CRITICAL_SECTION             QueueLock;
    BOOL                         QueueLockInit;
    struct TRITON12_QUEUE       *Queues[TRITON12_MAX_QUEUES];
    UINT                         QueueCount;
    /* Event rings set aside for the queues' gates (npt_event_gate_arm),
     * each to the queue which fewest queues use (GateRingUsers, under
     * QueueLock): a gate carries its own arm, so queues may share one. */
    UINT                         GateRings;
    UINT                         GateRingUsers[TRITON12_MAX_GATE_RINGS];

    /* ---- tile-mapping decode edge (see t12UpdateTileMappings) ----
     *
     * Where in which ring the most recent forwarded tile-mapping update
     * sits.  Work on any OTHER ring that could consume the mapping waits
     * for the host to have decoded past this point first.  Also guarded by
     * QueueLock; cleared when the owning queue goes away. */
    struct npt_ring             *TileMapRing;
    UINT32                       TileMapSeqno;
} TRITON12_DEVICE_KM;

typedef struct TRITON12_DEVICE {
    TRITON12_DEVICE_CORE         core;
    TRITON12_DEVICE_KM           km;
} TRITON12_DEVICE, *PTRITON12_DEVICE;

static inline PTRITON12_DEVICE
triton12Device(D3D12DDI_HDEVICE hDevice)
{
    return (PTRITON12_DEVICE)hDevice.pDrvPrivate;
}

/* Whether textures on CPU-visible heaps are built ROW_MAJOR for CPU access
 * (see TRITON12_ADAPTER). */
BOOL triton12CpuVisibleTextures(PTRITON12_ADAPTER pAdapter);

typedef struct TRITON12_DESCRIPTOR_HEAP
{
    ID3D12DescriptorHeap        *pHeap;
} TRITON12_DESCRIPTOR_HEAP, *PTRITON12_DESCRIPTOR_HEAP;

/* The entry of the device's share table a heap or resource belongs to.
 * Serial 0: none. */
typedef struct TRITON12_SHARE_REF
{
    UINT32                       Slot;
    UINT64                       Serial;
} TRITON12_SHARE_REF;

/* The end of the private data of every allocation this driver makes: which
 * entry of which device's share table the allocation belongs to. */
#pragma pack(push, 1)
typedef struct TRITON12_SHARE_KEY
{
    UINT32                       Magic;
    UINT32                       Pid;
    UINT64                       Device;
    UINT32                       Slot;
    UINT32                       Reserved;
    UINT64                       Serial;
} TRITON12_SHARE_KEY;
#pragma pack(pop)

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

/* TRITON12_HEAP: the kernel side. */
typedef struct TRITON12_HEAP_KM {
    /* Residency-only placeholder for a heap created without a covering
     * buffer; 0 when the heap+buffer shape carried the allocation on the
     * buffer resource instead. */
    D3DKMT_HANDLE                hKMAllocation;
    /* The runtime resource hKMAllocation was minted against: the handle
     * pfnDeallocateCb must be given to release it. */
    HANDLE                       hRTAllocResource;
    /* The share entry of this heap; the same one as its resource's, when
     * it was created or opened with one. */
    TRITON12_SHARE_REF           Share;
} TRITON12_HEAP_KM;

typedef struct TRITON12_HEAP {
    TRITON12_HEAP_CORE           core;
    TRITON12_HEAP_KM             km;
} TRITON12_HEAP, *PTRITON12_HEAP;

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
    /* Reserved (tiled) resource created on the host with
     * CreateReservedResource: the tile-mapping and CopyTiles DDIs are
     * forwarded for it.  FALSE means committed backing, where the
     * mapping DDIs have nothing to do. */
    BOOL                         TiledHost;
} TRITON12_RESOURCE_CORE;

/* TRITON12_RESOURCE: the kernel side. */
typedef struct TRITON12_RESOURCE_KM {
    D3DKMT_HANDLE                hKMAllocation;
    /* Present-copy companion.  Simple-2D render targets are created as
     * NATIVE host textures; hKMAllocation names this same-desc SHARED
     * linear surface instead, created beside them purely so the swapchain
     * machinery has a KM allocation to hold.  t12Present copies the
     * rendered frame into it ahead of the present's GPU-done gate, so
     * consumers (DWM, scanout) sample a GPU-complete frame.  A non-RT
     * texture gets one at its first present (t12Present).  NULL for
     * buffers, primaries (still shared directly) and textures never
     * presented. */
    ID3D12Resource              *pCompanion;
    /* t12Present cannot build a companion for this present source: its
     * shape has no shared surface, or the host refused the create.  Not
     * retried; any other failure is retried at the next present. */
    BOOL                         CompanionFailed;
    /* hKMAllocation is the residency-only placeholder from
     * triton12RegisterResidencyAlloc rather than a shared blob: it names no
     * memory, so a kernel present of it copies nothing.  t12Present gives
     * a present source a companion in its place where the source's shape
     * allows one. */
    BOOL                         ResidencyOnlyAlloc;
    /* hKMAllocation is the allocation of an opened resource: the runtime's
     * to close, and nothing to replace with an export. */
    BOOL                         OpenedAlloc;
    TRITON12_SHARE_REF           Share;
} TRITON12_RESOURCE_KM;

typedef struct TRITON12_RESOURCE {
    TRITON12_RESOURCE_CORE       core;
    TRITON12_RESOURCE_KM         km;
} TRITON12_RESOURCE, *PTRITON12_RESOURCE;

typedef struct TRITON12_QUERYHEAP
{
    ID3D12QueryHeap             *pHeap;
} TRITON12_QUERYHEAP, *PTRITON12_QUERYHEAP;

typedef struct TRITON12_FENCE
{
    ID3D12Fence                 *pFence;
} TRITON12_FENCE, *PTRITON12_FENCE;

/* TRITON12_QUEUE: what translating a DDI call needs. */
typedef struct TRITON12_QUEUE_CORE {
    ID3D12CommandQueue          *pQueue;
    PTRITON12_DEVICE             pDev;
    /* Per-queue kernel context (pfnCreateContextVirtualCb): the runtime
     * binds it to hRTCommandQueue and performs its kernel-side fence
     * signals/waits against it -- without one, Queue::Signal throws
     * STATUS_INVALID_PARAMETER. */
    D3D12DDI_HRTCOMMANDQUEUE     hRTCommandQueue;
} TRITON12_QUEUE_CORE;

/* TRITON12_QUEUE: the kernel side. */
typedef struct TRITON12_QUEUE_KM {
    HANDLE                       hKMContext;
    /* With a runtime of DDI 0050 or later, hKMContext is a context of the
     * scheduler's hardware node and HwQueue its hardware queue: the fence
     * packets and presents of the runtime go through it, and so does each
     * ExecuteCommandLists, as one submission (t12HwQueueSubmit).  The host
     * queue waits for StartValue on pStartFence ahead of the lists and the
     * submission's payload signals it, so the lists start when the scheduler
     * says so; the submission completes when the drain fence has the value
     * signalled behind them.  SubmitLock keeps what goes on the wire and
     * what goes to the scheduler in one order.  Without HasHwQueue the gate
     * below does the completion half on a queue of its own and nothing does
     * the start half. */
    struct wddm_virtgpu_hw_queue HwQueue;
    BOOL                         HasHwQueue;
    ID3D12Fence                 *pStartFence;
    UINT64                       StartValue;
    SRWLOCK                      SubmitLock;
    /* Without HasHwQueue only.  Monitored-fence gate state: the runtime
     * services app fences through dxgkrnl packets on hKMContext, which run
     * when the context is not waiting.  Per ECL batch we Signal pDrainFence
     * on the inner host queue, submit the GATE_WAIT to GateQueue (the
     * payload of a submission the host answers when the GPU truly reached
     * DrainValue; GateLock keeps the queue's submissions in order), and have
     * hKMContext wait for that queue's progress fence -- making every fence
     * the app observes GPU-true.  The gates of a queue complete in order, so
     * each queue has a hardware queue of its own (and the context that one
     * is on).  See tritonQueue12.c. */
    struct wddm_exec_context_virtual            GateCtx;
    struct wddm_virtgpu_hw_queue   GateQueue;
    BOOL                         HasGateCtx;
    BOOL                         HasGateQueue;
    SRWLOCK                      GateLock;
    /* The queue's gate ring + 1; 0: none, the queue is not gated. */
    UINT                         GateRingPlus1;
    ID3D12Fence                 *pDrainFence;
    /* Guards DrainValue and the Signal that publishes it (t12DrainSignal). */
    SRWLOCK                      DrainLock;
    UINT64                       DrainValue;
    /* Highest drain value whose Signal is already encoded into the wire
     * ring.  Cross-queue ordering must wait only on values a sibling has
     * actually sent: a Wait on a value whose Signal is not yet in the
     * ring is never resolved by the host's in-order submission. */
    UINT64                       DrainVisible;
    /* High-resolution 1 ms slice timer for the present wait.  The drain
     * fence's completed value is published through its feedback slot on a
     * ~100 us host cadence -- a faster path than the KMD completion event
     * (SEOC -> host eventfd -> sync worker -> virtio -> DPC -> waiter pool,
     * a multiple-ms floor on the D3D11 side) -- so t12Present polls the
     * value on 1 ms slices with the event as only a wake hint.  A
     * HIGH_RESOLUTION waitable timer, not a Wait timeout: timeouts quantize
     * to the process timer resolution (15.6 ms unless the app raised it). */
    HANDLE                       hPresentPaceTimer;
    /* Slot in pDev->Queues, and the highest drain value this queue has already
     * ordered itself behind for each sibling slot.  Keeping the high-water
     * mark stops us re-emitting a Wait for work we are already ordered after,
     * which would otherwise add one wait per sibling per ECL for the whole
     * run. */
    UINT                         Slot;
    UINT64                       XQueueSeen[TRITON12_MAX_QUEUES];
    /* Present-copy rig (companion resources, tritonPresent12.c): one list
     * re-recorded against a small allocator ring.  A ring rather than one
     * allocator because a KMD-gated present returns with its copy still
     * in flight; CopyAllocValue[i] is the drain-fence value whose
     * completion proves allocator i's list has executed and it is safe to
     * Reset.  Built lazily at the first companion present; presents on a
     * queue are runtime-serialised, so no lock. */
#define TRITON12_COPY_RING 4
    ID3D12CommandAllocator      *pCopyAlloc[TRITON12_COPY_RING];
    UINT64                       CopyAllocValue[TRITON12_COPY_RING];
    ID3D12GraphicsCommandList10   *pCopyList;
    UINT                         CopyIdx;
    BOOL                         CopyRigDead; /* build failed; don't retry */
} TRITON12_QUEUE_KM;

typedef struct TRITON12_QUEUE {
    TRITON12_QUEUE_CORE          core;
    TRITON12_QUEUE_KM            km;
} TRITON12_QUEUE, *PTRITON12_QUEUE;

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

/* Mint the queue's next drain value, Signal it on the host queue and
 * publish it as DrainVisible, as one step: values minted concurrently
 * must reach the wire in order, or the fence override sees a Signal below
 * its high-water mark, treats the fence as rewound and drops its
 * completed-value fast paths for good.  Returns the Signal's HRESULT;
 * *pValue gets the minted value either way. */
static __inline HRESULT
t12DrainSignal(PTRITON12_QUEUE q, UINT64 *pValue)
{
    AcquireSRWLockExclusive(&q->km.DrainLock);
    const UINT64 v = ++q->km.DrainValue;
    const HRESULT hr = ID3D12CommandQueue_Signal(q->core.pQueue, q->km.pDrainFence, v);
    if (SUCCEEDED(hr))
        InterlockedExchange64((volatile LONG64 *)&q->km.DrainVisible, (LONG64)v);
    ReleaseSRWLockExclusive(&q->km.DrainLock);
    *pValue = v;
    return hr;
}

typedef struct TRITON12_ALLOCATOR
{
    ID3D12CommandAllocator      *pAlloc;
} TRITON12_ALLOCATOR, *PTRITON12_ALLOCATOR;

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

typedef struct TRITON12_LIST
{
    ID3D12GraphicsCommandList10   *pList;
    PTRITON12_DEVICE             pDev;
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
} TRITON12_LIST, *PTRITON12_LIST;

/* Each object family installs its own slots into the tables the runtime
 * hands to pfnFillDDITable. */
/* Park the queue's kernel context behind the GPU completion of everything
 * submitted to its host queue so far (see tritonQueue12.c).  FALSE when no
 * gate was submitted, so nothing holds the context back. */
BOOL triton12QueueGate(PTRITON12_QUEUE q);

/* As tritonReportLost: the transport lost its host, the runtime is to remove
 * the device.  TRUE when it was lost. */
static inline BOOL
triton12ReportLost(PTRITON12_DEVICE p)
{
    if (!npt_device_lost(p->km.pNptDevice))
        return FALSE;
    p->core.pUMCallbacks->pfnSetErrorCb(p->core.hRTDevice, D3DDDIERR_DEVICEREMOVED);
    return TRUE;
}
void triton12SerialBatchesOn(PTRITON12_DEVICE p);
UINT64 triton12HwQueueBatchBegin(PTRITON12_QUEUE q);
UINT64 triton12HwQueueBatchEnd(PTRITON12_QUEUE q, UINT64 start);
/* Host objects of handles, for the generated list entry points. */
ID3D12RootSignature *triton12RootSig(D3D12DDI_HROOTSIGNATURE h);
ID3D12PipelineState *triton12Pso(D3D12DDI_HPIPELINESTATE h);
/* _0033 overrides: only the slots whose DDI signature changed past _0022
 * (the tables share member order, so the _0022 image is copied first). */
/* _0043: pools/recorders replace allocators; lists create without one. */
/* _0062: queue create takes a scheduling group (never created), present
 * moves its handles into broadcast arrays / an optional contexts struct,
 * and the meta-command / state-object / raytracing / VRS slots get
 * bodies that report "none" rather than the generic stub. */
/* _0080/_0074: the PSO args gain the mesh/amplification shader handles
 * (read by the _0075 PSO create), the resource desc a sampler-feedback mip
 * region the handlers never read; DispatchMesh and the mesh shader creates
 * are forwarded and the remaining new slots report "none". */

/* Give a presentable committed resource its shared-blob KM allocation,
 * which the runtime's kernel present needs to flip it.  pSurf is the host
 * surface whose blob backs the allocation: NULL exports r->pResource
 * itself (the resource IS the shared surface — primaries), non-NULL
 * exports that surface instead (the present-copy companion) while the
 * allocation is still registered against r's runtime handle. */
BOOL triton12RegisterSharedBlob(PTRITON12_DEVICE p, PTRITON12_RESOURCE r,
                                BOOL primary, ID3D12Resource *pSurf);

/* Give a resource a KM allocation that names no memory, so runtime-serviced
 * residency operations accept it (a VIRTIO_WDDM_ALLOCATE_BLOB with mem 0, no
 * flags and no format: the kernel driver makes no host resource for it).  Returns FALSE when the resource already has one or the
 * allocation callback is unavailable. */
BOOL triton12RegisterResidencyAlloc(PTRITON12_DEVICE p, PTRITON12_RESOURCE r);
/* Free a KM allocation this driver minted with pfnAllocateCb (shared blob
 * or residency-only placeholder) and clear *phAllocation.  The runtime does
 * not free driver-minted allocations with the resource.  Every such
 * allocation is minted against a runtime resource (ALLOCATE.hResource), and
 * the runtime refuses to free those by HandleList (E_INVALIDARG; they then
 * stay committed until the process exits): hRTResource must be the handle
 * the allocation was minted against, and the free releases every allocation
 * associated with it. */
void triton12DeallocateKM(PTRITON12_DEVICE p, HANDLE hRTResource,
                          D3DKMT_HANDLE *phAllocation);

/* Give r a shared linear companion surface whose blob backs its KM
 * allocation (the present copies the frame into it); desc/props are
 * the resource's own.  Replaces a residency-only placeholder.  Returns
 * the host's answer to the create, or E_FAIL when registering the blob
 * failed. */
HRESULT triton12CreateCompanion(PTRITON12_DEVICE p, PTRITON12_RESOURCE r,
                             const D3D12_HEAP_PROPERTIES *props,
                             const D3D12_RESOURCE_DESC *desc);

/* The bare allocation, for objects with no TRITON12_RESOURCE (standalone
 * heaps).  Returns 0 on failure. */
D3DKMT_HANDLE triton12AllocResidencyOnly(PTRITON12_DEVICE p,
                                         HANDLE hRTResource,
                                         const TRITON12_SHARE_REF *share);

/* ---------- heaps and resources opened again (tritonShare12.c) ---------- */

void triton12ShareInit(PTRITON12_DEVICE p);
void triton12ShareFini(PTRITON12_DEVICE p);
/* A new entry for a heap, a committed resource or both, with nothing in it
 * yet; ref stays empty when there is no memory for one. */
void triton12ShareReserve(PTRITON12_DEVICE p, TRITON12_SHARE_REF *ref);
/* Put the host objects of h and r into the entry: from here on it can be
 * opened. */
void triton12SharePublish(PTRITON12_DEVICE p, const TRITON12_SHARE_REF *ref,
                          PTRITON12_HEAP h, PTRITON12_RESOURCE r);
/* One user of the entry less; the last one frees it.  Clears ref. */
void triton12ShareRelease(PTRITON12_DEVICE p, TRITON12_SHARE_REF *ref);
/* The key for the private data of an allocation of ref's heap or resource
 * (all zero for an empty ref). */
void triton12ShareKey(PTRITON12_DEVICE p, const TRITON12_SHARE_REF *ref,
                      TRITON12_SHARE_KEY *key);
/* Fill the zeroed h and r of an open from the entry which the private data
 * of the opened allocation names.  FALSE when it names none of this
 * device. */
BOOL triton12ShareOpen(PTRITON12_DEVICE p, const void *priv, UINT privSize,
                       PTRITON12_HEAP h, PTRITON12_RESOURCE r);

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
/* _0025 layout: the _0010 desc with DepthBoundsTestEnable appended.  The
 * R3 (_0022) table hands the shorter desc, which leaves the flag clear. */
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

/* What the generated entry points of the later DDI revisions call
 * (tritonPipeline12.c).  pArgs75 names the mesh and amplification stages,
 * NULL from the 0022 table. */
HRESULT t12CreatePipelineStateImpl(D3D12DDI_HDEVICE hDevice,
                                   const D3D12DDIARG_CREATE_PIPELINE_STATE_0010 *pArgs,
                                   const D3D12DDIARG_CREATE_PIPELINE_STATE_0075 *pArgs75,
                                   D3D12DDI_HPIPELINESTATE hPipelineState,
                                   D3D12DDI_HRTPIPELINESTATE hRTPipelineState);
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
triton12ArrayView(PTRITON12_RESOURCE r, UINT viewArraySize, UINT firstSlice)
{
    if (r && r->core.pResource)
        return r->core.Desc.DepthOrArraySize > 1;
    return viewArraySize > 1 || firstSlice;
}

/* A cube resource is a cube array when it holds more than one cube. */
static inline BOOL
triton12CubeArrayView(PTRITON12_RESOURCE r, UINT numCubes, UINT firstFace)
{
    if (r && r->core.pResource)
        return r->core.Desc.DepthOrArraySize > 6;
    return numCubes > 1 || firstFace;
}

void t12HeapProps(const D3D12DDIARG_CREATEHEAP_0001 *pH, D3D12_HEAP_PROPERTIES *pProps);
BOOL t12IsSimpleTexture2D(const D3D12DDIARG_CREATERESOURCE_0003 *pRes);
void convert_D3D12DDI_HEAP_FLAGS_D3D12_HEAP_FLAGS(const D3D12DDI_HEAP_FLAGS *in, D3D12_HEAP_FLAGS *out);
BOOL t12RowMajorCapable(const D3D12DDIARG_CREATERESOURCE_0003 *pRes);
/* The layout of a texture being created (tritonResourceLayout12.c): on a host
 * which maps a texture in rows, one on a CPU-visible heap is asked for with
 * that layout, and the resource remembers it for its own description.  r is
 * NULL when only the description is wanted. */
void t12ResourceLayout(TRITON12_DEVICE_CORE *p, TRITON12_RESOURCE_CORE *r,
                       const D3D12DDIARG_CREATERESOURCE_0003 *pRes,
                       const D3D12_HEAP_PROPERTIES *pProps,
                       D3D12_RESOURCE_DESC *pDesc);
void t12ResourceDesc(const D3D12DDIARG_CREATERESOURCE_0003 *pR, D3D12_RESOURCE_DESC *pDesc);
VOID t12CreateShaderCommon(const D3D12DDIARG_CREATE_SHADER_0010 *pArgs, D3D12DDI_HSHADER hShader, const char *tag, int tessellation);

/* A capability of the adapter which is the host's to answer
 * (tritonCaps12.c); hostCaps is the capset's TRITON_HOSTCAP_* word. */
struct triton_host_caps12;
HRESULT triton12GetCapsFromHost(const struct triton_host_caps12 *hc, UINT32 hostCaps,
                                const D3D12DDIARG_GETCAPS *pArgs);
#endif /* TRITON12_H */
