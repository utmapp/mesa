/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D10 and D3D11 adapter queries, device creation and runtime callback
 * setup.
 */

#include "triton_device.h"
#include "triton_ddi_gen.h"
#include "triton_ddi_macros.h"
#include "triton_convert.h"
#include "triton_log.h"
#include "triton_callbacks.h"
#include "triton_submit.h"
#include "triton_present.h"
#include "triton_shared_bridge.h"
#include "triton_host_caps.h"
#include "triton_host_caps_list.h"
#include "triton_neptune.h"
#include "triton_adapter_info.h"
#include "triton_neptune_km.h"

#include <stdlib.h>

#include "util/macros.h"

/* ---------- DestroyDevice ---------- */

void APIENTRY triton_destroy_device(D3D10DDI_HDEVICE device)
{
    PTRITON_DEVICE p = (PTRITON_DEVICE)device.pDrvPrivate;
    if (!p) {
        TR_LOG("DestroyDevice: hDevice has no driver private");
        return;
    }
    if (p->core.context)
        ID3D11DeviceContext4_Flush(p->core.context);
    /* Release recorded work before destroying the context needed to signal
     * its order point. */
    if (p->km.order_fence)
        npt_device_order_fini(p->km.npt_device);
    if (p->km.km_order_context) {
        struct wddm_exec_context_virtual ctx = {
            .d3d = (uintptr_t)p->km.km_order_context,
        };
        /* Stop ordering new work against the destroyed context. */
        npt_device_set_order_context(p->km.npt_device, NULL);
        wddm_destroy_context_virtual(p->km.km.wddm, &ctx);
        p->km.km_order_context = NULL;
    }
    if (p->km.km_context) {
        struct wddm_exec_context_virtual ctx = {
            .d3d = (uintptr_t)p->km.km_context,
        };
        wddm_destroy_context_virtual(p->km.km.wddm, &ctx);
        p->km.km_context = NULL;
    }

    /* The device's paging queue goes, and with it the residency it granted
     * (the device's allocations are gone). */
    triton_km_destroy(&p->km.km);

    if (p->km.present_fence) { ID3D11Fence_Release(p->km.present_fence);  p->km.present_fence = NULL; }
    if (p->km.order_fence)   { ID3D11Fence_Release(p->km.order_fence);    p->km.order_fence = NULL; }
    if (p->km.blt_ext)      { npt_d3d11_ext_release(p->km.blt_ext);           p->km.blt_ext = NULL; }
    if (p->core.blit_vs)      { ID3D11VertexShader_Release(p->core.blit_vs);      p->core.blit_vs = NULL; }
    if (p->core.blit_ps)      { ID3D11PixelShader_Release(p->core.blit_ps);       p->core.blit_ps = NULL; }
    if (p->core.blit_sampler) { ID3D11SamplerState_Release(p->core.blit_sampler); p->core.blit_sampler = NULL; }
    if (p->core.blit_cb)      { ID3D11Buffer_Release(p->core.blit_cb);            p->core.blit_cb = NULL; }
    if (p->core.context) { ID3D11DeviceContext4_Release(p->core.context); p->core.context = NULL; }
    if (p->core.device) { ID3D11Device5_Release(p->core.device);          p->core.device = NULL; }
    npt_device_unref_runtime_destroyed(p->km.npt_device);
    p->km.npt_device = NULL;
    /* The runtime owns the TRITON_DEVICE memory (allocated via
     * pfnCalcPrivateDeviceSize); just clear the back-pointer. */
    p->km.adapter = NULL;
    TR_LOG("DestroyDevice");
}

/* ---------- pfnCreateDevice ---------- */

/* The runtime callbacks the D3D10/11 driver calls (triton_callbacks.h), by
 * the table they are in.  In the comments, the first version of the table
 * which has the callback. */
