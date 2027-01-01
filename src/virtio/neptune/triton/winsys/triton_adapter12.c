/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D12 adapter entry points and capability queries available before device
 * creation.
 */

#include "triton_device12.h"
#include "triton_log.h"
#include "triton_callbacks.h"
#include "triton_shared_bridge.h"
#include "triton_host_caps.h"
#include "triton_host_caps_list.h"
#include "triton_neptune.h"
#include "triton_adapter_info.h"
#include "triton_neptune_km.h"
#include "npt_env.h"

#include <stdlib.h>

#include "util/macros.h"
#include "util/u_atomic.h"

/* The transport allocates shared memory on the runtime's kernel device. D3D12
 * exposes the required allocation callbacks through the core layer. */
static HRESULT
t12_km_allocate(void *data, D3DDDICB_ALLOCATE *alloc)
{
    PTRITON12_DEVICE p = (PTRITON12_DEVICE)data;
    if (alloc->NumAllocations != 1 || !alloc->pAllocationInfo)
        return E_NOTIMPL;

    D3DDDI_ALLOCATIONINFO *in = alloc->pAllocationInfo;
    D3D12DDI_ALLOCATION_INFO_0022 ai;
    memset(&ai, 0, sizeof(ai));
    ai.pSystemMem            = in->pSystemMem;
    ai.pPrivateDriverData    = in->pPrivateDriverData;
    ai.PrivateDriverDataSize = in->PrivateDriverDataSize;
    if (in->Flags.Primary) {
        ai.VidPnSourceId = in->VidPnSourceId;
        ai.Flags = D3D12DDI_ALLOCATION_INFO_FLAGS_0022_PRIMARY;
    }

    D3D12DDICB_ALLOCATE_0022 cb;
    memset(&cb, 0, sizeof(cb));
    cb.pPrivateDriverData    = alloc->pPrivateDriverData;
    cb.PrivateDriverDataSize = alloc->PrivateDriverDataSize;
    cb.hResource             = alloc->hResource;
    cb.NumAllocations        = 1;
    cb.pAllocationInfo       = &ai;

    HRESULT hr = p->core.um_callbacks->pfnAllocateCb(p->core.rt_device, &cb);
    if (SUCCEEDED(hr)) {
        in->hAllocation     = ai.hAllocation;
        alloc->hKMResource  = cb.hKMResource;
    }
    return hr;
}

static HRESULT
t12_km_deallocate(void *data, const D3DDDICB_DEALLOCATE *dealloc)
{
    PTRITON12_DEVICE p = (PTRITON12_DEVICE)data;

    D3D12DDICB_DEALLOCATE_0022 da;
    memset(&da, 0, sizeof(da));
    da.hResource      = dealloc->hResource;
    da.NumAllocations = dealloc->NumAllocations;
    da.HandleList     = dealloc->HandleList;
    return p->core.um_callbacks->pfnDeallocateCb(p->core.rt_device, &da);
}

/* The core layer takes the command queue handle when creating its context and
 * hardware queue. */
static HRESULT
t12_km_create_context_on(void *data, uintptr_t owner,
                         D3DDDICB_CREATECONTEXTVIRTUAL *create)
{
    PTRITON12_DEVICE p = (PTRITON12_DEVICE)data;
    D3D12DDI_HRTCOMMANDQUEUE queue;
    queue.handle = (HANDLE)owner;
    return p->core.um_callbacks->pfnCreateContextVirtualCb(queue, create);
}

static HRESULT
t12_km_destroy_context_on(void *data, uintptr_t owner,
                          const D3DDDICB_DESTROYCONTEXT *destroy)
{
    PTRITON12_DEVICE p = (PTRITON12_DEVICE)data;
    D3D12DDI_HRTCOMMANDQUEUE queue;
    queue.handle = (HANDLE)owner;
    return p->core.um_callbacks->pfnDestroyContextCb(queue, destroy);
}

static HRESULT
t12_km_create_hw_queue_on(void *data, uintptr_t owner, D3DDDICB_CREATEHWQUEUE *create)
{
    PTRITON12_DEVICE p = (PTRITON12_DEVICE)data;
    D3D12DDI_HRTCOMMANDQUEUE queue;
    queue.handle = (HANDLE)owner;
    return p->core.um_callbacks50->pfnCreateHwQueueCb(queue, create);
}

