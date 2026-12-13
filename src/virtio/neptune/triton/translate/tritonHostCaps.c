/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Host capability snapshot (see tritonHostCaps.h): stands up the inner
 * Neptune device the adapter-scope GetCaps handlers need, asks it the
 * feature structs the handlers translate from, and prints the caps
 * ledger.
 *
 * Each CheckFeatureSupport is a synchronous round trip (it writes a
 * guest buffer), taken once per adapter; the elapsed time is logged so
 * the cost stays measured.
 */

#include "tritonCore.h"
#include <d3d12.h>
#include "triton_log.h"
#include "tritonHostCaps.h"

#include "tritonNeptune.h"
#include <stdio.h>

const char *
tritonHostBackendName(UINT backend)
{
    switch (backend) {
    case TRITON_BACKEND_D3DMETAL:     return "d3dmetal";
    case TRITON_BACKEND_DXMT:         return "dxmt";
    case TRITON_BACKEND_DXVK:         return "dxvk";
    case TRITON_BACKEND_VKD3D_PROTON: return "vkd3d-proton";
    default:                            return "unknown";
    }
}


/* ---------- D3D12 ---------- */


/* ---------- D3D11 ---------- */


/* ---------- ledger ---------- */

void
tritonHostCapsNote(const char *api, const char *name, BOOL hostKnown,
                   UINT64 hostValue, UINT64 reported,
                   enum triton_cap_policy policy, const char *reason)
{
    char host[24];
    if (hostKnown)
        _snprintf_s(host, sizeof(host), _TRUNCATE, "%llu",
                    (unsigned long long)hostValue);
    else
        _snprintf_s(host, sizeof(host), _TRUNCATE, "?");

    switch (policy) {
    case TRITON_CAP_POLICY_HOST:
        TR_LOG("caps[%s] %s host=%s -> %llu [host]", api, name, host,
               (unsigned long long)reported);
        break;
    case TRITON_CAP_POLICY_FIXED:
        TR_LOG("caps[%s] %s host=%s -> %llu [fixed: %s]", api, name, host,
               (unsigned long long)reported, reason ? reason : "");
        break;
    case TRITON_CAP_POLICY_TODO:
        if (hostKnown && hostValue > reported)
            TR_LOG("caps[%s] %s host=%s -> %llu [TODO host ahead: %s]", api,
                   name, host, (unsigned long long)reported,
                   reason ? reason : "");
        else
            TR_LOG("caps[%s] %s host=%s -> %llu [todo, host not ahead: %s]",
                   api, name, host, (unsigned long long)reported,
                   reason ? reason : "");
        break;
    }
}

void
tritonHostCapsNoteUnreachable(const char *api, const char *name,
                              BOOL hostKnown, UINT64 hostValue,
                              const char *reason)
{
    if (!hostKnown || !hostValue)
        return;
    TR_LOG("caps[%s] %s host=%llu -> (no field at this DDI revision) "
           "[TODO unreachable: %s]", api, name,
           (unsigned long long)hostValue, reason ? reason : "");
}
