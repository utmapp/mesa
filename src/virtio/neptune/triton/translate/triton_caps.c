/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Translate host D3D11 capabilities for adapter queries. Record why each
 * reported value differs from the host.
 */

#include "triton_core.h"
#include "triton_log.h"
#include "triton_host_caps.h"
#include "triton_wa_config.h"

void
triton_get_caps_from_host(const struct triton_wa_config *cfg,
                          const struct triton_host_caps11 *hc, D3D10_2DDICAPS_TYPE type,
                          void *data, UINT data_size)
{
    const struct { D3D10_2DDICAPS_TYPE type; void *data; UINT data_size; } request =
        { type, data, data_size }, *args = &request;

    switch (args->type) {
    case D3D11DDICAPS_SHADER: {
        /* The 0x10/0x20/0x40 bits are what back the runtime's OPTIONS2
         * PSSpecifiedStencilRef / TypedUAVLoadAdditionalFormats / ROVs
         * answers (OPTIONS2 at DDI level carries only the conservative-
         * rasterization tier).  The typed-UAV-load claim is backed per
         * format by UAV_READS in triton_translate_format_support -- keep the
         * two in sync. */
        D3D11DDI_SHADER_CAPS *caps = (D3D11DDI_SHADER_CAPS *)args->data;
        BOOL b;
#define SHADER_BIT(name, bit, hv, flag)                                       \
        do {                                                                   \
            b = FALSE;                                                         \
            CAP11_HOST(name, b, bit, hv);                                      \
            if (b) caps->Caps |= (flag);                                       \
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
        D3D11_1DDI_D3D11_OPTIONS_DATA *caps = (D3D11_1DDI_D3D11_OPTIONS_DATA *)args->data;
        /* Required for the 11.1 pipeline level; the host backs it. */
        CAP11_HOST("D3D11_OPTIONS.OutputMergerLogicOp", caps->OutputMergerLogicOp,
                   OPTIONS, hc->options.OutputMergerLogicOp);
        CAP11_FIXED("D3D11_OPTIONS.AssignDebugBinarySupport",
                    caps->AssignDebugBinarySupport, OPTIONS, 0, FALSE,
                    "no debug-binary DDI");
        break;
    }
    case D3D11_1DDICAPS_ARCHITECTURE_INFO: {
        /* Report FALSE even on tile-based hosts. Enabling tile-deferred paths
         * in Direct2D, DWM and XAML can leave Explorer and Start without text
         * or title bars. Use the D3D11 DDI structure defined in d3d10umddi.h.
         */
        D3D11_1DDI_ARCHITECTURE_INFO_DATA *caps =
            (D3D11_1DDI_ARCHITECTURE_INFO_DATA *)args->data;
        CAP11_TODO("ARCHITECTURE_INFO.TileBasedDeferredRenderer",
                   caps->TileBasedDeferredRenderer, ARCH,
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
        D3D11_DDI_SHADER_MIN_PRECISION_SUPPORT_DATA *caps =
            (D3D11_DDI_SHADER_MIN_PRECISION_SUPPORT_DATA *)args->data;
        CAP11_HOST("SHADER_MIN_PRECISION.PixelShader", caps->PixelShaderMinPrecision,
                   MINPREC, hc->min_prec.PixelShaderMinPrecision);
        CAP11_HOST("SHADER_MIN_PRECISION.AllOtherStages", caps->AllOtherStagesMinPrecision,
                   MINPREC, hc->min_prec.AllOtherShaderStagesMinPrecision);
        break;
    }
    case D3D11DDICAPS_3DPIPELINESUPPORT: {
        D3D11DDI_3DPIPELINESUPPORT_CAPS *caps = (D3D11DDI_3DPIPELINESUPPORT_CAPS *)args->data;
        /* Report every feature level from 10.0 through the highest supported
         * level, capped at 11.1. The runtime rejects masks that omit lower
         * levels. Without forced sample support or emulation the maximum is
         * 11.0. */
        UINT host_fl = (UINT)hc->feature_level;
        UINT top = 0;
        TRITON_CAP_HOST("d3d11", "3DPIPELINESUPPORT.HighestFeatureLevel", top,
                        hc->probed,
                        host_fl > (UINT)D3D_FEATURE_LEVEL_11_1 ? (UINT)D3D_FEATURE_LEVEL_11_1 : host_fl);
        caps->Caps = D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_0);
        if (top >= (UINT)D3D_FEATURE_LEVEL_10_1)
            caps->Caps |= D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_1);
        if (top >= (UINT)D3D_FEATURE_LEVEL_11_0)
            caps->Caps |= D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_11_0);
        if (top >= (UINT)D3D_FEATURE_LEVEL_11_1)
            caps->Caps |= D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11_1DDI_3DPIPELINELEVEL_11_1);
        break;
    }
    case D3DWDDM1_3DDICAPS_D3D11_OPTIONS1: {
        /* Leave tiled resources disabled because the WDDM 1.3 tile mapping
         * callbacks are stubs. Convert the host's ordinal tier to the DDI's
         * cumulative bitmask for diagnostics. */
        D3DWDDM1_3DDI_D3D11_OPTIONS_DATA1 *caps =
            (D3DWDDM1_3DDI_D3D11_OPTIONS_DATA1 *)args->data;
        CAP11_TODO("D3D11_OPTIONS1.TiledResourcesSupportFlags",
                   caps->TiledResourcesSupportFlags, OPTIONS2,
                   (1u << hc->options2.TiledResourcesTier) - 1, 0,
                   "tiled resources not wired (MISC_TILED/TILE_POOL dropped at create, tile DDIs stubbed)");
        break;
    }
    case D3DWDDM2_0DDICAPS_D3D11_OPTIONS2: {
        /* Only the conservative-rasterization tier lives at DDI level;
         * the rest of the API OPTIONS2 struct is SHADER caps + runtime. */
        D3DWDDM2_0DDI_D3D11_OPTIONS2_DATA *caps =
            (D3DWDDM2_0DDI_D3D11_OPTIONS2_DATA *)args->data;
        CAP11_HOST("D3D11_OPTIONS2.ConservativeRasterizationTier",
                   caps->ConservativeRasterizationTier, OPTIONS2,
                   hc->options2.ConservativeRasterizationTier);
        break;
    }
    case D3DWDDM2_0DDICAPS_D3D11_OPTIONS3: {
        /* Shader-side: the host routes SV_ViewportArrayIndex /
         * SV_RenderTargetArrayIndex written by any pre-rasterizer stage. */
        D3DWDDM2_0DDI_D3D11_OPTIONS3_DATA *caps =
            (D3DWDDM2_0DDI_D3D11_OPTIONS3_DATA *)args->data;
        CAP11_HOST("D3D11_OPTIONS3.VPAndRTArrayIndexFromAnyShaderFeedingRasterizer",
                   caps->VPAndRTArrayIndexFromAnyShaderFeedingRasterizer,
                   OPTIONS3, hc->options3.VPAndRTArrayIndexFromAnyShaderFeedingRasterizer);
        break;
    }
    case D3DWDDM2_2DDICAPS_SHADERCACHE: {
        /* WDDM 2.2 requires an answer to this query. Leave
         * RequestRuntimeShaderCache clear because the host compiles and
         * caches shaders. */
        D3DWDDM2_2DDICAPS_SHADERCACHE_DATA *caps =
            (D3DWDDM2_2DDICAPS_SHADERCACHE_DATA *)args->data;
        CAP11_FIXED("SHADERCACHE.RequestRuntimeShaderCache",
                    caps->RequestRuntimeShaderCache, SHADERCACHE,
                    hc->shader_cache.SupportFlags, FALSE,
                    "shaders compile host-side; a runtime cache of UMD blobs caches nothing");
        break;
    }
    default:
        /* Unhandled cap types keep the zero-filled data set above, i.e.
         * "feature off": D3DWDDM1_3DDICAPS_MARKER (137) and the
         * D3DWDDM2_xDDICAPS_TEXTURE_LAYOUT / _SWIZZLE_PATTERN family
         * (row-major only). */
        break;
    }
}

