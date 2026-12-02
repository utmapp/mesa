/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * OpenAdapter12: the D3D12 DDI front-end.
 *
 * Adapter-scope caps are answered here, before any device exists; the
 * device-scope tables live in the per-object TUs.  GetCaps zero-fills
 * every cap type it does not answer explicitly, so a type whose zero
 * value is a lie -- or which the runtime passes in/out -- needs a case
 * of its own.
 */

#include "tritonDevice12.h"
#include "triton_log.h"
#include "tritonCallbacks.h"
#include "tritonSharedBridge.h"
#include "tritonHostCaps.h"
#include "tritonHostCapsList.h"
#include "tritonNeptune.h"
#include "tritonAdapterInfo.h"
#include "tritonNeptuneKm.h"
#include "npt_env.h"

/* The Neptune transport runs on the runtime's kernel device and creates
 * allocations of its own on it (its shared memory).  For those the D3D12
 * runtime has only the core layer's callbacks: see wddm_d3dddi_hooks. */
static HRESULT
t12KmAllocate(void *data, D3DDDICB_ALLOCATE *pAlloc)
{
    PTRITON12_DEVICE p = (PTRITON12_DEVICE)data;
    if (pAlloc->NumAllocations != 1 || !pAlloc->pAllocationInfo)
        return E_NOTIMPL;

    D3DDDI_ALLOCATIONINFO *in = pAlloc->pAllocationInfo;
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
    cb.pPrivateDriverData    = pAlloc->pPrivateDriverData;
    cb.PrivateDriverDataSize = pAlloc->PrivateDriverDataSize;
    cb.hResource             = pAlloc->hResource;
    cb.NumAllocations        = 1;
    cb.pAllocationInfo       = &ai;

    HRESULT hr = p->core.pUMCallbacks->pfnAllocateCb(p->core.hRTDevice, &cb);
    if (SUCCEEDED(hr)) {
        in->hAllocation     = ai.hAllocation;
        pAlloc->hKMResource = cb.hKMResource;
    }
    return hr;
}

static HRESULT
t12KmDeallocate(void *data, const D3DDDICB_DEALLOCATE *pDealloc)
{
    PTRITON12_DEVICE p = (PTRITON12_DEVICE)data;

    D3D12DDICB_DEALLOCATE_0022 da;
    memset(&da, 0, sizeof(da));
    da.hResource      = pDealloc->hResource;
    da.NumAllocations = pDealloc->NumAllocations;
    da.HandleList     = pDealloc->HandleList;
    return p->core.pUMCallbacks->pfnDeallocateCb(p->core.hRTDevice, &da);
}

/* A command queue's kernel context and hardware queue are made on the
 * queue: the core layer's callbacks take its handle. */
static HRESULT
t12KmCreateContextOn(void *data, uintptr_t owner,
                     D3DDDICB_CREATECONTEXTVIRTUAL *pCreate)
{
    PTRITON12_DEVICE p = (PTRITON12_DEVICE)data;
    D3D12DDI_HRTCOMMANDQUEUE hQueue;
    hQueue.handle = (HANDLE)owner;
    return p->core.pUMCallbacks->pfnCreateContextVirtualCb(hQueue, pCreate);
}

static HRESULT
t12KmDestroyContextOn(void *data, uintptr_t owner,
                      const D3DDDICB_DESTROYCONTEXT *pDestroy)
{
    PTRITON12_DEVICE p = (PTRITON12_DEVICE)data;
    D3D12DDI_HRTCOMMANDQUEUE hQueue;
    hQueue.handle = (HANDLE)owner;
    return p->core.pUMCallbacks->pfnDestroyContextCb(hQueue, pDestroy);
}

static HRESULT
t12KmCreateHwQueueOn(void *data, uintptr_t owner, D3DDDICB_CREATEHWQUEUE *pCreate)
{
    PTRITON12_DEVICE p = (PTRITON12_DEVICE)data;
    D3D12DDI_HRTCOMMANDQUEUE hQueue;
    hQueue.handle = (HANDLE)owner;
    if (!p->core.pUMCallbacks50)
        return E_NOTIMPL;
    return p->core.pUMCallbacks50->pfnCreateHwQueueCb(hQueue, pCreate);
}

/* What the translation is given of the Neptune client (the callbacks of
 * TRITON12_DEVICE_CORE).  A Neptune host runs a list's calls after the list
 * is recorded, so the views a list reads are shadowed and its own ones are
 * written in its stream. */
