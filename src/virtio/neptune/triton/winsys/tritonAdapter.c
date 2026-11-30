/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * DDI thunk declarations + per-tier _DEVICEFUNCS tables, plus the
 * OpenAdapter10_2 export and adapter-level callbacks.
 *
 * OpenAdapter10_2 is the single entry point the WDDM runtime calls to
 * discover our adapter. It returns a D3D10_2DDI_ADAPTERFUNCS table whose
 * pfnCreateDevice fills in the device function table for the requested
 * DDI interface version.
 */

#include "tritonDevice.h"
#include "tritonDdiGen.h"
#include "tritonDdiMacros.h"
#include "tritonConvert.h"
#include "triton_log.h"
#include "tritonCallbacks.h"
/* npt_log for the DestroyDevice drain timeout: unbuffered WriteFile, so the
 * report survives a run with no debugger attached and output redirected. */
#include "npt_common.h"
#include "tritonDxgi.h"
#include "tritonPresent.h"
#include "tritonSharedBridge.h"
#include "tritonHostCaps.h"
#include "tritonAdapterInfo.h"
#include "tritonNeptuneKm.h"

/* The core's context lock (triton.h) is the present path's. */
static void
tritonContextLock(TRITON_DEVICE_CORE *pD)
{
    tritonPresentLock((PTRITON_DEVICE)pD);
}

static void
tritonContextUnlock(TRITON_DEVICE_CORE *pD)
{
    tritonPresentUnlock((PTRITON_DEVICE)pD);
}

/* ---------- DestroyDevice ---------- */

void APIENTRY tritonDestroyDevice(D3D10DDI_HDEVICE hDevice)
{
    PTRITON_DEVICE p = (PTRITON_DEVICE)hDevice.pDrvPrivate;
    if (!p) {
        TR_LOG("DestroyDevice: hDevice has no driver private");
        return;
    }
    /* Wait out any present still in flight (see presentInFlight in triton.h)
     * BEFORE touching anything it uses.  The DDI gives no guarantee that a
     * present has retired by DestroyDevice, and everything below -- the
     * context flush, the kernel-context destroy, the object releases and the
     * critical-section deletes -- tears out state a running present holds.
     *
     * The present gate's own wait is bounded, so this normally terminates
     * quickly.  The deadline exceeds that bound and is a canary for what the
     * bound does not cover -- a stuck pfnPresentCb or an unbalanced counter --
     * which would otherwise spin here forever with no diagnostic.
     *
     * On expiry there is no safe action left.  The runtime frees this private
     * device block as soon as DestroyDevice returns, and presentLock,
     * kmCtxLock and presentInFlight all live inside it, so skipping the
     * teardown does not keep a stuck present's state valid -- it only avoids
     * compounding the fault with a release the present is actively using.
     * Return without tearing down and report it. */
    {
        const ULONGLONG drain_deadline =
            GetTickCount64() + TRITON_PRESENT_DRAIN_MS;
        BOOL drained = TRUE;
        while (InterlockedCompareExchange(&p->km.presentInFlight, 0, 0) != 0) {
            if (GetTickCount64() >= drain_deadline) { drained = FALSE; break; }
            Sleep(1);
        }
        if (!drained) {
            npt_log("triton: DestroyDevice: presentInFlight still %ld after "
                    "%u ms -- skipping teardown. A present is genuinely stuck, "
                    "or the counter is unbalanced; the runtime frees this "
                    "device block on return either way.",
                    (long)InterlockedCompareExchange(&p->km.presentInFlight, 0, 0),
                    (unsigned)TRITON_PRESENT_DRAIN_MS);
            p->km.pAdapter = NULL;
            return;
        }
    }

    if (p->core.pCtx)
        ID3D11DeviceContext4_Flush(p->core.pCtx);
    /* Tear down the present kernel context before the device goes away, under
     * the HCONTEXT-domain lock (see kmCtxLock in triton.h) so it cannot run
     * against a pfnPresentCb on the same handle. */
    if (p->km.hKMContext) {
        D3DDDICB_DESTROYCONTEXT dc;
        memset(&dc, 0, sizeof(dc));
        dc.hContext = p->km.hKMContext;
        if (p->km.presentLockInit)
            EnterCriticalSection(&p->km.kmCtxLock);
        p->km.KTCallbacks.pfnDestroyContextCb(p->core.hRTDevice.handle, &dc);
        p->km.hKMContext = NULL;
        if (p->km.presentLockInit)
            LeaveCriticalSection(&p->km.kmCtxLock);
    }

    /* The residency requests the paging queue granted die with this
     * device's allocations. */
    tritonKmDestroy(&p->km.Km);

    /* Release the present fence and the blit objects under presentLock: a
     * present still on its way in finds no fence and reports the device
     * lost. */
    if (p->km.presentLockInit) {
        EnterCriticalSection(&p->km.presentLock);
        if (p->km.pPresentFence) { ID3D11Fence_Release(p->km.pPresentFence);  p->km.pPresentFence = NULL; }
        if (p->km.pBlitVS)      { ID3D11VertexShader_Release(p->km.pBlitVS);      p->km.pBlitVS = NULL; }
        if (p->km.pBlitPS)      { ID3D11PixelShader_Release(p->km.pBlitPS);       p->km.pBlitPS = NULL; }
        if (p->km.pBlitSampler) { ID3D11SamplerState_Release(p->km.pBlitSampler); p->km.pBlitSampler = NULL; }
        if (p->km.pBlitCB)      { ID3D11Buffer_Release(p->km.pBlitCB);            p->km.pBlitCB = NULL; }
        /* Drop the pooled events without closing them.  A pooled event can
         * still carry an outstanding arm: SetEventOnCompletion is serviced by
         * npt_event's waiter thread, which belongs to the process-wide device
         * singleton and outlives this Triton device, and releasing the fence
         * does not reach it.  Closing the handle would let that waiter signal
         * whatever object later inherits the handle value.  The leak is
         * bounded to TRITON_PRESENT_EVENT_POOL handles per device teardown. */
        p->km.presentEventPoolCount = 0;
        LeaveCriticalSection(&p->km.presentLock);
        DeleteCriticalSection(&p->km.presentLock);
        DeleteCriticalSection(&p->km.kmCtxLock);
        p->km.presentLockInit = FALSE;
    }
    if (p->core.pCtx) { ID3D11DeviceContext4_Release(p->core.pCtx); p->core.pCtx = NULL; }
    if (p->core.pDev) { ID3D11Device5_Release(p->core.pDev);        p->core.pDev = NULL; }
    npt_device_unref_runtime_destroyed(p->km.pNptDevice);
    p->km.pNptDevice = NULL;
    if (p->wa.pSigScratch) {
        HeapFree(GetProcessHeap(), 0, p->wa.pSigScratch);
        p->wa.pSigScratch = NULL;
    }
    /* The runtime owns the TRITON_DEVICE memory (allocated via
     * pfnCalcPrivateDeviceSize); just clear the back-pointer. */
    p->km.pAdapter = NULL;
    TR_LOG("DestroyDevice");
}

