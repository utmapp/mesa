/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#include "tritonDevice.h"
#include "tritonAdapterInfo.h"
#include "tritonNeptune.h"

#include "tritonNeptuneKm.h"
#include "triton_log.h"

BOOL
tritonAdapterInfoQuery(HANDLE hRTAdapter,
                       const D3DDDI_ADAPTERCALLBACKS *pAdapterCallbacks,
                       struct triton_adapter_info *out)
{
    memset(out, 0, sizeof(*out));
    if (!pAdapterCallbacks || !pAdapterCallbacks->pfnQueryAdapterInfoCb)
        return FALSE;

    /* The runtime has not created a device yet.  With only its adapter, we can
     * query the adapter info but not send an escape. */
    const VkD3DDDICallbacksMESA callbacks = {
        .sType = VK_STRUCTURE_TYPE_D3DDDI_CALLBACKS_MESA,
        .hRTAdapter = hRTAdapter,
        .pAdapterCallbacks = pAdapterCallbacks,
    };
    VIRTIO_WDDM_AdapterInfo info;
    struct wddm_device *wddm = wddm_open_device_d3dddi(&callbacks);
    const BOOL viogpu = wddm && wddm_virtgpu_adapter_info(wddm, &info);
    if (wddm)
        wddm_close_device(wddm);
    if (!viogpu) {
        TR_LOG("adapter info: not the virtio GPU's kernel driver");
        return FALSE;
    }
    out->viogpu = TRUE;
    out->hw_node = info.graphics.start;

    if (!(info.capset_mask & (1ull << TRITON_CAPSET_ID))) {
        TR_LOG("adapter info: the host has no Neptune capset (mask 0x%llx)",
               (unsigned long long)info.capset_mask);
        return FALSE;
    }

    /* The kernel driver returns a capset through an escape, and an escape
     * needs a device.  Open our own device on the same adapter and close it
     * again after reading the capset.  The escape does not return the length
     * of the capset, so clear the buffer first: whatever the kernel driver
     * does not write stays zero. */
    const UINT32 len = TRITON_CAPSET_STRUCT_SIZE + TRITON_D3D_CAPS_MAX;
    BYTE *capset = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, len);
    if (!capset)
        return FALSE;
    BOOL ok = FALSE;
    const struct wddm_luid luid = {
        .low = (uint32_t)info.luid,
        .high = (uint32_t)(info.luid >> 32),
    };
    NTSTATUS status = STATUS_NO_MEMORY;
    wddm = wddm_open_device_by_luid(&luid);
    if (wddm) {
        status = wddm_virtgpu_get_caps(wddm, TRITON_CAPSET_ID, 0, capset, len);
        wddm_close_device(wddm);
    }
    if (!NT_SUCCESS(status)) {
        TR_LOG("adapter info: reading the host's capset failed 0x%08lx",
               (unsigned long)status);
        goto done;
    }
    {
        const void *list = NULL;
        UINT32 size = 0;
        if (!triton_npt_parse_capset(capset, len, &out->caps_flags,
                                     &out->backend, &list, &size)) {
            TR_LOG("adapter info: the host's Neptune capset is not one this "
                   "driver reads");
            goto done;
        }
        out->host_ok = TRUE;
        if (size > TRITON_D3D_CAPS_MAX)
            size = TRITON_D3D_CAPS_MAX;
        out->d3d_caps_size = size;
        if (size)
            memcpy(out->d3d_caps, list, size);
        TR_LOG("adapter info: host caps=0x%08x backends=%u,%u, %u bytes of D3D caps",
               out->caps_flags, out->backend & 0xffu, (out->backend >> 8) & 0xffu,
               size);
    }
    ok = TRUE;

done:
    HeapFree(GetProcessHeap(), 0, capset);
    return ok;
}

BOOL
tritonAdapterInfoU32(const struct triton_adapter_info *info, UINT api,
                     UINT feature, UINT32 *out)
{
    return triton_npt_d3d_caps_entry(info->d3d_caps, info->d3d_caps_size, api,
                                     feature, out, sizeof(*out));
}

UINT32
tritonAdapterInfoWaKeys(const struct triton_adapter_info *info, UINT api,
                        UINT32 npt_flags)
{
    UINT32 flags = triton_npt_wa_flags(npt_flags);
    if (api == TRITON_D3DCAPS_API_D3D11) {
        /* The back ends behind a Neptune host map a typeless family's
         * members to formats of their own, whose multisample answers can
         * split the family (Metal has no multisampled integer target). */
        flags |= TRITON_WA_LIFT_MSAA_FAMILY;
    } else if (api == TRITON_D3DCAPS_API_D3D12) {
        /* Its D3D12 back ends are offered at 12_1 (the snapshot,
         * tritonHostCaps12FromList), which needs conservative rasterization
         * tier 1, which Metal does not have. */
        flags |= TRITON_WA_CONSERVATIVE_RASTER_TIER1_LABEL;
    }
    return flags;
}

UINT32
tritonAdapterInfoWaFlags(const struct triton_adapter_info *info, UINT api)
{
    UINT32 npt = 0;
    tritonAdapterInfoU32(info, api, TRITON_D3DCAPS_WORKAROUND_FLAGS, &npt);
    return tritonAdapterInfoWaKeys(info, api, npt);
}

BOOL
tritonAdapterInfoD3D11Tir(const struct triton_adapter_info *info)
{
    UINT32 npt = 0;
    tritonAdapterInfoU32(info, TRITON_D3DCAPS_API_D3D11,
                         TRITON_D3DCAPS_WORKAROUND_FLAGS, &npt);
    return (info->caps_flags & TRITON_HOSTCAP_D3D11_TIR) ||
           (triton_npt_wa_flags(npt) & TRITON_WA_FILL_PS_INPUT_COVERAGE_UNDER_TIR);
}

BOOL
tritonAdapterInfoOffersD3D12(const struct triton_adapter_info *info)
{
    return info->host_ok && (info->caps_flags & TRITON_HOSTCAP_D3D12) &&
           (info->caps_flags & TRITON_HOSTCAP_DXIL);
}
