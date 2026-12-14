/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The capabilities the D3D12 runtime asks an adapter for, where the answer
 * is the host's: each is what the host device reported, or a fixed value
 * with the reason the host's is not passed on.
 */

#include "tritonCore12.h"
#include "triton_log.h"
#include "tritonHostCaps.h"
#include "tritonWaConfig.h"

/* The pipeline level of a D3D12 feature level; 0, no pipeline, for none. */
static UINT
t12PipelineLevel(D3D_FEATURE_LEVEL fl)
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
triton12GetCapsFromHost(const struct triton_wa_config *cfg,
                        const struct triton_host_caps12 *hc,
                        const D3D12DDIARG_GETCAPS *pArgs)
{
    /* Pipeline level: the back end's own feature level.  Apps check the
     * label before they start; ValidateCapsForFeatureLevel requires, at
     * 12_1, TiledResourcesTier >= 2, TypedUAVLoadAdditionalFormats and
     * ConservativeRasterizationTier >= 1 behind it -- see D3D12_OPTIONS for
     * which of those the back end backs and which a workaround claims. */
    const UINT pipelineLevel = t12PipelineLevel(hc->featureLevel);

    if ((int)pArgs->Type == D3D12DDICAPS_TYPE_0081_3DPIPELINESUPPORT1) {
        /* In/out struct, exempt from the zero-fill default: field 0 is
         * the runtime's input (HighestRuntimeSupportedFeatureLevel) and
         * field 1 our answer, where zero reads as "no pipeline". */
        if (pArgs->DataSize >= 2 * sizeof(UINT)) {
            UINT *pLevels = (UINT *)pArgs->pData;
            TR_LOG("12.GetCaps 3DPIPELINESUPPORT1: runtime highest=%u", pLevels[0]);
            TRITON_CAP_HOST("d3d12", "3DPIPELINESUPPORT1.Level", pLevels[1],
                            hc->featureLevel != 0, pipelineLevel);
        }
        return S_OK;
    }

    if ((int)pArgs->Type == D3D12DDICAPS_TYPE_0011_SHADER_MODELS) {
        /* In/out pointer pair, exempt from the zero-fill default: the
         * runtime supplies the pointers. */
        D3D12DDI_D3D12_SHADER_MODELS_DATA_0011 *pData =
            (D3D12DDI_D3D12_SHADER_MODELS_DATA_0011 *)pArgs->pData;
        /* DXBC 5.1 is mandatory -- a list without it is a validation
         * reject.  SM 6.x is DXIL, which a back end D3D12 is offered on
         * takes (its winsys's to decide).  Advertising it makes the
         * runtime treat this driver as a DXIL consumer, so DXIL apps hand
         * their containers through pfnCreateShader (tritonPipeline12.c
         * detects the container magic).  The range follows the back end's
         * SHADER_MODEL.HighestShaderModel, capped at 6.6: 6.7+ carry cap
         * types (SHADER_MODEL_6_8_OPTIONS_0110) this DDI revision cannot
         * answer.  A back end which answered none is offered 5.1 alone. */
        UINT models[16];
        UINT cModels = 0;
        models[cModels++] = 0x00050015; /* D3D12DDI_SHADER_MODEL_5_1_RELEASE_0011 */
        UINT highest = 0;
        UINT hostHighest = HC12(SHADER_MODEL)
                               ? (UINT)hc->shaderModel.HighestShaderModel
                               : 0;
        CAP12_TODO("SHADER_MODELS.Highest", highest, SHADER_MODEL,
                   hostHighest, hostHighest > 0x66 ? 0x66 : hostHighest,
                   "SM 6.7+ needs the _0110 cap types: DDI revision bump");
        /* Release-bit encoding: 0x0006MMm5 for 6.M (d3d12umddi.h). */
        for (UINT minor = 0; highest >= 0x60 && minor <= (highest & 0xf); minor++)
            models[cModels++] = 0x00060005 | (minor << 4);
        if (!pData->pNumShaderModelsSupported)
            return S_OK;
        if (!pData->pShaderModelsSupported) {
            *pData->pNumShaderModelsSupported = cModels;
        } else {
            UINT n = *pData->pNumShaderModelsSupported;
            if (n > cModels)
                n = cModels;
            for (UINT i = 0; i < n; i++)
                pData->pShaderModelsSupported[i] =
                    (D3D12DDI_SHADER_MODEL)models[i];
            *pData->pNumShaderModelsSupported = n;
        }
        TR_LOG("12.GetCaps SHADER_MODELS: %u models (highest 0x%x)",
               cModels, highest);
        return S_OK;
    }

    ZeroMemory(pArgs->pData, pArgs->DataSize);

    switch ((int)pArgs->Type) {
    case D3D12DDICAPS_TYPE_3DPIPELINESUPPORT: {
        /* "For D3D12, drivers only report the maximum level they
         * support" (d3d12umddi.h).  Same answer as 3DPIPELINESUPPORT1. */
        *(D3D12DDI_3DPIPELINELEVEL *)pArgs->pData =
            (D3D12DDI_3DPIPELINELEVEL)pipelineLevel;
        break;
    }
    case D3D12DDICAPS_TYPE_ARCHITECTURE_INFO: {
        /* Deliberately FALSE even when the back end is tile-based: TRUE
         * switches D2D, DWM and XAML onto tile-deferred strategies this
         * stack does not execute correctly end to end, which costs text
         * labels and title bars in Explorer and the Start menu.  Same
         * answer as the D3D11 UMD's ARCHITECTURE_INFO. */
        D3D12DDI_ARCHITECTURE_INFO_DATA *pCaps =
            (D3D12DDI_ARCHITECTURE_INFO_DATA *)pArgs->pData;
        CAP12_TODO("ARCHITECTURE_INFO.TileBasedDeferredRenderer",
                   pCaps->TileBasedDeferredRenderer, ARCH1,
                   hc->arch1.TileBasedRenderer, FALSE,
                   "validate tile-deferred D2D/DWM/XAML paths before reporting TRUE");
        break;
    }
    case D3D12DDICAPS_TYPE_D3D12_OPTIONS: {
        D3D12DDI_D3D12_OPTIONS_DATA_0003 *pCaps =
            (D3D12DDI_D3D12_OPTIONS_DATA_0003 *)pArgs->pData;
        CAP12_HOST("OPTIONS.ResourceBindingTier", pCaps->ResourceBindingTier,
                   OPTIONS, hc->options.ResourceBindingTier);
        CAP12_HOST("OPTIONS.ResourceHeapTier", pCaps->ResourceHeapTier,
                   OPTIONS, hc->options.ResourceHeapTier);
        CAP12_HOST("OPTIONS.OutputMergerLogicOp", pCaps->OutputMergerLogicOp,
                   OPTIONS, hc->options.OutputMergerLogicOp);
        CAP12_HOST("OPTIONS.VPAndRTArrayIndexFromAnyShaderFeedingRasterizer",
                   pCaps->VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation,
                   OPTIONS,
                   hc->options.VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation);
        CAP12_FIXED("OPTIONS.CrossNodeSharingTier", pCaps->CrossNodeSharingTier,
                    OPTIONS, hc->options.CrossNodeSharingTier,
                    D3D12DDI_CROSS_NODE_SHARING_TIER_NOT_SUPPORTED,
                    "single node");
        /* Tiled tier 2 is an FL 12_0 requirement.  It is backed either
         * by the host's sparse tier (forwarded reserved resources,
         * tritonResourceKm12.c) or by the committed-backing shim
         * (reserved resources fully backed at create, UpdateTileMappings
         * a no-op, unmapped-reads-zero trivially true), so the claim
         * holds whatever the host reports.  D3D12DDI_TILED_RESOURCES_TIER
         * stops at 3, so the host's raw tier is never passed through. */
        CAP12_FIXED("OPTIONS.TiledResourcesTier", pCaps->TiledResourcesTier,
                    OPTIONS, hc->options.TiledResourcesTier,
                    D3D12DDI_TILED_RESOURCES_TIER_2,
                    "FL 12_0 requirement; committed-backing shim covers a host below tier 2");
        /* The back end's tier, and at least tier 1 where its provider asks
         * for the FL 12_1 label (conservative-raster-tier1-label), which
         * apps check before they will start: a back end without the
         * primitive (Metal) then fails a PSO which enables it at create --
         * loud and per-PSO, never silent corruption. */
        if (tritonWaLabelsConservativeRaster(cfg) &&
            (UINT)hc->options.ConservativeRasterizationTier <
                (UINT)D3D12DDI_CONSERVATIVE_RASTERIZATION_TIER_1)
            CAP12_FIXED("OPTIONS.ConservativeRasterizationTier",
                        pCaps->ConservativeRasterizationTier, OPTIONS,
                        hc->options.ConservativeRasterizationTier,
                        D3D12DDI_CONSERVATIVE_RASTERIZATION_TIER_1,
                        "FL 12_1 label; a PSO enabling it fails at create");
        else
            CAP12_HOST("OPTIONS.ConservativeRasterizationTier",
                       pCaps->ConservativeRasterizationTier, OPTIONS,
                       hc->options.ConservativeRasterizationTier);
        /* Later revisions grow this struct in place (d3d12umddi.h ladder
         * _0025 .. _0081); each step is guarded by DataSize so the fills
         * light up as the advertised DDI revision moves, and the host
         * values they would carry are in the ledger either way. */
#define OPT12_AT(ver) (pArgs->DataSize >= sizeof(D3D12DDI_D3D12_OPTIONS_DATA_##ver))
        if (OPT12_AT(0025)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0025 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0025 *)pArgs->pData;
            /* Host executes it from the PSO; no guest-side work. */
            CAP12_HOST("OPTIONS.DepthBoundsTestSupported",
                       o->DepthBoundsTestSupported, OPTIONS2,
                       hc->options2.DepthBoundsTestSupported);
        }
        if (OPT12_AT(0027)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0027 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0027 *)pArgs->pData;
            CAP12_HOST("OPTIONS.ProgrammableSamplePositionsTier",
                       o->ProgrammableSamplePositionsTier, OPTIONS2,
                       hc->options2.ProgrammableSamplePositionsTier);
        }
        if (OPT12_AT(0031)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0031 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0031 *)pArgs->pData;
            CAP12_HOST("OPTIONS.CopyQueueTimestampQueriesSupported",
                       o->CopyQueueTimestampQueriesSupported, OPTIONS3,
                       hc->options3.CopyQueueTimestampQueriesSupported);
        }
        if (OPT12_AT(0032)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0032 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0032 *)pArgs->pData;
            /* WriteBufferImmediate support is mandatory on every non-video
             * queue (DirectX-Specs, D3D12WriteBufferImmediate), and the
             * runtime validates each call against this cap: a zero report
             * latches E_INVALIDARG on the recording list, first visible as
             * device removal at ExecuteCommandLists.  Titles record
             * breadcrumb writes without checking the cap.
             *
             * The ledger holds API D3D12_COMMAND_LIST_SUPPORT_FLAGS
             * (DIRECT=1 BUNDLE=2 COMPUTE=4 COPY=8 VIDEO=0x70); this field
             * is D3D12DDI_COMMAND_QUEUE_FLAGS (3D=1 COMPUTE=2 COPY=4
             * PAGING=8 VIDEO=0x70).  COMPUTE and COPY shift down one bit,
             * BUNDLE has no queue bit (the runtime derives the API BUNDLE
             * flag from 3D), and PAGING is reserved -- passed through raw
             * the API COPY bit would set it and fail device creation. */
            const UINT wbiApi = hc->options3.WriteBufferImmediateSupportFlags;
            const UINT wbiDdi = (wbiApi & 0x1) |
                                ((wbiApi >> 1) & 0x6) |
                                (wbiApi & 0x70);
            CAP12_FIXED("OPTIONS.WriteBufferImmediateQueueFlags",
                        o->WriteBufferImmediateQueueFlags, OPTIONS3,
                        wbiApi, wbiDdi,
                        "API COMMAND_LIST_SUPPORT flags -> DDI COMMAND_QUEUE flags");
        }
        if (OPT12_AT(0033)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0033 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0033 *)pArgs->pData;
            CAP12_TODO("OPTIONS.ViewInstancingTier", o->ViewInstancingTier,
                       OPTIONS3, hc->options3.ViewInstancingTier, 0,
                       "pfnSetViewInstanceMask + PSO view-instancing desc not implemented");
            /* Shader-side: SV_Barycentrics is evaluated by the host. */
            CAP12_HOST("OPTIONS.BarycentricsSupported", o->BarycentricsSupported,
                       OPTIONS3, hc->options3.BarycentricsSupported);
        }
        if (OPT12_AT(0041)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0041 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0041 *)pArgs->pData;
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
                (D3D12DDI_D3D12_OPTIONS_DATA_0052 *)pArgs->pData;
            CAP12_HOST("OPTIONS.SRVOnlyTiledResourceTier3",
                       o->SRVOnlyTiledResourceTier3, OPTIONS5,
                       hc->options5.SRVOnlyTiledResourceTier3);
        }
        if (OPT12_AT(0053)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0053 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0053 *)pArgs->pData;
            CAP12_TODO("OPTIONS.RenderPassTier", o->RenderPassTier, OPTIONS5,
                       hc->options5.RenderPassesTier, 0,
                       "pfnBeginRenderPass/pfnEndRenderPass not implemented");
        }
        if (OPT12_AT(0054)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0054 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0054 *)pArgs->pData;
            CAP12_TODO("OPTIONS.RaytracingTier", o->RaytracingTier, OPTIONS5,
                       hc->options5.RaytracingTier, 0,
                       "state objects, acceleration structures and DispatchRays DDI not implemented");
        }
        if (OPT12_AT(0062)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0062 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0062 *)pArgs->pData;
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
                (D3D12DDI_D3D12_OPTIONS_DATA_0073 *)pArgs->pData;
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
                (D3D12DDI_D3D12_OPTIONS_DATA_0080 *)pArgs->pData;
            CAP12_FIXED("OPTIONS.DriverManagedShaderCachePresent",
                        o->DriverManagedShaderCachePresent, OPTIONS, 0, TRUE,
                        "shaders compile host-side; both backends keep their own caches");
        }
        if (OPT12_AT(0081)) {
            D3D12DDI_D3D12_OPTIONS_DATA_0081 *o =
                (D3D12DDI_D3D12_OPTIONS_DATA_0081 *)pArgs->pData;
            CAP12_HOST("OPTIONS.MeshShaderSupportsFullRangeRenderTargetArrayIndex",
                       o->MeshShaderSupportsFullRangeRenderTargetArrayIndex,
                       OPTIONS9,
                       hc->options9.MeshShaderSupportsFullRangeRenderTargetArrayIndex);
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
        if (pArgs->DataSize >= sizeof(D3D12DDI_SHADER_CAPS_0012)) {
            D3D12DDI_SHADER_CAPS_0012 *pCaps =
                (D3D12DDI_SHADER_CAPS_0012 *)pArgs->pData;
            /* Both signature readers take the ISG1 chunk min-precision
             * DXBC carries; the DDI and API flag encodings agree (10_BIT
             * = 1, 16_BIT = 2). */
            CAP12_HOST("SHADER.MinPrecision", pCaps->MinPrecision, OPTIONS,
                       hc->options.MinPrecisionSupport);
            CAP12_HOST("SHADER.Doubles", pCaps->Doubles, OPTIONS,
                       hc->options.DoublePrecisionFloatShaderOps);
            CAP12_HOST("SHADER.ShaderSpecifiedStencilRef",
                       pCaps->ShaderSpecifiedStencilRef, OPTIONS,
                       hc->options.PSSpecifiedStencilRefSupported);
            /* Backed per format by UAV_READS/UAV_WRITES in
             * triton12CheckFormatSupport -- keep the two in sync. */
            CAP12_HOST("SHADER.TypedUAVLoadAdditionalFormats",
                       pCaps->TypedUAVLoadAdditionalFormats, OPTIONS,
                       hc->options.TypedUAVLoadAdditionalFormats);
            CAP12_HOST("SHADER.ROVs", pCaps->ROVs, OPTIONS,
                       hc->options.ROVsSupported);
            CAP12_HOST("SHADER.WaveOps", pCaps->WaveOps, OPTIONS1,
                       hc->options1.WaveOps);
            CAP12_HOST("SHADER.WaveLaneCountMin", pCaps->WaveLaneCountMin,
                       OPTIONS1, hc->options1.WaveLaneCountMin);
            CAP12_HOST("SHADER.WaveLaneCountMax", pCaps->WaveLaneCountMax,
                       OPTIONS1, hc->options1.WaveLaneCountMax);
            CAP12_HOST("SHADER.TotalLaneCount", pCaps->TotalLaneCount,
                       OPTIONS1, hc->options1.TotalLaneCount);
        }
        if (pArgs->DataSize >= sizeof(D3D12DDI_SHADER_CAPS_0015)) {
            D3D12DDI_SHADER_CAPS_0015 *pCaps =
                (D3D12DDI_SHADER_CAPS_0015 *)pArgs->pData;
            CAP12_HOST("SHADER.Int64Ops", pCaps->Int64Ops, OPTIONS1,
                       hc->options1.Int64ShaderOps);
        }
        if (pArgs->DataSize >= sizeof(D3D12DDI_SHADER_CAPS_0042) &&
            pArgs->DataSize < sizeof(D3D12DDI_SHADER_CAPS_0082)) {
            /* R4..R7: Native16BitOps is the only addition. */
            D3D12DDI_SHADER_CAPS_0042 *pCaps =
                (D3D12DDI_SHADER_CAPS_0042 *)pArgs->pData;
            CAP12_HOST("SHADER.Native16BitOps", pCaps->Native16BitOps,
                       OPTIONS4, hc->options4.Native16BitShaderOpsSupported);
        }
        if (pArgs->DataSize >= sizeof(D3D12DDI_SHADER_CAPS_0082)) {
            /* Reached only once the advertised DDI revision is >= R8;
             * shader-side features the host executes from forwarded
             * DXIL, so host truth applies as-is. */
            D3D12DDI_SHADER_CAPS_0082 *pCaps =
                (D3D12DDI_SHADER_CAPS_0082 *)pArgs->pData;
            CAP12_HOST("SHADER.Native16BitOps", pCaps->Native16BitOps,
                       OPTIONS4, hc->options4.Native16BitShaderOpsSupported);
            /* Host truth, as D3DMetal reports it to every app (CrossOver
             * included).  It executes only part of what the cap promises:
             * on D3DMetal 3.0/4.0b2 typed and raw InterlockedMin/Max are
             * exact, but a dispatch containing a 64-bit
             * Add/And/Or/Xor/Exchange/CompareExchange writes nothing and
             * group-shared 64-bit atomics read back 0.
             * Without the cap UE5's SM6 renderer refuses the device. */
            CAP12_HOST("SHADER.AtomicInt64OnTypedResource",
                       pCaps->AtomicInt64OnTypedResource, OPTIONS9,
                       hc->options9.AtomicInt64OnTypedResourceSupported);
            CAP12_HOST("SHADER.AtomicInt64OnGroupShared",
                       pCaps->AtomicInt64OnGroupShared, OPTIONS9,
                       hc->options9.AtomicInt64OnGroupSharedSupported);
            CAP12_TODO("SHADER.DerivativesInMeshAndAmplificationShaders",
                       pCaps->DerivativesInMeshAndAmplificationShaders,
                       OPTIONS9,
                       hc->options9.DerivativesInMeshAndAmplificationShadersSupported,
                       FALSE, "not validated against the host's mesh path");
            /* The API encoding (D3D12_WAVE_MMA_TIER_1_0 = 10) does not
             * exist in D3D12DDI_WAVE_MMA_TIER, which encodes only
             * NOT_SUPPORTED and 0_5_EXPERIMENTAL: the host value cannot
             * pass through. */
            CAP12_FIXED("SHADER.WaveMMATier", pCaps->WaveMMATier, OPTIONS9,
                        hc->options9.WaveMMATier,
                        D3D12DDI_WAVE_MMA_TIER_NOT_SUPPORTED,
                        "API tier 1.0 has no encoding in D3D12DDI_WAVE_MMA_TIER");
        } else {
            const char *why = "SHADER_CAPS_0082 is DDI R8; the runtime "
                              "sized the query below it";
            if (pArgs->DataSize < sizeof(D3D12DDI_SHADER_CAPS_0042))
                TRITON_CAP_UNREACHABLE("d3d12", "SHADER.Native16BitOps",
                                       HC12(OPTIONS4),
                                       hc->options4.Native16BitShaderOpsSupported,
                                       "SHADER_CAPS_0042 is DDI R4");
            TRITON_CAP_UNREACHABLE("d3d12", "SHADER.AtomicInt64OnTypedResource",
                                   HC12(OPTIONS9),
                                   hc->options9.AtomicInt64OnTypedResourceSupported, why);
            TRITON_CAP_UNREACHABLE("d3d12", "SHADER.AtomicInt64OnGroupShared",
                                   HC12(OPTIONS9),
                                   hc->options9.AtomicInt64OnGroupSharedSupported, why);
        }
        if (pArgs->DataSize >= sizeof(D3D12DDI_SHADER_CAPS_0084)) {
            D3D12DDI_SHADER_CAPS_0084 *pCaps =
                (D3D12DDI_SHADER_CAPS_0084 *)pArgs->pData;
            CAP12_HOST("SHADER.AtomicInt64OnDescriptorHeapResource",
                       pCaps->AtomicInt64OnDescriptorHeapResource, OPTIONS11,
                       hc->options11.AtomicInt64OnDescriptorHeapResourceSupported);
        } else {
            TRITON_CAP_UNREACHABLE("d3d12", "SHADER.AtomicInt64OnDescriptorHeapResource",
                                   HC12(OPTIONS11),
                                   hc->options11.AtomicInt64OnDescriptorHeapResourceSupported,
                                   "SHADER_CAPS_0084 needs build 0084; this driver offers 0082");
        }
        TRITON_CAP_UNREACHABLE("d3d12", "OPTIONS9.MeshShaderPipelineStatsSupported",
                               HC12(OPTIONS9),
                               hc->options9.MeshShaderPipelineStatsSupported,
                               "no D3D12DDI field at any revision in WDK 26100");
        break;
    }
    case D3D12DDICAPS_TYPE_0022_TEXTURE_LAYOUT: {
        /* R3 asks through this type with the _0026 struct (adds
         * IndexableSwizzlePatterns); same row-major-only answer. */
        if (pArgs->DataSize >= sizeof(D3D12DDI_TEXTURE_LAYOUT_CAPS_0026)) {
            D3D12DDI_TEXTURE_LAYOUT_CAPS_0026 *pCaps =
                (D3D12DDI_TEXTURE_LAYOUT_CAPS_0026 *)pArgs->pData;
            pCaps->SupportsRowMajorTexture = TRUE;
        }
        break;
    }
    case D3D12DDICAPS_TYPE_TEXTURE_LAYOUT:
    case D3D12DDICAPS_TYPE_TEXTURE_LAYOUT1: {
        /* Row-major only: no device-dependent layouts, no standard
         * swizzle.  The _0001 variant carries SupportsRowMajorTexture;
         * discriminate by DataSize.  CacheHeapCaps asks through the
         * TEXTURE_LAYOUT1 alias and a zero fill there fails device
         * creation, so both types share this answer. */
        if (pArgs->DataSize >= sizeof(D3D12DDI_TEXTURE_LAYOUT_CAPS_0001)) {
            D3D12DDI_TEXTURE_LAYOUT_CAPS_0001 *pCaps =
                (D3D12DDI_TEXTURE_LAYOUT_CAPS_0001 *)pArgs->pData;
            pCaps->SupportsRowMajorTexture = TRUE;
        }
        break;
    }
    case D3D12DDICAPS_TYPE_TEXTURE_LAYOUT_SETS: {
        /* pInfo = UINT[2]{ D3D12DDI_TL_ROW_MAJOR, FUNCTIONAL_UNIT },
         * pData = D3D12DDI_ROW_MAJOR_LAYOUT_CAPS.  CacheHeapCaps fails
         * device creation on all-zero sub-caps, so answer the standard
         * D3D12 row-major rules: 256B row pitch alignment, 512B
         * placement alignment, texels up to 16B. */
        if (pArgs->DataSize >= sizeof(D3D12DDI_ROW_MAJOR_LAYOUT_CAPS)) {
            D3D12DDI_ROW_MAJOR_LAYOUT_CAPS *pCaps =
                (D3D12DDI_ROW_MAJOR_LAYOUT_CAPS *)pArgs->pData;
            for (int i = 0; i < 2; i++) {
                pCaps->SubCaps[i].MaxElementSize      = 16;
                pCaps->SubCaps[i].BaseOffsetAlignment = 512;
                pCaps->SubCaps[i].PitchAlignment      = 256;
                /* CacheHeapCaps validates this against a 0x100 ceiling
                 * and requires a non-zero power of two, so 512 fails. */
                pCaps->SubCaps[i].DepthPitchAlignment = 256;
            }
            pCaps->Flags = D3D12DDI_ROW_MAJOR_LAYOUT_FLAG_NONE;
        }
        break;
    }
    case D3D12DDICAPS_TYPE_0073_SUPPORT_BATCHED_MARKERS: {
        /* pData = BOOL; no marker DDI is implemented. */
        if (pArgs->DataSize >= sizeof(BOOL))
            *(BOOL *)pArgs->pData = FALSE;
        break;
    }
    default:
        /* Zero-filled, i.e. feature off. */
        break;
    }
    return S_OK;
}
