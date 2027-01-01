/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Decode the cached D3D feature entries appended to the Neptune capset.
 */

#include "triton_core.h"
#include <d3d12.h>
#include "triton_log.h"
#include "triton_host_caps.h"
#include "triton_host_caps_list.h"
#include "triton_neptune.h"

const char *
triton_host_backend_name(UINT backend)
{
    switch (backend) {
    case TRITON_BACKEND_D3DMETAL:     return "d3dmetal";
    case TRITON_BACKEND_DXMT:         return "dxmt";
    case TRITON_BACKEND_DXVK:         return "dxvk";
    case TRITON_BACKEND_VKD3D_PROTON: return "vkd3d-proton";
    default:                            return "unknown";
    }
}


/* ---------- the host's published list ---------- */

void
triton_host_caps12_from_list(struct triton_host_caps12 *s, UINT backend,
                             const void *list, UINT list_size)
{
    memset(s, 0, sizeof(*s));

#define HC12_ENTRY(bit, feature, field)                                      \
    do {                                                                     \
        if (triton_npt_d3d_caps_entry(list, list_size,                       \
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
        if (triton_npt_d3d_caps_entry(list, list_size, TRITON_D3DCAPS_API_D3D12,
                                      TRITON_D3DCAPS_REALTIME_QUEUE_TYPES,
                                      &types, sizeof(types))) {
            s->have |= TRITON_HC12_QUEUE_PRIORITY;
            if (types & (1u << D3D12_COMMAND_LIST_TYPE_DIRECT))
                s->global_realtime_queue_flags |= 0x1; /* D3D12DDI_COMMAND_QUEUE_FLAG_3D */
            if (types & (1u << D3D12_COMMAND_LIST_TYPE_COMPUTE))
                s->global_realtime_queue_flags |= 0x2; /* ..._COMPUTE */
            if (types & (1u << D3D12_COMMAND_LIST_TYPE_COPY))
                s->global_realtime_queue_flags |= 0x4; /* ..._COPY */
        }
    }
    {
        UINT32 row_major = 0;
        /* The host writes this one for every D3D12 device it made. */
        if (triton_npt_d3d_caps_entry(list, list_size, TRITON_D3DCAPS_API_D3D12,
                                      TRITON_D3DCAPS_ROW_MAJOR_ON_CPU_HEAP,
                                      &row_major, sizeof(row_major))) {
            s->probed = TRUE;
            s->row_major_on_cpu_heap = row_major != 0;
        }
    }
    {
        UINT32 model = 0;
        if (triton_npt_d3d_caps_entry(list, list_size, TRITON_D3DCAPS_API_D3D12,
                                      TRITON_D3DCAPS_HIGHEST_SHADER_MODEL,
                                      &model, sizeof(model))) {
            s->shader_model.HighestShaderModel = (D3D_SHADER_MODEL)model;
            s->have |= TRITON_HC12_SHADER_MODEL;
        } else {
            /* If the feature list omits shader models, use the DXIL backends'
             * upper bound of 6.6. */
            s->shader_model.HighestShaderModel = (D3D_SHADER_MODEL)0x66;
            s->have |= TRITON_HC12_SHADER_MODEL;
        }
    }
    /* The capset omits the D3D12 feature level. Supported Neptune backends
     * accept DXIL and expose 12_1, with a reporting override for conservative
     * rasterization where needed. Their row-major textures use packed rows.
     */
    s->feature_level = D3D_FEATURE_LEVEL_12_1;
    s->row_major_tight_rows = TRUE;
    TR_LOG("caps[d3d12] host backend=%s: %s, have=0x%04x",
           triton_host_backend_name(backend),
           s->probed ? "published" : "nothing published; reporting zero fill",
           s->have);
}

void
triton_host_caps11_from_list(struct triton_host_caps11 *s, UINT backend,
                             const void *list, UINT list_size)
{
    memset(s, 0, sizeof(*s));

    {
        UINT32 level = 0;
        /* The host writes this one for every D3D11 device it made. */
        if (triton_npt_d3d_caps_entry(list, list_size, TRITON_D3DCAPS_API_D3D11,
                                      TRITON_D3DCAPS_FEATURE_LEVEL, &level,
                                      sizeof(level))) {
            s->probed = TRUE;
            s->feature_level = (D3D_FEATURE_LEVEL)level;
        }
    }
#define HC11_ENTRY(bit, feature, field)                                      \
    do {                                                                     \
        if (triton_npt_d3d_caps_entry(list, list_size,                       \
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
    HC11_ENTRY(TRITON_HC11_MINPREC,   D3D11_FEATURE_SHADER_MIN_PRECISION_SUPPORT, min_prec);
    HC11_ENTRY(TRITON_HC11_OPTIONS1,  D3D11_FEATURE_D3D11_OPTIONS1, options1);
    HC11_ENTRY(TRITON_HC11_OPTIONS2,  D3D11_FEATURE_D3D11_OPTIONS2, options2);
    HC11_ENTRY(TRITON_HC11_OPTIONS3,  D3D11_FEATURE_D3D11_OPTIONS3, options3);
    HC11_ENTRY(TRITON_HC11_GPUVA,     D3D11_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT, gpuva);
    HC11_ENTRY(TRITON_HC11_SHADERCACHE, D3D11_FEATURE_SHADER_CACHE, shader_cache);
#undef HC11_ENTRY
    TR_LOG("caps[d3d11] host backend=%s: %s, fl=0x%x have=0x%04x",
           triton_host_backend_name(backend),
           s->probed ? "published" : "nothing published; reporting zero fill",
           (unsigned)s->feature_level, s->have);
}
