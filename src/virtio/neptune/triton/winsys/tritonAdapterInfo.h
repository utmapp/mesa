/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * What the driver needs to know about the host before the runtime creates a
 * device.  It comes from two places:
 * - The kernel driver's adapter info, which can be queried through the
 *   runtime's adapter.
 * - The host's Neptune capset.  Reading it needs a kernel device, so the
 *   driver opens one of its own and closes it again right away.
 */

#ifndef TRITON_ADAPTER_INFO_H
#define TRITON_ADAPTER_INFO_H

#include "tritonKm.h"

/* The largest list of D3D capabilities that a host can publish, in bytes. */
#define TRITON_D3D_CAPS_MAX 3072u

struct triton_adapter_info {
    /* The adapter is a virtio GPU with our kernel driver. */
    BOOL   viogpu;
    /* The host has a Neptune capset, and it uses the same wire format as this
     * driver. */
    BOOL   host_ok;
    /* TRITON_HOSTCAP_* (tritonNeptune.h). */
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
BOOL tritonAdapterInfoQuery(HANDLE hRTAdapter,
                            const D3DDDI_ADAPTERCALLBACKS *pAdapterCallbacks,
                            struct triton_adapter_info *out);

/* Reads one uint32_t entry from the host's list of D3D capabilities.  Returns
 * FALSE if the list has no such entry. */
BOOL tritonAdapterInfoU32(const struct triton_adapter_info *info, UINT api,
                          UINT feature, UINT32 *out);

#endif /* TRITON_ADAPTER_INFO_H */