static void
t12NptListCreateRtv(ID3D12GraphicsCommandList10 *pList, ID3D12Device14 *pDev,
                    ID3D12Resource *pResource,
                    const D3D12_RENDER_TARGET_VIEW_DESC *pDesc,
                    D3D12_CPU_DESCRIPTOR_HANDLE Dest)
{
    npt_d3d12_list_create_rtv(pList, pDev, pResource, pDesc, Dest);
}

static void
t12NptListCreateDsv(ID3D12GraphicsCommandList10 *pList, ID3D12Device14 *pDev,
                    ID3D12Resource *pResource,
                    const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc,
                    D3D12_CPU_DESCRIPTOR_HANDLE Dest)
{
    npt_d3d12_list_create_dsv(pList, pDev, pResource, pDesc, Dest);
}

static void
t12NptListCreateUav(ID3D12GraphicsCommandList10 *pList, ID3D12Device14 *pDev,
                    ID3D12Resource *pResource, ID3D12Resource *pCounterResource,
                    const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc,
                    D3D12_CPU_DESCRIPTOR_HANDLE Dest)
{
    npt_d3d12_list_create_uav(pList, pDev, pResource, pCounterResource, pDesc,
                              Dest);
}

static const struct triton12_list_views kT12NptListViews = {
    .pfnCreateRtv = t12NptListCreateRtv,
    .pfnCreateDsv = t12NptListCreateDsv,
    .pfnCreateUav = t12NptListCreateUav,
};

/* ---------- adapter funcs ---------- */

static SIZE_T APIENTRY
triton12CalcPrivateDeviceSize(D3D12DDI_HADAPTER hAdapter,
                              const D3D12DDIARG_CALCPRIVATEDEVICESIZE *pArgs)
{
    (void)hAdapter;
    TR_LOG("12.CalcPrivateDeviceSize: Interface=0x%08x Version=0x%08x Flags=0x%x",
           pArgs->Interface, pArgs->Version, (unsigned)pArgs->Flags);
    return sizeof(TRITON12_DEVICE);
}

/* The runtime callbacks the D3D12 driver calls (tritonCallbacks.h), by the
 * table they are in.  pfnAllocateCb and pfnDeallocateCb of the kernel
 * table are not here: the D3D12 runtime leaves them NULL and the core
 * layer has its own (wddm_d3dddi_hooks). */
#define KT(f) TRITON_REQUIRED_CALLBACK(D3DDDI_DEVICECALLBACKS, f)
static const struct triton_required_callback kTriton12KTCallbacks[] = {
    KT(pfnEscapeCb),                                  /* base */
    KT(pfnDestroyContextCb),
    KT(pfnCreateContextVirtualCb),                    /* WDDM 2.0 */
    KT(pfnCreatePagingQueueCb),
    KT(pfnMakeResidentCb),
    KT(pfnWaitForSynchronizationObjectFromGpuCb),
    KT(pfnWaitForSynchronizationObjectFromCpuCb),
    KT(pfnCreateHwQueueCb),                           /* WDDM 2.2 */
    KT(pfnDestroyHwQueueCb),
    KT(pfnSubmitCommandToHwQueueCb),
};
#undef KT

#define UM(f) \
    TRITON_REQUIRED_CALLBACK(D3D12DDI_CORELAYER_DEVICECALLBACKS_0022, f)
static const struct triton_required_callback kTriton12UMCallbacks[] = {
    UM(pfnSetErrorCb),                                /* DDI 0003 */
    UM(pfnSetCommandListErrorCb),
    UM(pfnSetCommandListDDITableCb),
    UM(pfnCreateContextVirtualCb),                    /* DDI 0022 */
    UM(pfnDestroyContextCb),
    UM(pfnAllocateCb),
    UM(pfnDeallocateCb),
};
#undef UM

/* A command queue is a hardware queue from DDI 0050 on (tritonQueueKm12.c). */
static const struct triton_required_callback kTriton12UMCallbacks50[] = {
    TRITON_REQUIRED_CALLBACK(D3D12DDI_CORELAYER_DEVICECALLBACKS_0050,
                             pfnCreateHwQueueCb),
};

