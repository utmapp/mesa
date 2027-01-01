/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Windows-specific D3D12 state for adapters, devices, heaps, resources and
 * queues. Embed the translation core first in runtime-owned objects.
 */

#ifndef TRITON_DEVICE12_H
#define TRITON_DEVICE12_H

#ifdef TRITON_LAYER_NO_WINSYS
#error "winsys headers are not for the translation and workaround layers"
#endif

#include "triton_device.h"
#include "triton_core12.h"

#include "util/simple_mtx.h"
#include "util/u_atomic.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct TRITON12_ADAPTER
{
    D3D12DDI_HRTADAPTER     rt_adapter;
    /* A copy: OpenAdapter's argument block is only an input. */
    D3DDDI_ADAPTERCALLBACKS adapter_callbacks_copy;
    CONST D3DDDI_ADAPTERCALLBACKS *adapter_callbacks;
    /* Runtime handles of the filled COMMAND_LIST_3D tables (num=0
     * direct, num=1 bundle), captured in pfnFillDDITable.
     * pfnCreateCommandList must hand the right one back through
     * pfnSetCommandListDDITableCb or the runtime dispatches through a
     * NULL table. */
    D3D12DDI_HRTTABLE       rt_table_cmd_list[2];
    /* Cache the host identity at adapter open. */
    struct triton_adapter_info info;
    /* Whether D3D12 is offered at all (triton_adapter_info_offers_d3d12),
     * latched at OpenAdapter12. */
    BOOL                    offers_d3d12;
    /* Host features captured at OpenAdapter12 for subsequent capability
     * queries. */
    struct triton_host_caps12 host_caps12;
    /* Cache a successful ID3D12GraphicsCommandList10 probe across devices on
     * this adapter. */
    int                     host_has_list10;
} TRITON12_ADAPTER, *PTRITON12_ADAPTER;

/* Maximum number of queues to drain per pass in triton12_settle_ungated. */
#define TRITON12_MAX_QUEUES 16
/* Maximum number of event rings reserved for submission gates. */
#define TRITON12_MAX_GATE_RINGS 32

/* Kernel state for a D3D12 device. */
typedef struct TRITON12_DEVICE_KM {
    PTRITON12_ADAPTER            adapter;
    D3DDDI_DEVICECALLBACKS       kt_callbacks;
    /* Serialize batches across command queues once a texture permits
     * simultaneous access. Create this host queue on demand under queue_lock.
     */
    ID3D12CommandQueue          *serial_queue;
    /* Publish serial_queue before setting this flag. Serialization stays
     * enabled for the lifetime of the device. */
    BOOL                         serial_batches;
    /* As TRITON_DEVICE.npt_device. */
    struct npt_device           *npt_device;
    /* Present and CheckResourceAllocationHandle can race to replace the same
     * placeholder. Serialize the replacement because freeing by resource
     * would also free a concurrent export. */
    simple_mtx_t                 km_alloc_lock;
    /* Share table used by pfnOpenHeapAndResource to recover heaps and
     * committed resources. */
    simple_mtx_t                 share_lock;
    struct TRITON12_SHARE_ENTRY *share;
    UINT                         share_cap;
    UINT                         share_free;   /* index + 1 */
    UINT64                       share_serial;
    UINT64                       share_id;
    /* Kernel callbacks, virtio context and residency requests for the
     * runtime's device. Protected by queue_lock. */
    TRITON_KM                    km;

    /* Hold queue_lock only for short operations on the queue and ring lists.
     * Creating serial_queue is the only host call made under this lock. */
    simple_mtx_t                 queue_lock;
    /* List of queues to check before releasing a host object. Protected by
     * queue_lock. */
    struct TRITON12_QUEUE       *all_queues;
    /* Last queue serial assigned under queue_lock. */
    UINT64                       last_queue_serial;
    /* Stop waiting for this device's host queues after a drain timeout. */
    int                          host_drain_gave_up;
    /* Assign each new queue to the least used gate ring. Gates carry their
     * own arm commands so several queues can share a ring. Protect
     * gate_ring_users with queue_lock. */
    UINT                         gate_rings;
    UINT                         gate_ring_users[TRITON12_MAX_GATE_RINGS];
} TRITON12_DEVICE_KM;

