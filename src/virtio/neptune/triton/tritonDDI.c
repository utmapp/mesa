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

#include "triton.h"
#include "tritonDdiGen.h"
#include "triton_log.h"
#include "tritonCallbacks.h"
/* npt_log for the DestroyDevice drain timeout: unbuffered WriteFile, so the
 * report survives a run with no debugger attached and output redirected. */
#include "npt_common.h"
#include "tritonDxgi.h"
#include "tritonPresent.h"
#include "tritonSharedBridge.h"
#include "tritonHostCaps.h"
#include "npt_workaround.h"

/* Statically linked from src/virtio/neptune/npt_entry_d3d11.c.  The
 * function pulls in the protocol-generated COM machinery internally;
 * declaring the extern here lets tritonCreateDevice call it without
 * dragging the protocol headers into Triton's SDK-flavoured include
 * graph. */
extern HRESULT
npt_d3d11_create_device_internal(IDXGIAdapter *pAdapter,
                                 D3D_DRIVER_TYPE DriverType,
                                 HMODULE Software,
                                 UINT Flags,
                                 const D3D_FEATURE_LEVEL *pFeatureLevels,
                                 UINT FeatureLevels,
                                 UINT SDKVersion,
                                 ID3D11Device **ppDevice,
                                 D3D_FEATURE_LEVEL *pFeatureLevel,
                                 ID3D11DeviceContext **ppImmediateContext);

/* The same, on a transport of its own that runs on the runtime's kernel
 * device.  *ppNptDevice is that transport's device. */
struct npt_device;
extern HRESULT
npt_d3d11_create_device_ddi(const struct npt_wddm_runtime *rt,
                            UINT Flags,
                            const D3D_FEATURE_LEVEL *pFeatureLevels,
                            UINT FeatureLevels,
                            UINT SDKVersion,
                            ID3D11Device **ppDevice,
                            D3D_FEATURE_LEVEL *pFeatureLevel,
                            ID3D11DeviceContext **ppImmediateContext,
                            struct npt_device **ppNptDevice);

/* WDDM 2.2 shader-cache-session stubs.  The runtime only drives these when
 * the driver requests a runtime cache (D3DWDDM2_2DDICAPS_SHADERCACHE,
 * answered FALSE -- compilation happens host-side and both backends keep
 * their own caches), but the entries must be callable-safe regardless. */
SIZE_T APIENTRY tritonCalcPrivateShaderCacheSessionSize(D3D10DDI_HDEVICE hDevice)
{
    (void)hDevice;
    return sizeof(void *); /* smallest non-zero private size */
}

VOID APIENTRY tritonCreateShaderCacheSession(D3D10DDI_HDEVICE hDevice,
                                                    D3DWDDM2_2DDI_HCACHESESSION hSession,
                                                    D3DWDDM2_2DDI_HRTCACHESESSION hRTSession)
{
    (void)hDevice; (void)hSession; (void)hRTSession;
}

VOID APIENTRY tritonDestroyShaderCacheSession(D3D10DDI_HDEVICE hDevice,
                                                     D3DWDDM2_2DDI_HCACHESESSION hSession)
{
    (void)hDevice; (void)hSession;
}

VOID APIENTRY tritonSetShaderCacheSession(D3D10DDI_HDEVICE hDevice,
                                                 D3DWDDM2_2DDI_HCACHESESSION hSession)
{
    (void)hDevice; (void)hSession;
}

/* ---------- DestroyDevice ---------- */

