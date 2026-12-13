/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The D3D12 driver's adapter, device, heaps, resources and queues whole:
 * each core with the kernel side.
 */

#ifndef TRITON_DEVICE12_H
#define TRITON_DEVICE12_H

#ifdef TRITON_LAYER_NO_WINSYS
#error "winsys headers are not for the translation and workaround layers"
#endif

#include "tritonDevice.h"
#include "tritonCore12.h"

#ifdef __cplusplus
extern "C" {
#endif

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
    /* What the host is: read when the adapter is opened. */
    struct triton_adapter_info Info;
    /* Whether D3D12 is offered at all (tritonAdapterInfoOffersD3D12),
     * latched at OpenAdapter12. */
    BOOL                    OffersD3D12;
    /* Host feature snapshot (tritonHostCaps.h), taken on the first
     * GetCaps; every host-backed cap answer translates out of it. */
    INIT_ONCE               HostCapsOnce;
    struct triton_host_caps12 *pHostCaps12;
    /* Set once a device has found ID3D12GraphicsCommandList10 on the host,
     * so the devices after it need not ask (triton12CreateDevice). */
    volatile LONG           HostHasList10;
} TRITON12_ADAPTER, *PTRITON12_ADAPTER;

/* Command queues per device tracked for cross-queue ordering.  The cap only
 * bounds the registry walk; overflow degrades to "not ordered against the
 * extras", never to incorrect behaviour. */
#define TRITON12_MAX_QUEUES 16
/* At most this many of the device's event rings are its gate rings. */
#define TRITON12_MAX_GATE_RINGS 32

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
    /* Every queue with a drain fence, in the registry or past its end,
     * linked through TRITON12_QUEUE_KM.pNextQueue under QueueLock: the
     * queues triton12SettleUngated waits for. */
    struct TRITON12_QUEUE       *pAllQueues;
    /* The last TRITON12_QUEUE_KM.Serial given, under QueueLock. */
    UINT64                       LastQueueSerial;
    /* A wait for the host's queue ran out of time (t12WaitHostDrain): the
     * host is stuck, and nothing of this device waits for it again. */
    volatile LONG                HostDrainGaveUp;
    /* Event rings set aside for the queues' gates (npt_event_gate_arm),
     * each to the queue which fewest queues use (GateRingUsers, under
     * QueueLock): a gate carries its own arm, so queues may share one. */
    UINT                         GateRings;
    UINT                         GateRingUsers[TRITON12_MAX_GATE_RINGS];
} TRITON12_DEVICE_KM;

typedef struct TRITON12_DEVICE {
    TRITON12_DEVICE_CORE         core;
    TRITON12_DEVICE_KM           km;
} TRITON12_DEVICE, *PTRITON12_DEVICE;
/* The translation and workaround layers reach the core through the
 * runtime's handle (pDrvPrivate), which points at the whole object. */
_Static_assert(offsetof(TRITON12_DEVICE, core) == 0, "core first");

static inline PTRITON12_DEVICE
triton12Device(D3D12DDI_HDEVICE hDevice)
{
    return (PTRITON12_DEVICE)hDevice.pDrvPrivate;
}

/* Whether textures on CPU-visible heaps are built ROW_MAJOR for CPU access
 * (see TRITON12_ADAPTER). */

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
_Static_assert(offsetof(TRITON12_HEAP, core) == 0, "core first");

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
_Static_assert(offsetof(TRITON12_RESOURCE, core) == 0, "core first");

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
    /* The drain value the host was last waited for outside the scheduler
     * (triton12SettleUngated), under the device's QueueLock. */
    UINT64                       SettledValue;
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
     * is on).  See tritonQueueKm12.c. */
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
    /* Slot in pDev->Queues, and the highest drain value this queue has already
     * ordered itself behind for each sibling slot.  Keeping the high-water
     * mark stops us re-emitting a Wait for work we are already ordered after,
     * which would otherwise add one wait per sibling per ECL for the whole
     * run. */
    UINT                         Slot;
    UINT64                       XQueueSeen[TRITON12_MAX_QUEUES];
    /* The next of the device's queues (TRITON12_DEVICE_KM.pAllQueues), and
     * which queue this is among them: the runtime may give a new queue the
     * memory of a destroyed one. */
    struct TRITON12_QUEUE       *pNextQueue;
    UINT64                       Serial;
    /* Present-copy rig (companion resources, tritonPresent12.c): one list
     * re-recorded against one of a few allocators.  More than one because
     * a present returns with its copy still in flight; CopyAllocValue[i]
     * is the drain-fence value whose completion proves allocator i's list
     * has executed and it is safe to Reset (UINT64_MAX: never).  An
     * allocator is made when none is free, up to TRITON12_COPY_ALLOCS;
     * past that a present waits for the oldest.  Presents on a queue are
     * runtime-serialised, so no lock. */