typedef struct TRITON12_DEVICE {
    TRITON12_DEVICE_CORE         core;
    TRITON12_DEVICE_KM           km;
} TRITON12_DEVICE, *PTRITON12_DEVICE;
/* Keep the core first so pDrvPrivate can be used by all layers. */
_Static_assert(offsetof(TRITON12_DEVICE, core) == 0, "core first");

static inline PTRITON12_DEVICE
triton12_device(D3D12DDI_HDEVICE device)
{
    return (PTRITON12_DEVICE)device.pDrvPrivate;
}

/* Whether textures on CPU-visible heaps are built ROW_MAJOR for CPU access
 * (see TRITON12_ADAPTER). */

/* A zero serial means the heap or resource has no share table entry. */
typedef struct TRITON12_SHARE_REF
{
    UINT32                       slot;
    UINT64                       serial;
} TRITON12_SHARE_REF;

/* The last field in each allocation's private data identifies its device and
 * share table entry. */
#pragma pack(push, 1)
typedef struct TRITON12_SHARE_KEY
{
    UINT32                       magic;
    UINT32                       pid;
    UINT64                       device;
    UINT32                       slot;
    UINT32                       reserved;
    UINT64                       serial;
} TRITON12_SHARE_KEY;
#pragma pack(pop)

/* Kernel state for a D3D12 heap. */
typedef struct TRITON12_HEAP_KM {
    /* Residency-only placeholder for a heap created without a covering
     * buffer; 0 when the heap+buffer shape carried the allocation on the
     * buffer resource instead. */
    D3DKMT_HANDLE                km_allocation;
    /* Pass the original runtime resource handle to pfnDeallocateCb when
     * releasing km_allocation. */
    HANDLE                       rt_alloc_resource;
    /* The heap and its associated resource share a single entry. */
    TRITON12_SHARE_REF           share;
} TRITON12_HEAP_KM;

typedef struct TRITON12_HEAP {
    TRITON12_HEAP_CORE           core;
    TRITON12_HEAP_KM             km;
} TRITON12_HEAP, *PTRITON12_HEAP;
_Static_assert(offsetof(TRITON12_HEAP, core) == 0, "core first");

/* Kernel state for a D3D12 resource. */
typedef struct TRITON12_RESOURCE_KM {
    D3DKMT_HANDLE                km_allocation;
    /* Render into a native host texture and let km_allocation refer to a
     * shared linear copy. Copy the frame before signaling completion so
     * scanout and DWM see a complete frame. Allocate the companion at
     * creation for eligible render targets and on first present for other
     * eligible textures. Primaries are shared directly. */
    ID3D12Resource              *companion;
    /* Suppress retries after an unsupported shape or a host creation
     * rejection. Retry transient failures on the next present. */
    BOOL                         companion_failed;
    /* A residency placeholder has no shared storage. */
    BOOL                         residency_only_alloc;
    /* The runtime owns the opened allocation. Keep it until the runtime
     * closes it. */
    BOOL                         opened_alloc;
    TRITON12_SHARE_REF           share;
} TRITON12_RESOURCE_KM;

typedef struct TRITON12_RESOURCE {
    TRITON12_RESOURCE_CORE       core;
    TRITON12_RESOURCE_KM         km;
} TRITON12_RESOURCE, *PTRITON12_RESOURCE;
_Static_assert(offsetof(TRITON12_RESOURCE, core) == 0, "core first");

/* D3D12 queue state shared with the translation layer. */
typedef struct TRITON12_QUEUE_CORE {
    ID3D12CommandQueue          *queue;
    PTRITON12_DEVICE             device;
    /* Per-queue kernel context (pfnCreateContextVirtualCb, on the hardware
     * node): the runtime binds it to rt_command_queue and performs its
     * kernel-side fence signals/waits against it -- without one,
     * Queue::Signal throws STATUS_INVALID_PARAMETER. */
    D3D12DDI_HRTCOMMANDQUEUE     rt_command_queue;
} TRITON12_QUEUE_CORE;

