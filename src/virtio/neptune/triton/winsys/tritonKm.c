/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Triton's kernel plumbing on the D3D runtime's device.  See tritonKm.h.
 */

#include "tritonDevice.h"
#include "triton_log.h"

void
tritonKmInit(TRITON_KM *km, HANDLE hRTAdapter, HANDLE hRTDevice,
             const D3DDDI_ADAPTERCALLBACKS *pAdapterCallbacks,
             const D3DDDI_DEVICECALLBACKS *pCallbacks)
{
    memset(km, 0, sizeof(*km));
    km->Runtime.callbacks.sType = VK_STRUCTURE_TYPE_D3DDDI_CALLBACKS_MESA;
    km->Runtime.callbacks.hRTAdapter        = hRTAdapter;
    km->Runtime.callbacks.hRTDevice         = hRTDevice;
    km->AdapterCallbacks                    = *pAdapterCallbacks;
    km->Runtime.callbacks.pAdapterCallbacks = &km->AdapterCallbacks;
    km->Runtime.callbacks.pKTCallbacks      = pCallbacks;
}

BOOL
tritonKmAttach(TRITON_KM *km, struct npt_device *dev)
{
    km->pWddm = npt_device_wddm(dev);
    km->pPaging = npt_device_paging_queue(dev);
    if (!km->pWddm || !km->pPaging)
        TR_LOG("km: the transport has no kernel connection");
    return km->pWddm && km->pPaging;
}

void
tritonKmDestroy(TRITON_KM *km)
{
    /* The device's paging queue is the transport's connection's, and goes
     * with the device. */
    if (km->pWddm && km->pPaging && km->pPaging->handle)
        wddm_destroy_paging_queue(km->pWddm, km->pPaging);
    km->pWddm = NULL;
    km->pPaging = NULL;
}

void
tritonKmRequestResidency(TRITON_KM *km, D3DKMT_HANDLE hAllocation)
{
    if (!hAllocation || !km->pWddm || !km->pPaging || !km->pPaging->handle)
        return;
    /* Without MustSucceed: one that cannot be made resident fails alone. */
    const struct wddm_bo bo = { .allocation = hAllocation };
    UINT64 value = 0;
    NTSTATUS status =
        wddm_make_resident(km->pWddm, km->pPaging, &bo, false, &value);
    if (status == STATUS_PENDING)
        status = wddm_wait_syncs_from_cpu(km->pWddm, 1,
                                          &km->pPaging->paging_fence.handle,
                                          &value, false, 0);
    if (!NT_SUCCESS(status))
        TR_LOG("km: MakeResident(alloc=0x%x) FAILED 0x%08lx -- a blt-model "
               "present referencing it will remove the device",
               hAllocation, (unsigned long)status);
}