/* Neptune replays commands after recording. Install callbacks to snapshot CPU
 * views and recreate them in each list's stream. */
static void
t12_npt_list_create_rtv(ID3D12GraphicsCommandList10 *list, ID3D12Device14 *device,
                        ID3D12Resource *resource,
                        const D3D12_RENDER_TARGET_VIEW_DESC *desc,
                        D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    npt_d3d12_list_create_rtv(list, device, resource, desc, dest);
}

static void
t12_npt_list_create_dsv(ID3D12GraphicsCommandList10 *list, ID3D12Device14 *device,
                        ID3D12Resource *resource,
                        const D3D12_DEPTH_STENCIL_VIEW_DESC *desc,
                        D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    npt_d3d12_list_create_dsv(list, device, resource, desc, dest);
}

static void
t12_npt_list_create_uav(ID3D12GraphicsCommandList10 *list, ID3D12Device14 *device,
                        ID3D12Resource *resource, ID3D12Resource *counter_resource,
                        const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc,
                        D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
    npt_d3d12_list_create_uav(list, device, resource, counter_resource, desc,
                              dest);
}

static const struct triton12_list_views t12_npt_list_views = {
    .create_rtv = t12_npt_list_create_rtv,
    .create_dsv = t12_npt_list_create_dsv,
    .create_uav = t12_npt_list_create_uav,
};

/* ---------- adapter funcs ---------- */

static SIZE_T APIENTRY
triton12_calc_private_device_size(D3D12DDI_HADAPTER adapter,
                                  const D3D12DDIARG_CALCPRIVATEDEVICESIZE *args)
{
    (void)adapter;
    TR_LOG("12.CalcPrivateDeviceSize: Interface=0x%08x Version=0x%08x Flags=0x%x",
           args->Interface, args->Version, (unsigned)args->Flags);
    return sizeof(TRITON12_DEVICE);
}

/* Check the callbacks used by D3D12. The runtime leaves the kernel allocation
 * callbacks NULL and supplies them through the core layer instead. */
#define KT(f) TRITON_REQUIRED_CALLBACK(D3DDDI_DEVICECALLBACKS, f)
static const struct triton_required_callback triton12_kt_callbacks[] = {
    KT(pfnEscapeCb),                                  /* base */
    KT(pfnDestroyContextCb),
    KT(pfnDestroySynchronizationObjectCb),
    KT(pfnCreateSynchronizationObject2Cb),            /* WDDM 1.1 */
    KT(pfnCreateContextVirtualCb),                    /* WDDM 2.0 */
    KT(pfnCreatePagingQueueCb),
    KT(pfnDestroyPagingQueueCb),
    KT(pfnMakeResidentCb),
    KT(pfnWaitForSynchronizationObjectFromGpuCb),
    KT(pfnWaitForSynchronizationObjectFromCpuCb),
    KT(pfnCreateHwQueueCb),                           /* WDDM 2.2 */
    KT(pfnDestroyHwQueueCb),
    KT(pfnSubmitCommandToHwQueueCb),
    KT(pfnSubmitWaitForSyncObjectsToHwQueueCb),
    KT(pfnSubmitSignalSyncObjectsToHwQueueCb),
};
#undef KT

#define UM(f) \
    TRITON_REQUIRED_CALLBACK(D3D12DDI_CORELAYER_DEVICECALLBACKS_0022, f)
static const struct triton_required_callback triton12_um_callbacks[] = {
    UM(pfnSetErrorCb),                                /* DDI 0003 */
    UM(pfnSetCommandListErrorCb),
    UM(pfnSetCommandListDDITableCb),
    UM(pfnCreateContextVirtualCb),                    /* DDI 0022 */
    UM(pfnDestroyContextCb),
    UM(pfnAllocateCb),
    UM(pfnDeallocateCb),
};
#undef UM

/* A command queue is a hardware queue (triton_queue_km12.c), made with the
 * callback DDI 0050 adds. */
static const struct triton_required_callback triton12_um_callbacks50[] = {
    TRITON_REQUIRED_CALLBACK(D3D12DDI_CORELAYER_DEVICECALLBACKS_0050,
                             pfnCreateHwQueueCb),
};

