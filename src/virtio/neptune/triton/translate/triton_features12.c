/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Device-local D3D12 feature queries, including the single-adapter node map.
 */

#include "triton_core12.h"
#include "triton_log.h"
#include "triton_host_caps.h"

VOID APIENTRY
t12_query_node_map(D3D12DDI_HDEVICE device, UINT num_physical_adapters,
                     UINT *map)
{
    (void)device;
    TR_LOG_HOT("12.QueryNodeMap: n=%u", num_physical_adapters);
    if (!map)
        return;
    /* Single physical adapter: identity map. */
    for (UINT i = 0; i < num_physical_adapters; i++)
        map[i] = i;
}

HRESULT APIENTRY
t12_get_supported_extended_features(D3D12DDI_HDEVICE device,
                                     UINT32 *feature_count,
                                     D3D12DDI_FEATURE_0020 *features)
{
    (void)device;
    (void)features;
    TR_LOG_HOT("12.GetSupportedExtendedFeatures: n=%u", feature_count ? *feature_count : 0);
    if (!feature_count)
        return E_INVALIDARG;
    *feature_count = 0; /* no extended features */
    return S_OK;
}

HRESULT APIENTRY
t12_get_supported_extended_feature_versions(D3D12DDI_HDEVICE device,
                                            D3D12DDI_FEATURE_0020 feature,
                                            UINT32 *feature_version_count,
                                            UINT32 *feature_versions)
{
    (void)device;
    (void)feature_versions;
    TR_LOG("12.GetSupportedExtendedFeatureVersions: feature=%d", (int)feature);
    if (!feature_version_count)
        return E_INVALIDARG;
    *feature_version_count = 0;
    return S_OK;
}

HRESULT APIENTRY
t12_enable_extended_feature(D3D12DDI_HDEVICE device,
                              D3D12DDI_FEATURE_0020 feature,
                              UINT32 feature_version)
{
    (void)device;
    TR_LOG("12.EnableExtendedFeature: feature=%d ver=%u", (int)feature,
           feature_version);
    return E_NOTIMPL; /* nothing to enable */
}

HRESULT APIENTRY
t12_set_extended_feature_callbacks(D3D12DDI_HDEVICE device,
                                    D3D12DDI_TABLE_TYPE table_type,
                                    const void *table,
                                    SIZE_T table_size)
{
    (void)device;
    (void)table;
    TR_LOG("12.SetExtendedFeatureCallbacks: table=%d size=%zu", (int)table_type,
           table_size);
    return S_OK;
}