/* Kernel state for a D3D12 command queue. */
typedef struct TRITON12_QUEUE_KM {
    HANDLE                       km_context;
    /* Submit ExecuteCommandLists on the same hardware queue as runtime fence
     * packets and presents. The scheduler signals start_fence to release the
     * host batch. The host signals the drain fence after GPU completion. Hold
     * submit_lock to keep ring and scheduler submissions in the same order.
     *
     * has_hw_queue distinguishes a live queue from a partially constructed
     * one during cleanup. */
    struct wddm_virtgpu_hw_queue hw_queue;
    BOOL                         has_hw_queue;
    /* Last drain value waited on by triton12_settle_ungated. */
    UINT64                       settled_value;
    ID3D12Fence                 *start_fence;
    UINT64                       start_value;
    simple_mtx_t                 submit_lock;
    /* One-based gate ring index. Zero until queue creation assigns a ring. */
    UINT                         gate_ring_plus1;
    ID3D12Fence                 *drain_fence;
    /* Guards drain_value and the Signal that publishes it (t12_drain_signal). */
    simple_mtx_t                 drain_lock;
    UINT64                       drain_value;
    /* Highest drain value whose Signal is already in the ring. Waiting for a
     * later value could block the host before it decodes the corresponding
     * signal. */
    UINT64                       drain_visible;
    /* Identify each queue by serial as well as address. The runtime can reuse
     * a destroyed queue's memory. */
    struct TRITON12_QUEUE       *next_queue;
    UINT64                       serial;
    /* Present-copy rig (companion resources, triton_present12.c): one list
     * re-recorded against one of a few allocators.  More than one because
     * a present returns with its copy still in flight; copy_alloc_value[i]
     * is the drain-fence value whose completion proves allocator i's list
     * has executed and it is safe to Reset (UINT64_MAX: never).  An
     * allocator is made when none is free, up to TRITON12_COPY_ALLOCS;
     * past that a present waits for the oldest.  Presents on a queue are
     * runtime-serialised, so no lock. */
#define TRITON12_COPY_ALLOCS 32
    ID3D12CommandAllocator      *copy_alloc[TRITON12_COPY_ALLOCS];
    UINT64                       copy_alloc_value[TRITON12_COPY_ALLOCS];
    UINT                         copy_alloc_count;
    ID3D12GraphicsCommandList10   *copy_list;
    BOOL                         copy_rig_dead; /* build failed; don't retry */
    /* The host handles a blt present and queue submissions on different
     * rings. Order the blt after earlier batches and before subsequent ones.
     * The runtime submits the kernel present after the DDI returns. Only the
     * presenting thread's next submission is guaranteed to follow it.
     *
     * Keep ordering all batches until each thread in blt_threads has
     * submitted again. Protect this set with submit_lock. */
    struct wddm_sync             order_fence;
    UINT64                       order_value;
    DWORD                        blt_threads[8];
    UINT                         blt_thread_count; /* more than fit: always order */
} TRITON12_QUEUE_KM;

typedef struct TRITON12_QUEUE {
    TRITON12_QUEUE_CORE          core;
    TRITON12_QUEUE_KM            km;
} TRITON12_QUEUE, *PTRITON12_QUEUE;
_Static_assert(offsetof(TRITON12_QUEUE, core) == 0, "core first");

/* Assign a drain value, enqueue its signal and publish drain_visible as one
 * operation. */
static __inline HRESULT
t12_drain_signal(PTRITON12_QUEUE q, UINT64 *value)
{
    simple_mtx_lock(&q->km.drain_lock);
    const UINT64 v = ++q->km.drain_value;
    const HRESULT hr = ID3D12CommandQueue_Signal(q->core.queue, q->km.drain_fence, v);
    if (SUCCEEDED(hr))
        p_atomic_set(&q->km.drain_visible, v);
    simple_mtx_unlock(&q->km.drain_lock);
    *value = v;
    return hr;
}