#define TRITON12_COPY_ALLOCS 32
    ID3D12CommandAllocator      *pCopyAlloc[TRITON12_COPY_ALLOCS];
    UINT64                       CopyAllocValue[TRITON12_COPY_ALLOCS];
    UINT                         CopyAllocCount;
    ID3D12GraphicsCommandList10   *pCopyList;
    BOOL                         CopyRigDead; /* build failed; don't retry */
} TRITON12_QUEUE_KM;

typedef struct TRITON12_QUEUE {
    TRITON12_QUEUE_CORE          core;
    TRITON12_QUEUE_KM            km;
} TRITON12_QUEUE, *PTRITON12_QUEUE;
_Static_assert(offsetof(TRITON12_QUEUE, core) == 0, "core first");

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

/* Each object family installs its own slots into the tables the runtime
 * hands to pfnFillDDITable. */
/* Park the queue's kernel context behind the GPU completion of everything
 * submitted to its host queue so far (see tritonQueueKm12.c).  FALSE when the
 * gate could not be submitted, which means the host or the kernel device is
 * gone: the caller loses the device.  A queue with nothing to gate it, or a
 * context the kernel would not park, runs its fences early and gets TRUE.
 * pPrimaries: the allocations of the surfaces the kernel can show which the
 * queue's work wrote since its last submission, named in this one. */
BOOL triton12QueueGate(PTRITON12_QUEUE q, const D3DKMT_HANDLE *pPrimaries,
                       UINT cPrimaries);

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
void triton12SettleUngated(TRITON12_DEVICE_CORE *pCore);
UINT64 triton12HwQueueBatchEnd(PTRITON12_QUEUE q, UINT64 start,
                               const D3DKMT_HANDLE *pPrimaries, UINT cPrimaries);
/* ---- the Neptune client's, for the device core's callbacks ---- */

/* A D3D12 command list's own descriptors (npt_overrides_d3d12_list.c). */
/* Create*View on the device, sent in the list's stream: the host writes the
 * descriptor when it runs the list's calls, ahead of the call which reads
 * it.  For descriptors which belong to that list alone. */
void npt_d3d12_list_create_rtv(void *list_wrapper, void *device_wrapper,
                               ID3D12Resource *pResource,
                               const D3D12_RENDER_TARGET_VIEW_DESC *pDesc,
                               D3D12_CPU_DESCRIPTOR_HANDLE Dest);
void npt_d3d12_list_create_dsv(void *list_wrapper, void *device_wrapper,
                               ID3D12Resource *pResource,
                               const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc,
                               D3D12_CPU_DESCRIPTOR_HANDLE Dest);
void npt_d3d12_list_create_uav(void *list_wrapper, void *device_wrapper,
                               ID3D12Resource *pResource,
                               ID3D12Resource *pCounterResource,
                               const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc,
                               D3D12_CPU_DESCRIPTOR_HANDLE Dest);

/* npt_entry_d3d12.c (aliased to the public export by d3d12.def): the
 * client's D3D12SerializeVersionedRootSignature, which serializes on the
 * host. */
HRESULT __stdcall
npt_D3D12SerializeVersionedRootSignature(
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *pRootSignature,
    ID3DBlob **ppBlob, ID3DBlob **ppErrorBlob);

/* What the generated entry points of the _0043 and _0075 slots call: the
 * one revision of heap-and-resource creation and opening the driver has
 * (tritonResourceKm12.c). */
D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY
t12CalcPrivateHeapAndResourceSizes(D3D12DDI_HDEVICE hDevice,
                                   const D3D12DDIARG_CREATEHEAP_0001 *pHeap,
                                   const D3D12DDIARG_CREATERESOURCE_0003 *pRes);
HRESULT APIENTRY
t12CreateHeapAndResource(D3D12DDI_HDEVICE hDevice,
                         const D3D12DDIARG_CREATEHEAP_0001 *pHeap,
                         D3D12DDI_HHEAP hHeap, D3D12DDI_HRTRESOURCE hRTResource,
                         const D3D12DDIARG_CREATERESOURCE_0003 *pRes,
                         const D3D12DDI_CLEAR_VALUES *pClearValues,
                         D3D12DDI_HRESOURCE hResource);
D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY
t12CalcPrivateOpenedHeapAndResourceSizes(D3D12DDI_HDEVICE hDevice,
                                         const D3D12DDIARG_OPENHEAP_0003 *pOpen);
HRESULT APIENTRY
t12OpenHeapAndResource(D3D12DDI_HDEVICE hDevice,
                       const D3D12DDIARG_OPENHEAP_0003 *pOpen,
                       D3D12DDI_HHEAP hHeap, D3D12DDI_HRTRESOURCE hRTResource,
                       D3D12DDI_HRESOURCE hResource);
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

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TRITON_DEVICE12_H */
