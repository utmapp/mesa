/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Capture host D3D11 capabilities and log how the driver derives its reported
 * values.
 */

#include "triton_core.h"
#include <d3d12.h>
#include "triton_log.h"
#include "triton_host_caps.h"

#include <stdio.h>

/* ---------- ledger ---------- */

void
triton_host_caps_note(const char *api, const char *name, BOOL host_known,
                      UINT64 host_value, UINT64 reported,
                      enum triton_cap_policy policy, const char *reason)
{
    char host[24];
    if (host_known)
        _snprintf_s(host, sizeof(host), _TRUNCATE, "%llu",
                    (unsigned long long)host_value);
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
        if (host_known && host_value > reported)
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
triton_host_caps_note_unreachable(const char *api, const char *name,
                                  BOOL host_known, UINT64 host_value,
                                  const char *reason)
{
    if (!host_known || !host_value)
        return;
    TR_LOG("caps[%s] %s host=%llu -> (no field at this DDI revision) "
           "[TODO unreachable: %s]", api, name,
           (unsigned long long)host_value, reason ? reason : "");
}

/* ---------- snapshot of a device ---------- */

void
triton_host_caps11_from_device(struct triton_host_caps11 *s, ID3D11Device *dev)
{
    memset(s, 0, sizeof(*s));
    s->feature_level = ID3D11Device_GetFeatureLevel(dev);
    s->probed = TRUE;
#define HC11_ASK(bit, feature, field)                                        \
    do {                                                                     \
        if (SUCCEEDED(ID3D11Device_CheckFeatureSupport(dev, (feature),       \
                                                       &s->field,            \
                                                       sizeof(s->field))))   \
            s->have |= (bit);                                                \
    } while (0)
    HC11_ASK(TRITON_HC11_THREADING, D3D11_FEATURE_THREADING, threading);
    HC11_ASK(TRITON_HC11_DOUBLES,   D3D11_FEATURE_DOUBLES, doubles);
    HC11_ASK(TRITON_HC11_D3D10X,    D3D11_FEATURE_D3D10_X_HARDWARE_OPTIONS, d3d10x);
    HC11_ASK(TRITON_HC11_OPTIONS,   D3D11_FEATURE_D3D11_OPTIONS, options);
    HC11_ASK(TRITON_HC11_ARCH,      D3D11_FEATURE_ARCHITECTURE_INFO, arch);
    HC11_ASK(TRITON_HC11_MINPREC,   D3D11_FEATURE_SHADER_MIN_PRECISION_SUPPORT, min_prec);
    HC11_ASK(TRITON_HC11_OPTIONS1,  D3D11_FEATURE_D3D11_OPTIONS1, options1);
    HC11_ASK(TRITON_HC11_OPTIONS2,  D3D11_FEATURE_D3D11_OPTIONS2, options2);
    HC11_ASK(TRITON_HC11_OPTIONS3,  D3D11_FEATURE_D3D11_OPTIONS3, options3);
    HC11_ASK(TRITON_HC11_GPUVA,     D3D11_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT, gpuva);
    HC11_ASK(TRITON_HC11_SHADERCACHE, D3D11_FEATURE_SHADER_CACHE, shader_cache);
#undef HC11_ASK
    TR_LOG("caps[d3d11] device: fl=0x%x have=0x%04x",
           (unsigned)s->feature_level, s->have);
}