static BOOL
triton12CheckCallbacks(const D3D12DDIARG_CREATEDEVICE_0003 *pArgs)
{
    const BOOL r5 = pArgs->Interface >= D3D12DDI_INTERFACE_VERSION_R5;
    const struct {
        const char *name;
        const void *table;
        const struct triton_required_callback *rows;
        size_t count;
    } tables[] = {
        { "KTCallbacks", pArgs->pKTCallbacks,
          kTriton12KTCallbacks, ARRAYSIZE(kTriton12KTCallbacks) },
        { "UMCallbacks", pArgs->p12UMCallbacks_0022,
          kTriton12UMCallbacks, ARRAYSIZE(kTriton12UMCallbacks) },
        { "UMCallbacks", pArgs->p12UMCallbacks_0050,
          kTriton12UMCallbacks50, r5 ? ARRAYSIZE(kTriton12UMCallbacks50) : 0 },
    };
    for (size_t i = 0; i < ARRAYSIZE(tables); i++) {
        const char *missing = tables[i].table
            ? tritonMissingCallback(tables[i].table, tables[i].rows,
                                    tables[i].count)
            : "(the table)";
        if (missing) {
            TR_LOG("12.CreateDevice: runtime callback %s.%s is NULL "
                   "(Interface=0x%08x); refusing the device",
                   tables[i].name, missing, pArgs->Interface);
            return FALSE;
        }
    }
    return TRUE;
}

static const struct triton_host_caps12 *
triton12HostCaps(PTRITON12_ADAPTER pAdapter);

static HRESULT APIENTRY
triton12CreateDevice(D3D12DDI_HADAPTER hAdapter,
                     const D3D12DDIARG_CREATEDEVICE_0003 *pArgs)
{
    PTRITON12_ADAPTER pAdapter = (PTRITON12_ADAPTER)hAdapter.pDrvPrivate;
    PTRITON12_DEVICE p = (PTRITON12_DEVICE)pArgs->hDrvDevice.pDrvPrivate;

    TR_LOG("12.CreateDevice: Interface=0x%08x Version=0x%08x Flags=0x%x",
           pArgs->Interface, pArgs->Version, (unsigned)pArgs->Flags);
    if (!pAdapter || !p)
        return E_INVALIDARG;
    /* Every callback the driver calls, once: nothing tests one after this. */
    if (!triton12CheckCallbacks(pArgs))
        return E_FAIL;

    memset(p, 0, sizeof(*p));
    p->km.pAdapter     = pAdapter;
    p->core.hRTDevice    = pArgs->hRTDevice;
    p->km.KTCallbacks  = *pArgs->pKTCallbacks;
    tritonKmInit(&p->km.Km, pAdapter->hRTAdapter.handle, pArgs->hRTDevice.handle,
                 pAdapter->pAdapterCallbacks, &p->km.KTCallbacks);
    p->core.pUMCallbacks = pArgs->p12UMCallbacks_0022;
    p->core.pfnSettle = triton12SettleUngated;
    if (pArgs->Interface >= D3D12DDI_INTERFACE_VERSION_R5)
        p->core.pUMCallbacks50 = pArgs->p12UMCallbacks_0050;
    p->km.Km.Runtime.hooks = (struct wddm_d3dddi_hooks){
        .data                   = p,
        .allocate               = t12KmAllocate,
        .deallocate             = t12KmDeallocate,
        .create_context_virtual = t12KmCreateContextOn,
        .destroy_context        = t12KmDestroyContextOn,
        .create_hw_queue        = t12KmCreateHwQueueOn,
    };

    /* The host device, on a Neptune transport of its own which runs on the
     * runtime's kernel device: the queues' kernel contexts, the allocations
     * which are presented and the transport's fences are then all of one
     * kernel device, which is what lets the scheduler order them. */
    ID3D12Device14 *dev = NULL;
    if (!pAdapter->OffersD3D12) {
        TR_LOG("12.CreateDevice: the host has no D3D12 back end which takes "
               "DXIL (caps=0x%08x)", pAdapter->Info.caps_flags);
        tritonKmDestroy(&p->km.Km);
        return DXGI_ERROR_UNSUPPORTED;
    }
    HRESULT hr = npt_d3d12_create_device_ddi(
        &p->km.Km.Runtime, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device14,
        (void **)&dev);
    if (FAILED(hr) || !dev) {
        TR_LOG("12.CreateDevice: host has no ID3D12Device14 (0x%08lx)",
               (unsigned long)hr);
        tritonKmDestroy(&p->km.Km);
        return FAILED(hr) ? hr : E_FAIL;
    }
    TR_LOG("12.CreateDevice: inner Neptune ID3D12Device up (%p)", (void *)dev);
    /* Before anything on the device arms an event, the probe below
     * included: the queues' gates get rings of their own (GateRings in
     * winsys/tritonDevice12.h). */
    p->km.GateRings = npt_d3d12_reserve_gate_rings(dev);

    /* The driver holds a command list as ID3D12GraphicsCommandList10.  A
     * list is created without waiting for the host's answer, so whether the
     * host has that interface is asked here, of a list made for the
     * question, until one device has had a yes: the host is the adapter's.
     * A no is not kept, so a failed round trip refuses one device only. */
    if (!ReadAcquire(&pAdapter->HostHasList10)) {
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
            tritonKmDestroy(&p->km.Km);
            return hr;
        }
        WriteRelease(&pAdapter->HostHasList10, TRUE);
    }
    p->core.pDev = dev;
    p->km.pNptDevice = npt_device_ref_of_wrapper(dev);
    p->core.pfnSerializeVersionedRootSignature =
        npt_D3D12SerializeVersionedRootSignature;
    /* A Neptune host runs a list later than it was recorded: the views a
     * list reads at record time are made again in its stream. */
    p->core.pListViews = &kT12NptListViews;

    {
        const struct triton_host_caps12 *hc = triton12HostCaps(pAdapter);
        p->core.RowMajorOnCpuHeap = hc->rowMajorOnCpuHeap;
        p->core.RowMajorTightRows = hc->rowMajorTightRows;
    }
    /* What the host asks for for this device, as its ring says: the word
     * the adapter answered GetCaps from (the host has one per back-end
     * library). */
    triton_wa_init(&p->core.Wa,
                   tritonAdapterInfoWaKeys(&pAdapter->Info, TRITON_D3DCAPS_API_D3D12,
                                           npt_device_workaround_flags(p->km.pNptDevice)));
    p->core.phRTTableCmdList = pAdapter->hRTTableCmdList;

    /* Host tiled-resource support, which picks the reserved-resource
     * path in tritonResourceKm12.c: a nonzero tier means the host honours
     * CreateReservedResource + UpdateTileMappings with real sparse
     * backing. */
    {
        D3D12_FEATURE_DATA_D3D12_OPTIONS opts;
        memset(&opts, 0, sizeof(opts));
        p->core.HostTiledTier = 0;
        if (SUCCEEDED(ID3D12Device14_CheckFeatureSupport(
                dev, D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof(opts))))
            p->core.HostTiledTier = (UINT)opts.TiledResourcesTier;
        TR_LOG("12.CreateDevice: host TiledResourcesTier=%u -> reserved resources %s",
               p->core.HostTiledTier,
               p->core.HostTiledTier ? "FORWARDED (sparse host backing)"
                                : "committed-backing shim");
    }

    /* Queue registry lock, for cross-queue submission ordering.  Initialised
     * here rather than lazily on first queue create: CreateCommandQueue is
     * free-threaded, so a lazy init would race two queues into two locks. */
    InitializeCriticalSection(&p->km.QueueLock);
    InitializeCriticalSection(&p->core.ScratchLock);
    InitializeSRWLock(&p->km.KmAllocLock);
    triton12ShareInit(p);
    p->km.QueueLockInit = TRUE;
    p->km.Km.pLock = &p->km.QueueLock;

    /* Device-funcs tables are not filled here: the runtime requests each
     * one separately through pfnFillDDITable. */
    return S_OK;
}

