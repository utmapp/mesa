/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#include "triton_device.h"
#include "triton_adapter_info.h"
#include "triton_neptune.h"

#include "triton_neptune_km.h"
#include "triton_log.h"

#include <stdlib.h>

BOOL
triton_adapter_info_query(HANDLE rt_adapter,
                          const D3DDDI_ADAPTERCALLBACKS *adapter_callbacks,
                          struct triton_adapter_info *out)
{
    memset(out, 0, sizeof(*out));
    if (!adapter_callbacks || !adapter_callbacks->pfnQueryAdapterInfoCb)
        return FALSE;

    /* The runtime has not created a device yet.  With only its adapter, we can
     * query the adapter info but not send an escape. */
    const VkD3DDDICallbacksMESA callbacks = {
        .sType = VK_STRUCTURE_TYPE_D3DDDI_CALLBACKS_MESA,
        .hRTAdapter = rt_adapter,
        .pAdapterCallbacks = adapter_callbacks,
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
    BYTE *capset = calloc(1, len);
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
            TR_LOG("adapter info: incompatible Neptune "
                   "capset");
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
    free(capset);
    return ok;
}

BOOL
triton_adapter_info_u32(const struct triton_adapter_info *info, UINT api,
                        UINT feature, UINT32 *out)
{
    return triton_npt_d3d_caps_entry(info->d3d_caps, info->d3d_caps_size, api,
                                     feature, out, sizeof(*out));
}

UINT32
triton_adapter_info_wa_flags(const struct triton_adapter_info *info, UINT api)
{
    UINT32 npt = 0;
    triton_adapter_info_u32(info, api, TRITON_D3DCAPS_WORKAROUND_FLAGS, &npt);
    return triton_npt_wa_flags(npt);
}

BOOL
triton_adapter_info_d3d11_tir(const struct triton_adapter_info *info)
{
    return (info->caps_flags & TRITON_HOSTCAP_D3D11_TIR) ||
           (triton_adapter_info_wa_flags(info, TRITON_D3DCAPS_API_D3D11) &
            TRITON_WA_FILL_PS_INPUT_COVERAGE_UNDER_TIR);
}

BOOL
triton_adapter_info_offers_d3d12(const struct triton_adapter_info *info)
{
    return info->host_ok && (info->caps_flags & TRITON_HOSTCAP_D3D12) &&
           (info->caps_flags & TRITON_HOSTCAP_DXIL);
}
