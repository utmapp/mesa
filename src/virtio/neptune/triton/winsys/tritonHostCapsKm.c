/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The host's capabilities, read once per adapter from a host device made for
 * the purpose: the snapshot the capability answers are given from.
 */

#include "tritonDevice.h"
#include <d3d12.h>
#include "triton_log.h"
#include "tritonHostCaps.h"
#include "tritonNeptune.h"
#include "tritonNeptuneKm.h"
#include <stdio.h>

static double
hc_elapsed_ms(const LARGE_INTEGER *t0)
{
    LARGE_INTEGER t1, f;
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&f);
    return (double)(t1.QuadPart - t0->QuadPart) * 1000.0 / (double)f.QuadPart;
}

BOOL
tritonHostCaps12Snapshot(struct triton_host_caps12 *s, ID3D12Device14 **ppDev)
{
    memset(s, 0, sizeof(*s));
    s->backend = triton_npt_backend(12);
    TR_LOG("caps[d3d12] host backend=%s", tritonHostBackendName(s->backend));
    *ppDev = NULL;

    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);

    ID3D12Device14 *dev = NULL;
    HRESULT hr = npt_d3d12_create_device_internal(
        NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device14, (void **)&dev);
    if (FAILED(hr) || !dev) {
        TR_LOG("caps[d3d12]: inner device create failed 0x%08lx; "
               "reporting zero fill", (unsigned long)hr);
        return FALSE;
    }
    const double createMs = hc_elapsed_ms(&t0);

    UINT asked = 0;
#define HC12_QUERY(bit, feature, field)                                      \
    do {                                                                     \
        asked++;                                                             \
        if (SUCCEEDED(ID3D12Device14_CheckFeatureSupport(                      \
                dev, (D3D12_FEATURE)(feature), &s->field, sizeof(s->field))))\
            s->have |= (bit);                                                \
    } while (0)

    HC12_QUERY(TRITON_HC12_OPTIONS,  D3D12_FEATURE_D3D12_OPTIONS,  options);
    HC12_QUERY(TRITON_HC12_ARCH1,    D3D12_FEATURE_ARCHITECTURE1,  arch1);
    HC12_QUERY(TRITON_HC12_GPUVA,    D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT, gpuva);
    HC12_QUERY(TRITON_HC12_OPTIONS1, D3D12_FEATURE_D3D12_OPTIONS1, options1);
    HC12_QUERY(TRITON_HC12_OPTIONS2, D3D12_FEATURE_D3D12_OPTIONS2, options2);
    HC12_QUERY(TRITON_HC12_OPTIONS3, D3D12_FEATURE_D3D12_OPTIONS3, options3);
    HC12_QUERY(TRITON_HC12_OPTIONS4, D3D12_FEATURE_D3D12_OPTIONS4, options4);
    HC12_QUERY(TRITON_HC12_OPTIONS5, D3D12_FEATURE_D3D12_OPTIONS5, options5);
    HC12_QUERY(TRITON_HC12_OPTIONS6, D3D12_FEATURE_D3D12_OPTIONS6, options6);
    HC12_QUERY(TRITON_HC12_OPTIONS7, D3D12_FEATURE_D3D12_OPTIONS7, options7);
    HC12_QUERY(TRITON_HC12_OPTIONS9, TRITON_HC12_FEATURE_OPTIONS9, options9);
    HC12_QUERY(TRITON_HC12_OPTIONS11, TRITON_HC12_FEATURE_OPTIONS11, options11);
#undef HC12_QUERY

    /* GLOBAL_REALTIME queue priority is answered per queue type; fold the
     * three answers into one DDI queue-flag mask.  A query the host
     * rejects leaves that type out. */
    {
        static const struct { D3D12_COMMAND_LIST_TYPE type; UINT flag; } kTypes[] = {
            { D3D12_COMMAND_LIST_TYPE_DIRECT,  0x1 /* D3D12DDI_COMMAND_QUEUE_FLAG_3D */ },
            { D3D12_COMMAND_LIST_TYPE_COMPUTE, 0x2 /* ..._COMPUTE */ },
            { D3D12_COMMAND_LIST_TYPE_COPY,    0x4 /* ..._COPY */ },
        };
        for (UINT i = 0; i < sizeof(kTypes) / sizeof(kTypes[0]); i++) {
            D3D12_FEATURE_DATA_COMMAND_QUEUE_PRIORITY q;
            memset(&q, 0, sizeof(q));
            q.CommandListType = kTypes[i].type;
            q.Priority = D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME;
            asked++;
            if (SUCCEEDED(ID3D12Device14_CheckFeatureSupport(
                    dev, D3D12_FEATURE_COMMAND_QUEUE_PRIORITY, &q, sizeof(q)))) {
                s->have |= TRITON_HC12_QUEUE_PRIORITY;
                if (q.PriorityForTypeIsSupported)
                    s->globalRealtimeQueueFlags |= kTypes[i].flag;
            }
        }
    }

    /* SHADER_MODEL is "ask high, get told what you may have": an
     * unknown model is E_INVALIDARG, so walk down from the newest. */
    {
        static const UINT asks[] = { 0x69, 0x68, 0x67, 0x66, 0x65, 0x64,
                                     0x63, 0x62, 0x61, 0x60, 0x51 };
        for (UINT i = 0; i < sizeof(asks) / sizeof(asks[0]); i++) {
            asked++;
            s->shaderModel.HighestShaderModel = (D3D_SHADER_MODEL)asks[i];
            if (SUCCEEDED(ID3D12Device14_CheckFeatureSupport(
                    dev, D3D12_FEATURE_SHADER_MODEL, &s->shaderModel,
                    sizeof(s->shaderModel)))) {
                s->have |= TRITON_HC12_SHADER_MODEL;
                break;
            }
        }
        if (!(s->have & TRITON_HC12_SHADER_MODEL))
            s->shaderModel.HighestShaderModel = (D3D_SHADER_MODEL)0;
    }

    s->probed = TRUE;
    *ppDev = dev;
    TR_LOG("caps[d3d12]: snapshot have=0x%04x (%u queries) device %.1f ms, "
           "queries %.1f ms", s->have, asked, createMs,
           hc_elapsed_ms(&t0) - createMs);
    return TRUE;
}