static BOOL
triton12_check_callbacks(const D3D12DDIARG_CREATEDEVICE_0003 *args)
{
    const struct {
        const char *name;
        const void *table;
        const struct triton_required_callback *rows;
        size_t count;
    } tables[] = {
        { "KTCallbacks", args->pKTCallbacks,
          triton12_kt_callbacks, ARRAY_SIZE(triton12_kt_callbacks) },
        { "UMCallbacks", args->p12UMCallbacks_0022,
          triton12_um_callbacks, ARRAY_SIZE(triton12_um_callbacks) },
        { "UMCallbacks", args->p12UMCallbacks_0050,
          triton12_um_callbacks50, ARRAY_SIZE(triton12_um_callbacks50) },
    };
    for (size_t i = 0; i < ARRAY_SIZE(tables); i++) {
        const char *missing = tables[i].table
            ? triton_missing_callback(tables[i].table, tables[i].rows,
                                      tables[i].count)
            : "(the table)";
        if (missing) {
            TR_LOG("12.CreateDevice: runtime callback %s.%s is NULL "
                   "(Interface=0x%08x); refusing the device",
                   tables[i].name, missing, args->Interface);
            return FALSE;
        }
    }
    return TRUE;
}

static HRESULT APIENTRY
triton12_create_device(D3D12DDI_HADAPTER adapter_handle,
                       const D3D12DDIARG_CREATEDEVICE_0003 *args)
{
    PTRITON12_ADAPTER adapter = (PTRITON12_ADAPTER)adapter_handle.pDrvPrivate;
    PTRITON12_DEVICE p = (PTRITON12_DEVICE)args->hDrvDevice.pDrvPrivate;

    TR_LOG("12.CreateDevice: Interface=0x%08x Version=0x%08x Flags=0x%x",
           args->Interface, args->Version, (unsigned)args->Flags);
    if (!adapter || !p)
        return E_INVALIDARG;
    /* Validate required callbacks once at device creation. */
    if (!triton12_check_callbacks(args))
        return E_FAIL;

    memset(p, 0, sizeof(*p));
    p->km.adapter     =   adapter;
    p->core.rt_device     = args->hRTDevice;
    p->km.kt_callbacks  = *args->pKTCallbacks;
    triton_km_init(&p->km.km, adapter->rt_adapter.handle, args->hRTDevice.handle,
                   adapter->adapter_callbacks, &p->km.kt_callbacks);
    p->core.um_callbacks = args->p12UMCallbacks_0022;
    u_rwlock_init(&p->core.shadow_lock);
    u_rwlock_init(&p->core.heap_range_lock);
    p->core.settle = triton12_settle_ungated;
    p->core.um_callbacks50 = args->p12UMCallbacks_0050;
    p->km.km.runtime.hooks = (struct wddm_d3dddi_hooks){
        .data                   = p,
        .allocate               = t12_km_allocate,
        .deallocate             = t12_km_deallocate,
        .create_context_virtual = t12_km_create_context_on,
        .destroy_context        = t12_km_destroy_context_on,
        .create_hw_queue        = t12_km_create_hw_queue_on,
    };

    /* Use the runtime's kernel device for the transport so the scheduler can
     * order queue submissions, present allocations and transport fences
     * together. */
    ID3D12Device14 *dev = NULL;
    if (!adapter->offers_d3d12) {
        TR_LOG("12.CreateDevice: no D3D12 backend with support for "
               "DXIL (caps=0x%08x)", adapter->info.caps_flags);
        triton_km_destroy(&p->km.km);
        return DXGI_ERROR_UNSUPPORTED;
    }
    HRESULT hr = npt_d3d12_create_device_ddi(
        &p->km.km.runtime, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device14,
        (void **)&dev);
    if (FAILED(hr) || !dev) {
        TR_LOG("12.CreateDevice: host has no ID3D12Device14 (0x%08lx)",
               (unsigned long)hr);
        triton_km_destroy(&p->km.km);
        return FAILED(hr) ? hr : E_FAIL;
    }
    TR_LOG("12.CreateDevice: inner Neptune ID3D12Device up (%p)", (void *)dev);
    /* Before anything on the device arms an event, the probe below
     * included: the queues' gates get rings of their own (gate_rings in
     * winsys/triton_device12.h). */
    p->km.gate_rings = npt_d3d12_reserve_gate_rings(dev);

    /* List creation is asynchronous, so probe ID3D12GraphicsCommandList10
     * with a temporary list before creating application lists. Cache success
     * per adapter. A failed round trip should affect only this device. */
    if (!p_atomic_read(&adapter->host_has_list10)) {
        ID3D12CommandAllocator *alloc = NULL;
        ID3D12GraphicsCommandList *base = NULL;
        ID3D12GraphicsCommandList10 *list = NULL;
        hr = ID3D12Device14_CreateCommandAllocator(
            dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator,
            (void **)&alloc);
        if (SUCCEEDED(hr))
            hr = ID3D12Device14_CreateCommandList(
                dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL,
                &IID_ID3D12GraphicsCommandList, (void **)&base);
        if (SUCCEEDED(hr)) {
            hr = ID3D12GraphicsCommandList_QueryInterface(
                base, &IID_ID3D12GraphicsCommandList10, (void **)&list);
            ID3D12GraphicsCommandList_Close(base);
        }
        if (list)
            ID3D12GraphicsCommandList10_Release(list);
        if (base)
            ID3D12GraphicsCommandList_Release(base);
        if (alloc)
            ID3D12CommandAllocator_Release(alloc);
        if (FAILED(hr)) {
            TR_LOG("12.CreateDevice: host has no ID3D12GraphicsCommandList10 "
                   "(0x%08lx)", (unsigned long)hr);
            ID3D12Device14_Release(dev);
            triton_km_destroy(&p->km.km);
            return hr;
        }
        p_atomic_set(&adapter->host_has_list10, TRUE);
    }
    p->core.device = dev;
    p->km.npt_device = npt_device_ref_of_wrapper(dev);
    /* The device's one kernel connection is the transport's. */
    if (!triton_km_attach(&p->km.km, p->km.npt_device)) {
        ID3D12Device14_Release(dev);
        p->core.device = NULL;
        npt_device_unref_runtime_destroyed(p->km.npt_device);
        p->km.npt_device = NULL;
        return E_FAIL;
    }
    p->core.serialize_versioned_root_signature =
        npt_D3D12SerializeVersionedRootSignature;
    /* Snapshot CPU descriptors because the host replays the list after
     * recording. */
    p->core.list_views = &t12_npt_list_views;

    {
        const struct triton_host_caps12 *hc = &adapter->host_caps12;
        p->core.row_major_on_cpu_heap = hc->row_major_on_cpu_heap;
        p->core.row_major_tight_rows = hc->row_major_tight_rows;
    }
    /* Use the same backend workaround flags as the adapter's GetCaps
     * implementation. */
    triton_wa_init(&p->core.wa,
                   triton_npt_wa_flags(npt_device_workaround_flags(p->km.npt_device)));
    p->core.rt_table_cmd_list = adapter->rt_table_cmd_list;

    /* Select sparse or committed storage from the host's tiled resource tier.
     * Tile pools need a host heap. The driver creates every heap for all
     * resource types, which requires heap tier 2. */
    {
        D3D12_FEATURE_DATA_D3D12_OPTIONS opts;
        memset(&opts, 0, sizeof(opts));
        p->core.host_tiled_tier = 0;
        if (SUCCEEDED(ID3D12Device14_CheckFeatureSupport(
                dev, D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts))) &&
            opts.ResourceHeapTier >= D3D12_RESOURCE_HEAP_TIER_2)
            p->core.host_tiled_tier = (UINT)opts.TiledResourcesTier;
        TR_LOG("12.CreateDevice: host TiledResourcesTier=%u ResourceHeapTier=%u -> reserved resources %s",
               (UINT)opts.TiledResourcesTier, (UINT)opts.ResourceHeapTier,
               p->core.host_tiled_tier ? "FORWARDED (sparse host backing)"
                                : "committed-backing shim");
    }

    triton12_share_init(p);

    /* Device-funcs tables are not filled here: the runtime requests each
     * one separately through pfnFillDDITable. */
    return S_OK;
}

