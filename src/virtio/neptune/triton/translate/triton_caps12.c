/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Translate host D3D12 capabilities for adapter queries. Record why each
 * reported value differs from the host.
 */

#include "triton_core12.h"
#include "triton_log.h"
#include "triton_host_caps.h"
#include "triton_wa_config.h"

/* Map a feature level to its DDI pipeline level. Zero indicates no supported
 * pipeline. */
static UINT
t12_pipeline_level(D3D_FEATURE_LEVEL fl)
{
    switch ((UINT)fl) {
    case D3D_FEATURE_LEVEL_11_0: return (UINT)D3D12DDI_3DPIPELINELEVEL_11_0;
    case D3D_FEATURE_LEVEL_11_1: return (UINT)D3D12DDI_3DPIPELINELEVEL_11_1;
    case D3D_FEATURE_LEVEL_12_0: return (UINT)D3D12DDI_3DPIPELINELEVEL_12_0;
    case D3D_FEATURE_LEVEL_12_1: return (UINT)D3D12DDI_3DPIPELINELEVEL_12_1;
    case D3D_FEATURE_LEVEL_12_2: return (UINT)D3D12DDI_3DPIPELINELEVEL_12_2;
    default:                     return 0;
    }
}

HRESULT
triton12_get_caps_from_host(const struct triton_wa_config *cfg,
                            const struct triton_host_caps12 *hc,
                            const D3D12DDIARG_GETCAPS *args)
{
    /* Use the backend's feature level. For 12_1 the runtime also checks for
     * tiled resources tier 2, typed UAV loads on additional formats and
     * conservative rasterization tier 1. See the D3D12_OPTIONS overrides
     * below. */
    const UINT pipeline_level = t12_pipeline_level(hc->feature_level);

    if ((int)args->Type == D3D12DDICAPS_TYPE_0081_3DPIPELINESUPPORT1) {
        /* Preserve the runtime's highest feature level in the first word.
         * Write the supported pipeline level to the second. Zero means no
         * pipeline. */
        if (args->DataSize >= 2 * sizeof(UINT)) {
            UINT *levels = (UINT *)args->pData;
            TR_LOG("12.GetCaps 3DPIPELINESUPPORT1: runtime highest=%u", levels[0]);
            TRITON_CAP_HOST("d3d12", "3DPIPELINESUPPORT1.Level", levels[1],
                            hc->feature_level != 0, pipeline_level);
        }
        return S_OK;
    }

    if ((int)args->Type == D3D12DDICAPS_TYPE_0011_SHADER_MODELS) {
        /* Preserve the two pointers supplied by the runtime. */
        D3D12DDI_D3D12_SHADER_MODELS_DATA_0011 *data =
            (D3D12DDI_D3D12_SHADER_MODELS_DATA_0011 *)args->pData;
        /* Always include shader model 5.1 for runtime validation. Advertising
         * a 6.x model tells the runtime to deliver DXIL through
         * pfnCreateShader. Cap the host's range at 6.6 because newer models
         * need capability structures unavailable in this DDI revision.
         * Without a model in the snapshot, report only 5.1. */
        UINT models[16];
        UINT model_count = 0;
        models[model_count++] = 0x00050015; /* D3D12DDI_SHADER_MODEL_5_1_RELEASE_0011 */
        UINT highest = 0;
        UINT host_highest = HC12(SHADER_MODEL)
                               ? (UINT)hc->shader_model.HighestShaderModel
                               : 0;
        CAP12_TODO("SHADER_MODELS.Highest", highest, SHADER_MODEL,
                   host_highest, host_highest > 0x66 ? 0x66 : host_highest,
                   "SM 6.7 and later require newer DDI capability structures");
        /* Release-bit encoding: 0x0006MMm5 for 6.M (d3d12umddi.h). */
        for (UINT minor = 0; highest >= 0x60 && minor <= (highest & 0xf); minor++)
            models[model_count++] = 0x00060005 | (minor << 4);
        if (!data->pNumShaderModelsSupported)
            return S_OK;
        if (!data->pShaderModelsSupported) {
            *data->pNumShaderModelsSupported = model_count;
        } else {
            UINT n = *data->pNumShaderModelsSupported;
            if (n > model_count)
                n = model_count;
            for (UINT i = 0; i < n; i++)
                data->pShaderModelsSupported[i] =
                    (D3D12DDI_SHADER_MODEL)models[i];
            *data->pNumShaderModelsSupported = n;
        }
        TR_LOG("12.GetCaps SHADER_MODELS: %u models (highest 0x%x)",
               model_count, highest);
        return S_OK;
    }

    memset(args->pData, 0, args->DataSize);

    switch ((int)args->Type) {
    case D3D12DDICAPS_TYPE_3DPIPELINESUPPORT: {
        /* "For D3D12, drivers only report the maximum level they
         * support" (d3d12umddi.h).  Same answer as 3DPIPELINESUPPORT1. */
        *(D3D12DDI_3DPIPELINELEVEL *)args->pData =
            (D3D12DDI_3DPIPELINELEVEL)pipeline_level;
        break;
    }
    case D3D12DDICAPS_TYPE_ARCHITECTURE_INFO: {
        /* Disable tile-deferred rendering for the same reason as D3D11. The
         * D2D, DWM and XAML paths can lose text and title bars on tile-based
         * hosts. */
        D3D12DDI_ARCHITECTURE_INFO_DATA *caps =
            (D3D12DDI_ARCHITECTURE_INFO_DATA *)args->pData;
        CAP12_TODO("ARCHITECTURE_INFO.TileBasedDeferredRenderer",
                   caps->TileBasedDeferredRenderer, ARCH1,
                   hc->arch1.TileBasedRenderer, FALSE,
                   "validate tile-deferred D2D/DWM/XAML paths before reporting TRUE");
        break;
    }
    case D3D12DDICAPS_TYPE_D3D12_OPTIONS: {
        D3D12DDI_D3D12_OPTIONS_DATA_0003 *caps =
            (D3D12DDI_D3D12_OPTIONS_DATA_0003 *)args->pData;
        CAP12_HOST("OPTIONS.ResourceBindingTier", caps->ResourceBindingTier,
                   OPTIONS, hc->options.ResourceBindingTier);
        CAP12_HOST("OPTIONS.ResourceHeapTier", caps->ResourceHeapTier,
                   OPTIONS, hc->options.ResourceHeapTier);
        CAP12_HOST("OPTIONS.OutputMergerLogicOp", caps->OutputMergerLogicOp,
                   OPTIONS, hc->options.OutputMergerLogicOp);
        CAP12_HOST("OPTIONS.VPAndRTArrayIndexFromAnyShaderFeedingRasterizer",
                   caps->VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation,
                   OPTIONS,
                   hc->options.VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation);
        CAP12_FIXED("OPTIONS.CrossNodeSharingTier", caps->CrossNodeSharingTier,
                    OPTIONS, hc->options.CrossNodeSharingTier,
                    D3D12DDI_CROSS_NODE_SHARING_TIER_NOT_SUPPORTED,
                    "single node");
        /* Report tier 2 to satisfy the feature level 12_0 check. Host sparse
         * support varies. Without it the driver allocates the entire resource
         * at creation and ignores mapping changes. This fallback does not
         * provide tier 2 behavior. An unmapped tile keeps its contents, and
         * tiles mapped to the same heap tile do not share theirs. */
        CAP12_FIXED("OPTIONS.TiledResourcesTier", caps->TiledResourcesTier,
                    OPTIONS, hc->options.TiledResourcesTier,
                    D3D12DDI_TILED_RESOURCES_TIER_2,
                    "FL 12_0 requires tier 2, host tile mapping support varies");
        /* Report at least tier 1 only when the backend requests the feature
         * level 12_1 override. This changes the advertised capability only.
         * D3DMetal creates a pipeline that enables conservative rasterization
         * and ignores the setting. */
        if (triton_wa_labels_conservative_raster(cfg) &&
            (UINT)hc->options.ConservativeRasterizationTier <
                (UINT)D3D12DDI_CONSERVATIVE_RASTERIZATION_TIER_1)
            CAP12_FIXED("OPTIONS.ConservativeRasterizationTier",
                        caps->ConservativeRasterizationTier, OPTIONS,
                        hc->options.ConservativeRasterizationTier,
                        D3D12DDI_CONSERVATIVE_RASTERIZATION_TIER_1,
                        "FL 12_1 override, backend may ignore the pipeline setting");
        else
            CAP12_HOST("OPTIONS.ConservativeRasterizationTier",
                       caps->ConservativeRasterizationTier, OPTIONS,
                       hc->options.ConservativeRasterizationTier);
        /* Later revisions grow this struct in place (d3d12umddi.h ladder
         * _0025 .. _0081); each step is guarded by DataSize so the fills
         * light up as the advertised DDI revision moves, and the host
         * values they would carry are in the ledger either way. */
#define OPT12_AT(ver) (args->DataSize >= sizeof(D3D12DDI_D3D12_OPTIONS_DATA_##ver))
        if (OPT12_AT(0025)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0025 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0025 *)args->pData;
            /* Host executes it from the PSO; no guest-side work. */
            CAP12_HOST("OPTIONS.DepthBoundsTestSupported",
                       o->DepthBoundsTestSupported, OPTIONS2,
                       hc->options2.DepthBoundsTestSupported);
        }
        if (OPT12_AT(0027)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0027 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0027 *)args->pData;
            CAP12_HOST("OPTIONS.ProgrammableSamplePositionsTier",
                       o->ProgrammableSamplePositionsTier, OPTIONS2,
                       hc->options2.ProgrammableSamplePositionsTier);
        }
        if (OPT12_AT(0031)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0031 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0031 *)args->pData;
            CAP12_HOST("OPTIONS.CopyQueueTimestampQueriesSupported",
                       o->CopyQueueTimestampQueriesSupported, OPTIONS3,
                       hc->options3.CopyQueueTimestampQueriesSupported);
        }
        if (OPT12_AT(0032)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0032 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0032 *)args->pData;
            /* The runtime validates WriteBufferImmediate on every non-video
             * queue. A missing bit can invalidate the command list and cause
             * device removal at ExecuteCommandLists.
             *
             * The API mask has a BUNDLE bit after DIRECT. The DDI derives
             * bundle support from 3D and uses that bit for COMPUTE. Shift
             * COMPUTE and COPY down by one. Copying the API mask directly
             * would set the reserved PAGING bit. */
            const UINT wbi_api = hc->options3.WriteBufferImmediateSupportFlags;
            const UINT wbi_ddi = (wbi_api & 0x1) |
                                 ((wbi_api >> 1) & 0x6) |
                                 (wbi_api & 0x70);
            CAP12_FIXED("OPTIONS.WriteBufferImmediateQueueFlags",
                        o->WriteBufferImmediateQueueFlags, OPTIONS3,
                        wbi_api, wbi_ddi,
                        "API COMMAND_LIST_SUPPORT flags -> DDI COMMAND_QUEUE flags");
        }
        if (OPT12_AT(0033)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0033 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0033 *)args->pData;
            CAP12_TODO("OPTIONS.ViewInstancingTier", o->ViewInstancingTier,
                       OPTIONS3, hc->options3.ViewInstancingTier, 0,
                       "pfnSetViewInstanceMask + PSO view-instancing desc not implemented");
            /* Shader-side: SV_Barycentrics is evaluated by the host. */
            CAP12_HOST("OPTIONS.BarycentricsSupported", o->BarycentricsSupported,
                       OPTIONS3, hc->options3.BarycentricsSupported);
        }
        if (OPT12_AT(0041)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0041 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0041 *)args->pData;
            /* Despite the field name, the runtime consumes this only as
             * the API MSAA64KBAlignedTextureSupported cap (d3d12umddi.h:
             * "Actually just 64KB aligned MSAA support").  The host
             * executes all placement, and the heap path already passes
             * the API-legal 64KB alignment through. */
            CAP12_HOST("OPTIONS.ReservedBufferPlacementSupported",
                       o->ReservedBufferPlacementSupported, OPTIONS4,
                       hc->options4.MSAA64KBAlignedTextureSupported);
            CAP12_FIXED("OPTIONS.Deterministic64KBUndefinedSwizzle",
                        o->Deterministic64KBUndefinedSwizzle, OPTIONS,
                        hc->options.StandardSwizzle64KBSupported, FALSE,
                        "row-major only (TEXTURE_LAYOUT)");
        }
        if (OPT12_AT(0052)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0052 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0052 *)args->pData;
            CAP12_HOST("OPTIONS.SRVOnlyTiledResourceTier3",
                       o->SRVOnlyTiledResourceTier3, OPTIONS5,
                       hc->options5.SRVOnlyTiledResourceTier3);
        }
        if (OPT12_AT(0053)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0053 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0053 *)args->pData;
            CAP12_TODO("OPTIONS.RenderPassTier", o->RenderPassTier, OPTIONS5,
                       hc->options5.RenderPassesTier, 0,
                       "pfnBeginRenderPass/pfnEndRenderPass not implemented");
        }
        if (OPT12_AT(0054)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0054 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0054 *)args->pData;
            CAP12_TODO("OPTIONS.RaytracingTier", o->RaytracingTier, OPTIONS5,
                       hc->options5.RaytracingTier, 0,
                       "state objects, acceleration structures and DispatchRays DDI not implemented");
        }
        if (OPT12_AT(0062)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0062 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0062 *)args->pData;
            CAP12_TODO("OPTIONS.VariableShadingRateTier",
                       o->VariableShadingRateTier, OPTIONS6,
                       hc->options6.VariableShadingRateTier, 0,
                       "pfnRSSetShadingRate(Image) not implemented");
            CAP12_HOST("OPTIONS.PerPrimitiveShadingRateSupportedWithViewportIndexing",
                       o->PerPrimitiveShadingRateSupportedWithViewportIndexing,
                       OPTIONS6,
                       hc->options6.PerPrimitiveShadingRateSupportedWithViewportIndexing);
            CAP12_HOST("OPTIONS.AdditionalShadingRatesSupported",
                       o->AdditionalShadingRatesSupported, OPTIONS6,
                       hc->options6.AdditionalShadingRatesSupported);
            CAP12_HOST("OPTIONS.ShadingRateImageTileSize",
                       o->ShadingRateImageTileSize, OPTIONS6,
                       hc->options6.ShadingRateImageTileSize);
            CAP12_TODO("OPTIONS.BackgroundProcessingSupported",
                       o->BackgroundProcessingSupported, OPTIONS6,
                       hc->options6.BackgroundProcessingSupported, FALSE,
                       "pfnSetBackgroundProcessingMode + pfnQueueBackgroundProcessingWorkCb not implemented");
        }
        if (OPT12_AT(0073)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0073 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0073 *)args->pData;
            /* D3D12DDI_MESH_SHADER_TIER_1 and D3D12_MESH_SHADER_TIER_1 are
             * both 10. */
            CAP12_HOST("OPTIONS.MeshShaderTier", o->MeshShaderTier, OPTIONS7,
                       hc->options7.MeshShaderTier);
            CAP12_TODO("OPTIONS.SamplerFeedbackTier", o->SamplerFeedbackTier,
                       OPTIONS7, hc->options7.SamplerFeedbackTier, 0,
                       "pfnCreateSamplerFeedbackUnorderedAccessView not implemented");
        }
        if (OPT12_AT(0080)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0080 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0080 *)args->pData;
            CAP12_FIXED("OPTIONS.DriverManagedShaderCachePresent",
                        o->DriverManagedShaderCachePresent, OPTIONS, 0, TRUE,
                        "shaders compile host-side; both backends keep their own caches");
        }
        if (OPT12_AT(0081)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0081 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0081 *)args->pData;
            CAP12_HOST("OPTIONS.MeshShaderSupportsFullRangeRenderTargetArrayIndex",
                       o->MeshShaderSupportsFullRangeRenderTargetArrayIndex,
                       OPTIONS9,
                       hc->options9.mesh_shader_supports_full_range_render_target_array_index);
        }
