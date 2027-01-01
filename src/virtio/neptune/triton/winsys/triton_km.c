/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Triton's kernel plumbing on the D3D runtime's device.  See triton_km.h.
 */

#include "triton_device.h"
#include "triton_log.h"

void
triton_km_init(TRITON_KM *km, HANDLE rt_adapter, HANDLE rt_device,
               const D3DDDI_ADAPTERCALLBACKS *adapter_callbacks,
               const D3DDDI_DEVICECALLBACKS *callbacks)
{
    memset(km, 0, sizeof(*km));
    km->runtime.callbacks.sType = VK_STRUCTURE_TYPE_D3DDDI_CALLBACKS_MESA;
    km->runtime.callbacks.hRTAdapter        = rt_adapter;
    km->runtime.callbacks.hRTDevice         = rt_device;
    km->adapter_callbacks                   = *adapter_callbacks;
    km->runtime.callbacks.pAdapterCallbacks = &km->adapter_callbacks;
    km->runtime.callbacks.pKTCallbacks      = callbacks;
}

BOOL
triton_km_attach(TRITON_KM *km, struct npt_device *dev)
{
    km->wddm = npt_device_wddm(dev);
    km->paging = npt_device_paging_queue(dev);
    if (!km->wddm || !km->paging)
        TR_LOG("km: the transport has no kernel connection");
    return km->wddm && km->paging;
}

void
triton_km_destroy(TRITON_KM *km)
{
    /* The device's paging queue is the transport's connection's, and goes
     * with the device. */
    if (km->wddm && km->paging && km->paging->handle)
        wddm_destroy_paging_queue(km->wddm, km->paging);
    km->wddm = NULL;
    km->paging = NULL;
}

void
triton_km_request_residency(TRITON_KM *km, D3DKMT_HANDLE allocation)
{
    if (!allocation || !km->wddm || !km->paging || !km->paging->handle)
        return;
    /* Without MustSucceed: one that cannot be made resident fails alone. */
    const struct wddm_bo bo = { .allocation = allocation };
    UINT64 value = 0;
    NTSTATUS status =
        wddm_make_resident(km->wddm, km->paging, &bo, false, &value);
    if (status == STATUS_PENDING)
        status = wddm_wait_syncs_from_cpu(km->wddm, 1,
                                          &km->paging->paging_fence.handle,
                                          &value, false, 0);
    if (!NT_SUCCESS(status))
        TR_LOG("km: MakeResident(alloc=0x%x) FAILED 0x%08lx -- a blt-model "
               "present referencing it will remove the device",
               allocation, (unsigned long)status);
}