static VOID APIENTRY
triton12_destroy_device(D3D12DDI_HDEVICE device)
{
    PTRITON12_DEVICE p = (PTRITON12_DEVICE)device.pDrvPrivate;
    TR_LOG("12.DestroyDevice");
    if (!p)
        return;
    for (UINT i = 0; i < TRITON12_POOL_TYPES; i++) {
        if (p->core.scratch_alloc[i]) {
            ID3D12CommandAllocator_Release(p->core.scratch_alloc[i]);
            p->core.scratch_alloc[i] = NULL;
        }
    }
    if (p->km.serial_queue) {
        ID3D12CommandQueue_Release(p->km.serial_queue);
        p->km.serial_queue = NULL;
    }
    /* Release child objects before their parent device. */
    triton12_share_fini(p);
    /* Release the descriptor heaps used by recorded lists. */
    t12_shadow_device_fini(&p->core);
    /* Destroy the paging queue before closing the transport connection it
     * uses. */
    triton_km_destroy(&p->km.km);
    if (p->core.device) {
        ID3D12Device14_Release(p->core.device);
        p->core.device = NULL;
    }
    npt_device_unref_runtime_destroyed(p->km.npt_device);
    p->km.npt_device = NULL;
    u_rwlock_destroy(&p->core.heap_range_lock);
    u_rwlock_destroy(&p->core.shadow_lock);
    p->km.adapter = NULL;
}