/* ---------- pfnCreateDevice ---------- */

/* The runtime callbacks the D3D10/11 driver calls (tritonCallbacks.h), by
 * the table they are in.  In the comments, the first version of the table
 * which has the callback. */
#define KT(f) TRITON_REQUIRED_CALLBACK(D3DDDI_DEVICECALLBACKS, f)
static const struct triton_required_callback kTritonKTCallbacks[] = {
    KT(pfnAllocateCb),                                /* base */
    KT(pfnDeallocateCb),
    KT(pfnQueryResidencyCb),
    KT(pfnEscapeCb),
    KT(pfnSetDisplayModeCb),
    KT(pfnCreateContextCb),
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

/* D3D11DDI_CORELAYER_DEVICECALLBACKS is the start of the core layer's
 * table at every WDDM 2 version. */
#define UM(f) TRITON_REQUIRED_CALLBACK(D3D11DDI_CORELAYER_DEVICECALLBACKS, f)
static const struct triton_required_callback kTritonUMCallbacks[] = {
    UM(pfnSetErrorCb),                                /* D3D10.0 */
    UM(pfnStateVsSrvCb),
    UM(pfnStateGsSrvCb),
    UM(pfnStatePsSrvCb),
    UM(pfnStatePsSamplerCb),
    UM(pfnStatePsConstBufCb),
    UM(pfnStateVsShaderCb),
    UM(pfnStateGsShaderCb),
    UM(pfnStatePsShaderCb),
    UM(pfnStateIaInputLayoutCb),
    UM(pfnStateIaPrimitiveTopologyCb),
    UM(pfnStateOmRenderTargetsCb),
    UM(pfnStateOmBlendStateCb),
    UM(pfnStateOmDepthStateCb),
    UM(pfnStateRsRastStateCb),
    UM(pfnStateRsViewportsCb),
    UM(pfnStateHsSrvCb),                              /* D3D11.0 */
    UM(pfnStateDsSrvCb),
    UM(pfnStateHsShaderCb),
    UM(pfnStateDsShaderCb),
    UM(pfnStateCsSrvCb),
    UM(pfnStateCsUavCb),
    UM(pfnPerformAmortizedProcessingCb),
};
#undef UM

static const struct triton_required_callback kTritonDXGICallbacks[] = {
    TRITON_REQUIRED_CALLBACK(DXGI_DDI_BASE_CALLBACKS, pfnPresentCb),
};

static BOOL tritonCheckCallbacks(const D3D10DDIARG_CREATEDEVICE *pArgs)
{
    const struct {
        const char *name;
        const void *table;
        const struct triton_required_callback *rows;
        size_t count;
    } tables[] = {
        { "KTCallbacks", pArgs->pKTCallbacks,
          kTritonKTCallbacks, ARRAYSIZE(kTritonKTCallbacks) },
        { "UMCallbacks", pArgs->p11UMCallbacks,
          kTritonUMCallbacks, ARRAYSIZE(kTritonUMCallbacks) },
        { "DXGIBaseCallbacks", pArgs->DXGIBaseDDI.pDXGIBaseCallbacks,
          kTritonDXGICallbacks, ARRAYSIZE(kTritonDXGICallbacks) },
    };
    for (size_t i = 0; i < ARRAYSIZE(tables); i++) {
        const char *missing = tables[i].table
            ? tritonMissingCallback(tables[i].table, tables[i].rows,
                                    tables[i].count)
            : "(the table)";
        if (missing) {
            TR_LOG("CreateDevice: runtime callback %s.%s is NULL "
                   "(Interface=0x%08x); refusing the device",
                   tables[i].name, missing, pArgs->Interface);
            return FALSE;
        }
    }
    return TRUE;
}

static HRESULT APIENTRY tritonCreateDevice(D3D10DDI_HADAPTER hAdapter,
                                           D3D10DDIARG_CREATEDEVICE *pArgs)
{
    PTRITON_ADAPTER pAdapter = (PTRITON_ADAPTER)(hAdapter.pDrvPrivate);
    PTRITON_DEVICE  p        = (PTRITON_DEVICE)(pArgs->hDrvDevice.pDrvPrivate);
    if (!pAdapter || !p) {
        TR_LOG("CreateDevice: missing pDrvPrivate (adapter=%p, device=%p)",
               (void *)pAdapter, (void *)p);
        return E_INVALIDARG;
    }

    /* Zero the private block before touching anything.  The runtime allocates
     * it from the size returned by pfnCalcPrivateDeviceSize, guarantees
     * nothing about its contents, and recycles it across Create/Destroy within
     * a process, so any field the assignments below miss would arrive holding
     * the previous device's value.  Zeroing makes "every field is initialised"
     * true by construction instead of by keeping that list in sync with the
     * struct, and is safe because this is opaque driver-owned storage that
     * nothing reads a pre-existing value out of. */
    memset(p, 0, sizeof(*p));
    p->core.pWa = &p->wa;
    p->core.pfnContextLock = tritonContextLock;
    p->core.pfnContextUnlock = tritonContextUnlock;

    TR_LOG("CreateDevice: Interface=0x%08x Version=0x%08x Flags=0x%08x",
           pArgs->Interface, pArgs->Version, pArgs->Flags);

    /* One of the WDDM 2 versions tritonSelectVersions offers; its table is
     * filled below, once there is a host device to fill it for. */
    switch (pArgs->Interface) {
    case D3DWDDM2_0_DDI_INTERFACE_VERSION:
    case D3DWDDM2_1_DDI_INTERFACE_VERSION:
    case D3DWDDM2_2_DDI_INTERFACE_VERSION:
    case D3DWDDM2_3_DDI_INTERFACE_VERSION:
        break;
    default:
        TR_LOG("CreateDevice: unsupported interface 0x%08x", pArgs->Interface);
        return E_FAIL;
    }

    /* Every callback the driver calls, once: nothing tests one after this. */
    if (!tritonCheckCallbacks(pArgs))
        return E_FAIL;

    p->core.hRTDevice    = pArgs->hRTDevice;
    p->core.uIfVersion   = pArgs->Interface;
    p->km.pAdapter     = pAdapter;
    p->km.KTCallbacks  = *pArgs->pKTCallbacks;
    tritonKmInit(&p->km.Km, pAdapter->hRTAdapter.handle, pArgs->hRTDevice.handle,
                 pAdapter->pAdapterCallbacks, &p->km.KTCallbacks);
    p->core.hRTCoreLayer   = pArgs->hRTCoreLayer;
    /* The CREATEDEVICE callbacks are a union: every member aliases the
     * same pointer. Every D3D*DDI_CORELAYER_DEVICECALLBACKS version shares
     * pfnSetErrorCb as its first field, and the pfnState*Cb slots follow at
     * the same offsets in each, so reading through the 11.0-typed member is
     * correct for every tier tritonCreateDevice accepts. */
    p->core.pUMCallbacks   = pArgs->p11UMCallbacks;

    /* The runtime encodes the requested pipeline level in pArgs->Flags
     * (per D3D11DDICAPS_3DPIPELINESUPPORT). Accept the full 10.0..11.1
     * range advertised by GetCaps; the host creates a device clamped to
     * the requested feature level. */
    const D3D11DDI_3DPIPELINELEVEL level =
        D3D11DDI_EXTRACT_3DPIPELINELEVEL_FROM_FLAGS(pArgs->Flags);
    D3D_FEATURE_LEVEL requested;
    switch (level) {
    case D3D11DDI_3DPIPELINELEVEL_10_0:    requested = D3D_FEATURE_LEVEL_10_0; break;
    case D3D11DDI_3DPIPELINELEVEL_10_1:    requested = D3D_FEATURE_LEVEL_10_1; break;
    case D3D11DDI_3DPIPELINELEVEL_11_0:    requested = D3D_FEATURE_LEVEL_11_0; break;
    case D3D11_1DDI_3DPIPELINELEVEL_11_1:  requested = D3D_FEATURE_LEVEL_11_1; break;
    default:
        TR_LOG("CreateDevice: pipeline level %d unsupported (Triton requires >= 10.0; Flags=0x%08x)",
               level, pArgs->Flags);
        return E_FAIL;
    }

    /* Statically-linked internal factory.  Returns the base
     * ID3D11Device + ID3D11DeviceContext; QI down to the Tier 1 forms
     * Triton works with. */
    ID3D11Device        *raw_dev = NULL;
    ID3D11DeviceContext *raw_ctx = NULL;
    HRESULT hr = S_OK;
    D3D_FEATURE_LEVEL hostLevel = requested;
    /* A host device on a transport of its own, which runs on this runtime
     * device: its virtio context is this kernel device's, so the scheduler
     * sees the driver's rendering and its presents as one device's work. */
    /* D3D11DDICAPS_THREADING reports no FREETHREADED (tritonGetCaps). */
    p->km.Km.Runtime.callbacks_in_ddi_calls_only = true;
    hr = npt_d3d11_create_device_ddi(&p->km.Km.Runtime, 0 /* Flags */, &requested,
                                     1, D3D11_SDK_VERSION, &raw_dev,
                                     &hostLevel, &raw_ctx, NULL);
    if (FAILED(hr) || !raw_dev || !raw_ctx) {
        TR_LOG("CreateDevice: npt_d3d11_create_device_ddi failed 0x%08lx", hr);
        if (raw_dev) ID3D11Device_Release(raw_dev);
        if (raw_ctx) ID3D11DeviceContext_Release(raw_ctx);
        return FAILED(hr) ? hr : E_FAIL;
    }
    /* Both host backends (D3DMetal, DXMT) implement D3D11.4, and every DDI
     * generation is translated to it. */
    hr = ID3D11Device_QueryInterface(raw_dev, &IID_ID3D11Device5,
                                     (void **)&p->core.pDev);
    ID3D11Device_Release(raw_dev);
    if (FAILED(hr) || !p->core.pDev) {
        TR_LOG("CreateDevice: QI ID3D11Device5 failed 0x%08lx", hr);
        ID3D11DeviceContext_Release(raw_ctx);
        return FAILED(hr) ? hr : E_NOINTERFACE;
    }
    hr = ID3D11DeviceContext_QueryInterface(raw_ctx, &IID_ID3D11DeviceContext4,
                                            (void **)&p->core.pCtx);
    ID3D11DeviceContext_Release(raw_ctx);
    if (FAILED(hr) || !p->core.pCtx) {
        TR_LOG("CreateDevice: QI ID3D11DeviceContext4 failed 0x%08lx", hr);
        ID3D11Device5_Release(p->core.pDev); p->core.pDev = NULL;
        return FAILED(hr) ? hr : E_NOINTERFACE;
    }
    p->km.pNptDevice = npt_device_ref_of_wrapper(p->core.pDev);

    /* The fence whose values end the device's frames, and the gate rings
     * its gates go out on, before anything on the device arms an event.
     * The host has to know the fence before the first gate names it: a
     * gate travels in a kernel submission, not on the fence's ring.  A
     * device which cannot have them is not created: it could not present.
     * (A host whose gate takes no D3D11 fence fails at the first present
     * instead, which loses the device.) */
    {
        ID3D11Fence *pFence = NULL;
        const UINT rings = npt_d3d11_reserve_gate_rings(p->core.pDev);
        hr = rings ? ID3D11Device5_CreateFence(p->core.pDev, 0, D3D11_FENCE_FLAG_NONE,
                                               &IID_ID3D11Fence, (void **)&pFence)
                   : E_FAIL;
        if (FAILED(hr) || !pFence) {
            TR_LOG("CreateDevice: no present fence (%u gate rings, 0x%08lx)",
                   rings, (unsigned long)hr);
            ID3D11DeviceContext4_Release(p->core.pCtx); p->core.pCtx = NULL;
            ID3D11Device5_Release(p->core.pDev); p->core.pDev = NULL;
            npt_device_unref_runtime_destroyed(p->km.pNptDevice);
            p->km.pNptDevice = NULL;
            return FAILED(hr) ? hr : E_FAIL;
        }
        npt_d3d11_fence_roundtrip(pFence);
        p->km.pPresentFence = pFence;
        p->km.presentFenceValue = 0;
    }

    /* The device-funcs table of the requested interface.  The fills are
     * generated (gen/triton_ddi_gen.py): each puts every slot of its table
     * in by name.  Filled here, after the host device was made: which entry
     * points a device gets depends on what its host asks for, and that is
     * known only now. */
    switch (pArgs->Interface) {
    case D3DWDDM2_0_DDI_INTERFACE_VERSION:
        tritonFillWDDM2_0DeviceFuncs(pArgs->pWDDM2_0DeviceFuncs);
        break;
    case D3DWDDM2_1_DDI_INTERFACE_VERSION:
        tritonFillWDDM2_1DeviceFuncs(pArgs->pWDDM2_1DeviceFuncs);
        break;
    default:
        /* 2.3 has no device-funcs struct of its own -- the
         * D3D10DDIARG_CREATEDEVICE union goes straight from
         * pWDDM2_2DeviceFuncs to pWDDM2_6DeviceFuncs. */
        tritonFillWDDM2_2DeviceFuncs(pArgs->pWDDM2_2DeviceFuncs);
        break;
    }

    /* What the host asks the driver to do for its backend, latched for the
     * device.  A workaround of the binds lives behind entry points of its
     * own, which a device whose host does not ask for it never has: every
     * WDDM 2 table begins as the 2.0 one. */
    triton_wa_init(&p->wa.cfg, triton_npt_workaround_flags(), triton_npt_capset_flags());
    p->wa.waTirCoverage =
        triton_wa_enabled(&p->wa.cfg, TRITON_WA_ID_TIR_FIXED_COVERAGE_PS);
    triton_wa_patch_device_funcs(&p->wa.cfg, pArgs->pWDDM2_0DeviceFuncs);
    TR_LOG("CreateDevice: got Neptune device, requested level 0x%x, host level 0x%x",
           (unsigned)requested, (unsigned)hostLevel);

    /* Wire DXGI runtime callbacks once the D3D11 device is up; this also
     * records pfnPresentCb from the DXGI base callbacks. */
    tritonInstallDXGIFuncs(p, pArgs);

    /* Present-path locks; what each covers is documented on presentLock /
     * kmCtxLock in triton.h.  Created only on the success path: a failed
     * CreateDevice gets no matching DestroyDevice, so anything initialised
     * before this point would never be deleted. */
    InitializeCriticalSection(&p->km.presentLock);
    InitializeCriticalSection(&p->km.kmCtxLock);
    p->km.presentLockInit = TRUE;
    p->km.Km.pLock = &p->km.kmCtxLock;

    /* The kernel context must exist before the runtime's first
     * dxgkrnl-side operation on it, and those are not all DDI-visible:
     * ID3D11DeviceContext4::Signal / Wait on a monitored fence never reach
     * the UMD (there are no fence DDIs), the runtime signals from GPU on
     * the device's context itself -- and a headless device (no swapchain,
     * no primary; the EOS overlay's in-game D3D11 device is one) fails
     * that with E_INVALIDARG when the context is still missing. */
    tritonPresentCreateKernelContext(p);
    return S_OK;
}

static SIZE_T APIENTRY tritonCalcPrivateDeviceSize(D3D10DDI_HADAPTER hAdapter,
                                                   const D3D10DDIARG_CALCPRIVATEDEVICESIZE *pArgs)
{
    (void)hAdapter;
    (void)pArgs;
    return sizeof(TRITON_DEVICE);
}

static HRESULT APIENTRY tritonCloseAdapter(D3D10DDI_HADAPTER hAdapter)
{
    PTRITON_ADAPTER pAdapter = (PTRITON_ADAPTER)(hAdapter.pDrvPrivate);
    TR_LOG("CloseAdapter");
    if (pAdapter) {
        if (pAdapter->pHostCaps11)
            HeapFree(GetProcessHeap(), 0, pAdapter->pHostCaps11);
        HeapFree(GetProcessHeap(), 0, pAdapter);
    }
    return S_OK;
}

/* Capability-driven DDI version ladder.  The ceiling depends on state
 * only a kernel probe can see -- the KMD's WDDM mode and the host capset
 * -- and GetSupportedVersions runs before any device (and therefore any
 * transport) exists, so it is asked of the kernel driver when the adapter
 * is opened (tritonAdapterInfoQuery).
 *
 * WDDM2.x needs the KMD in WDDM2 (GpuMmu) mode: the runtime's device
 * finalization enforces the depth-stencil-family MSAA consistency rule
 * (satisfied via MULTISAMPLE_LOAD reporting, see tritonQuery.c) and
 * queries GPU-VA caps that must match the KMD's GpuMmu configuration.
 * The kernel driver is WDDM 2.9, so the full 2.0-2.3 range is offered
 * whenever the probe sees it (dxgkrnl validates each tier's features --
 * offer/reclaim v2, sync tokens, shader-cache sessions -- against the
 * kernel driver's version).  The runtime picks the highest.
 *
 * Nothing below WDDM 2.0 is offered: the driver needs the kernel driver in
 * WDDM 2 mode and a host it can talk to, and without them OpenAdapter10_2
 * refuses the adapter.
 *
 * The 2.3 UMD DDI is the highest offered.  It adds no device-funcs entry
 * of its own -- the CREATEDEVICE union skips from pWDDM2_2DeviceFuncs to
 * pWDDM2_6DeviceFuncs, so 2.3 reuses the 2.2 struct -- but the runtime's
 * per-format requirement tables
 * (CD3D11FormatHelper::TypedUnorderedAccessViewSupport) only consult the
 * driver's typed-UAV format bits at driverVersion >= 7, which is the 2.3
 * DDI; at 2.2 and below BGRA8 typed UAV is table-blocked outright no
 * matter what the format mask says. */
static UINT32 tritonSelectVersions(const TRITON_ADAPTER *pAdapter, UINT64 *pVersions)
{
    UINT32 n = 0;
    /* The kernel driver is WDDM 2 only: one which answered is in that
     * mode, and OpenAdapter10_2 opened no other. */
    if (!pAdapter)
        return n;
    pVersions[n++] = D3DWDDM2_0_DDI_SUPPORTED;
    pVersions[n++] = D3DWDDM2_1_DDI_SUPPORTED;
    pVersions[n++] = D3DWDDM2_2_DDI_SUPPORTED;
    pVersions[n++] = D3DWDDM2_3_DDI_SUPPORTED;
    return n;
}

static HRESULT APIENTRY tritonGetSupportedVersions(D3D10DDI_HADAPTER hAdapter,
                                                   UINT32 *puEntries,
                                                   UINT64 *pSupportedDDIInterfaceVersions)
{
    UINT64 versions[8];
    const UINT32 kCount = tritonSelectVersions(
        (const TRITON_ADAPTER *)hAdapter.pDrvPrivate, versions);

    if (!puEntries)
        return E_INVALIDARG;

    if (!pSupportedDDIInterfaceVersions) {
        *puEntries = kCount;
        return S_OK;
    }

    const UINT32 toCopy = (*puEntries < kCount) ? *puEntries : kCount;
    for (UINT32 i = 0; i < toCopy; ++i)
        pSupportedDDIInterfaceVersions[i] = versions[i];
    *puEntries = toCopy;
    TR_LOG("GetSupportedVersions: %u entries (ceiling 0x%08x)",
           toCopy, kCount ? (UINT32)(versions[kCount - 1] >> 32) : 0);
    return S_OK;
}

/* ---------- adapter-scope host caps ---------- */

static BOOL CALLBACK tritonHostCapsInit(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once; (void)ctx;
    PTRITON_ADAPTER pAdapter = (PTRITON_ADAPTER)param;
    struct triton_host_caps11 *s = (struct triton_host_caps11 *)HeapAlloc(
        GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*s));
    if (!s)
        return TRUE;
    tritonHostCaps11FromList(s, pAdapter->Info.backend & 0xffu,
                             pAdapter->Info.d3d_caps,
                             pAdapter->Info.d3d_caps_size);
    pAdapter->pHostCaps11 = s;
    return TRUE;
}

