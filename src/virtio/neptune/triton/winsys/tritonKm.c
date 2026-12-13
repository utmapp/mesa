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
    km->pWddm = wddm_open_device_d3dddi(&km->Runtime.callbacks);
    if (!km->pWddm) {
        TR_LOG("km: opening the runtime's device failed");
        return;
    }
    VIRTIO_WDDM_AdapterInfo info;
    if (wddm_virtgpu_adapter_info(km->pWddm, &info))
        km->HwNode = info.graphics.start;
}

void
tritonKmDestroy(TRITON_KM *km)
{
    /* The paging queue and what it made resident go with the runtime's
     * device. */
    wddm_close_device(km->pWddm);
    km->pWddm = NULL;
    km->Paging = (struct wddm_paging_queue){0};
}

void
tritonKmRequestResidency(TRITON_KM *km, D3DKMT_HANDLE hAllocation)
{
    if (!hAllocation || !km->pWddm)
        return;

    if (km->pLock)
        EnterCriticalSection(km->pLock);
    if (!km->PagingQueueTried) {
        km->PagingQueueTried = TRUE;
        NTSTATUS status = wddm_create_paging_queue(km->pWddm, &km->Paging);
        if (!NT_SUCCESS(status))
            TR_LOG("km: creating the paging queue failed 0x%08lx",
                   (unsigned long)status);
    }
    const BOOL havePagingQueue = km->Paging.handle != 0;
    if (km->pLock)
        LeaveCriticalSection(km->pLock);
    if (!havePagingQueue)
        return;

    /* Without MustSucceed: one that cannot be made resident fails alone. */
    const struct wddm_bo bo = { .allocation = hAllocation };
    UINT64 value = 0;
    NTSTATUS status =
        wddm_make_resident(km->pWddm, &km->Paging, &bo, false, &value);
    if (status == STATUS_PENDING)
        status = wddm_wait_syncs_from_cpu(km->pWddm, 1,
                                          &km->Paging.paging_fence.handle,
                                          &value, false, 0);
    if (!NT_SUCCESS(status))
        TR_LOG("km: MakeResident(alloc=0x%x) FAILED 0x%08lx -- a blt-model "
               "present referencing it will remove the device",
               hAllocation, (unsigned long)status);
}