static HRESULT APIENTRY
triton12_close_adapter(D3D12DDI_HADAPTER adapter_handle)
{
    PTRITON12_ADAPTER adapter = (PTRITON12_ADAPTER)adapter_handle.pDrvPrivate;
    TR_LOG("12.CloseAdapter");
    if (adapter) {
        free(adapter);
    }
    return S_OK;
}

static HRESULT APIENTRY
triton12_get_supported_versions(D3D12DDI_HADAPTER adapter_handle,
                                UINT32 *entries,
                                UINT64 *supported_ddi_interface_versions)
{
    /* Advertise DDI 0082 (R8), and 0076 (R7) for Windows 10, whose runtime
     * supports nothing newer. Both use hardware queues to order application
     * fences against command batches. R8 requires DXIL support. Reject devices
     * without a DXIL-capable host in both version negotiation and
     * CreateDevice. */
    PTRITON12_ADAPTER adapter = (PTRITON12_ADAPTER)adapter_handle.pDrvPrivate;
    const UINT64 supported_versions[] = {
        D3D12DDI_SUPPORTED_0082,
        D3D12DDI_SUPPORTED_0076,
    };
    const UINT32 count =
        adapter && adapter->offers_d3d12 ? ARRAY_SIZE(supported_versions) : 0;

    if (!entries)
        return E_INVALIDARG;

    if (!supported_ddi_interface_versions) {
        TR_LOG("12.GetSupportedVersions: size query -> %u", count);
        *entries = count;
        return S_OK;
    }

    const UINT32 to_copy = (*entries < count) ? *entries : count;
    for (UINT32 i = 0; i < to_copy; ++i) {
        supported_ddi_interface_versions[i] = supported_versions[i];
        TR_LOG("12.GetSupportedVersions: offering 0x%016llx",
               (unsigned long long)supported_versions[i]);
    }
    *entries = to_copy;
    return S_OK;
}

/* Report UMA if the host advertises it or CPU-visible custom heaps allow
 * direct texture uploads via WriteToSubresource. DEFAULT heaps remain
 * CPU-inaccessible. */
static BOOL
t12_adapter_is_uma(PTRITON12_ADAPTER adapter)
{
    const struct triton_host_caps12 *hc = &adapter->host_caps12;
    return ((hc->have & TRITON_HC12_ARCH1) != 0 && hc->arch1.UMA) ||
           hc->row_major_on_cpu_heap;
}