/* Each object family installs its own slots into the tables the runtime
 * hands to pfnFillDDITable. */
/* Submit a gate without command lists to delay subsequent runtime work until
 * the GPU finishes prior submissions. Include primary allocations written
 * since the last submit. Treat a failed submission as device loss. */
BOOL triton12_queue_gate(PTRITON12_QUEUE q, const D3DKMT_HANDLE *primaries,
                         UINT primary_count);

/* Report device removal to the runtime if the transport has lost the host. */
static inline BOOL
triton12_report_lost(PTRITON12_DEVICE p)
{
    if (!npt_device_lost(p->km.npt_device))
        return FALSE;
    p->core.um_callbacks->pfnSetErrorCb(p->core.rt_device, D3DDDIERR_DEVICEREMOVED);
    return TRUE;
}
void triton12_serial_batches_on(PTRITON12_DEVICE p);
/* Order a blt after the batch containing list, or after all queued work if
 * list is NULL. */
BOOL triton12_queue_blt_follows(PTRITON12_QUEUE q, PTRITON12_LIST list);
UINT64 triton12_hw_queue_batch_begin(PTRITON12_QUEUE q);
void triton12_settle_ungated(TRITON12_DEVICE_CORE *core);
UINT64 triton12_hw_queue_batch_end(PTRITON12_QUEUE q, UINT64 start,
                                   const D3DKMT_HANDLE *primaries, UINT primary_count);
/* Neptune callbacks for the device core. */

/* A D3D12 command list's own descriptors (npt_overrides_d3d12_list.c). */
/* Create*View on the device, sent in the list's stream: the host writes the
 * descriptor when it runs the list's calls, ahead of the call which reads
 * it.  For descriptors which belong to that list alone. */
void npt_d3d12_list_create_rtv(void *list_wrapper, void *device_wrapper,
                               ID3D12Resource *resource,
                               const D3D12_RENDER_TARGET_VIEW_DESC *desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE dest);
void npt_d3d12_list_create_dsv(void *list_wrapper, void *device_wrapper,
                               ID3D12Resource *resource,
                               const D3D12_DEPTH_STENCIL_VIEW_DESC *desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE dest);
void npt_d3d12_list_create_uav(void *list_wrapper, void *device_wrapper,
                               ID3D12Resource *resource,
                               ID3D12Resource *counter_resource,
                               const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc,
                               D3D12_CPU_DESCRIPTOR_HANDLE dest);

/* npt_entry_d3d12.c (aliased to the public export by d3d12.def): the
 * client's D3D12SerializeVersionedRootSignature, which serializes on the
 * host. */
HRESULT __stdcall
npt_D3D12SerializeVersionedRootSignature(
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *root_signature,
    ID3DBlob **blob, ID3DBlob **error_blob);

/* Share the heap and resource creation and open implementations across the
 * generated 0043 and 0075 entry points. */
D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY
t12_calc_private_heap_and_resource_sizes_impl(D3D12DDI_HDEVICE device,
                                   const D3D12DDIARG_CREATEHEAP_0001 *heap,
                                   const D3D12DDIARG_CREATERESOURCE_0003 *res);
HRESULT APIENTRY
t12_create_heap_and_resource_impl(D3D12DDI_HDEVICE device,
                         const D3D12DDIARG_CREATEHEAP_0001 *heap,
                         D3D12DDI_HHEAP heap_handle, D3D12DDI_HRTRESOURCE rt_resource,
                         const D3D12DDIARG_CREATERESOURCE_0003 *res,
                         const D3D12DDI_CLEAR_VALUES *clear_values,
                         D3D12DDI_HRESOURCE resource);
D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY
t12_calc_private_opened_heap_and_resource_sizes_impl(D3D12DDI_HDEVICE device,
                                         const D3D12DDIARG_OPENHEAP_0003 *open);