void APIENTRY tritonDestroyDevice(D3D10DDI_HDEVICE hDevice)
{
    PTRITON_DEVICE p = (PTRITON_DEVICE)(hDevice.pDrvPrivate);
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
        while (InterlockedCompareExchange(&p->presentInFlight, 0, 0) != 0) {
            if (GetTickCount64() >= drain_deadline) { drained = FALSE; break; }
            Sleep(1);
        }
        if (!drained) {
            npt_log("triton: DestroyDevice: presentInFlight still %ld after "
                    "%u ms -- skipping teardown. A present is genuinely stuck, "
                    "or the counter is unbalanced; the runtime frees this "
                    "device block on return either way.",
                    (long)InterlockedCompareExchange(&p->presentInFlight, 0, 0),
                    (unsigned)TRITON_PRESENT_DRAIN_MS);
            p->pAdapter = NULL;
            return;
        }
    }

    if (p->pCtx)
        ID3D11DeviceContext4_Flush(p->pCtx);
    /* Tear down the present kernel context before the device goes away, under
     * the HCONTEXT-domain lock (see kmCtxLock in triton.h) so it cannot run
     * against a pfnPresentCb on the same handle. */
    if (p->hKMContext) {
        D3DDDICB_DESTROYCONTEXT dc;
        memset(&dc, 0, sizeof(dc));
        dc.hContext = p->hKMContext;
        if (p->presentLockInit)
            EnterCriticalSection(&p->kmCtxLock);
        p->KTCallbacks.pfnDestroyContextCb(p->hRTDevice.handle, &dc);
        p->hKMContext = NULL;
        if (p->presentLockInit)
            LeaveCriticalSection(&p->kmCtxLock);
    }

    /* The residency requests the paging queue granted die with this
     * device's allocations. */
    tritonKmDestroy(&p->Km);

    /* Release the lazily-created present-fence objects under presentLock,
     * marking the fence not-ready+disabled first so a present still inside
     * the fence protocol falls back to unfenced instead of reviving a
     * torn-down object. */
    if (p->presentLockInit) {
        EnterCriticalSection(&p->presentLock);
        p->presentFenceReady    = FALSE;
        p->presentFenceDisabled = TRUE;
        if (p->pPresentFence) { ID3D11Fence_Release(p->pPresentFence);  p->pPresentFence = NULL; }
        if (p->pBlitVS)      { ID3D11VertexShader_Release(p->pBlitVS);      p->pBlitVS = NULL; }
        if (p->pBlitPS)      { ID3D11PixelShader_Release(p->pBlitPS);       p->pBlitPS = NULL; }
        if (p->pBlitSampler) { ID3D11SamplerState_Release(p->pBlitSampler); p->pBlitSampler = NULL; }
        if (p->pBlitCB)      { ID3D11Buffer_Release(p->pBlitCB);            p->pBlitCB = NULL; }
        /* Drop the pooled events without closing them.  A pooled event can
         * still carry an outstanding arm: SetEventOnCompletion is serviced by
         * npt_event's waiter thread, which belongs to the process-wide device
         * singleton and outlives this Triton device, and releasing the fence
         * does not reach it.  Closing the handle would let that waiter signal
         * whatever object later inherits the handle value.  The leak is
         * bounded to TRITON_PRESENT_EVENT_POOL handles per device teardown. */
        p->presentEventPoolCount = 0;
        LeaveCriticalSection(&p->presentLock);
        DeleteCriticalSection(&p->presentLock);
        DeleteCriticalSection(&p->kmCtxLock);
        p->presentLockInit = FALSE;
    }
    if (p->pCtx) { ID3D11DeviceContext4_Release(p->pCtx); p->pCtx = NULL; }
    if (p->pDev) { ID3D11Device5_Release(p->pDev);        p->pDev = NULL; }
    npt_device_unref_runtime_destroyed(p->pNptDevice);
    p->pNptDevice = NULL;
    if (p->pSigScratch) {
        HeapFree(GetProcessHeap(), 0, p->pSigScratch);
        p->pSigScratch = NULL;
    }
    /* The runtime owns the TRITON_DEVICE memory (allocated via
     * pfnCalcPrivateDeviceSize); just clear the back-pointer. */
    p->pAdapter = NULL;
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

    TR_LOG("CreateDevice: Interface=0x%08x Version=0x%08x Flags=0x%08x",
           pArgs->Interface, pArgs->Version, pArgs->Flags);

    /* Fill the device-funcs table of the requested interface, one of the
     * WDDM 2 versions tritonSelectVersions offers.  The fills are
     * generated (gen/triton_ddi_gen.py): each puts every slot of its table
     * in by name. */
    switch (pArgs->Interface) {
    case D3DWDDM2_0_DDI_INTERFACE_VERSION:
        tritonFillWDDM2_0DeviceFuncs(pArgs->pWDDM2_0DeviceFuncs);
        break;
    case D3DWDDM2_1_DDI_INTERFACE_VERSION:
        tritonFillWDDM2_1DeviceFuncs(pArgs->pWDDM2_1DeviceFuncs);
        break;
    case D3DWDDM2_2_DDI_INTERFACE_VERSION:
    case D3DWDDM2_3_DDI_INTERFACE_VERSION:
        /* 2.3 has no device-funcs struct of its own -- the
         * D3D10DDIARG_CREATEDEVICE union goes straight from
         * pWDDM2_2DeviceFuncs to pWDDM2_6DeviceFuncs. */
        tritonFillWDDM2_2DeviceFuncs(pArgs->pWDDM2_2DeviceFuncs);
        break;
    default:
        TR_LOG("CreateDevice: unsupported interface 0x%08x", pArgs->Interface);
        return E_FAIL;
    }

    /* Every callback the driver calls, once: nothing tests one after this. */
    if (!tritonCheckCallbacks(pArgs))
        return E_FAIL;

    p->hRTDevice    = pArgs->hRTDevice;
    p->uIfVersion   = pArgs->Interface;
    p->pAdapter     = pAdapter;
    p->KTCallbacks  = *pArgs->pKTCallbacks;
    tritonKmInit(&p->Km, pAdapter->hRTAdapter.handle, pArgs->hRTDevice.handle,
                 pAdapter->pAdapterCallbacks, &p->KTCallbacks);
    p->hRTCoreLayer   = pArgs->hRTCoreLayer;
    /* The CREATEDEVICE callbacks are a union: every member aliases the
     * same pointer. Every D3D*DDI_CORELAYER_DEVICECALLBACKS version shares
     * pfnSetErrorCb as its first field, and the pfnState*Cb slots follow at
     * the same offsets in each, so reading through the 11.0-typed member is
     * correct for every tier tritonCreateDevice accepts. */
    p->pUMCallbacks   = pArgs->p11UMCallbacks;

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
     * sees the driver's rendering and its presents as one device's work.
     * The device the caps snapshot (GetCaps) stood up cannot be adopted for
     * that reason: it predates the runtime device and has its own. */
    /* D3D11DDICAPS_THREADING reports no FREETHREADED (tritonGetCaps). */
    p->Km.Runtime.callbacks_in_ddi_calls_only = true;
    hr = npt_d3d11_create_device_ddi(&p->Km.Runtime, 0 /* Flags */, &requested,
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
                                     (void **)&p->pDev);
    ID3D11Device_Release(raw_dev);
    if (FAILED(hr) || !p->pDev) {
        TR_LOG("CreateDevice: QI ID3D11Device5 failed 0x%08lx", hr);
        ID3D11DeviceContext_Release(raw_ctx);
        return FAILED(hr) ? hr : E_NOINTERFACE;
    }
    hr = ID3D11DeviceContext_QueryInterface(raw_ctx, &IID_ID3D11DeviceContext4,
                                            (void **)&p->pCtx);
    ID3D11DeviceContext_Release(raw_ctx);
    if (FAILED(hr) || !p->pCtx) {
        TR_LOG("CreateDevice: QI ID3D11DeviceContext4 failed 0x%08lx", hr);
        ID3D11Device5_Release(p->pDev); p->pDev = NULL;
        return FAILED(hr) ? hr : E_NOINTERFACE;
    }
    p->pNptDevice = npt_device_ref_of_wrapper(p->pDev);

    /* What the host asks the driver to do for its backend, latched for the
     * device.  The coverage patch for target-independent rasterization
     * lives behind three entry points of its own, which a device whose
     * host does not ask for it never has: every WDDM 2 table begins as the
     * 2.0 one. */
    p->waTirCoverage = (npt_host_workaround_flags() &
                        NPT_WA_FILL_PS_INPUT_COVERAGE_UNDER_TIR) != 0;
    if (p->waTirCoverage)
        tritonWaTirInstall(pArgs->pWDDM2_0DeviceFuncs);
    TR_LOG("CreateDevice: got Neptune device, requested level 0x%x, host level 0x%x",
           (unsigned)requested, (unsigned)hostLevel);

    /* Wire DXGI runtime callbacks once the D3D11 device is up; this also
     * records pfnPresentCb from the DXGI base callbacks. */
    tritonInstallDXGIFuncs(p, pArgs);

    /* Present-path locks; what each covers is documented on presentLock /
     * kmCtxLock in triton.h.  Created only on the success path: a failed
     * CreateDevice gets no matching DestroyDevice, so anything initialised
     * before this point would never be deleted. */
    InitializeCriticalSection(&p->presentLock);
    InitializeCriticalSection(&p->kmCtxLock);
    p->presentLockInit = TRUE;
    p->Km.pLock = &p->kmCtxLock;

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
        if (pAdapter->pCapsCtx)
            ID3D11DeviceContext_Release(pAdapter->pCapsCtx);
        if (pAdapter->pCapsDev)
            ID3D11Device_Release(pAdapter->pCapsDev);
        if (pAdapter->pHostCaps11)
            HeapFree(GetProcessHeap(), 0, pAdapter->pHostCaps11);
        HeapFree(GetProcessHeap(), 0, pAdapter);
    }
    return S_OK;
}