static HRESULT APIENTRY
triton12_get_caps(D3D12DDI_HADAPTER adapter_handle, const D3D12DDIARG_GETCAPS *args)
{
    PTRITON12_ADAPTER adapter = (PTRITON12_ADAPTER)adapter_handle.pDrvPrivate;
    TR_LOG_HOT("12.GetCaps: Type=%d DataSize=%u pInfo=%p",
           (int)args->Type, args->DataSize, args->pInfo);
    if (!args->pData || !args->DataSize)
        return S_OK;

    const struct triton_host_caps12 *hc = &adapter->host_caps12;

    /* Handle the kernel memory model, virtual address width and queues here.
     * Delegate other features to triton_caps12.c. */
    switch ((int)args->Type) {
    case D3D12DDICAPS_TYPE_GPUVA_CAPS: {
        memset(args->pData, 0, args->DataSize);
        /* The VA width is the KMD's (DXGK_GPUMMUCAPS.VirtualAddressBitCount),
         * not the host's: the host never sees guest VAs.  Zero here kills
         * device create. */
        D3D12DDI_GPUVA_CAPS_0004 *caps =
            (D3D12DDI_GPUVA_CAPS_0004 *)args->pData;
        CAP12_FIXED("GPUVA.MaxGPUVirtualAddressBitsPerResource",
                    caps->MaxGPUVirtualAddressBitsPerResource, GPUVA,
                    hc->gpuva.MaxGPUVirtualAddressBitsPerResource, 48,
                    "KMD GpuMmu VA width; host VAs are not guest VAs");
        break;
    }
    case D3D12DDICAPS_TYPE_MEMORY_ARCHITECTURE: {
        memset(args->pData, 0, args->DataSize);
        /* D3DMetal can report a discrete adapter even when custom heaps
         * support direct texture uploads. In that case advertise UMA. The
         * runtime requires IOCoherent for device creation. Leave
         * CacheCoherent clear because the CPU accesses blobs through the
         * KMD's BAR mapping. */
        D3D12DDI_MEMORY_ARCHITECTURE_CAPS *caps =
            (D3D12DDI_MEMORY_ARCHITECTURE_CAPS *)args->pData;
        CAP12_FIXED("MEMORY_ARCHITECTURE.UMA", caps->UMA, ARCH1,
                    hc->arch1.UMA, t12_adapter_is_uma(adapter),
                    "UMA, or a host that gives textures a CPU address");
        /* No API field carries IOCoherent, so there is no host value. */
        TRITON_CAP_FIXED("d3d12", "MEMORY_ARCHITECTURE.IOCoherent",
                         caps->IOCoherent, FALSE, 0, TRUE,
                         "D3D12 requires it; device creation fails without");
        CAP12_FIXED("MEMORY_ARCHITECTURE.CacheCoherent", caps->CacheCoherent,
                    ARCH1, hc->arch1.CacheCoherentUMA, FALSE,
                    "BAR-mapped blob access has no GPU cache coherency contract");
        break;
    }
    case D3D12DDICAPS_TYPE_0022_CPU_PAGE_TABLE_FALSE_POSITIVES: {
        memset(args->pData, 0, args->DataSize);
        /* pData = D3D12DDI_COMMAND_QUEUE_FLAGS of the queue types whose
         * CPU page-table walks can report false positives.  Guest VAs are
         * resolved by the KMD's GpuMmu, never by a host page walk. */
        if (args->DataSize >= sizeof(UINT))
            *(UINT *)args->pData = D3D12DDI_COMMAND_QUEUE_FLAG_NONE;
        break;
    }
    case D3D12DDICAPS_TYPE_EXECUTECOMMANDLISTS_PARALLELISM: {
        memset(args->pData, 0, args->DataSize);
        /* ExecuteCommandLists publishes staged commands from every thread to
         * a single ring. Concurrent submissions already serialize there. */
        if (args->DataSize >= sizeof(BOOL)) {
            BOOL *caps = (BOOL *)args->pData;
            TRITON_CAP_TODO("d3d12", "EXECUTECOMMANDLISTS_PARALLELISM", *caps,
                            FALSE, 0, FALSE,
                            "ExecuteCommandLists serializes when flushing staged commands");
        }
        break;
    }
    case D3D12DDICAPS_TYPE_0050_HARDWARE_SCHEDULING_CAPS: {
        memset(args->pData, 0, args->DataSize);
        /* Each queue has a separate kernel context. Disable scheduling
         * groups. */
        if (args->DataSize >= sizeof(D3D12DDICAPS_HARDWARE_SCHEDULING_CAPS_0050))
            ((D3D12DDICAPS_HARDWARE_SCHEDULING_CAPS_0050 *)args->pData)
                ->ComputeQueuesPer3DQueue = 0;
        break;
    }
    case D3D12DDICAPS_TYPE_0023_UMD_BASED_COMMAND_QUEUE_PRIORITY: {
        memset(args->pData, 0, args->DataSize);
        /* The runtime answers D3D12_FEATURE_COMMAND_QUEUE_PRIORITY for
         * GLOBAL_REALTIME from this mask; the host queue takes the
         * priority at create (t12_create_command_queue). */
        if (args->DataSize >= sizeof(D3D12DDICAPS_UMD_BASED_COMMAND_QUEUE_PRIORITY_DATA_0023)) {
            D3D12DDICAPS_UMD_BASED_COMMAND_QUEUE_PRIORITY_DATA_0023 *o =
                (D3D12DDICAPS_UMD_BASED_COMMAND_QUEUE_PRIORITY_DATA_0023 *)args->pData;
            CAP12_HOST("QUEUE_PRIORITY.SupportedQueueFlagsForGlobalRealtimeQueues",
                       o->SupportedQueueFlagsForGlobalRealtimeQueues,
                       QUEUE_PRIORITY,
                       (D3D12DDI_COMMAND_QUEUE_FLAGS)hc->global_realtime_queue_flags);
        }
        break;
    }
    default:
    {
        /* Use the adapter snapshot until a device exists. */
        struct triton_wa_config cfg;
        triton_wa_init(&cfg, adapter ? triton_adapter_info_wa_flags(&adapter->info,
                                                                    TRITON_D3DCAPS_API_D3D12)
                                     : 0);
        return triton12_get_caps_from_host(&cfg, hc, args);
    }
    }
    return S_OK;
}