HRESULT APIENTRY
t12_open_heap_and_resource_impl(D3D12DDI_HDEVICE device,
                       const D3D12DDIARG_OPENHEAP_0003 *open,
                       D3D12DDI_HHEAP heap, D3D12DDI_HRTRESOURCE rt_resource,
                       D3D12DDI_HRESOURCE resource);
/* Give a presentable committed resource its shared-blob KM allocation,
 * which the runtime's kernel present needs to flip it.  surf is the host
 * surface whose blob backs the allocation: NULL exports r->resource
 * itself (the resource IS the shared surface — primaries), non-NULL
 * exports that surface instead (the present-copy companion) while the
 * allocation is still registered against r's runtime handle. */
BOOL triton12_register_shared_blob(PTRITON12_DEVICE p, PTRITON12_RESOURCE r,
                                   BOOL primary, ID3D12Resource *surf);

/* Give a resource a KM allocation that names no memory, so runtime-serviced
 * residency operations accept it (a VIRTIO_WDDM_ALLOCATE_BLOB with mem 0, no
 * flags and no format: the kernel driver makes no host resource for it).  Returns FALSE when the resource already has one or the
 * allocation callback is unavailable. */
BOOL triton12_register_residency_alloc(PTRITON12_DEVICE p, PTRITON12_RESOURCE r);
/* Free a KM allocation this driver minted with pfnAllocateCb (shared blob
 * or residency-only placeholder) and clear *allocation.  The runtime does
 * not free driver-minted allocations with the resource.  Every such
 * allocation is minted against a runtime resource (ALLOCATE.hResource), and
 * the runtime refuses to free those by HandleList (E_INVALIDARG; they then
 * stay committed until the process exits): rt_resource must be the handle
 * the allocation was minted against, and the free releases every allocation
 * associated with it. */
void triton12_deallocate_km(PTRITON12_DEVICE p, HANDLE rt_resource,
                            D3DKMT_HANDLE *allocation);

/* Give r a shared linear companion surface whose blob backs its KM
 * allocation (the present copies the frame into it); desc/props are
 * the resource's own.  Replaces a residency-only placeholder.  Returns
 * the host's answer to the create, or E_FAIL when registering the blob
 * failed. */
HRESULT triton12_create_companion(PTRITON12_DEVICE p, PTRITON12_RESOURCE r,
                             const D3D12_HEAP_PROPERTIES *props,
                             const D3D12_RESOURCE_DESC *desc);

/* Allocate a placeholder for a standalone heap. Return zero on failure. */
D3DKMT_HANDLE triton12_alloc_residency_only(PTRITON12_DEVICE p,
                                            HANDLE rt_resource,
                                            const TRITON12_SHARE_REF *share);

void triton12_share_init(PTRITON12_DEVICE p);
void triton12_share_fini(PTRITON12_DEVICE p);
/* A new entry for a heap, a committed resource or both, with nothing in it
 * yet; ref stays empty when there is no memory for one. */
void triton12_share_reserve(PTRITON12_DEVICE p, TRITON12_SHARE_REF *ref);
/* Publish the host objects so other opens can use this entry. */
void triton12_share_publish(PTRITON12_DEVICE p, const TRITON12_SHARE_REF *ref,
                            PTRITON12_HEAP h, PTRITON12_RESOURCE r);
/* Clear ref and free the entry when the last reference goes away. */
void triton12_share_release(PTRITON12_DEVICE p, TRITON12_SHARE_REF *ref);
/* Store the share key in allocation private data. An empty reference yields
 * an all-zero key. */
void triton12_share_key(PTRITON12_DEVICE p, const TRITON12_SHARE_REF *ref,
                        TRITON12_SHARE_KEY *key);
/* Fill the zeroed h and r of an open from the entry which the private data
 * of the opened allocation names.  FALSE when it names none of this
 * device. */
BOOL triton12_share_open(PTRITON12_DEVICE p, const void *priv, UINT priv_size,
                         PTRITON12_HEAP h, PTRITON12_RESOURCE r);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TRITON_DEVICE12_H */