#undef OPT12_AT
        break;
    }
    case D3D12DDICAPS_TYPE_SHADER: {
        /* All size variants share the _0012 prefix; the runtime sizes
         * the buffer to the negotiated DDI revision (40 bytes = _0015 at
         * _0022), so the later fields are guarded by DataSize and the
         * host caps they would carry are logged as unreachable instead.
         * The wave fields must be honest either way: zero lane counts
         * read as an invalid topology and the runtime rejects the
         * adapter. */
        if (args->DataSize >= sizeof(D3D12DDI_SHADER_CAPS_0012)) {
            D3D12DDI_SHADER_CAPS_0012 *caps =
                (D3D12DDI_SHADER_CAPS_0012 *)args->pData;
            /* Both signature readers take the ISG1 chunk min-precision
             * DXBC carries; the DDI and API flag encodings agree (10_BIT
             * = 1, 16_BIT = 2). */
            CAP12_HOST("SHADER.MinPrecision", caps->MinPrecision, OPTIONS,
                       hc->options.MinPrecisionSupport);
            CAP12_HOST("SHADER.Doubles", caps->Doubles, OPTIONS,
                       hc->options.DoublePrecisionFloatShaderOps);
            CAP12_HOST("SHADER.ShaderSpecifiedStencilRef",
                       caps->ShaderSpecifiedStencilRef, OPTIONS,
                       hc->options.PSSpecifiedStencilRefSupported);
            /* Backed per format by UAV_READS/UAV_WRITES in
             * t12_check_format_support -- keep the two in sync. */
            CAP12_HOST("SHADER.TypedUAVLoadAdditionalFormats",
                       caps->TypedUAVLoadAdditionalFormats, OPTIONS,
                       hc->options.TypedUAVLoadAdditionalFormats);
            CAP12_HOST("SHADER.ROVs", caps->ROVs, OPTIONS,
                       hc->options.ROVsSupported);
            CAP12_HOST("SHADER.WaveOps", caps->WaveOps, OPTIONS1,
                       hc->options1.WaveOps);
            CAP12_HOST("SHADER.WaveLaneCountMin", caps->WaveLaneCountMin,
                       OPTIONS1, hc->options1.WaveLaneCountMin);
            CAP12_HOST("SHADER.WaveLaneCountMax", caps->WaveLaneCountMax,
                       OPTIONS1, hc->options1.WaveLaneCountMax);
            CAP12_HOST("SHADER.TotalLaneCount", caps->TotalLaneCount,
                       OPTIONS1, hc->options1.TotalLaneCount);
        }
        if (args->DataSize >= sizeof(D3D12DDI_SHADER_CAPS_0015)) {
            D3D12DDI_SHADER_CAPS_0015 *caps =
                (D3D12DDI_SHADER_CAPS_0015 *)args->pData;
            CAP12_HOST("SHADER.Int64Ops", caps->Int64Ops, OPTIONS1,
                       hc->options1.Int64ShaderOps);
        }
        if (args->DataSize >= sizeof(D3D12DDI_SHADER_CAPS_0042) &&
            args->DataSize < sizeof(D3D12DDI_SHADER_CAPS_0082)) {
            /* R4..R7: Native16BitOps is the only addition. */
            D3D12DDI_SHADER_CAPS_0042 *caps =
                (D3D12DDI_SHADER_CAPS_0042 *)args->pData;
            CAP12_HOST("SHADER.Native16BitOps", caps->Native16BitOps,
                       OPTIONS4, hc->options4.Native16BitShaderOpsSupported);
        }
        if (args->DataSize >= sizeof(D3D12DDI_SHADER_CAPS_0082)) {
            /* Reached only once the advertised DDI revision is >= R8;
             * shader-side features the host executes from forwarded
             * DXIL, so host truth applies as-is. */
            D3D12DDI_SHADER_CAPS_0082 *caps =
                (D3D12DDI_SHADER_CAPS_0082 *)args->pData;
            CAP12_HOST("SHADER.Native16BitOps", caps->Native16BitOps,
                       OPTIONS4, hc->options4.Native16BitShaderOpsSupported);
            /* Forward the advertised host capability. UE5 checks it before
             * enabling SM6. D3DMetal 3.0 and 4.0 beta 2 implement typed and
             * raw 64-bit Min and Max, but dispatches using Add, And, Or, Xor,
             * Exchange or CompareExchange can produce no writes. Group-shared
             * 64-bit atomics can return zero. */
            CAP12_HOST("SHADER.AtomicInt64OnTypedResource",
                       caps->AtomicInt64OnTypedResource, OPTIONS9,
                       hc->options9.atomic_int64_on_typed_resource_supported);
            CAP12_HOST("SHADER.AtomicInt64OnGroupShared",
                       caps->AtomicInt64OnGroupShared, OPTIONS9,
                       hc->options9.atomic_int64_on_group_shared_supported);
            CAP12_TODO("SHADER.DerivativesInMeshAndAmplificationShaders",
                       caps->DerivativesInMeshAndAmplificationShaders,
                       OPTIONS9,
                       hc->options9.derivatives_in_mesh_and_amplification_shaders_supported,
                       FALSE, "not validated against the host's mesh path");
            /* The API encoding (D3D12_WAVE_MMA_TIER_1_0 = 10) does not
             * exist in D3D12DDI_WAVE_MMA_TIER, which encodes only
             * NOT_SUPPORTED and 0_5_EXPERIMENTAL: the host value cannot
             * pass through. */
            CAP12_FIXED("SHADER.WaveMMATier", caps->WaveMMATier, OPTIONS9,
                        hc->options9.wave_mma_tier,
                        D3D12DDI_WAVE_MMA_TIER_NOT_SUPPORTED,
                        "API tier 1.0 has no encoding in D3D12DDI_WAVE_MMA_TIER");
        } else {
            const char *why = "query buffer too small for "
                              "SHADER_CAPS_0082 (DDI R8)";
            if (args->DataSize < sizeof(D3D12DDI_SHADER_CAPS_0042))
                TRITON_CAP_UNREACHABLE("d3d12", "SHADER.Native16BitOps",
                                       HC12(OPTIONS4),
                                       hc->options4.Native16BitShaderOpsSupported,
                                       "SHADER_CAPS_0042 is DDI R4");
            TRITON_CAP_UNREACHABLE("d3d12", "SHADER.AtomicInt64OnTypedResource",
                                   HC12(OPTIONS9),
                                   hc->options9.atomic_int64_on_typed_resource_supported, why);
            TRITON_CAP_UNREACHABLE("d3d12", "SHADER.AtomicInt64OnGroupShared",
                                   HC12(OPTIONS9),
                                   hc->options9.atomic_int64_on_group_shared_supported, why);
        }
        if (args->DataSize >= sizeof(D3D12DDI_SHADER_CAPS_0084)) {
            D3D12DDI_SHADER_CAPS_0084 *caps =
                (D3D12DDI_SHADER_CAPS_0084 *)args->pData;
            CAP12_HOST("SHADER.AtomicInt64OnDescriptorHeapResource",
                       caps->AtomicInt64OnDescriptorHeapResource, OPTIONS11,
                       hc->options11.atomic_int64_on_descriptor_heap_resource_supported);
        } else {
            TRITON_CAP_UNREACHABLE("d3d12", "SHADER.AtomicInt64OnDescriptorHeapResource",
                                   HC12(OPTIONS11),
                                   hc->options11.atomic_int64_on_descriptor_heap_resource_supported,
                                   "SHADER_CAPS_0084 needs build 0084; this driver offers 0082");
        }
        TRITON_CAP_UNREACHABLE("d3d12", "OPTIONS9.MeshShaderPipelineStatsSupported",
                               HC12(OPTIONS9),
                               hc->options9.mesh_shader_pipeline_stats_supported,
                               "no D3D12DDI field at any revision in WDK 26100");
        break;
    }
    case D3D12DDICAPS_TYPE_0022_TEXTURE_LAYOUT: {
        /* The _0026 structure adds IndexableSwizzlePatterns. Continue to
         * report only row-major layouts. */
        if (args->DataSize >= sizeof(D3D12DDI_TEXTURE_LAYOUT_CAPS_0026)) {
            D3D12DDI_TEXTURE_LAYOUT_CAPS_0026 *caps =
                (D3D12DDI_TEXTURE_LAYOUT_CAPS_0026 *)args->pData;
            caps->SupportsRowMajorTexture = TRUE;
        }
        break;
    }
    case D3D12DDICAPS_TYPE_TEXTURE_LAYOUT:
    case D3D12DDICAPS_TYPE_TEXTURE_LAYOUT1: {
        /* Handle both aliases of the row-major query. Check DataSize before
         * writing SupportsRowMajorTexture in the 0001 variant. The runtime
         * rejects an empty response to TEXTURE_LAYOUT1 during device
         * creation. */
        if (args->DataSize >= sizeof(D3D12DDI_TEXTURE_LAYOUT_CAPS_0001)) {
            D3D12DDI_TEXTURE_LAYOUT_CAPS_0001 *caps =
                (D3D12DDI_TEXTURE_LAYOUT_CAPS_0001 *)args->pData;
            caps->SupportsRowMajorTexture = TRUE;
        }
        break;
    }
    case D3D12DDICAPS_TYPE_TEXTURE_LAYOUT_SETS: {
        /* The runtime rejects zeroed row-major capabilities. Report 256-byte
         * row alignment, 512-byte placement alignment and texel sizes up to
         * 16 bytes. */
        if (args->DataSize >= sizeof(D3D12DDI_ROW_MAJOR_LAYOUT_CAPS)) {
            D3D12DDI_ROW_MAJOR_LAYOUT_CAPS *caps =
                (D3D12DDI_ROW_MAJOR_LAYOUT_CAPS *)args->pData;
            for (int i = 0; i < 2; i++) {
                caps->SubCaps[i].MaxElementSize       = 16;
                caps->SubCaps[i].BaseOffsetAlignment  = 512;
                caps->SubCaps[i].PitchAlignment       = 256;
                /* CacheHeapCaps validates this against a 0x100 ceiling
                 * and requires a non-zero power of two, so 512 fails. */
                caps->SubCaps[i].DepthPitchAlignment = 256;
            }
            caps->Flags = D3D12DDI_ROW_MAJOR_LAYOUT_FLAG_NONE;
        }
        break;
    }
    case D3D12DDICAPS_TYPE_0073_SUPPORT_BATCHED_MARKERS: {
        /* data = BOOL; no marker DDI is implemented. */
        if (args->DataSize >= sizeof(BOOL))
            *(BOOL *)args->pData = FALSE;
        break;
    }
    default:
        /* Zero-filled, i.e. feature off. */
        break;
    }
    return S_OK;
}