static HRESULT APIENTRY
triton12_get_optional_ddi_tables(D3D12DDI_HADAPTER adapter,
                                 UINT32 *entries,
                                 D3D12DDI_TABLE_REQUEST *tables)
{
    (void)adapter;
    TR_LOG_HOT("12.GetOptionalDDITables: puEntries=%p(%u) pTables=%p",
           (void *)entries, entries ? *entries : 0, (void *)tables);
    if (!entries)
        return E_INVALIDARG;
    (void)tables;
    *entries = 0;
    return S_OK;
}

static HRESULT APIENTRY
triton12_fill_ddi_table(D3D12DDI_HADAPTER adapter_handle,
                        D3D12DDI_TABLE_TYPE table_type,
                        VOID *table,
                        SIZE_T table_size,
                        UINT table_num,
                        D3D12DDI_HRTTABLE rt_table)
{
    TR_LOG_HOT("12.FillDDITable: type=%d size=%zu num=%u pTable=%p",
           (int)table_type, table_size, table_num, table);
    if (!table || !table_size)
        return S_OK;
    /* The generator assigns a typed entry point or a logging stub to each
     * slot of the DDI 0082 tables. The tables of DDI 0076 are the same, except
     * that its device table ends before the last slot. Leave undersized tables
     * zeroed. */
    memset(table, 0, table_size);

    switch ((int)table_type) {
    case D3D12DDI_TABLE_TYPE_DEVICE_CORE: {
        STATIC_ASSERT(offsetof(D3D12DDI_DEVICE_FUNCS_CORE_0080,
                               pfnImplicitShaderCacheControl) ==
                      sizeof(D3D12DDI_DEVICE_FUNCS_CORE_0075));
        D3D12DDI_DEVICE_FUNCS_CORE_0080 funcs;
        if (table_size < sizeof(D3D12DDI_DEVICE_FUNCS_CORE_0075))
            break;
        /* Install translation entries before the winsys entries. */
        memset(&funcs, 0, sizeof(funcs));
        triton12_fill_device_funcs_0080(&funcs);
        triton12_fill_device_funcs_0080_winsys(&funcs);
        memcpy(table, &funcs, MIN2(table_size, sizeof(funcs)));
        break;
    }
    case D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D: {
        PTRITON12_ADAPTER adapter = (PTRITON12_ADAPTER)adapter_handle.pDrvPrivate;
        if (table_size < sizeof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0074))
            break;
        if (adapter && table_num < 2)
            adapter->rt_table_cmd_list[table_num] = rt_table;
        triton12_fill_list_funcs_0074((D3D12DDI_COMMAND_LIST_FUNCS_3D_0074 *)table);
        triton12_fill_list_funcs_0074_winsys((D3D12DDI_COMMAND_LIST_FUNCS_3D_0074 *)table);
        break;
    }
    case D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D:
        if (table_size >= sizeof(D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001)) {
            triton12_fill_queue_funcs((D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 *)table);
            triton12_fill_queue_funcs_winsys((D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 *)table);
        }
        break;
    case D3D12DDI_TABLE_TYPE_DXGI:
        /* Every DXGI DDI revision is a prefix-compatible array of
         * HRESULT (*)(arg *) entries, so the newest layout stubs any: the
         * fill touches the slots which fit the size. */
        triton12_fill_dxgi_funcs((DXGI1_6_1_DDI_BASE_FUNCTIONS *)table, table_size);
        break;
    case D3D12DDI_TABLE_TYPE_0020_EXTENDED_FEATURES:
        /* The runtime calls slot 0 immediately after the fill and throws
         * on a garbage out-count, so these have real bodies even though
         * no extended feature is supported. */
        if (table_size >= sizeof(D3D12DDI_EXTENDED_FEATURES_FUNCS_0021))
            triton12_fill_extended_features_funcs(
                (D3D12DDI_EXTENDED_FEATURES_FUNCS_0021 *)table);
        break;
    default:
        TR_LOG("12.FillDDITable: no slots for table type %d (size %zu)",
               (int)table_type, table_size);
        break;
    }
    return S_OK;
}