static const struct triton_host_caps11 *tritonHostCaps(PTRITON_ADAPTER pAdapter)
{
    static const struct triton_host_caps11 kNone;
    if (!pAdapter)
        return &kNone;
    InitOnceExecuteOnce(&pAdapter->HostCapsOnce, tritonHostCapsInit,
                        pAdapter, NULL);
    return pAdapter->pHostCaps11 ? pAdapter->pHostCaps11 : &kNone;
}

static HRESULT APIENTRY tritonGetCaps(D3D10DDI_HADAPTER hAdapter,
                                      const D3D10_2DDIARG_GETCAPS *pArgs)
{
    PTRITON_ADAPTER pAdapter = (PTRITON_ADAPTER)hAdapter.pDrvPrivate;
    TR_LOG_HOT("GetCaps: Type=%d", pArgs->Type);
    if (!pArgs->pData || !pArgs->DataSize) return S_OK;
    ZeroMemory(pArgs->pData, pArgs->DataSize);

    const struct triton_host_caps11 *hc = tritonHostCaps(pAdapter);

    /* What the driver's own threading and the kernel driver's memory model
     * decide is answered here; the rest is the host's, as the translation
     * reports it (tritonCaps.c). */
    switch (pArgs->Type) {
    case D3D11DDICAPS_THREADING: {
        /* Not a reporting gap: without COMMANDLISTS the runtime emulates
         * deferred contexts in software, but claiming FREETHREADED +
         * COMMANDLISTS needs the UMD to be safe for concurrent creates
         * and to implement driver command lists.  A claim without that is
         * a data race, not a wrong pixel. */
        D3D11DDI_THREADING_CAPS *pCaps = (D3D11DDI_THREADING_CAPS *)pArgs->pData;
        UINT hostBits = 0;
        if (hc->threading.DriverConcurrentCreates) hostBits |= D3D11DDICAPS_FREETHREADED;
        if (hc->threading.DriverCommandLists) hostBits |= D3D11DDICAPS_COMMANDLISTS_BUILD_2;
        CAP11_TODO("THREADING.Caps", pCaps->Caps, THREADING, hostBits, 0,
                   "UMD thread-safety for concurrent creates + driver command lists");
        break;
    }
    case D3DWDDM2_0DDICAPS_MEMORY_ARCHITECTURE: {
        /* Virtual GPU over host system memory: UMA on every host.  D3D11
         * maps a DEFAULT texture through the guest's map ring
         * (MapOnDefaultTextures, npt_d3d11_texture_is_mappable), never
         * through a host texture's own CPU address, so unlike D3D12 the
         * answer does not depend on the host taking ROW_MAJOR textures.
         * Not CacheCoherent -- the KMD's GpuMmu is bookkeeping-only and
         * blob CPU access rides the KMD-owned BAR mapping, so no coherency
         * contract with GPU caches can be promised. */
        D3DWDDM2_0DDI_MEMORY_ARCHITECTURE_CAPS *pCaps =
            (D3DWDDM2_0DDI_MEMORY_ARCHITECTURE_CAPS *)pArgs->pData;
        CAP11_FIXED("MEMORY_ARCHITECTURE.UMA", pCaps->UMA, OPTIONS2,
                    hc->options2.UnifiedMemoryArchitecture, TRUE,
                    "KMD segment model: guest blobs live in host system memory");
        CAP11_FIXED("MEMORY_ARCHITECTURE.CacheCoherent", pCaps->CacheCoherent,
                    OPTIONS2, 0, FALSE,
                    "BAR-mapped blob access has no GPU cache coherency contract");
        break;
    }
    case D3DWDDM2_0DDICAPS_GPUVA_CAPS: {
        /* Must match the KMD's DXGK_GPUMMUCAPS.VirtualAddressBitCount (48)
         * and the D3D12 UMD's MaxGPUVirtualAddressBitsPerResource; zero
         * fails device create at the WDDM2.x interface. */
        D3DWDDM2_0DDI_GPUVA_CAPS_DATA *pCaps =
            (D3DWDDM2_0DDI_GPUVA_CAPS_DATA *)pArgs->pData;
        CAP11_FIXED("GPUVA.MaxGPUVirtualAddressBitsPerResource",
                    pCaps->MaxGPUVirtualAddressBitsPerResource, GPUVA,
                    hc->gpuva.MaxGPUVirtualAddressBitsPerResource, 48,
                    "KMD GpuMmu VA width; host VAs are not guest VAs");
        break;
    }
    default:
        {
            /* No device yet: the host as the adapter finds it. */
            struct triton_wa_config cfg;
            triton_wa_init(&cfg, triton_npt_workaround_flags(), triton_npt_capset_flags());
            tritonGetCapsFromHost(&cfg,
                                  triton_wa_enabled(&cfg, TRITON_WA_ID_TIR_FIXED_COVERAGE_PS),
                                  hc, pArgs->Type, pArgs->pData, pArgs->DataSize);
        }
        break;
    }
    return S_OK;
}