/* Capability-driven DDI version ladder.  The ceiling depends on state
 * only a kernel probe can see -- the KMD's WDDM mode and the host capset
 * -- and GetSupportedVersions runs before any device (and therefore any
 * transport) exists, so the probe is a latched one-shot D3DKMT query
 * (tritonSharedBridgeAdapterProbe).
 *
 * WDDM2.x needs the KMD in WDDM2 (GpuMmu) mode: the runtime's device
 * finalization enforces the depth-stencil-family MSAA consistency rule
 * (satisfied via MULTISAMPLE_LOAD reporting, see tritonQuery.c) and
 * queries GPU-VA caps that must match the KMD's GpuMmu configuration.
 * The kernel driver is WDDM 2.9, so the full 2.0-2.3 range is offered
 * whenever the probe sees it (dxgkrnl validates each tier's features --
 * offer/reclaim v2, sync tokens, shader-cache sessions -- against the
 * kernel driver's version).  The runtime picks the highest; NPT_DEBUG=wddm2_0_only clamps for triage.
 *
 * Nothing below WDDM 2.0 is offered: the driver needs the kernel driver in
 * WDDM 2 mode and a host it can talk to, and without them it has no
 * interface version to give, so the runtime makes no device.
 *
 * The 2.3 UMD DDI is the highest offered.  It adds no device-funcs entry
 * of its own -- the CREATEDEVICE union skips from pWDDM2_2DeviceFuncs to
 * pWDDM2_6DeviceFuncs, so 2.3 reuses the 2.2 struct -- but the runtime's
 * per-format requirement tables
 * (CD3D11FormatHelper::TypedUnorderedAccessViewSupport) only consult the
 * driver's typed-UAV format bits at driverVersion >= 7, which is the 2.3
 * DDI; at 2.2 and below BGRA8 typed UAV is table-blocked outright no
 * matter what the format mask says. */
