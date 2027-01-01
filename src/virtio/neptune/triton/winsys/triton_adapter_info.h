/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Host identity and feature information needed before the runtime creates a
 * device.
 */

#ifndef TRITON_ADAPTER_INFO_H
#define TRITON_ADAPTER_INFO_H

#include "triton_km.h"
#include "triton_host_caps.h"

/* The largest list of D3D capabilities that a host can publish, in bytes. */
#define TRITON_D3D_CAPS_MAX 3072u

struct triton_adapter_info {
    /* The adapter is a virtio GPU with our kernel driver. */
    BOOL   viogpu;
    /* The node on which D3D12 command queues create their hardware queues.
     * It is the first graphics engine that the kernel driver reports. */
    UINT32 hw_node;
    /* The host has a Neptune capset, and it uses the same wire format as this
     * driver. */
    BOOL   host_ok;
    /* TRITON_HOSTCAP_* (triton_neptune.h). */
    UINT32 caps_flags;
    /* enum triton_backend: bits 0-7 for D3D11, bits 8-15 for D3D12. */
    UINT32 backend;
    /* The host's list of D3D capabilities, made of npt_capset_d3d_entry.  It is
     * empty if the host does not publish one. */
    UINT32 d3d_caps_size;
    BYTE   d3d_caps[TRITON_D3D_CAPS_MAX];
};

/* Fills in *out.  Returns FALSE in two cases:
 * - The adapter does not have our kernel driver.  *out is all zero.
 * - The host has no Neptune capset that this driver can read.  Only the fields
 *   that come from the kernel driver are set. */
BOOL triton_adapter_info_query(HANDLE rt_adapter,
                               const D3DDDI_ADAPTERCALLBACKS *adapter_callbacks,
                               struct triton_adapter_info *out);

/* Whether the driver offers D3D12 on this host.  This needs a D3D12 back end
 * that accepts DXIL shaders (shader model 6) in signed containers. */
BOOL triton_adapter_info_offers_d3d12(const struct triton_adapter_info *info);

/* Level 11.1 requires target-independent rasterization. Accept native support
 * or the host-requested shader workaround. */
BOOL triton_adapter_info_d3d11_tir(const struct triton_adapter_info *info);

/* Return the backend's enabled TRITON_WA_* flags. */
UINT32 triton_adapter_info_wa_flags(const struct triton_adapter_info *info, UINT api);

/* Reads one uint32_t entry from the host's list of D3D capabilities.  Returns
 * FALSE if the list has no such entry. */
BOOL triton_adapter_info_u32(const struct triton_adapter_info *info, UINT api,
                             UINT feature, UINT32 *out);

#endif /* TRITON_ADAPTER_INFO_H */