static VOID APIENTRY
triton12DestroyDevice(D3D12DDI_HDEVICE hDevice)
{
    PTRITON12_DEVICE p = (PTRITON12_DEVICE)hDevice.pDrvPrivate;
    TR_LOG("12.DestroyDevice");
    if (!p)
        return;
    for (UINT i = 0; i < TRITON12_POOL_TYPES; i++) {
        if (p->core.pScratchAlloc[i]) {
            ID3D12CommandAllocator_Release(p->core.pScratchAlloc[i]);
            p->core.pScratchAlloc[i] = NULL;
        }
    }
    if (p->km.pSerialQueue) {
        ID3D12CommandQueue_Release(p->km.pSerialQueue);
        p->km.pSerialQueue = NULL;
    }
    /* Before the device: the entries hold its children. */
    triton12ShareFini(p);
    /* Likewise the descriptor heaps lists recorded through. */
    t12ShadowDeviceFini(&p->core);
    if (p->core.pDev) {
        ID3D12Device14_Release(p->core.pDev);
        p->core.pDev = NULL;
    }
    npt_device_unref_runtime_destroyed(p->km.pNptDevice);
    p->km.pNptDevice = NULL;
    /* The residency requests the paging queue granted die with this
     * device's allocations. */
    tritonKmDestroy(&p->km.Km);
    if (p->km.QueueLockInit) {
        p->km.QueueLockInit = FALSE;
        p->km.QueueCount = 0;
        DeleteCriticalSection(&p->km.QueueLock);
        DeleteCriticalSection(&p->core.ScratchLock);
    }
    p->km.pAdapter = NULL;
}

static HRESULT APIENTRY
triton12CloseAdapter(D3D12DDI_HADAPTER hAdapter)
{
    PTRITON12_ADAPTER pAdapter = (PTRITON12_ADAPTER)hAdapter.pDrvPrivate;
    TR_LOG("12.CloseAdapter");
    if (pAdapter) {
        if (pAdapter->pHostCaps12)
            HeapFree(GetProcessHeap(), 0, pAdapter->pHostCaps12);
        HeapFree(GetProcessHeap(), 0, pAdapter);
    }
    return S_OK;
}