BOOL
tritonHostCaps11Snapshot(struct triton_host_caps11 *s, ID3D11Device **ppDev,
                         ID3D11DeviceContext **ppCtx)
{
    memset(s, 0, sizeof(*s));
    s->backend = triton_npt_backend(11);
    TR_LOG("caps[d3d11] host backend=%s", tritonHostBackendName(s->backend));
    *ppDev = NULL;
    *ppCtx = NULL;

    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);

    static const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
    };
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    D3D_FEATURE_LEVEL fl = (D3D_FEATURE_LEVEL)0;
    HRESULT hr = npt_d3d11_create_device_internal(
        NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, levels,
        sizeof(levels) / sizeof(levels[0]), D3D11_SDK_VERSION,
        &dev, &fl, &ctx);
    if (FAILED(hr) || !dev || !ctx) {
        TR_LOG("caps[d3d11]: inner device create failed 0x%08lx; "
               "reporting zero fill", (unsigned long)hr);
        if (dev) ID3D11Device_Release(dev);
        if (ctx) ID3D11DeviceContext_Release(ctx);
        return FALSE;
    }
    const double createMs = hc_elapsed_ms(&t0);
    s->featureLevel = fl;

    UINT asked = 0;
#define HC11_QUERY(bit, feature, field)                                      \
    do {                                                                     \
        asked++;                                                             \
        if (SUCCEEDED(ID3D11Device_CheckFeatureSupport(                      \
                dev, (D3D11_FEATURE)(feature), &s->field, sizeof(s->field))))\
            s->have |= (bit);                                                \
    } while (0)

    HC11_QUERY(TRITON_HC11_THREADING, D3D11_FEATURE_THREADING, threading);
    HC11_QUERY(TRITON_HC11_DOUBLES,   D3D11_FEATURE_DOUBLES, doubles);
    HC11_QUERY(TRITON_HC11_D3D10X,    D3D11_FEATURE_D3D10_X_HARDWARE_OPTIONS, d3d10x);
    HC11_QUERY(TRITON_HC11_OPTIONS,   D3D11_FEATURE_D3D11_OPTIONS, options);
    HC11_QUERY(TRITON_HC11_ARCH,      D3D11_FEATURE_ARCHITECTURE_INFO, arch);
    HC11_QUERY(TRITON_HC11_MINPREC,   D3D11_FEATURE_SHADER_MIN_PRECISION_SUPPORT, minPrec);
    HC11_QUERY(TRITON_HC11_OPTIONS1,  D3D11_FEATURE_D3D11_OPTIONS1, options1);
    HC11_QUERY(TRITON_HC11_OPTIONS2,  D3D11_FEATURE_D3D11_OPTIONS2, options2);
    HC11_QUERY(TRITON_HC11_OPTIONS3,  D3D11_FEATURE_D3D11_OPTIONS3, options3);
    HC11_QUERY(TRITON_HC11_GPUVA,     D3D11_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT, gpuva);
    HC11_QUERY(TRITON_HC11_SHADERCACHE, D3D11_FEATURE_SHADER_CACHE, shaderCache);
#undef HC11_QUERY

    s->probed = TRUE;
    *ppDev = dev;
    *ppCtx = ctx;
    TR_LOG("caps[d3d11]: snapshot have=0x%04x (%u queries) fl=0x%x device "
           "%.1f ms, queries %.1f ms", s->have, asked, (unsigned)fl,
           createMs, hc_elapsed_ms(&t0) - createMs);
    return TRUE;
}
