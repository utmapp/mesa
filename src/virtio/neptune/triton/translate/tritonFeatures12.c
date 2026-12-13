/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The device's answers which translate nothing: the node map of the one
 * adapter, and the extended features, of which none is offered.
 */

#include "triton12.h"
#include "triton_log.h"
#include "tritonCallbacks.h"
#include "tritonSharedBridge.h"
#include "tritonHostCaps.h"
#include "tritonNeptuneKm.h"
#include "npt_env.h"

VOID APIENTRY
triton12QueryNodeMap(D3D12DDI_HDEVICE hDevice, UINT NumPhysicalAdapters,
                     UINT *pMap)
{
    (void)hDevice;
    TR_LOG_HOT("12.QueryNodeMap: n=%u", NumPhysicalAdapters);
    if (!pMap)
        return;
    /* Single physical adapter: identity map. */
    for (UINT i = 0; i < NumPhysicalAdapters; i++)
        pMap[i] = i;
}

HRESULT APIENTRY
triton12GetSupportedExtendedFeatures(D3D12DDI_HDEVICE hDevice,
                                     UINT32 *puFeatures,
                                     D3D12DDI_FEATURE_0020 *pFeatures)
{
    (void)hDevice;
    (void)pFeatures;
    TR_LOG_HOT("12.GetSupportedExtendedFeatures: n=%u", puFeatures ? *puFeatures : 0);
    if (!puFeatures)
        return E_INVALIDARG;
    *puFeatures = 0; /* no extended features */
    return S_OK;
}

HRESULT APIENTRY
triton12GetSupportedExtendedFeatureVersions(D3D12DDI_HDEVICE hDevice,
                                            D3D12DDI_FEATURE_0020 Feature,
                                            UINT32 *puFeatureVersions,
                                            UINT32 *pFeatureVersions)
{
    (void)hDevice;
    (void)pFeatureVersions;
    TR_LOG("12.GetSupportedExtendedFeatureVersions: feature=%d", (int)Feature);
    if (!puFeatureVersions)
        return E_INVALIDARG;
    *puFeatureVersions = 0;
    return S_OK;
}

HRESULT APIENTRY
triton12EnableExtendedFeature(D3D12DDI_HDEVICE hDevice,
                              D3D12DDI_FEATURE_0020 Feature,
                              UINT32 FeatureVersion)
{
    (void)hDevice;
    TR_LOG("12.EnableExtendedFeature: feature=%d ver=%u", (int)Feature,
           FeatureVersion);
    return E_NOTIMPL; /* nothing to enable */
}

HRESULT APIENTRY
triton12SetExtendedFeatureCallbacks(D3D12DDI_HDEVICE hDevice,
                                    D3D12DDI_TABLE_TYPE Table,
                                    const void *pTable,
                                    SIZE_T TableSize)
{
    (void)hDevice;
    (void)pTable;
    TR_LOG("12.SetExtendedFeatureCallbacks: table=%d size=%zu", (int)Table,
           TableSize);
    return S_OK;
}