static HRESULT APIENTRY
triton12GetSupportedVersions(D3D12DDI_HADAPTER hAdapter,
                             UINT32 *puEntries,
                             UINT64 *pSupportedDDIInterfaceVersions)
{
    /* One revision, _0082 (R8), and only to a host whose D3D12 back end
     * takes DXIL.  R8 makes the runtime refuse a driver that advertises no
     * DXIL (D3D12CreateDevice fails DXGI_ERROR_UNSUPPORTED right after its
     * caps sweep), and its queues are hardware queues of the scheduler,
     * which is what orders a queue's work against the application's
     * fences (tritonQueueKm12.c).  A host without a D3D12 back end, or
     * whose back end takes no DXIL, gets no D3D12: nothing is offered, as
     * without a host at all (as tritonSelectVersions does for D3D11), and
     * CreateDevice refuses it as well. */
    PTRITON12_ADAPTER pAdapter = (PTRITON12_ADAPTER)hAdapter.pDrvPrivate;
    const UINT64 kSupportedVersions[] = { D3D12DDI_SUPPORTED_0082 };
    const UINT32 kCount = pAdapter && pAdapter->OffersD3D12 ? 1 : 0;

    if (!puEntries)
        return E_INVALIDARG;

    if (!pSupportedDDIInterfaceVersions) {
        TR_LOG("12.GetSupportedVersions: size query -> %u", kCount);
        *puEntries = kCount;
        return S_OK;
    }

    const UINT32 toCopy = (*puEntries < kCount) ? *puEntries : kCount;
    for (UINT32 i = 0; i < toCopy; ++i) {
        pSupportedDDIInterfaceVersions[i] = kSupportedVersions[i];
        TR_LOG("12.GetSupportedVersions: offering 0x%016llx",
               (unsigned long long)kSupportedVersions[i]);
    }
    *puEntries = toCopy;
    return S_OK;
}

/* ---------- adapter-scope host caps ---------- */

static BOOL CALLBACK
triton12HostCapsInit(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once; (void)ctx;
    PTRITON12_ADAPTER pAdapter = (PTRITON12_ADAPTER)param;
    struct triton_host_caps12 *s = (struct triton_host_caps12 *)HeapAlloc(
        GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*s));
    if (!s)
        return TRUE;
    tritonHostCaps12FromList(s, (pAdapter->Info.backend >> 8) & 0xffu,
                             pAdapter->Info.d3d_caps,
                             pAdapter->Info.d3d_caps_size);
    TR_LOG("caps[d3d12]: textures on CPU-visible heaps %s",
           s->rowMajorOnCpuHeap ? "ROW_MAJOR" : "opaque");
    pAdapter->pHostCaps12 = s;
    return TRUE;
}

static const struct triton_host_caps12 *
triton12HostCaps(PTRITON12_ADAPTER pAdapter)
{
    static const struct triton_host_caps12 kNone;
    if (!pAdapter)
        return &kNone;
    InitOnceExecuteOnce(&pAdapter->HostCapsOnce, triton12HostCapsInit,
                        pAdapter, NULL);
    return pAdapter->pHostCaps12 ? pAdapter->pHostCaps12 : &kNone;
}

/* Whether to report a UMA adapter: the host says UMA, or textures on its
 * CPU-visible custom heaps can be given a CPU address.  UMA is what invites
 * apps to put textures on such heaps and upload them in place with
 * WriteToSubresource; DEFAULT heaps stay CPU-inaccessible either way
 * (GetCustomHeapProperties). */
static BOOL
t12AdapterIsUma(PTRITON12_ADAPTER pAdapter)
{
    const struct triton_host_caps12 *hc = triton12HostCaps(pAdapter);
    return ((hc->have & TRITON_HC12_ARCH1) != 0 && hc->arch1.UMA) ||
           hc->rowMajorOnCpuHeap;
}