#define KT(f) TRITON_REQUIRED_CALLBACK(D3DDDI_DEVICECALLBACKS, f)
static const struct triton_required_callback triton_kt_callbacks[] = {
    KT(pfnAllocateCb),                                /* base */
    KT(pfnDeallocateCb),
    KT(pfnQueryResidencyCb),
    KT(pfnEscapeCb),
    KT(pfnSetDisplayModeCb),
    KT(pfnCreateContextCb),
    KT(pfnDestroyContextCb),
    KT(pfnDestroySynchronizationObjectCb),
    KT(pfnCreateSynchronizationObject2Cb),            /* Windows 8 */
    KT(pfnCreateContextVirtualCb),                    /* WDDM 2.0 */
    KT(pfnCreatePagingQueueCb),
    KT(pfnDestroyPagingQueueCb),
    KT(pfnMakeResidentCb),
    KT(pfnWaitForSynchronizationObjectFromGpuCb),
    KT(pfnWaitForSynchronizationObjectFromCpuCb),
    KT(pfnSignalSynchronizationObjectFromGpu2Cb),
    KT(pfnCreateHwQueueCb),                           /* WDDM 2.2 */
    KT(pfnDestroyHwQueueCb),
    KT(pfnSubmitCommandToHwQueueCb),
    KT(pfnSubmitWaitForSyncObjectsToHwQueueCb),
};
#undef KT

/* D3D11DDI_CORELAYER_DEVICECALLBACKS is the start of the core layer's
 * table at every WDDM 2 version. */
