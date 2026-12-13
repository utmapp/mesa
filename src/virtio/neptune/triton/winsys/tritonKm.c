/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Triton's kernel plumbing on the D3D runtime's device.  See tritonKm.h.
 */

#include "tritonDevice.h"
#include "triton_log.h"
#include "tritonSharedBridge.h"
#include "npt_shared_texture.h"

#include "virtio/virtio-gpu/virgl_hw.h"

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

BOOL
tritonKmFillSharedAlloc(TRITON_ALLOC_PRIVATE *ap, void *pResourceWrapper,
                        const TRITON_KM_SHARED_DESC *d, BOOL primary)
{
    memset(ap, 0, sizeof(*ap));

    struct triton_shared_texture_desc exp;
    memset(&exp, 0, sizeof(exp));
    if (!tritonSharedBridgeExportBlob(pResourceWrapper, &exp)) {
        TR_LOG("km: shared export failed %llux%u fmt=%d",
               (unsigned long long)d->Width, d->Height, (int)d->Format);
        return FALSE;
    }
    if (exp.plane_count < 1 || exp.plane_count > 4) {
        TR_LOG("km: shared export has %u planes", exp.plane_count);
        return FALSE;
    }

    /* The export refuses a size of 0. */
    const UINT64 size = (exp.allocation_size + 4095ull) & ~4095ull;

    /* Every shared blob carries a texture description for the host's virgl
     * context: without one the kernel driver has nothing to type the blob
     * with when it is the source of a blt present or a scanout.  A
     * single-sample 2D texture is typed with its exact copy format, so the
     * blt reads it in the layout it was rendered in -- a primary too, whose
     * scanout formats it maps to themselves, and whose others (an FP16
     * flip-model buffer) it must not label 8-bit BGRA; anything else takes
     * the scanout mapping. */
    const uint32_t copyFmt = (d->Is2D && d->SampleCount <= 1)
        ? npt_shared_texture_virgl_copy_format(d->Format) : 0;

    VIRTIO_WDDM_CreateAllocation *k = &ap->Kmd;
    k->base.blob.tag         = VIRTIO_WDDM_ALLOCATE_BLOB_TAG;
    k->base.blob.id          = exp.blob_id;
    k->base.blob.mem         = VIRTIO_WDDM_BLOB_MEM_HOST3D;
    k->base.blob.flags       = VIRTIO_WDDM_BLOB_FLAG_SHAREABLE;
    k->base.blob.size        = size;
    k->base.blob.info.width  = (uint32_t)d->Width;
    k->base.blob.info.height = d->Height;
    k->base.blob.info.format =
        copyFmt ? copyFmt : npt_shared_texture_virgl_format(d->Format);
    k->base.blob.info.bind   = VIRGL_BIND_RENDER_TARGET |
                               VIRGL_BIND_SAMPLER_VIEW |
                               VIRGL_BIND_SHARED |
                               (primary ? VIRGL_BIND_SCANOUT : 0);
    k->num_planes            = exp.plane_count;
    /* 0 is DRM_FORMAT_MOD_LINEAR, which the kernel driver's scanout and
     * the host's import (macOS: always linear) take it as. */
    k->modifier              = exp.modifier;
    for (UINT i = 0; i < exp.plane_count; i++) {
        k->planes[i].offset = exp.planes[i].offset;
        k->planes[i].stride = exp.planes[i].pitch;
        k->planes[i].size   = i == 0 ? size : 0;
    }

    ap->Magic          = TRITON_ALLOC_MAGIC;
    ap->Size           = sizeof(*ap);
    ap->Width          = (UINT32)d->Width;
    ap->Height         = d->Height;
    ap->MipLevels      = d->MipLevels ? d->MipLevels : 1;
    ap->ArraySize      = d->ArraySize ? d->ArraySize : 1;
    ap->Format         = (UINT32)d->Format;
    ap->SampleCount    = d->SampleCount ? d->SampleCount : 1;
    ap->Usage          = d->Usage;
    ap->BindFlags      = d->BindFlags;
    ap->CpuAccessFlags = d->CpuAccessFlags;
    ap->MiscFlags      = d->MiscFlags;
    ap->TextureLayout  = exp.texture_layout;
    ap->Primary        = primary ? 1u : 0u;
    ap->ExportSize     = exp.allocation_size;
    return TRUE;
}