static HRESULT APIENTRY
triton12GetCaps(D3D12DDI_HADAPTER hAdapter, const D3D12DDIARG_GETCAPS *pArgs)
{
    PTRITON12_ADAPTER pAdapter = (PTRITON12_ADAPTER)hAdapter.pDrvPrivate;
    TR_LOG_HOT("12.GetCaps: Type=%d DataSize=%u pInfo=%p",
           (int)pArgs->Type, pArgs->DataSize, pArgs->pInfo);
    if (!pArgs->pData || !pArgs->DataSize)
        return S_OK;

    const struct triton_host_caps12 *hc = triton12HostCaps(pAdapter);

    /* What the kernel driver's memory model and the driver's own queues
     * decide is answered here; the rest is the host's, as the translation
     * reports it (tritonCaps12.c). */
    switch ((int)pArgs->Type) {
    case D3D12DDICAPS_TYPE_GPUVA_CAPS: {
        ZeroMemory(pArgs->pData, pArgs->DataSize);
        /* The VA width is the KMD's (DXGK_GPUMMUCAPS.VirtualAddressBitCount),
         * not the host's: the host never sees guest VAs.  Zero here kills
         * device create. */
        D3D12DDI_GPUVA_CAPS_0004 *pCaps =
            (D3D12DDI_GPUVA_CAPS_0004 *)pArgs->pData;
        CAP12_FIXED("GPUVA.MaxGPUVirtualAddressBitsPerResource",
                    pCaps->MaxGPUVirtualAddressBitsPerResource, GPUVA,
                    hc->gpuva.MaxGPUVirtualAddressBitsPerResource, 48,
                    "KMD GpuMmu VA width; host VAs are not guest VAs");
        break;
    }
    case D3D12DDICAPS_TYPE_MEMORY_ARCHITECTURE: {
        ZeroMemory(pArgs->pData, pArgs->DataSize);
        /* UMA where the host says UMA, or where it gives textures on
         * CPU-visible custom heaps a CPU address (D3DMetal answers
         * discrete on Apple's unified memory, and its apps upload such
         * textures in place, the UMA path).  A discrete host whose
         * textures have no CPU address stays discrete.  IOCoherent is
         * unconditional: the runtime fails device creation
         * (DRIVER_INTERNAL_ERROR) when it is clear.  Not CacheCoherent:
         * GpuMmu is bookkeeping-only and blob CPU access rides the
         * KMD-owned BAR mapping. */
        D3D12DDI_MEMORY_ARCHITECTURE_CAPS *pCaps =
            (D3D12DDI_MEMORY_ARCHITECTURE_CAPS *)pArgs->pData;
        CAP12_FIXED("MEMORY_ARCHITECTURE.UMA", pCaps->UMA, ARCH1,
                    hc->arch1.UMA, t12AdapterIsUma(pAdapter),
                    "UMA, or a host that gives textures a CPU address");
        /* No API field carries IOCoherent, so there is no host value. */
        TRITON_CAP_FIXED("d3d12", "MEMORY_ARCHITECTURE.IOCoherent",
                         pCaps->IOCoherent, FALSE, 0, TRUE,
                         "D3D12 requires it; device creation fails without");
        CAP12_FIXED("MEMORY_ARCHITECTURE.CacheCoherent", pCaps->CacheCoherent,
                    ARCH1, hc->arch1.CacheCoherentUMA, FALSE,
                    "BAR-mapped blob access has no GPU cache coherency contract");
        break;
    }
    case D3D12DDICAPS_TYPE_0022_CPU_PAGE_TABLE_FALSE_POSITIVES: {
        ZeroMemory(pArgs->pData, pArgs->DataSize);
        /* pData = D3D12DDI_COMMAND_QUEUE_FLAGS of the queue types whose
         * CPU page-table walks can report false positives.  Guest VAs are
         * resolved by the KMD's GpuMmu, never by a host page walk. */
        if (pArgs->DataSize >= sizeof(UINT))
            *(UINT *)pArgs->pData = D3D12DDI_COMMAND_QUEUE_FLAG_NONE;
        break;
    }
    case D3D12DDICAPS_TYPE_EXECUTECOMMANDLISTS_PARALLELISM: {
        ZeroMemory(pArgs->pData, pArgs->DataSize);
        /* pData = BOOL.  Every ExecuteCommandLists first publishes all
         * threads' staged commands into the one ring
         * (npt_overrides_d3d12_queue.c), so concurrent calls serialise
         * there and the runtime gains nothing from issuing them in
         * parallel. */
        if (pArgs->DataSize >= sizeof(BOOL)) {
            BOOL *pCaps = (BOOL *)pArgs->pData;
            TRITON_CAP_TODO("d3d12", "EXECUTECOMMANDLISTS_PARALLELISM", *pCaps,
                            FALSE, 0, FALSE,
                            "ExecuteCommandLists serialises on the ring's stage flush");
        }
        break;
    }
    case D3D12DDICAPS_TYPE_0050_HARDWARE_SCHEDULING_CAPS: {
        ZeroMemory(pArgs->pData, pArgs->DataSize);
        /* ComputeQueuesPer3DQueue = 0: no scheduling groups, every queue
         * gets its own kernel context as today. */
        if (pArgs->DataSize >= sizeof(D3D12DDICAPS_HARDWARE_SCHEDULING_CAPS_0050))
            ((D3D12DDICAPS_HARDWARE_SCHEDULING_CAPS_0050 *)pArgs->pData)
                ->ComputeQueuesPer3DQueue = 0;
        break;
    }
    case D3D12DDICAPS_TYPE_0023_UMD_BASED_COMMAND_QUEUE_PRIORITY: {
        ZeroMemory(pArgs->pData, pArgs->DataSize);
        /* The runtime answers D3D12_FEATURE_COMMAND_QUEUE_PRIORITY for
         * GLOBAL_REALTIME from this mask; the host queue takes the
         * priority at create (t12CreateCommandQueue0023). */
        if (pArgs->DataSize >= sizeof(D3D12DDICAPS_UMD_BASED_COMMAND_QUEUE_PRIORITY_DATA_0023)) {
            D3D12DDICAPS_UMD_BASED_COMMAND_QUEUE_PRIORITY_DATA_0023 *o =
                (D3D12DDICAPS_UMD_BASED_COMMAND_QUEUE_PRIORITY_DATA_0023 *)pArgs->pData;
            CAP12_HOST("QUEUE_PRIORITY.SupportedQueueFlagsForGlobalRealtimeQueues",
                       o->SupportedQueueFlagsForGlobalRealtimeQueues,
                       QUEUE_PRIORITY,
                       (D3D12DDI_COMMAND_QUEUE_FLAGS)hc->globalRealtimeQueueFlags);
        }
        break;
    }
    default:
    {
        /* No device yet: the host as the adapter found it. */
        struct triton_wa_config cfg;
        triton_wa_init(&cfg, pAdapter ? tritonAdapterInfoWaFlags(&pAdapter->Info,
                                                                 TRITON_D3DCAPS_API_D3D12)
                                      : 0);
        return triton12GetCapsFromHost(&cfg, hc, pArgs);
    }
    }
    return S_OK;
}