/* ---------- OpenAdapter12 ---------- */

__declspec(dllexport)
HRESULT APIENTRY OpenAdapter12(D3D12DDIARG_OPENADAPTER *open_data);

__declspec(dllexport)
HRESULT APIENTRY OpenAdapter12(D3D12DDIARG_OPENADAPTER *open_data)
{
    TR_LOG("OpenAdapter12");

    if (!open_data || !open_data->pAdapterFuncs)
        return E_INVALIDARG;

    PTRITON12_ADAPTER adapter = calloc(1, sizeof(TRITON12_ADAPTER));
    if (!adapter)
        return E_OUTOFMEMORY;

    adapter->rt_adapter  = open_data->hRTAdapter;
    adapter->adapter_callbacks_copy = *open_data->pAdapterCallbacks;
    adapter->adapter_callbacks      = &adapter->adapter_callbacks_copy;

    /* Probe host capabilities before the runtime creates a device. */
    triton_adapter_info_query(adapter->rt_adapter.handle,
                              adapter->adapter_callbacks, &adapter->info);
    /* The winsys decides whether to advertise D3D12. */
    adapter->offers_d3d12 = triton_adapter_info_offers_d3d12(&adapter->info);
    TR_LOG("OpenAdapter12: host caps=0x%08x", adapter->info.caps_flags);
    triton_host_caps12_from_list(&adapter->host_caps12,
                                 (adapter->info.backend >> 8) & 0xffu,
                                 adapter->info.d3d_caps,
                                 adapter->info.d3d_caps_size);
    TR_LOG("caps[d3d12]: textures on CPU-visible heaps %s",
           adapter->host_caps12.row_major_on_cpu_heap ? "ROW_MAJOR" : "opaque");

    open_data->hAdapter.pDrvPrivate = adapter;

    D3D12DDI_ADAPTERFUNCS *p = open_data->pAdapterFuncs;
    p->pfnCalcPrivateDeviceSize = triton12_calc_private_device_size;
    p->pfnCreateDevice          = triton12_create_device;
    p->pfnCloseAdapter          = triton12_close_adapter;
    p->pfnGetSupportedVersions  = triton12_get_supported_versions;
    p->pfnGetCaps               = triton12_get_caps;
    p->pfnGetOptionalDDITables  = triton12_get_optional_ddi_tables;
    p->pfnFillDDITable          = triton12_fill_ddi_table;
    p->pfnDestroyDevice         = triton12_destroy_device;
    return S_OK;
}
