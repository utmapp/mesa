/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The capabilities the D3D11 runtime asks an adapter for, where the answer
 * is the host's: each is what the host device reported, or a fixed value
 * with the reason the host's is not passed on.
 */

#include "tritonCore.h"
#include "triton_log.h"
#include "tritonHostCaps.h"
#include "tritonWaConfig.h"

void
tritonGetCapsFromHost(const struct triton_wa_config *cfg,
                      const struct triton_host_caps11 *hc, D3D10_2DDICAPS_TYPE Type,
                      void *pData, UINT DataSize)
{
    const struct { D3D10_2DDICAPS_TYPE Type; void *pData; UINT DataSize; } args =
        { Type, pData, DataSize }, *pArgs = &args;

    switch (pArgs->Type) {
    case D3D11DDICAPS_SHADER: {
        /* The 0x10/0x20/0x40 bits are what back the runtime's OPTIONS2
         * PSSpecifiedStencilRef / TypedUAVLoadAdditionalFormats / ROVs
         * answers (OPTIONS2 at DDI level carries only the conservative-
         * rasterization tier).  The typed-UAV-load claim is backed per
         * format by UAV_READS in tritonTranslateFormatSupport -- keep the
         * two in sync. */
        D3D11DDI_SHADER_CAPS *pCaps = (D3D11DDI_SHADER_CAPS *)pArgs->pData;
        BOOL b;
#define SHADER_BIT(name, bit, hv, flag)                                       \
        do {                                                                   \
            b = FALSE;                                                         \
            CAP11_HOST(name, b, bit, hv);                                      \
            if (b) pCaps->Caps |= (flag);                                      \
        } while (0)
        SHADER_BIT("SHADER.Doubles", DOUBLES,
                   hc->doubles.DoublePrecisionFloatShaderOps,
                   D3D11DDICAPS_SHADER_DOUBLES);
        SHADER_BIT("SHADER.ComputePlusRawAndStructuredBuffersInShader4x", D3D10X,
                   hc->d3d10x.ComputeShaders_Plus_RawAndStructuredBuffers_Via_Shader_4_x,
                   D3D11DDICAPS_SHADER_COMPUTE_PLUS_RAW_AND_STRUCTURED_BUFFERS_IN_SHADER_4_X);
        SHADER_BIT("SHADER.SpecifiedStencilRef", OPTIONS2,
                   hc->options2.PSSpecifiedStencilRefSupported,
                   D3D11DDICAPS_SHADER_SPECIFIED_STENCIL_REF);
        SHADER_BIT("SHADER.TypedUAVLoadAdditionalFormats", OPTIONS2,
                   hc->options2.TypedUAVLoadAdditionalFormats,
                   D3D11DDICAPS_SHADER_TYPED_UAV_LOAD_ADDITIONAL_FORMATS);
        SHADER_BIT("SHADER.ROVs", OPTIONS2, hc->options2.ROVsSupported,
                   D3D11DDICAPS_SHADER_ROVS);
#undef SHADER_BIT
        break;
    }
    case D3D11_1DDICAPS_D3D11_OPTIONS: {
        D3D11_1DDI_D3D11_OPTIONS_DATA *pCaps = (D3D11_1DDI_D3D11_OPTIONS_DATA *)pArgs->pData;
        /* Required for the 11.1 pipeline level; the host backs it. */
        CAP11_HOST("D3D11_OPTIONS.OutputMergerLogicOp", pCaps->OutputMergerLogicOp,
                   OPTIONS, hc->options.OutputMergerLogicOp);
        CAP11_FIXED("D3D11_OPTIONS.AssignDebugBinarySupport",
                    pCaps->AssignDebugBinarySupport, OPTIONS, 0, FALSE,
                    "no debug-binary DDI");
        break;
    }
    case D3D11_1DDICAPS_ARCHITECTURE_INFO: {
        /* DDI struct (d3d10umddi.h), not the layout-identical KMD
         * D3DDDICAPS_ARCHITECTURE_INFO.
         *
         * Deliberately FALSE even when the back end is tile-based:
         * reporting TRUE switches D2D, DWM and XAML onto tile-deferred
         * rendering strategies this stack does not execute correctly end
         * to end, which costs text labels and title bars in Explorer and
         * the Start menu.  The ledger keeps the back end's answer; revisit
         * once those paths are validated. */
        D3D11_1DDI_ARCHITECTURE_INFO_DATA *pCaps =
            (D3D11_1DDI_ARCHITECTURE_INFO_DATA *)pArgs->pData;
        CAP11_TODO("ARCHITECTURE_INFO.TileBasedDeferredRenderer",
                   pCaps->TileBasedDeferredRenderer, ARCH,
                   hc->arch.TileBasedDeferredRenderer, FALSE,
                   "validate tile-deferred D2D/DWM/XAML paths before reporting TRUE");
        break;
    }
    case D3D11_1DDICAPS_SHADER_MIN_PRECISION_SUPPORT: {
        /* DDI struct (d3d10umddi.h), not the KMD
         * D3DDDICAPS_SHADER_MIN_PRECISION_SUPPORT -- same 8 bytes but
         * different fields.  Both host backends report 16-bit minimum
         * precision for every stage (half is ~2x on Apple GPUs); without
         * this the runtime promotes min16float to fp32 before the DXBC
         * ever reaches the host.  The DDI and API flag encodings agree
         * (10_BIT = 1, 16_BIT = 2). */
        D3D11_DDI_SHADER_MIN_PRECISION_SUPPORT_DATA *pCaps =
            (D3D11_DDI_SHADER_MIN_PRECISION_SUPPORT_DATA *)pArgs->pData;
        CAP11_HOST("SHADER_MIN_PRECISION.PixelShader", pCaps->PixelShaderMinPrecision,
                   MINPREC, hc->minPrec.PixelShaderMinPrecision);
        CAP11_HOST("SHADER_MIN_PRECISION.AllOtherStages", pCaps->AllOtherStagesMinPrecision,
                   MINPREC, hc->minPrec.AllOtherShaderStagesMinPrecision);
        break;
    }
    case D3D11DDICAPS_3DPIPELINESUPPORT: {
        D3D11DDI_3DPIPELINESUPPORT_CAPS *pCaps = (D3D11DDI_3DPIPELINESUPPORT_CAPS *)pArgs->pData;
        /* D3D feature levels are strict supersets: an 11.0-capable device
         * must also report 10.1/10.0. Advertising 11.x alone is an invalid
         * mask and the runtime rejects the adapter (falling back to WARP).
         * The range runs from 10.0 to the level of the back end (the
         * snapshot's: one which cannot rasterize at 11.1's forced sample
         * counts is at 11.0 there), capped at 11.1: the 12_x pipeline
         * levels are D3D12's. */
        UINT hostFL = (UINT)hc->featureLevel;
        UINT top = 0;
        TRITON_CAP_HOST("d3d11", "3DPIPELINESUPPORT.HighestFeatureLevel", top,
                        hc->probed,
                        hostFL > (UINT)D3D_FEATURE_LEVEL_11_1 ? (UINT)D3D_FEATURE_LEVEL_11_1 : hostFL);
        pCaps->Caps = D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_0);
        if (top >= (UINT)D3D_FEATURE_LEVEL_10_1)
            pCaps->Caps |= D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_1);
        if (top >= (UINT)D3D_FEATURE_LEVEL_11_0)
            pCaps->Caps |= D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_11_0);
        if (top >= (UINT)D3D_FEATURE_LEVEL_11_1)
            pCaps->Caps |= D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11_1DDI_3DPIPELINELEVEL_11_1);
        break;
    }
    case D3DWDDM1_3DDICAPS_D3D11_OPTIONS1: {
        /* Tiled resources need the WDDM 1.3 tile-mapping DDI entry
         * points, which are stubs; the flags stay clear
         * whatever the host's tier.  The field is a cumulative
         * D3DWDDM1_3DDI_TILED_RESOURCES_SUPPORT_FLAG bitmask (tier N =
         * (1 << N) - 1), not the API's ordinal tier, so the host tier
         * is encoded as flags before it enters the ledger. */
        D3DWDDM1_3DDI_D3D11_OPTIONS_DATA1 *pCaps =
            (D3DWDDM1_3DDI_D3D11_OPTIONS_DATA1 *)pArgs->pData;
        CAP11_TODO("D3D11_OPTIONS1.TiledResourcesSupportFlags",
                   pCaps->TiledResourcesSupportFlags, OPTIONS2,
                   (1u << hc->options2.TiledResourcesTier) - 1, 0,
                   "tiled resources not wired (MISC_TILED/TILE_POOL dropped at create, tile DDIs stubbed)");
        break;
    }
    case D3DWDDM2_0DDICAPS_D3D11_OPTIONS2: {
        /* Only the conservative-rasterization tier lives at DDI level;
         * the rest of the API OPTIONS2 struct is SHADER caps + runtime. */
        D3DWDDM2_0DDI_D3D11_OPTIONS2_DATA *pCaps =
            (D3DWDDM2_0DDI_D3D11_OPTIONS2_DATA *)pArgs->pData;
        CAP11_HOST("D3D11_OPTIONS2.ConservativeRasterizationTier",
                   pCaps->ConservativeRasterizationTier, OPTIONS2,
                   hc->options2.ConservativeRasterizationTier);
        break;
    }
    case D3DWDDM2_0DDICAPS_D3D11_OPTIONS3: {
        /* Shader-side: the host routes SV_ViewportArrayIndex /
         * SV_RenderTargetArrayIndex written by any pre-rasterizer stage. */
        D3DWDDM2_0DDI_D3D11_OPTIONS3_DATA *pCaps =
            (D3DWDDM2_0DDI_D3D11_OPTIONS3_DATA *)pArgs->pData;
        CAP11_HOST("D3D11_OPTIONS3.VPAndRTArrayIndexFromAnyShaderFeedingRasterizer",
                   pCaps->VPAndRTArrayIndexFromAnyShaderFeedingRasterizer,
                   OPTIONS3, hc->options3.VPAndRTArrayIndexFromAnyShaderFeedingRasterizer);
        break;
    }
    case D3DWDDM2_2DDICAPS_SHADERCACHE: {
        /* Queried by the runtime once the 2.2 DDI is advertised; the case
         * must exist (an unhandled type at a new tier is the historical
         * 0x887a0020 failure shape).  RequestRuntimeShaderCache stays
         * FALSE: shader compilation happens host-side and both backends
         * keep their own caches, so a runtime-managed cache of UMD blobs
         * would cache nothing real.  The session entrypoints in the 2.2
         * device funcs are callable-safe stubs regardless. */
        D3DWDDM2_2DDICAPS_SHADERCACHE_DATA *pCaps =
            (D3DWDDM2_2DDICAPS_SHADERCACHE_DATA *)pArgs->pData;
        CAP11_FIXED("SHADERCACHE.RequestRuntimeShaderCache",
                    pCaps->RequestRuntimeShaderCache, SHADERCACHE,
                    hc->shaderCache.SupportFlags, FALSE,
                    "shaders compile host-side; a runtime cache of UMD blobs caches nothing");
        break;
    }
    default:
        /* Unhandled cap types keep the zero-filled pData set above, i.e.
         * "feature off": D3DWDDM1_3DDICAPS_MARKER (137) and the
         * D3DWDDM2_xDDICAPS_TEXTURE_LAYOUT / _SWIZZLE_PATTERN family
         * (row-major only). */
        break;
    }
}