static HRESULT APIENTRY
triton12GetOptionalDDITables(D3D12DDI_HADAPTER hAdapter,
                             UINT32 *puEntries,
                             D3D12DDI_TABLE_REQUEST *pTables)
{
    (void)hAdapter;
    TR_LOG_HOT("12.GetOptionalDDITables: puEntries=%p(%u) pTables=%p",
           (void *)puEntries, puEntries ? *puEntries : 0, (void *)pTables);
    if (!puEntries)
        return E_INVALIDARG;
    (void)pTables;
    *puEntries = 0;
    return S_OK;
}

static HRESULT APIENTRY
triton12FillDDITable(D3D12DDI_HADAPTER hAdapter,
                     D3D12DDI_TABLE_TYPE tableType,
                     VOID *pTable,
                     SIZE_T tableSize,
                     UINT tableNum,
                     D3D12DDI_HRTTABLE hRTTable)
{
    TR_LOG_HOT("12.FillDDITable: type=%d size=%zu num=%u pTable=%p",
           (int)tableType, tableSize, tableNum, pTable);
    if (!pTable || !tableSize)
        return S_OK;
    /* The fills are generated (gen/triton_ddi_gen.py): each puts every
     * slot of its table in by name, an entry point or, for what is not
     * implemented, a stub with the slot's prototype, so that an entry the
     * runtime reaches is a named log line and not a jump through garbage.
     *
     * Two interface versions are offered (triton12GetSupportedVersions),
     * and with them two revisions of the device and the command list
     * tables: 0022 to a host without DXIL, the newest otherwise.  The size
     * the runtime gives says which; a table too small for either is left
     * zeroed. */
    memset(pTable, 0, tableSize);

    switch ((int)tableType) {
    case D3D12DDI_TABLE_TYPE_DEVICE_CORE:
        if (tableSize >= sizeof(D3D12DDI_DEVICE_FUNCS_CORE_0080))
        {
            /* The translation's slots, then the winsys's own. */
            triton12FillDeviceFuncs0080((D3D12DDI_DEVICE_FUNCS_CORE_0080 *)pTable);
            triton12FillDeviceFuncs0080Winsys((D3D12DDI_DEVICE_FUNCS_CORE_0080 *)pTable);
        }
        else if (tableSize >= sizeof(D3D12DDI_DEVICE_FUNCS_CORE_0022))
        {
            triton12FillDeviceFuncs0022((D3D12DDI_DEVICE_FUNCS_CORE_0022 *)pTable);
            triton12FillDeviceFuncs0022Winsys((D3D12DDI_DEVICE_FUNCS_CORE_0022 *)pTable);
        }
        break;
    case D3D12DDI_TABLE_TYPE_COMMAND_LIST_3D: {
        PTRITON12_ADAPTER pAdapter = (PTRITON12_ADAPTER)hAdapter.pDrvPrivate;
        if (tableSize < sizeof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0022))
            break;
        if (pAdapter && tableNum < 2)
            pAdapter->hRTTableCmdList[tableNum] = hRTTable;
        if (tableSize >= sizeof(D3D12DDI_COMMAND_LIST_FUNCS_3D_0074)) {
            triton12FillListFuncs0074((D3D12DDI_COMMAND_LIST_FUNCS_3D_0074 *)pTable);
            triton12FillListFuncs0074Winsys((D3D12DDI_COMMAND_LIST_FUNCS_3D_0074 *)pTable);
        } else {
            triton12FillListFuncs0022((D3D12DDI_COMMAND_LIST_FUNCS_3D_0022 *)pTable);
        }
        break;
    }
    case D3D12DDI_TABLE_TYPE_COMMAND_QUEUE_3D:
        if (tableSize >= sizeof(D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001)) {
            triton12FillQueueFuncs((D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 *)pTable);
            triton12FillQueueFuncsWinsys((D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 *)pTable);
        }
        break;
    case D3D12DDI_TABLE_TYPE_DXGI:
        /* Every DXGI DDI revision is a prefix-compatible array of
         * HRESULT (*)(arg *) entries, so the newest layout stubs any: the
         * fill touches the slots which fit the size. */
        triton12FillDxgiFuncs((DXGI1_6_1_DDI_BASE_FUNCTIONS *)pTable, tableSize);
        break;
    case D3D12DDI_TABLE_TYPE_0020_EXTENDED_FEATURES:
        /* The runtime calls slot 0 immediately after the fill and throws
         * on a garbage out-count, so these have real bodies even though
         * no extended feature is supported. */
        if (tableSize >= sizeof(D3D12DDI_EXTENDED_FEATURES_FUNCS_0021))
            triton12FillExtendedFeaturesFuncs(
                (D3D12DDI_EXTENDED_FEATURES_FUNCS_0021 *)pTable);
        break;
    default:
        TR_LOG("12.FillDDITable: no slots for table type %d (size %zu)",
               (int)tableType, tableSize);
        break;
    }
    return S_OK;
}

