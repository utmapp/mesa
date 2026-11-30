/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The host's published D3D capabilities (the list behind its capset),
 * parsed for the adapter-scope GetCaps handlers, and the caps ledger (see
 * tritonHostCaps.h).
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

/* ---------- the host's published list ---------- */

void
tritonHostCaps12FromList(struct triton_host_caps12 *s, UINT backend,
                         const void *list, UINT listSize, BOOL *pRowMajor)
{
    memset(s, 0, sizeof(*s));
    s->backend = backend;
    *pRowMajor = FALSE;

#define HC12_ENTRY(bit, feature, field)                                      \
    do {                                                                     \
        if (triton_npt_d3d_caps_entry(list, listSize,                        \
                                      TRITON_D3DCAPS_API_D3D12,              \
                                      (unsigned)(feature), &s->field,        \
                                      sizeof(s->field)))                     \
            s->have |= (bit);                                                \
    } while (0)
    HC12_ENTRY(TRITON_HC12_OPTIONS,  D3D12_FEATURE_D3D12_OPTIONS,  options);
    HC12_ENTRY(TRITON_HC12_ARCH1,    D3D12_FEATURE_ARCHITECTURE1,  arch1);
    HC12_ENTRY(TRITON_HC12_GPUVA,    D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT, gpuva);
    HC12_ENTRY(TRITON_HC12_OPTIONS1, D3D12_FEATURE_D3D12_OPTIONS1, options1);
    HC12_ENTRY(TRITON_HC12_OPTIONS2, D3D12_FEATURE_D3D12_OPTIONS2, options2);
    HC12_ENTRY(TRITON_HC12_OPTIONS3, D3D12_FEATURE_D3D12_OPTIONS3, options3);
    HC12_ENTRY(TRITON_HC12_OPTIONS4, D3D12_FEATURE_D3D12_OPTIONS4, options4);
    HC12_ENTRY(TRITON_HC12_OPTIONS5, D3D12_FEATURE_D3D12_OPTIONS5, options5);
    HC12_ENTRY(TRITON_HC12_OPTIONS6, D3D12_FEATURE_D3D12_OPTIONS6, options6);
    HC12_ENTRY(TRITON_HC12_OPTIONS7, D3D12_FEATURE_D3D12_OPTIONS7, options7);
    HC12_ENTRY(TRITON_HC12_OPTIONS9, TRITON_HC12_FEATURE_OPTIONS9, options9);
    HC12_ENTRY(TRITON_HC12_OPTIONS11, TRITON_HC12_FEATURE_OPTIONS11, options11);
#undef HC12_ENTRY

    /* The queue types which take the global realtime priority, a bit per
     * D3D12_COMMAND_LIST_TYPE in the list, as DDI queue flags here. */
    {
        UINT32 types = 0;
        if (triton_npt_d3d_caps_entry(list, listSize, TRITON_D3DCAPS_API_D3D12,
                                      TRITON_D3DCAPS_REALTIME_QUEUE_TYPES,
                                      &types, sizeof(types))) {
            s->have |= TRITON_HC12_QUEUE_PRIORITY;
            if (types & (1u << D3D12_COMMAND_LIST_TYPE_DIRECT))
                s->globalRealtimeQueueFlags |= 0x1; /* D3D12DDI_COMMAND_QUEUE_FLAG_3D */
            if (types & (1u << D3D12_COMMAND_LIST_TYPE_COMPUTE))
                s->globalRealtimeQueueFlags |= 0x2; /* ..._COMPUTE */
            if (types & (1u << D3D12_COMMAND_LIST_TYPE_COPY))
                s->globalRealtimeQueueFlags |= 0x4; /* ..._COPY */
        }
    }
    {
        UINT32 model = 0;
        if (triton_npt_d3d_caps_entry(list, listSize, TRITON_D3DCAPS_API_D3D12,
                                      TRITON_D3DCAPS_HIGHEST_SHADER_MODEL,
                                      &model, sizeof(model))) {
            s->shaderModel.HighestShaderModel = (D3D_SHADER_MODEL)model;
            s->have |= TRITON_HC12_SHADER_MODEL;
        }
    }
    {
        UINT32 rowMajor = 0;
        /* The host writes this one for every D3D12 device it made. */
        if (triton_npt_d3d_caps_entry(list, listSize, TRITON_D3DCAPS_API_D3D12,
                                      TRITON_D3DCAPS_ROW_MAJOR_ON_CPU_HEAP,
                                      &rowMajor, sizeof(rowMajor))) {
            s->probed = TRUE;
            *pRowMajor = rowMajor != 0;
        }
    }
    TR_LOG("caps[d3d12] host backend=%s: %s, have=0x%04x",
           tritonHostBackendName(s->backend),
           s->probed ? "published" : "nothing published; reporting zero fill",
           s->have);
}

void
tritonHostCaps11FromList(struct triton_host_caps11 *s, UINT backend,
                         const void *list, UINT listSize)
{
    memset(s, 0, sizeof(*s));
    s->backend = backend;

    {
        UINT32 level = 0;
        /* The host writes this one for every D3D11 device it made. */
        if (triton_npt_d3d_caps_entry(list, listSize, TRITON_D3DCAPS_API_D3D11,
                                      TRITON_D3DCAPS_FEATURE_LEVEL, &level,
                                      sizeof(level))) {
            s->probed = TRUE;
            s->featureLevel = (D3D_FEATURE_LEVEL)level;
        }
    }
#define HC11_ENTRY(bit, feature, field)                                      \
    do {                                                                     \
        if (triton_npt_d3d_caps_entry(list, listSize,                        \
                                      TRITON_D3DCAPS_API_D3D11,              \
                                      (unsigned)(feature), &s->field,        \
                                      sizeof(s->field)))                     \
            s->have |= (bit);                                                \
    } while (0)
    HC11_ENTRY(TRITON_HC11_THREADING, D3D11_FEATURE_THREADING, threading);
    HC11_ENTRY(TRITON_HC11_DOUBLES,   D3D11_FEATURE_DOUBLES, doubles);
    HC11_ENTRY(TRITON_HC11_D3D10X,    D3D11_FEATURE_D3D10_X_HARDWARE_OPTIONS, d3d10x);
    HC11_ENTRY(TRITON_HC11_OPTIONS,   D3D11_FEATURE_D3D11_OPTIONS, options);
    HC11_ENTRY(TRITON_HC11_ARCH,      D3D11_FEATURE_ARCHITECTURE_INFO, arch);
    HC11_ENTRY(TRITON_HC11_MINPREC,   D3D11_FEATURE_SHADER_MIN_PRECISION_SUPPORT, minPrec);
    HC11_ENTRY(TRITON_HC11_OPTIONS1,  D3D11_FEATURE_D3D11_OPTIONS1, options1);
    HC11_ENTRY(TRITON_HC11_OPTIONS2,  D3D11_FEATURE_D3D11_OPTIONS2, options2);
    HC11_ENTRY(TRITON_HC11_OPTIONS3,  D3D11_FEATURE_D3D11_OPTIONS3, options3);
    HC11_ENTRY(TRITON_HC11_GPUVA,     D3D11_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT, gpuva);
    HC11_ENTRY(TRITON_HC11_SHADERCACHE, D3D11_FEATURE_SHADER_CACHE, shaderCache);
#undef HC11_ENTRY
    TR_LOG("caps[d3d11] host backend=%s: %s, fl=0x%x have=0x%04x",
           tritonHostBackendName(s->backend),
           s->probed ? "published" : "nothing published; reporting zero fill",
           (unsigned)s->featureLevel, s->have);
}