HRESULT
tritonGetCaps(const struct triton_wa_config *cfg,
              const struct triton_host_caps11 *hc,
              const D3D10_2DDIARG_GETCAPS *pArgs)
{
    if (!pArgs->pData || !pArgs->DataSize) return S_OK;
    ZeroMemory(pArgs->pData, pArgs->DataSize);

    switch (pArgs->Type) {
    case D3D11DDICAPS_THREADING: {
        /* Not a reporting gap: without COMMANDLISTS the runtime emulates
         * deferred contexts in software, but claiming FREETHREADED +
         * COMMANDLISTS needs the UMD to be safe for concurrent creates
         * and to implement driver command lists.  A claim without that is
         * a data race, not a wrong pixel. */
        D3D11DDI_THREADING_CAPS *pCaps = (D3D11DDI_THREADING_CAPS *)pArgs->pData;
        UINT hostBits = 0;
        if (hc->threading.DriverConcurrentCreates) hostBits |= D3D11DDICAPS_FREETHREADED;
        if (hc->threading.DriverCommandLists) hostBits |= D3D11DDICAPS_COMMANDLISTS_BUILD_2;
        CAP11_TODO("THREADING.Caps", pCaps->Caps, THREADING, hostBits, 0,
                   "UMD thread-safety for concurrent creates + driver command lists");
        break;
    }
    case D3DWDDM2_0DDICAPS_MEMORY_ARCHITECTURE: {
        /* The back end's UMA answer.  The API says nothing of cache
         * coherency, so none is promised. */
        D3DWDDM2_0DDI_MEMORY_ARCHITECTURE_CAPS *pCaps =
            (D3DWDDM2_0DDI_MEMORY_ARCHITECTURE_CAPS *)pArgs->pData;
        CAP11_HOST("MEMORY_ARCHITECTURE.UMA", pCaps->UMA, OPTIONS2,
                   hc->options2.UnifiedMemoryArchitecture);
        break;
    }
    case D3DWDDM2_0DDICAPS_GPUVA_CAPS: {
        D3DWDDM2_0DDI_GPUVA_CAPS_DATA *pCaps =
            (D3DWDDM2_0DDI_GPUVA_CAPS_DATA *)pArgs->pData;
        CAP11_HOST("GPUVA.MaxGPUVirtualAddressBitsPerResource",
                   pCaps->MaxGPUVirtualAddressBitsPerResource, GPUVA,
                   hc->gpuva.MaxGPUVirtualAddressBitsPerResource);
        break;
    }
    default:
        tritonGetCapsFromHost(cfg, hc, pArgs->Type, pArgs->pData, pArgs->DataSize);
        break;
    }
    return S_OK;
}