/* ---------- OpenAdapter12 ---------- */

__declspec(dllexport)
HRESULT APIENTRY OpenAdapter12(D3D12DDIARG_OPENADAPTER *pOpenData);

__declspec(dllexport)
HRESULT APIENTRY OpenAdapter12(D3D12DDIARG_OPENADAPTER *pOpenData)
{
    TR_LOG("OpenAdapter12");

    if (!pOpenData || !pOpenData->pAdapterFuncs)
        return E_INVALIDARG;

    PTRITON12_ADAPTER pAdapter = (PTRITON12_ADAPTER)HeapAlloc(
        GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(TRITON12_ADAPTER));
    if (!pAdapter)
        return E_OUTOFMEMORY;

    pAdapter->hRTAdapter  = pOpenData->hRTAdapter;
    pAdapter->AdapterCallbacks  = *pOpenData->pAdapterCallbacks;
    pAdapter->pAdapterCallbacks = &pAdapter->AdapterCallbacks;

    /* Find out what the host supports.  This does not need the runtime's
     * device, which does not exist yet. */
    tritonAdapterInfoQuery(pAdapter->hRTAdapter.handle,
                           pAdapter->pAdapterCallbacks, &pAdapter->Info);
    /* Whether D3D12 is offered at all: the winsys's decision. */
    pAdapter->OffersD3D12 = tritonAdapterInfoOffersD3D12(&pAdapter->Info);
    TR_LOG("OpenAdapter12: host caps=0x%08x", pAdapter->Info.caps_flags);

    pOpenData->hAdapter.pDrvPrivate = pAdapter;

    D3D12DDI_ADAPTERFUNCS *p = pOpenData->pAdapterFuncs;
    p->pfnCalcPrivateDeviceSize = triton12CalcPrivateDeviceSize;
    p->pfnCreateDevice          = triton12CreateDevice;
    p->pfnCloseAdapter          = triton12CloseAdapter;
    p->pfnGetSupportedVersions  = triton12GetSupportedVersions;
    p->pfnGetCaps               = triton12GetCaps;
    p->pfnGetOptionalDDITables  = triton12GetOptionalDDITables;
    p->pfnFillDDITable          = triton12FillDDITable;
    p->pfnDestroyDevice         = triton12DestroyDevice;
    return S_OK;
}