static UINT32 tritonSelectVersions(UINT64 *pVersions)
{
    struct triton_adapter_probe probe;
    tritonSharedBridgeAdapterProbe(&probe);

    UINT32 n = 0;
    if (!probe.viogpu || !probe.wddm2 || !probe.host_ok)
        return n;
    pVersions[n++] = D3DWDDM2_0_DDI_SUPPORTED;
    if (!probe.wddm2_0_only) {
        pVersions[n++] = D3DWDDM2_1_DDI_SUPPORTED;
        pVersions[n++] = D3DWDDM2_2_DDI_SUPPORTED;
        pVersions[n++] = D3DWDDM2_3_DDI_SUPPORTED;
    }
    return n;
}

static HRESULT APIENTRY tritonGetSupportedVersions(D3D10DDI_HADAPTER hAdapter,
                                                   UINT32 *puEntries,
                                                   UINT64 *pSupportedDDIInterfaceVersions)
{
    (void)hAdapter;
    UINT64 versions[8];
    const UINT32 kCount = tritonSelectVersions(versions);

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
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *devCtx = NULL;
    tritonHostCaps11Snapshot(s, &dev, &devCtx);
    pAdapter->pCapsDev = dev;
    pAdapter->pCapsCtx = devCtx;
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

#define HC11(bit) ((hc->have & TRITON_HC11_##bit) != 0)
#define CAP11_HOST(name, lv, bit, hv) \
    TRITON_CAP_HOST("d3d11", name, lv, HC11(bit), hv)
#define CAP11_FIXED(name, lv, bit, hv, v, why) \
    TRITON_CAP_FIXED("d3d11", name, lv, HC11(bit), hv, v, why)
#define CAP11_TODO(name, lv, bit, hv, v, why) \
    TRITON_CAP_TODO("d3d11", name, lv, HC11(bit), hv, v, why)

static HRESULT APIENTRY tritonGetCaps(D3D10DDI_HADAPTER hAdapter,
                                      const D3D10_2DDIARG_GETCAPS *pArgs)
{
    PTRITON_ADAPTER pAdapter = (PTRITON_ADAPTER)hAdapter.pDrvPrivate;
    TR_LOG_HOT("GetCaps: Type=%d", pArgs->Type);
    if (!pArgs->pData || !pArgs->DataSize) return S_OK;
    ZeroMemory(pArgs->pData, pArgs->DataSize);

    const struct triton_host_caps11 *hc = tritonHostCaps(pAdapter);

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
    case D3D11DDICAPS_SHADER: {
        /* The 0x10/0x20/0x40 bits are what back the runtime's OPTIONS2
         * PSSpecifiedStencilRef / TypedUAVLoadAdditionalFormats / ROVs
         * answers (OPTIONS2 at DDI level carries only the conservative-
         * rasterization tier).  The typed-UAV-load claim is backed per
         * format by UAV_READS in tritonTranslateFormatSupport -- keep the
         * two in sync. */
        D3D11DDI_SHADER_CAPS *pCaps = (D3D11DDI_SHADER_CAPS *)pArgs->pData;
        BOOL b;
#define SHADER_BIT(name, bit, hv, flag)                                       \
        do {                                                                   \
            b = FALSE;                                                         \
            CAP11_HOST(name, b, bit, hv);                                      \
            if (b) pCaps->Caps |= (flag);                                      \
        } while (0)
        SHADER_BIT("SHADER.Doubles", DOUBLES,
                   hc->doubles.DoublePrecisionFloatShaderOps,
                   D3D11DDICAPS_SHADER_DOUBLES);
        SHADER_BIT("SHADER.ComputePlusRawAndStructuredBuffersInShader4x", D3D10X,
                   hc->d3d10x.ComputeShaders_Plus_RawAndStructuredBuffers_Via_Shader_4_x,
                   D3D11DDICAPS_SHADER_COMPUTE_PLUS_RAW_AND_STRUCTURED_BUFFERS_IN_SHADER_4_X);
        SHADER_BIT("SHADER.SpecifiedStencilRef", OPTIONS2,
                   hc->options2.PSSpecifiedStencilRefSupported,
                   D3D11DDICAPS_SHADER_SPECIFIED_STENCIL_REF);
        SHADER_BIT("SHADER.TypedUAVLoadAdditionalFormats", OPTIONS2,
                   hc->options2.TypedUAVLoadAdditionalFormats,
                   D3D11DDICAPS_SHADER_TYPED_UAV_LOAD_ADDITIONAL_FORMATS);
        SHADER_BIT("SHADER.ROVs", OPTIONS2, hc->options2.ROVsSupported,
                   D3D11DDICAPS_SHADER_ROVS);
#undef SHADER_BIT
        break;
    }
    case D3D11_1DDICAPS_D3D11_OPTIONS: {
        D3D11_1DDI_D3D11_OPTIONS_DATA *pCaps = (D3D11_1DDI_D3D11_OPTIONS_DATA *)pArgs->pData;
        /* Required for the 11.1 pipeline level; the host backs it. */
        CAP11_HOST("D3D11_OPTIONS.OutputMergerLogicOp", pCaps->OutputMergerLogicOp,
                   OPTIONS, hc->options.OutputMergerLogicOp);
        CAP11_FIXED("D3D11_OPTIONS.AssignDebugBinarySupport",
                    pCaps->AssignDebugBinarySupport, OPTIONS, 0, FALSE,
                    "no debug-binary DDI");
        break;
    }
    case D3D11_1DDICAPS_ARCHITECTURE_INFO: {
        /* DDI struct (d3d10umddi.h), not the layout-identical KMD
         * D3DDDICAPS_ARCHITECTURE_INFO.
         *
         * Deliberately FALSE even when the host is tile-based (the capset
         * carries TRITON_HOSTCAP_TBDR for DXMT): reporting TRUE switches
         * D2D, DWM and XAML onto tile-deferred rendering strategies this
         * stack does not execute correctly end to end, which costs text
         * labels and title bars in Explorer and the Start menu.  The
         * ledger keeps the host-truth record; revisit once those paths
         * are validated. */
        D3D11_1DDI_ARCHITECTURE_INFO_DATA *pCaps =
            (D3D11_1DDI_ARCHITECTURE_INFO_DATA *)pArgs->pData;
        struct triton_adapter_probe probe;
        tritonSharedBridgeAdapterProbe(&probe);
        const BOOL hostTbdr = (probe.caps_flags & TRITON_HOSTCAP_TBDR) ||
                              (HC11(ARCH) && hc->arch.TileBasedDeferredRenderer);
        TRITON_CAP_TODO("d3d11", "ARCHITECTURE_INFO.TileBasedDeferredRenderer",
                        pCaps->TileBasedDeferredRenderer, TRUE, hostTbdr, FALSE,
                        "validate tile-deferred D2D/DWM/XAML paths before reporting TRUE");
        break;
    }
    case D3D11_1DDICAPS_SHADER_MIN_PRECISION_SUPPORT: {
        /* DDI struct (d3d10umddi.h), not the KMD
         * D3DDDICAPS_SHADER_MIN_PRECISION_SUPPORT -- same 8 bytes but
         * different fields.  Both host backends report 16-bit minimum
         * precision for every stage (half is ~2x on Apple GPUs); without
         * this the runtime promotes min16float to fp32 before the DXBC
         * ever reaches the host.  The DDI and API flag encodings agree
         * (10_BIT = 1, 16_BIT = 2). */
        D3D11_DDI_SHADER_MIN_PRECISION_SUPPORT_DATA *pCaps =
            (D3D11_DDI_SHADER_MIN_PRECISION_SUPPORT_DATA *)pArgs->pData;
        CAP11_HOST("SHADER_MIN_PRECISION.PixelShader", pCaps->PixelShaderMinPrecision,
                   MINPREC, hc->minPrec.PixelShaderMinPrecision);
        CAP11_HOST("SHADER_MIN_PRECISION.AllOtherStages", pCaps->AllOtherStagesMinPrecision,
                   MINPREC, hc->minPrec.AllOtherShaderStagesMinPrecision);
        break;
    }
    case D3D11DDICAPS_3DPIPELINESUPPORT: {
        D3D11DDI_3DPIPELINESUPPORT_CAPS *pCaps = (D3D11DDI_3DPIPELINESUPPORT_CAPS *)pArgs->pData;
        /* D3D feature levels are strict supersets: an 11.0-capable device
         * must also report 10.1/10.0. Advertising 11.x alone is an invalid
         * mask and the runtime rejects the adapter (falling back to WARP).
         * The range runs from 10.0 to the level the host device came up
         * at, capped at 11.1: the 12_x pipeline levels are D3D12's. */
        UINT hostFL = (UINT)hc->featureLevel;
        UINT top = 0;
        /* 11.1 requires target-independent rasterization.  The host either
         * does it (the capset's D3D11_TIR) or asks for the coverage patch
         * which stands in for it (a workaround flag); a host which says
         * neither, as every host before the two bits, gets 11.0. */
        struct triton_adapter_probe tirProbe;
        tritonSharedBridgeAdapterProbe(&tirProbe);
        const BOOL tir =
            (tirProbe.caps_flags & TRITON_HOSTCAP_D3D11_TIR) ||
            (npt_host_workaround_flags() &
             NPT_WA_FILL_PS_INPUT_COVERAGE_UNDER_TIR);
        if (hc->probed && hostFL > (UINT)D3D_FEATURE_LEVEL_11_0 && !tir)
            TRITON_CAP_FIXED("d3d11", "3DPIPELINESUPPORT.HighestFeatureLevel",
                             top, TRUE, hostFL, (UINT)D3D_FEATURE_LEVEL_11_0,
                             "no target-independent rasterization on this host");
        else
            TRITON_CAP_HOST("d3d11", "3DPIPELINESUPPORT.HighestFeatureLevel", top,
                            hc->probed,
                            hostFL > (UINT)D3D_FEATURE_LEVEL_11_1 ? (UINT)D3D_FEATURE_LEVEL_11_1 : hostFL);
        pCaps->Caps = D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_0);
        if (top >= (UINT)D3D_FEATURE_LEVEL_10_1)
            pCaps->Caps |= D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_1);
        if (top >= (UINT)D3D_FEATURE_LEVEL_11_0)
            pCaps->Caps |= D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_11_0);
        if (top >= (UINT)D3D_FEATURE_LEVEL_11_1)
            pCaps->Caps |= D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11_1DDI_3DPIPELINELEVEL_11_1);
        break;
    }
    case D3DWDDM1_3DDICAPS_D3D11_OPTIONS1: {
        /* Tiled resources need the WDDM 1.3 tile-mapping DDI entry
         * points, which are stubs; the flags stay clear
         * whatever the host's tier.  The field is a cumulative
         * D3DWDDM1_3DDI_TILED_RESOURCES_SUPPORT_FLAG bitmask (tier N =
         * (1 << N) - 1), not the API's ordinal tier, so the host tier
         * is encoded as flags before it enters the ledger. */
        D3DWDDM1_3DDI_D3D11_OPTIONS_DATA1 *pCaps =
            (D3DWDDM1_3DDI_D3D11_OPTIONS_DATA1 *)pArgs->pData;
        CAP11_TODO("D3D11_OPTIONS1.TiledResourcesSupportFlags",
                   pCaps->TiledResourcesSupportFlags, OPTIONS2,
                   (1u << hc->options2.TiledResourcesTier) - 1, 0,
                   "tiled resources not wired (MISC_TILED/TILE_POOL dropped at create, tile DDIs stubbed)");
        break;
    }
    case D3DWDDM2_0DDICAPS_D3D11_OPTIONS2: {
        /* Only the conservative-rasterization tier lives at DDI level;
         * the rest of the API OPTIONS2 struct is SHADER caps + runtime. */
        D3DWDDM2_0DDI_D3D11_OPTIONS2_DATA *pCaps =
            (D3DWDDM2_0DDI_D3D11_OPTIONS2_DATA *)pArgs->pData;
        CAP11_HOST("D3D11_OPTIONS2.ConservativeRasterizationTier",
                   pCaps->ConservativeRasterizationTier, OPTIONS2,
                   hc->options2.ConservativeRasterizationTier);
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
    case D3DWDDM2_0DDICAPS_D3D11_OPTIONS3: {
        /* Shader-side: the host routes SV_ViewportArrayIndex /
         * SV_RenderTargetArrayIndex written by any pre-rasterizer stage. */
        D3DWDDM2_0DDI_D3D11_OPTIONS3_DATA *pCaps =
            (D3DWDDM2_0DDI_D3D11_OPTIONS3_DATA *)pArgs->pData;
        CAP11_HOST("D3D11_OPTIONS3.VPAndRTArrayIndexFromAnyShaderFeedingRasterizer",
                   pCaps->VPAndRTArrayIndexFromAnyShaderFeedingRasterizer,
                   OPTIONS3, hc->options3.VPAndRTArrayIndexFromAnyShaderFeedingRasterizer);
        break;
    }
    case D3DWDDM2_2DDICAPS_SHADERCACHE: {
        /* Queried by the runtime once the 2.2 DDI is advertised; the case
         * must exist (an unhandled type at a new tier is the historical
         * 0x887a0020 failure shape).  RequestRuntimeShaderCache stays
         * FALSE: shader compilation happens host-side and both backends
         * keep their own caches, so a runtime-managed cache of UMD blobs
         * would cache nothing real.  The session entrypoints in the 2.2
         * device funcs are callable-safe stubs regardless. */
        D3DWDDM2_2DDICAPS_SHADERCACHE_DATA *pCaps =
            (D3DWDDM2_2DDICAPS_SHADERCACHE_DATA *)pArgs->pData;
        CAP11_FIXED("SHADERCACHE.RequestRuntimeShaderCache",
                    pCaps->RequestRuntimeShaderCache, SHADERCACHE,
                    hc->shaderCache.SupportFlags, FALSE,
                    "shaders compile host-side; a runtime cache of UMD blobs caches nothing");
        break;
    }
    default:
        /* Unhandled cap types keep the zero-filled pData set above, i.e.
         * "feature off": D3DWDDM1_3DDICAPS_MARKER (137) and the
         * D3DWDDM2_xDDICAPS_TEXTURE_LAYOUT / _SWIZZLE_PATTERN family
         * (row-major only). */
        break;
    }
    return S_OK;
}

#undef HC11
#undef CAP11_HOST
#undef CAP11_FIXED
#undef CAP11_TODO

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

    pOpenData->hAdapter.pDrvPrivate = pAdapter;

    D3D10_2DDI_ADAPTERFUNCS *p = pOpenData->pAdapterFuncs_2;
    p->pfnCalcPrivateDeviceSize  = tritonCalcPrivateDeviceSize;
    p->pfnCreateDevice           = tritonCreateDevice;
    p->pfnCloseAdapter           = tritonCloseAdapter;
    p->pfnGetSupportedVersions   = tritonGetSupportedVersions;
    p->pfnGetCaps                = tritonGetCaps;
    return S_OK;
}