#define UM(f) TRITON_REQUIRED_CALLBACK(D3D11DDI_CORELAYER_DEVICECALLBACKS, f)
static const struct triton_required_callback triton_um_callbacks[] = {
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

static const struct triton_required_callback triton_dxgi_callbacks[] = {
    TRITON_REQUIRED_CALLBACK(DXGI_DDI_BASE_CALLBACKS, pfnPresentCb),
};

static BOOL triton_check_callbacks(const D3D10DDIARG_CREATEDEVICE *args)
{
    const struct {
        const char *name;
        const void *table;
        const struct triton_required_callback *rows;
        size_t count;
    } tables[] = {
        { "KTCallbacks", args->pKTCallbacks,
          triton_kt_callbacks, ARRAY_SIZE(triton_kt_callbacks) },
        { "UMCallbacks", args->p11UMCallbacks,
          triton_um_callbacks, ARRAY_SIZE(triton_um_callbacks) },
        { "DXGIBaseCallbacks", args->DXGIBaseDDI.pDXGIBaseCallbacks,
          triton_dxgi_callbacks, ARRAY_SIZE(triton_dxgi_callbacks) },
    };
    for (size_t i = 0; i < ARRAY_SIZE(tables); i++) {
        const char *missing = tables[i].table
            ? triton_missing_callback(tables[i].table, tables[i].rows,
                                      tables[i].count)
            : "(the table)";
        if (missing) {
            TR_LOG("CreateDevice: runtime callback %s.%s is NULL "
                   "(Interface=0x%08x); refusing the device",
                   tables[i].name, missing, args->Interface);
            return FALSE;
        }
    }
    return TRUE;
}

static HRESULT APIENTRY triton_create_device(D3D10DDI_HADAPTER adapter_handle,
                                             D3D10DDIARG_CREATEDEVICE *args)
{
    PTRITON_ADAPTER adapter  = (PTRITON_ADAPTER)(adapter_handle.pDrvPrivate);
    PTRITON_DEVICE  p        = (PTRITON_DEVICE)(args->hDrvDevice.pDrvPrivate);
    if (!adapter || !p) {
        TR_LOG("CreateDevice: missing pDrvPrivate (adapter=%p, device=%p)",
               (void *)adapter, (void *)p);
        return E_INVALIDARG;
    }

    /* The runtime can reuse private storage across device creations. Clear
     * the entire block before initializing individual fields. */
    memset(p, 0, sizeof(*p));
    p->core.state.sample_mask = UINT_MAX;
    for (unsigned i = 0; i < 4; i++)
        p->core.state.blend_factor[i] = 1.0f;
    p->core.winsys = &triton_npt_winsys;

    TR_LOG("CreateDevice: Interface=0x%08x Version=0x%08x Flags=0x%08x",
           args->Interface, args->Version, args->Flags);

    /* One of the WDDM 2 versions triton_select_versions offers; its table is
     * filled below, once there is a host device to fill it for. */
    switch (args->Interface) {
    case D3DWDDM2_0_DDI_INTERFACE_VERSION:
    case D3DWDDM2_1_DDI_INTERFACE_VERSION:
    case D3DWDDM2_2_DDI_INTERFACE_VERSION:
    case D3DWDDM2_3_DDI_INTERFACE_VERSION:
        break;
    default:
        TR_LOG("CreateDevice: unsupported interface 0x%08x", args->Interface);
        return E_FAIL;
    }

    /* Validate required callbacks once at device creation. */
    if (!triton_check_callbacks(args))
        return E_FAIL;

    p->core.rt_device         = args->hRTDevice;
    p->core.interface_version = args->Interface;
    p->km.adapter      =       adapter;
    p->km.kt_callbacks =     *args->pKTCallbacks;
    triton_km_init(&p->km.km, adapter->rt_adapter.handle, args->hRTDevice.handle,
                   adapter->adapter_callbacks, &p->km.kt_callbacks);
    p->core.rt_core_layer   = args->hRTCoreLayer;
    /* The CREATEDEVICE callbacks are a union: every member aliases the
     * same pointer. Every D3D*DDI_CORELAYER_DEVICECALLBACKS version shares
     * pfnSetErrorCb as its first field, and the pfnState*Cb slots follow at
     * the same offsets in each, so reading through the 11.0-typed member is
     * correct for every tier triton_create_device accepts. */
    p->core.um_callbacks   = args->p11UMCallbacks;
    p->km.present_cb       = args->DXGIBaseDDI.pDXGIBaseCallbacks->pfnPresentCb;

    /* The runtime encodes the requested pipeline level in args->Flags
     * (per D3D11DDICAPS_3DPIPELINESUPPORT). Accept the full 10.0..11.1
     * range advertised by GetCaps; the host creates a device clamped to
     * the requested feature level. */
    const D3D11DDI_3DPIPELINELEVEL level =
        D3D11DDI_EXTRACT_3DPIPELINELEVEL_FROM_FLAGS(args->Flags);
    D3D_FEATURE_LEVEL requested;
    switch (level) {
    case D3D11DDI_3DPIPELINELEVEL_10_0:    requested = D3D_FEATURE_LEVEL_10_0; break;
    case D3D11DDI_3DPIPELINELEVEL_10_1:    requested = D3D_FEATURE_LEVEL_10_1; break;
    case D3D11DDI_3DPIPELINELEVEL_11_0:    requested = D3D_FEATURE_LEVEL_11_0; break;
    case D3D11_1DDI_3DPIPELINELEVEL_11_1:  requested = D3D_FEATURE_LEVEL_11_1; break;
    default:
        TR_LOG("CreateDevice: pipeline level %d unsupported (Triton requires >= 10.0; Flags=0x%08x)",
               level, args->Flags);
        return E_FAIL;
    }

    /* Statically-linked internal factory.  Returns the base
     * ID3D11Device + ID3D11DeviceContext; QI down to the Tier 1 forms
     * Triton works with. */
    ID3D11Device        *raw_dev = NULL;
    ID3D11DeviceContext *raw_ctx = NULL;
    HRESULT hr = S_OK;
    D3D_FEATURE_LEVEL host_level = requested;
    /* Attach a dedicated Neptune transport to the runtime's kernel device. */
    /* D3D11DDICAPS_THREADING reports no FREETHREADED (triton_get_caps). */
    p->km.km.runtime.callbacks_in_ddi_calls_only = true;
    hr = npt_d3d11_create_device_ddi(&p->km.km.runtime, 0 /* Flags */, &requested,
                                     1, D3D11_SDK_VERSION, &raw_dev,
                                     &host_level, &raw_ctx, NULL);
    if (FAILED(hr) || !raw_dev || !raw_ctx) {
        TR_LOG("CreateDevice: npt_d3d11_create_device_ddi failed 0x%08lx", hr);
        if (raw_dev) ID3D11Device_Release(raw_dev);
        if (raw_ctx) ID3D11DeviceContext_Release(raw_ctx);
        return FAILED(hr) ? hr : E_FAIL;
    }
    /* Both host backends (D3DMetal, DXMT) implement D3D11.4, and every DDI
     * generation is translated to it. */
    hr = ID3D11Device_QueryInterface(raw_dev, &IID_ID3D11Device5,
                                     (void **)&p->core.device);
    ID3D11Device_Release(raw_dev);
    if (FAILED(hr) || !p->core.device) {
        TR_LOG("CreateDevice: QI ID3D11Device5 failed 0x%08lx", hr);
        ID3D11DeviceContext_Release(raw_ctx);
        return FAILED(hr) ? hr : E_NOINTERFACE;
    }
    hr = ID3D11DeviceContext_QueryInterface(raw_ctx, &IID_ID3D11DeviceContext4,
                                            (void **)&p->core.context);
    ID3D11DeviceContext_Release(raw_ctx);
    if (FAILED(hr) || !p->core.context) {
        TR_LOG("CreateDevice: QI ID3D11DeviceContext4 failed 0x%08lx", hr);
        ID3D11Device5_Release(p->core.device); p->core.device = NULL;
        return FAILED(hr) ? hr : E_NOINTERFACE;
    }
    p->km.npt_device = npt_device_ref_of_wrapper(p->core.device);
    /* The device's one kernel connection is the transport's. */
    if (!triton_km_attach(&p->km.km, p->km.npt_device)) {
        ID3D11DeviceContext4_Release(p->core.context); p->core.context = NULL;
        ID3D11Device5_Release(p->core.device); p->core.device = NULL;
        npt_device_unref_runtime_destroyed(p->km.npt_device);
        p->km.npt_device = NULL;
        return E_FAIL;
    }

    /* The fence whose values end the device's frames, and the gate rings
     * its gates go out on, before anything on the device arms an event.
     * The host has to know the fence before the first gate names it: a
     * gate travels in a kernel submission, not on the fence's ring.  A
     * device which cannot have them is not created: it could not present.
     * (A host whose gate takes no D3D11 fence fails at the first present
     * instead, which loses the device.) */
    {
        ID3D11Fence *fence = NULL;
        const UINT rings = npt_d3d11_reserve_gate_rings(p->core.device);
        hr = rings ? ID3D11Device5_CreateFence(p->core.device, 0, D3D11_FENCE_FLAG_NONE,
                                               &IID_ID3D11Fence, (void **)&fence)
                   : E_FAIL;
        if (FAILED(hr) || !fence) {
            TR_LOG("CreateDevice: no present fence (%u gate rings, 0x%08lx)",
                   rings, (unsigned long)hr);
            ID3D11DeviceContext4_Release(p->core.context); p->core.context = NULL;
            ID3D11Device5_Release(p->core.device); p->core.device = NULL;
            triton_km_destroy(&p->km.km);
            npt_device_unref_runtime_destroyed(p->km.npt_device);
            p->km.npt_device = NULL;
            return FAILED(hr) ? hr : E_FAIL;
        }
        npt_d3d11_fence_roundtrip(fence);
        p->km.present_fence = fence;
        /* Select the presentation blit supported by this backend. */
        p->km.blt_ext = npt_d3d11_context_blt_ext(p->core.context);
        TR_LOG("CreateDevice: blits %s", p->km.blt_ext ? "through the host's back end"
                                                       : "drawn by the driver");
        p->km.present_fence_value = 0;

        /* The fence the device's GPU work waits on behind the runtime's
         * waits, which the host raises when the kernel lets the raise
         * through (npt_d3d11_order_init).  A host which cannot raise it
         * holds nothing, and the device goes on without. */
        ID3D11Fence *order_fence = NULL;
        p->km.order_fence = NULL;
        if (SUCCEEDED(ID3D11Device5_CreateFence(p->core.device, 0, D3D11_FENCE_FLAG_NONE,
                                                &IID_ID3D11Fence,
                                                (void **)&order_fence)) &&
            order_fence) {
            npt_d3d11_fence_roundtrip(order_fence);
            if (npt_d3d11_order_init(p->core.context, order_fence))
                p->km.order_fence = order_fence;
            else
                ID3D11Fence_Release(order_fence);
        }
    }

    /* The device-funcs table of the requested interface (one of those the
     * switch above let through).  The fills are generated
     * (gen/triton_ddi_gen.py): the translation's puts every slot of its
     * table in by name, the winsys's own NULL, which the winsys's fill then
     * puts in. */
    switch (args->Interface) {
    case D3DWDDM2_0_DDI_INTERFACE_VERSION:
        triton_fill_wddm2_0_device_funcs(args->pWDDM2_0DeviceFuncs);
        triton_fill_wddm2_0_device_funcs_winsys(args->pWDDM2_0DeviceFuncs);
        break;
    case D3DWDDM2_1_DDI_INTERFACE_VERSION:
        triton_fill_wddm2_1_device_funcs(args->pWDDM2_1DeviceFuncs);
        triton_fill_wddm2_1_device_funcs_winsys(args->pWDDM2_1DeviceFuncs);
        break;
    case D3DWDDM2_2_DDI_INTERFACE_VERSION:
    case D3DWDDM2_3_DDI_INTERFACE_VERSION:
        /* 2.3 has no device-funcs struct of its own -- the
         * D3D10DDIARG_CREATEDEVICE union goes straight from
         * pWDDM2_2DeviceFuncs to pWDDM2_6DeviceFuncs. */
        triton_fill_wddm2_2_device_funcs(args->pWDDM2_2DeviceFuncs);
        triton_fill_wddm2_2_device_funcs_winsys(args->pWDDM2_2DeviceFuncs);
        break;
    }

    /* Workaround flags selected by the backend. */
    triton_wa_init(&p->core.wa,
                   triton_npt_wa_flags(npt_device_workaround_flags(p->km.npt_device)));
    TR_LOG("CreateDevice: got Neptune device, requested level 0x%x, host level 0x%x",
           (unsigned)requested, (unsigned)host_level);

    triton_install_dxgi_funcs(args);

    /* The kernel context must exist before the runtime's first
     * dxgkrnl-side operation on it, and those are not all DDI-visible:
     * ID3D11DeviceContext4::Signal / Wait on a monitored fence never reach
     * the UMD (there are no fence DDIs), the runtime signals from GPU on
     * the device's context itself -- and a headless device (no swapchain,
     * no primary; the EOS overlay's in-game D3D11 device is one) fails
     * that with E_INVALIDARG when the context is still missing. */
    triton_present_create_kernel_context(p);
    /* Order subsequent GPU work after runtime waits on km_order_context. */
    if (p->km.km_context && !triton_present_create_order_context(p)) {
        struct wddm_exec_context_virtual ctx = {
            .d3d = (uintptr_t)p->km.km_context,
        };
        wddm_destroy_context_virtual(p->km.km.wddm, &ctx);
        p->km.km_context = NULL;
    }
    if (!p->km.km_context) {
        /* Without a frame gate the driver cannot order presentation or shared
         * surface handoff. Fail device creation and release partially
         * initialized state. */
        triton_km_destroy(&p->km.km);
        if (p->km.blt_ext) { npt_d3d11_ext_release(p->km.blt_ext); p->km.blt_ext = NULL; }
        if (p->km.order_fence) {
            npt_device_order_fini(p->km.npt_device);
            ID3D11Fence_Release(p->km.order_fence); p->km.order_fence = NULL;
        }
        ID3D11Fence_Release(p->km.present_fence); p->km.present_fence = NULL;
        ID3D11DeviceContext4_Release(p->core.context); p->core.context = NULL;
        ID3D11Device5_Release(p->core.device); p->core.device = NULL;
        npt_device_unref_runtime_destroyed(p->km.npt_device);
        p->km.npt_device = NULL;
        return E_FAIL;
    }
    return S_OK;
}

static SIZE_T APIENTRY triton_calc_private_device_size(D3D10DDI_HADAPTER adapter,
                                                       const D3D10DDIARG_CALCPRIVATEDEVICESIZE *args)
{
    (void)adapter;
    (void)args;
    return sizeof(TRITON_DEVICE);
}

static HRESULT APIENTRY triton_close_adapter(D3D10DDI_HADAPTER adapter_handle)
{
    PTRITON_ADAPTER adapter = (PTRITON_ADAPTER)(adapter_handle.pDrvPrivate);
    TR_LOG("CloseAdapter");
    if (adapter) {
        free(adapter);
    }
    return S_OK;
}

/* Query the kernel driver at adapter open because GetSupportedVersions
 * precedes device creation. Require WDDM 2 GPU virtual addressing and a
 * compatible Neptune capset. Offer DDI versions 2.0 through 2.3 when
 * supported by the kernel.
 *
 * DDI 2.3 uses the 2.2 device function table but changes format validation.
 * Starting at driverVersion 7 the runtime consults the driver's typed UAV
 * support bits for BGRA8. Earlier versions reject that format regardless of
 * the mask. */
static UINT32 triton_select_versions(const TRITON_ADAPTER *adapter, UINT64 *versions)
{
    UINT32 n = 0;
    /* The kernel driver is WDDM 2 only: one which answered is in that
     * mode, and OpenAdapter10_2 opened no other. */
    if (!adapter)
        return n;
    versions[n++] = D3DWDDM2_0_DDI_SUPPORTED;
    versions[n++] = D3DWDDM2_1_DDI_SUPPORTED;
    versions[n++] = D3DWDDM2_2_DDI_SUPPORTED;
    versions[n++] = D3DWDDM2_3_DDI_SUPPORTED;
    return n;
}

static HRESULT APIENTRY triton_get_supported_versions(D3D10DDI_HADAPTER adapter,
                                                      UINT32 *entries,
                                                      UINT64 *supported_ddi_interface_versions)
{
    UINT64 versions[8];
    const UINT32 count = triton_select_versions(
        (const TRITON_ADAPTER *)adapter.pDrvPrivate, versions);

    if (!entries)
        return E_INVALIDARG;

    if (!supported_ddi_interface_versions) {
        *entries = count;
        return S_OK;
    }

    const UINT32 to_copy = (*entries < count) ? *entries : count;
    for (UINT32 i = 0; i < to_copy; ++i)
        supported_ddi_interface_versions[i] = versions[i];
    *entries = to_copy;
    TR_LOG("GetSupportedVersions: %u entries (ceiling 0x%08x)",
           to_copy, count ? (UINT32)(versions[count - 1] >> 32) : 0);
    return S_OK;
}

/* ---------- adapter-scope host caps ---------- */

static void
triton_host_caps_init(PTRITON_ADAPTER adapter)
{
    struct triton_host_caps11 *s = &adapter->host_caps11;
    triton_host_caps11_from_list(s, adapter->info.backend & 0xffu,
                                 adapter->info.d3d_caps,
                                 adapter->info.d3d_caps_size);
    /* 11.1 requires target-independent rasterization: a back end which
     * came up at 11.1 without it, or the coverage patch standing in for
     * it, is at 11.0. */
    if (s->feature_level > D3D_FEATURE_LEVEL_11_0 &&
        !triton_adapter_info_d3d11_tir(&adapter->info)) {
        TR_LOG("caps[d3d11] level 0x%x without target-independent "
               "rasterization: 11.0", (unsigned)s->feature_level);
        s->feature_level = D3D_FEATURE_LEVEL_11_0;
    }
}

static HRESULT APIENTRY triton_adapter_get_caps(D3D10DDI_HADAPTER adapter_handle,
                                                const D3D10_2DDIARG_GETCAPS *args)
{
    PTRITON_ADAPTER adapter = (PTRITON_ADAPTER)adapter_handle.pDrvPrivate;
    TR_LOG_HOT("GetCaps: Type=%d", args->Type);
    if (!args->pData || !args->DataSize) return S_OK;

    const struct triton_host_caps11 *hc = &adapter->host_caps11;

    /* The winsys supplies capabilities determined by the kernel memory model.
     */
    switch (args->Type) {
    case D3DWDDM2_0DDICAPS_MEMORY_ARCHITECTURE: {
        /* Virtual GPU over host system memory: UMA on every host.  D3D11
         * maps a DEFAULT texture through the guest's map ring
         * (MapOnDefaultTextures, npt_d3d11_texture_is_mappable), never
         * through a host texture's own CPU address, so unlike D3D12 the
         * answer does not depend on the host taking ROW_MAJOR textures.
         * Not CacheCoherent -- the KMD's GpuMmu is bookkeeping-only and
         * blob CPU access rides the KMD-owned BAR mapping, so no coherency
         * contract with GPU caches can be promised. */
        memset(args->pData, 0, args->DataSize);
        D3DWDDM2_0DDI_MEMORY_ARCHITECTURE_CAPS *caps =
            (D3DWDDM2_0DDI_MEMORY_ARCHITECTURE_CAPS *)args->pData;
        CAP11_FIXED("MEMORY_ARCHITECTURE.UMA", caps->UMA, OPTIONS2,
                    hc->options2.UnifiedMemoryArchitecture, TRUE,
                    "KMD segment model: guest blobs live in host system memory");
        CAP11_FIXED("MEMORY_ARCHITECTURE.CacheCoherent", caps->CacheCoherent,
                    OPTIONS2, 0, FALSE,
                    "BAR-mapped blob access has no GPU cache coherency contract");
        return S_OK;
    }
    case D3DWDDM2_0DDICAPS_GPUVA_CAPS: {
        /* Must match the KMD's DXGK_GPUMMUCAPS.VirtualAddressBitCount (48)
         * and the D3D12 UMD's MaxGPUVirtualAddressBitsPerResource; zero
         * fails device create at the WDDM2.x interface. */
        memset(args->pData, 0, args->DataSize);
        D3DWDDM2_0DDI_GPUVA_CAPS_DATA *caps =
            (D3DWDDM2_0DDI_GPUVA_CAPS_DATA *)args->pData;
        CAP11_FIXED("GPUVA.MaxGPUVirtualAddressBitsPerResource",
                    caps->MaxGPUVirtualAddressBitsPerResource, GPUVA,
                    hc->gpuva.MaxGPUVirtualAddressBitsPerResource, 48,
                    "KMD GpuMmu VA width; host VAs are not guest VAs");
        return S_OK;
    }
    default: {
        /* No device yet: the host as the adapter finds it. */
        struct triton_wa_config cfg;
        triton_wa_init(&cfg, triton_adapter_info_wa_flags(&adapter->info,
                                                       TRITON_D3DCAPS_API_D3D11));
        return triton_get_caps(&cfg, hc, args);
    }
    }
}

/* ---------- OpenAdapter10_2 ---------- */

__declspec(dllexport)
HRESULT APIENTRY OpenAdapter10_2(D3D10DDIARG_OPENADAPTER *open_data);

__declspec(dllexport)
HRESULT APIENTRY OpenAdapter10_2(D3D10DDIARG_OPENADAPTER *open_data)
{
    TR_LOG("OpenAdapter10_2: Interface=0x%08x Version=0x%08x",
           open_data->Interface, open_data->Version);

    PTRITON_ADAPTER adapter = calloc(1, sizeof(TRITON_ADAPTER));
    if (!adapter) return E_OUTOFMEMORY;

    adapter->rt_adapter  = open_data->hRTAdapter;
    adapter->adapter_callbacks_copy = *open_data->pAdapterCallbacks;
    adapter->adapter_callbacks      = &adapter->adapter_callbacks_copy;

    /* Probe host support before runtime device creation. */
    if (!triton_adapter_info_query(adapter->rt_adapter.handle,
                                   adapter->adapter_callbacks, &adapter->info)) {
        free(adapter);
        return ERROR_GRAPHICS_DRIVER_MISMATCH;
    }
    triton_host_caps_init(adapter);

    open_data->hAdapter.pDrvPrivate = adapter;

    D3D10_2DDI_ADAPTERFUNCS *p = open_data->pAdapterFuncs_2;
    p->pfnCalcPrivateDeviceSize  = triton_calc_private_device_size;
    p->pfnCreateDevice           = triton_create_device;
    p->pfnCloseAdapter           = triton_close_adapter;
    p->pfnGetSupportedVersions   = triton_get_supported_versions;
    p->pfnGetCaps                = triton_adapter_get_caps;
    return S_OK;
}

/* The clears, CopyStructureCount, GenerateMips and the binding of shader
 * resource and unordered access views are generated: gen/triton_ddi_gen.py. */
/* WDDM 2.0 Flush(context_type, flush_flags).
 *
 * context_type is the DDI's D3DWDDM2_0DDI_CONTEXTTYPE_FLAG bit flag, which
 * is NOT value-equal to D3D11_CONTEXT_TYPE at COPY/VIDEO (DDI COPY=4 would
 * cast to VIDEO; DDI VIDEO=8 is out of range): converted, not cast. */
BOOL APIENTRY
triton_flush(D3D10DDI_HDEVICE device, UINT context_type, UINT flush_flags)
{
    PTRITON_DEVICE dev = (PTRITON_DEVICE)(device.pDrvPrivate);
    if (triton_report_lost(dev))
        return FALSE;
    /* Skip conditional flushes when the stream has not advanced. */
    if ((flush_flags & D3D11_1DDI_FLUSH_UNLESS_NO_COMMANDS) && dev->core.context &&
        !dev->core.written_count &&
        npt_d3d11_context_position(dev->core.context) == dev->km.flushed_position)
        return FALSE;
    D3D11_CONTEXT_TYPE type;
    CONVERT_DISPATCH(CONTEXT_TYPE, D3DWDDM2_0DDI, D3D11, &context_type, &type);
    triton_flush_ordered(dev, type);
    return TRUE;
}
