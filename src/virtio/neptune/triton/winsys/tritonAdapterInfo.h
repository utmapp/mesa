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
#include "tritonHostCaps.h"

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

/* Whether the driver offers D3D12 on this host.  This needs a D3D12 back end
 * that accepts DXIL shaders (shader model 6) in signed containers. */
BOOL tritonAdapterInfoOffersD3D12(const struct triton_adapter_info *info);

/* Whether D3D11 can offer target-independent rasterization, which feature
 * level 11.1 requires.  Either the host supports it, or the host asks for the
 * workaround that patches shaders to get the same result. */
BOOL tritonAdapterInfoD3D11Tir(const struct triton_adapter_info *info);

/* The workarounds the driver applies for an API (TRITON_D3DCAPS_API_*) of
 * the host, in Triton's keys (TRITON_WA_*): the host's protocol bits for
 * it, npt_flags (a device's ring word or the list's entry), and what a
 * Neptune host needs beyond them, which no host reports (the capability
 * labels its back ends are offered with). */
UINT32 tritonAdapterInfoWaKeys(const struct triton_adapter_info *info, UINT api,
                               UINT32 npt_flags);

/* tritonAdapterInfoWaKeys of the host's protocol bits for the API as its
 * list publishes them: what the adapter answers its capabilities with
 * before there is a device. */
UINT32 tritonAdapterInfoWaFlags(const struct triton_adapter_info *info, UINT api);

/* Reads one uint32_t entry from the host's list of D3D capabilities.  Returns
 * FALSE if the list has no such entry. */
BOOL tritonAdapterInfoU32(const struct triton_adapter_info *info, UINT api,
                          UINT feature, UINT32 *out);

#endif /* TRITON_ADAPTER_INFO_H */