/* ---------- OpenAdapter10_2 ---------- */

__declspec(dllexport)
HRESULT APIENTRY OpenAdapter10_2(D3D10DDIARG_OPENADAPTER *pOpenData);

__declspec(dllexport)
HRESULT APIENTRY OpenAdapter10_2(D3D10DDIARG_OPENADAPTER *pOpenData)
{
    TR_LOG("OpenAdapter10_2: Interface=0x%08x Version=0x%08x",
           pOpenData->Interface, pOpenData->Version);

    PTRITON_ADAPTER pAdapter = (PTRITON_ADAPTER)(
        HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(TRITON_ADAPTER)));
    if (!pAdapter) return E_OUTOFMEMORY;

    pAdapter->hRTAdapter  = pOpenData->hRTAdapter;
    pAdapter->AdapterCallbacks  = *pOpenData->pAdapterCallbacks;
    pAdapter->pAdapterCallbacks = &pAdapter->AdapterCallbacks;

    /* Find out what the host supports.  This does not need the runtime's
     * device, which does not exist yet.  If the adapter does not have our
     * kernel driver, or if we cannot talk to its host, tell the runtime right
     * away that this driver cannot open it.  Upstream's virtio-d3d11 does the
     * same. */
    if (!tritonAdapterInfoQuery(pAdapter->hRTAdapter.handle,
                                pAdapter->pAdapterCallbacks, &pAdapter->Info)) {
        HeapFree(GetProcessHeap(), 0, pAdapter);
        return ERROR_GRAPHICS_DRIVER_MISMATCH;
    }
    {
        UINT32 wa;
        triton_npt_set_host(pAdapter->Info.caps_flags);
        if (tritonAdapterInfoU32(&pAdapter->Info, TRITON_D3DCAPS_API_D3D11,
                                 TRITON_D3DCAPS_WORKAROUND_FLAGS, &wa) ||
            tritonAdapterInfoU32(&pAdapter->Info, TRITON_D3DCAPS_API_D3D12,
                                 TRITON_D3DCAPS_WORKAROUND_FLAGS, &wa))
            triton_npt_publish_workaround_flags(wa);
    }

    pOpenData->hAdapter.pDrvPrivate = pAdapter;

    D3D10_2DDI_ADAPTERFUNCS *p = pOpenData->pAdapterFuncs_2;
    p->pfnCalcPrivateDeviceSize  = tritonCalcPrivateDeviceSize;
    p->pfnCreateDevice           = tritonCreateDevice;
    p->pfnCloseAdapter           = tritonCloseAdapter;
    p->pfnGetSupportedVersions   = tritonGetSupportedVersions;
    p->pfnGetCaps                = tritonGetCaps;
    return S_OK;
}

/* The clears, CopyStructureCount, GenerateMips and the binding of shader
 * resource and unordered access views are generated: gen/triton_ddi_gen.py. */
/* WDDM 2.0 Flush(ContextType, FlushFlags).
 *
 * ContextType is the DDI's D3DWDDM2_0DDI_CONTEXTTYPE_FLAG bit flag, which
 * is NOT value-equal to D3D11_CONTEXT_TYPE at COPY/VIDEO (DDI COPY=4 would
 * cast to VIDEO; DDI VIDEO=8 is out of range): converted, not cast. */
BOOL APIENTRY
tritonFlush_WDDM2_0(D3D10DDI_HDEVICE hDevice, UINT ContextType, UINT FlushFlags)
{
    (void)FlushFlags;
    PTRITON_DEVICE pD = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
    if (tritonReportLost(pD))
        return FALSE;
    D3D11_CONTEXT_TYPE type;
    CONVERT_DISPATCH(CONTEXT_TYPE, D3DWDDM2_0DDI, D3D11, &ContextType, &type);
    ID3D11DeviceContext4_Flush1(pD->core.pCtx, type, NULL);
    return TRUE;
}
