/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Windows-specific D3D10 and D3D11 object state. Embed the translation core
 * first so runtime handles work in both layers.
 */

#ifndef TRITON_DEVICE_H
#define TRITON_DEVICE_H

#ifdef TRITON_LAYER_NO_WINSYS
#error "winsys headers are not for the translation and workaround layers"
#endif

#include "triton_wa.h"

#include <d3dkmthk.h>


#include "triton_km.h"
#include "triton_adapter_info.h"
#include "triton_host_caps.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct TRITON_ADAPTER {
    D3D10DDI_HRTADAPTER          rt_adapter;
    /* A copy: OpenAdapter's argument block is only an input. */
    D3DDDI_ADAPTERCALLBACKS      adapter_callbacks_copy;
    const D3DDDI_ADAPTERCALLBACKS *adapter_callbacks;
    /* Cache the host identity at adapter open. */
    struct triton_adapter_info   info;
    /* Host feature snapshot (triton_host_caps.h), taken at OpenAdapter10_2;
     * every host-backed cap answer translates out of it. */
    struct triton_host_caps11    host_caps11;
} TRITON_ADAPTER, *PTRITON_ADAPTER;

/* The kernel side: the runtime's kernel device, the transport on it and
 * presentation. */
typedef struct TRITON_KMD_DEVICE {
    PTRITON_ADAPTER                 adapter;
    D3DDDI_DEVICECALLBACKS          kt_callbacks;
    /* A reference to the transport device runs on, dropped at DestroyDevice
     * (npt_device_unref_runtime_destroyed): wrappers which outlive this
     * runtime device must not reach it afterwards. */
    struct npt_device              *npt_device;

    /* Kernel context for present submission, created with the device
     * (triton_present_create_kernel_context).  pfnPresentCb consumes it to reach the KMD's
     * DxgkDdiPresent / DxgkDdiSetVidPnSourceAddress.  Made with the device,
     * which is not created without it. */
    HANDLE                                           km_context;
    /* Use a separate kernel context for runtime waits. Signal an order point
     * there so the CPU signal releasing later GPU work follows those waits
     * without waiting for the frame itself. */
    HANDLE                                           km_order_context;
    PFNDDXGIDDI_PRESENTCB                            present_cb;

    /* Escapes, runtime virtio context and residency requests on the
     * runtime's kernel device (triton_km.h). */
    TRITON_KM                                        km;

    /* Require a GPU completion fence for both presents and flushes. The
     * producing device and the compositor share the same storage across
     * processes. Metal supplies no implicit cross-device synchronization, so
     * an early flip can expose an incomplete frame. */
    ID3D11Fence                    *present_fence;
    UINT64                          present_fence_value;
    /* The fence the device's GPU work waits on behind the runtime's waits
     * (npt_d3d11_order_init); NULL on a host which cannot raise it. */
    ID3D11Fence                    *order_fence;
    /* Stream position of the last flush that ordered the kernel context. Skip
     * conditional flushes while the position is unchanged. */
    UINT                            flushed_position;
    /* Optional ID3D11NeptuneExtContext for host-assisted blits. */
    void                           *blt_ext;
} TRITON_KMD_DEVICE;

typedef struct TRITON_DEVICE {
    TRITON_DEVICE_CORE              core;
    TRITON_KMD_DEVICE               km;
} TRITON_DEVICE, *PTRITON_DEVICE;
/* Keep the core first so pDrvPrivate can be used by all layers. */
_Static_assert(offsetof(TRITON_DEVICE, core) == 0, "core first");

/* The transport lost its host (its worker died): the runtime removes the
 * device, so the application sees DEVICE_REMOVED instead of waiting out
 * timeouts against a device which is gone.  TRUE when it was lost. */
static inline BOOL triton_report_lost(PTRITON_DEVICE dev)
{
    if (!npt_device_lost(dev->km.npt_device))
        return FALSE;
    triton_set_error(&dev->core, D3DDDIERR_DEVICEREMOVED);
    return TRUE;
}

/* TRITON_RESOURCE: the kernel side. */
typedef struct TRITON_RESOURCE_KM {
    /* TRUE when this resource is a display primary (BIND_PRESENT with
     * pPrimaryDesc): its host texture is a linear dmabuf export and its
     * KM allocation is a flippable scanout primary the KMD scans out
     * via SET_SCANOUT_BLOB.  It describes the storage, so identity
     * rotation moves it with km_allocation. */
    BOOL                   is_presentable;

    /* KM allocation backing this resource's virtio-gpu blob (shared
     * textures and primaries; 0 otherwise).  Owned by the creator;
     * consumers leave it 0 and release their opened allocation by
     * resource (is_opened). */
    D3DKMT_HANDLE          km_allocation;
    /* An allocation was minted on this resource's runtime handle
     * (ALLOCATE.hResource, triton_register_shared_blob).  Not rotated with
     * km_allocation: the runtime keeps an allocation with the resource it
     * was minted on, and DestroyResource frees it by that resource, so it
     * is this flag, not whichever allocation rotation left here, which says
     * whether there is one to free. */
    BOOL                   alloc_minted;

    /* TRUE for a resource made by OpenResource: DestroyResource releases
     * the runtime resource's opened allocations by rt_resource. */
    BOOL                   is_opened;

    /* Single-sample, single-mip, single-slice shared texture a back buffer of
     * any other shape presents through (the host exports only that shape);
     * km_allocation then names its blob.  NULL otherwise. */
    ID3D11Resource        *present_companion;
    /* The companion was copied to since the last flush named it
     * (triton_submit_flush). */
    BOOL                   companion_written;
} TRITON_RESOURCE_KM;

typedef struct TRITON_RESOURCE {
    TRITON_RESOURCE_CORE         core;
    TRITON_RESOURCE_KM           km;
} TRITON_RESOURCE, *PTRITON_RESOURCE;
_Static_assert(offsetof(TRITON_RESOURCE, core) == 0, "core first");

/* Fill r's present companion, if any (triton_resource_km.c). */
void triton_resource_sync_present_companion(TRITON_DEVICE_CORE *dev, PTRITON_RESOURCE r);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TRITON_DEVICE_H */