HRESULT
triton_get_caps(const struct triton_wa_config *cfg,
                const struct triton_host_caps11 *hc,
                const D3D10_2DDIARG_GETCAPS *args)
{
    if (!args->pData || !args->DataSize) return S_OK;
    memset(args->pData, 0, args->DataSize);

    switch (args->Type) {
    case D3D11DDICAPS_THREADING: {
        /* Not a reporting gap: without COMMANDLISTS the runtime emulates
         * deferred contexts in software, but claiming FREETHREADED +
         * COMMANDLISTS needs the UMD to be safe for concurrent creates
         * and to implement driver command lists.  A claim without that is
         * a data race, not a wrong pixel. */
        D3D11DDI_THREADING_CAPS *caps = (D3D11DDI_THREADING_CAPS *)args->pData;
        UINT host_bits = 0;
        if (hc->threading.DriverConcurrentCreates) host_bits |= D3D11DDICAPS_FREETHREADED;
        if (hc->threading.DriverCommandLists) host_bits |= D3D11DDICAPS_COMMANDLISTS_BUILD_2;
        CAP11_TODO("THREADING.Caps", caps->Caps, THREADING, host_bits, 0,
                   "UMD thread-safety for concurrent creates + driver command lists");
        break;
    }
    case D3DWDDM2_0DDICAPS_MEMORY_ARCHITECTURE: {
        /* Forward UMA support without inferring cache coherency. */
        D3DWDDM2_0DDI_MEMORY_ARCHITECTURE_CAPS *caps =
            (D3DWDDM2_0DDI_MEMORY_ARCHITECTURE_CAPS *)args->pData;
        CAP11_HOST("MEMORY_ARCHITECTURE.UMA", caps->UMA, OPTIONS2,
                   hc->options2.UnifiedMemoryArchitecture);
        break;
    }
    case D3DWDDM2_0DDICAPS_GPUVA_CAPS: {
        D3DWDDM2_0DDI_GPUVA_CAPS_DATA *caps =
            (D3DWDDM2_0DDI_GPUVA_CAPS_DATA *)args->pData;
        CAP11_HOST("GPUVA.MaxGPUVirtualAddressBitsPerResource",
                   caps->MaxGPUVirtualAddressBitsPerResource, GPUVA,
                   hc->gpuva.MaxGPUVirtualAddressBitsPerResource);
        break;
    }
    default:
        triton_get_caps_from_host(cfg, hc, args->Type, args->pData, args->DataSize);
        break;
    }
    return S_OK;
}
