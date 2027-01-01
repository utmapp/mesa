/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Cache D3D11 format support and multisample quality. The runtime checks
 * consistency across related formats during device creation.
 */

#include "triton_core.h"
#include "triton_ddi_macros.h"
#include "triton_convert.h"
#include "triton_log.h"
#include "triton_wa.h"

#include "util/macros.h"
#include "util/u_atomic.h"

/* The DDI combines selected bits from FORMAT_SUPPORT and FORMAT_SUPPORT2 with
 * different numeric values. For example, RENDER_TARGET is 0x2 in the DDI and
 * 0x4000 in the API. Translate each bit and leave capabilities without an API
 * equivalent clear. */
/* Use triton_msaa_quality for both the quality query and
 * MULTISAMPLE_RENDERTARGET. During device creation the runtime rejects
 * inconsistent answers with DXGI_ERROR_DRIVER_INTERNAL_ERROR. Renderable
 * views in a typeless family must also agree, even if the backend uses
 * formats with different sample count limits. */
/* Cache format queries to avoid a synchronous call on every DWM composition
 * frame. Publish the result and its validity bit in one interlocked 64-bit
 * operation. Separate stores could expose a stale zero on ARM64, and a plain
 * 64-bit load can tear in a 32-bit driver. Use bit 32 because bit 31 is
 * D3D10_DDI_FORMAT_SUPPORT_NOT_SUPPORTED. */
#define TRITON_CACHE_VALID (1ll << 32)
static int64_t msaa_cache[256][33];
static int64_t msaa_tiled_cache[256][33];
static int64_t fmt_cache[256];

static int64_t triton_cache_load(int64_t *slot)
{
    return p_atomic_read(slot);
}

/* Cache E_FAIL and E_INVALIDARG as unsupported formats. A transport error or
 * device removal says nothing about format support and must remain retryable.
 */
static BOOL triton_host_answered(HRESULT hr)
{
    return SUCCEEDED(hr) || hr == E_FAIL || hr == E_INVALIDARG;
}

/* The host's CheckFormatSupport, asked of the host once per format: four
 * places need its answer while their own caches fill (whether a format can
 * be created, the two MSAA helpers and the DDI's format query).  The
 * host's "unsupported" is kept like any other answer, as E_FAIL; a query
 * which failed in the transport is not kept.  Bit 33 marks the kept
 * E_FAIL. */
#define TRITON_CACHE_REFUSED (1ll << 33)
static int64_t host_fmt_cache[256];

static HRESULT
triton_host_format_support(TRITON_DEVICE_CORE *dev, DXGI_FORMAT format, UINT *support)
{
    *support = 0;
    if ((UINT)format < 256u) {
        const int64_t e = triton_cache_load(&host_fmt_cache[format]);
        if (e & TRITON_CACHE_VALID) {
            if (e & TRITON_CACHE_REFUSED)
                return E_FAIL;
            *support = (UINT)e;
            return S_OK;
        }
    }
    const HRESULT hr = ID3D11Device5_CheckFormatSupport(dev->device, format,
                                                        support);
    if (FAILED(hr))
        *support = 0;
    if (triton_host_answered(hr) && (UINT)format < 256u)
        p_atomic_set(&host_fmt_cache[format],
                              TRITON_CACHE_VALID |
                              (FAILED(hr) ? TRITON_CACHE_REFUSED
                                          : (int64_t)*support));
    return hr;
}

/* Test whether the host supports creating resources in this format. */
BOOL
triton_format_creatable(TRITON_DEVICE_CORE *dev, DXGI_FORMAT format)
{
    if ((UINT)format >= 256u)
        return TRUE;
    UINT s1 = 0;
    const HRESULT hr = triton_host_format_support(dev, format, &s1);
    if (!triton_host_answered(hr))
        return TRUE;
    return SUCCEEDED(hr) && s1 != 0;
}

/* Check the host's render target support for this format. */
BOOL
triton_format_renderable(TRITON_DEVICE_CORE *dev, DXGI_FORMAT format)
{
    if ((UINT)format >= 256u)
        return TRUE;
    UINT s1 = 0;
    const HRESULT hr = triton_host_format_support(dev, format, &s1);
    if (!triton_host_answered(hr))
        return TRUE;
    return SUCCEEDED(hr) && (s1 & D3D11_FORMAT_SUPPORT_RENDER_TARGET);
}

/* Every DXGI typeless format family: the typeless parent together with all
 * its typed view formats (depth, colour, integer, sRGB).  MSAA is a
 * resource-allocation property shared by the whole family, but each host
 * backend maps the members to DIFFERENT underlying formats with independent
 * MSAA support -- DXVK maps them to different VkFormats (framebufferColor vs
 * framebufferIntegerColor vs framebufferDepth sample counts), and DXMT maps a
 * TYPELESS parent to *Uint (no MSAA on Apple GPUs) while the FLOAT view maps
 * to *Float (MSAA).  Column 0 of every row is the typeless parent, which
 * triton_msaa_quality and triton_check_format_support treat as the row's parent.
 * Rows shorter than the width are zero-filled by C, and DXGI_FORMAT_UNKNOWN
 * (0) terminates each row. */
static const DXGI_FORMAT msaa_groups[][7] = {
    { DXGI_FORMAT_R32G32B32A32_TYPELESS, DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32G32B32A32_SINT },
    { DXGI_FORMAT_R32G32B32_TYPELESS, DXGI_FORMAT_R32G32B32_FLOAT, DXGI_FORMAT_R32G32B32_UINT, DXGI_FORMAT_R32G32B32_SINT },
    { DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_UINT, DXGI_FORMAT_R16G16B16A16_SNORM, DXGI_FORMAT_R16G16B16A16_SINT },
    { DXGI_FORMAT_R32G32_TYPELESS, DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_R32G32_SINT },
    { DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, DXGI_FORMAT_X32_TYPELESS_G8X24_UINT },
    { DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UINT, DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM },
    { DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R8G8B8A8_SINT },
    { DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_UNORM, DXGI_FORMAT_R16G16_UINT, DXGI_FORMAT_R16G16_SNORM, DXGI_FORMAT_R16G16_SINT },
    { DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_SINT },
    { DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, DXGI_FORMAT_X24_TYPELESS_G8_UINT },
    { DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_UINT, DXGI_FORMAT_R8G8_SNORM, DXGI_FORMAT_R8G8_SINT },
    { DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_D16_UNORM, DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R16_SNORM, DXGI_FORMAT_R16_SINT },
    { DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UINT, DXGI_FORMAT_R8_SNORM, DXGI_FORMAT_R8_SINT },
    { DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM_SRGB },
    { DXGI_FORMAT_BC2_TYPELESS, DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC2_UNORM_SRGB },
    { DXGI_FORMAT_BC3_TYPELESS, DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC3_UNORM_SRGB },
    { DXGI_FORMAT_BC4_TYPELESS, DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_SNORM },
    { DXGI_FORMAT_BC5_TYPELESS, DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_BC5_SNORM },
    { DXGI_FORMAT_B8G8R8A8_TYPELESS, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB },
    { DXGI_FORMAT_B8G8R8X8_TYPELESS, DXGI_FORMAT_B8G8R8X8_UNORM, DXGI_FORMAT_B8G8R8X8_UNORM_SRGB },
    { DXGI_FORMAT_BC6H_TYPELESS, DXGI_FORMAT_BC6H_UF16, DXGI_FORMAT_BC6H_SF16 },
    { DXGI_FORMAT_BC7_TYPELESS, DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_UNORM_SRGB },
};

/* Locate the family row containing format, or NULL for a standalone format
 * (R11G11B10_FLOAT, A8_UNORM, packed/video) that has no typeless family and
 * thus no parent<->child constraint. */
static const DXGI_FORMAT *triton_msaa_group(DXGI_FORMAT format)
{
    if (format == DXGI_FORMAT_UNKNOWN)
        return NULL;
    for (unsigned i = 0; i < ARRAY_SIZE(msaa_groups); i++)
        for (unsigned j = 0; j < 7 && msaa_groups[i][j] != DXGI_FORMAT_UNKNOWN; j++)
            if (msaa_groups[i][j] == format)
                return msaa_groups[i];
    return NULL;
}

/* Whether format is a typeless parent, which can be the format of a
 * resource but of no render target view. */
BOOL
triton_format_typeless(DXGI_FORMAT format)
{
    const DXGI_FORMAT *group = triton_msaa_group(format);
    return group && group[0] == format;
}

/* The X-padded depth-read / stencil-read view formats of the R32G8X24 and
 * R24G8 families are shader-resource-only: you create the MSAA depth resource
 * through the typeless / typed-depth member and only READ it through these, so
 * they are never MSAA targets and must report 0. */
static BOOL triton_msaa_read_only_depth_view(DXGI_FORMAT format)
{
    switch (format) {
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
    case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
    case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        return TRUE;
    default:
        return FALSE;
    }
}

/* Compute the maximum from typed render targets. Typeless parents inherit the
 * result but cannot contribute to it. Read-only depth views never count as
 * targets. */
static BOOL triton_msaa_forbidden(DXGI_FORMAT format)
{
    /* R10G10B10_XR_BIAS_A2_UNORM is in the R10G10B10A2 cast set
     * (D3DFCS_R10G10B10A2), so it is a member of the family, but it cannot be
     * a render target. */
    return triton_format_typeless(format) || triton_msaa_read_only_depth_view(format) ||
           format == DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM;
}

/* Check renderability before using native MSAA quality. DXMT can report
 * device-wide sample counts for formats it cannot render to. */
static UINT triton_native_msaa_quality(TRITON_DEVICE_CORE *dev, DXGI_FORMAT format,
                                       UINT sample_count, BOOL *answered)
{
    UINT support = 0;
    UINT quality = 0;
    HRESULT hr = triton_host_format_support(dev, format, &support);
    if (!triton_host_answered(hr))
        *answered = FALSE;
    if (FAILED(hr) || !(support & D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET))
        return 0;
    hr = ID3D11Device5_CheckMultisampleQualityLevels(dev->device, format,
                                                     sample_count, &quality);
    if (!triton_host_answered(hr))
        *answered = FALSE;
    return SUCCEEDED(hr) ? quality : 0;
}

/* Include color and depth-stencil targets in the family comparison. Read-only
 * views are exempt. */
static BOOL triton_host_render_targetable(TRITON_DEVICE_CORE *dev, DXGI_FORMAT format,
                                          BOOL *answered)
{
    UINT support = 0;
    HRESULT hr = triton_host_format_support(dev, format, &support);
    if (!triton_host_answered(hr))
        *answered = FALSE;
    if (FAILED(hr))
        return FALSE;
    return (support & (D3D11_FORMAT_SUPPORT_RENDER_TARGET |
                       D3D11_FORMAT_SUPPORT_DEPTH_STENCIL)) != 0;
}

static UINT triton_msaa_quality(TRITON_DEVICE_CORE *dev, DXGI_FORMAT format,
                                UINT sample_count, BOOL *answered)
{
    if ((UINT)format < 256u && sample_count <= 32u) {
        const int64_t e = triton_cache_load(&msaa_cache[format][sample_count]);
        if (e & TRITON_CACHE_VALID)
            return (UINT)e;
    }

    /* Required DDI edge cases, independent of format capability. */
    if (sample_count == 1)
        return 1;
    if (sample_count == 0 || sample_count > 32)
        return 0;

    const DXGI_FORMAT *group = triton_msaa_group(format);
    if (group) {
        /* Use the maximum quality across typed targets. DXMT can multisample
         * R32G32B32A32_FLOAT even though Metal cannot multisample its integer
         * sibling. */
        UINT fam_max = 0;
        for (unsigned j = 0; j < 7 && group[j] != DXGI_FORMAT_UNKNOWN; j++) {
            if (triton_msaa_forbidden(group[j]))
                continue;
            UINT m = triton_native_msaa_quality(dev, group[j], sample_count, answered);
            if (m > fam_max)
                fam_max = m;
        }
        /* The typeless parent inherits the family maximum. Keep non-target
         * and read-only depth views at zero. With lift-msaa-family, raise all
         * typed targets to the maximum so an integer view cannot disable MSAA
         * on the entire family. Otherwise report native quality. */
        const BOOL lift = triton_wa_lifts_msaa_family(&dev->wa);
        UINT vals[7] = { 0 };
        for (unsigned j = 0; j < 7 && group[j] != DXGI_FORMAT_UNKNOWN; j++) {
            if (triton_msaa_read_only_depth_view(group[j]))
                vals[j] = 0;
            else if (j == 0)
                vals[j] = fam_max;
            else if (triton_host_render_targetable(dev, group[j], answered))
                vals[j] = lift ? fam_max
                               : triton_native_msaa_quality(dev, group[j], sample_count,
                                                            answered);
        }
        if (*answered)
            for (unsigned j = 0; j < 7 && group[j] != DXGI_FORMAT_UNKNOWN; j++)
                if ((UINT)group[j] < 256u)
                    p_atomic_set(&msaa_cache[group[j]][sample_count],
                                          TRITON_CACHE_VALID | (int64_t)vals[j]);
        /* Recompute for formats beyond the cache's 256 entries as well. */
        if (triton_msaa_read_only_depth_view(format))    return 0;
        if (format == group[0])                          return fam_max;
        if (triton_host_render_targetable(dev, format, answered))
            return lift ? fam_max
                        : triton_native_msaa_quality(dev, format, sample_count, answered);
        return 0;
    }

    /* Standalone formats use native quality. */
    UINT n = triton_native_msaa_quality(dev, format, sample_count, answered);
    if (*answered && (UINT)format < 256u && sample_count <= 32u)
        p_atomic_set(&msaa_cache[format][sample_count],
                              TRITON_CACHE_VALID | (int64_t)n);
    return n;
}

/* Read-only depth views cannot be render targets but must support
 * MULTISAMPLE_LOAD whenever the underlying family supports MSAA. */
static UINT triton_msaa_family_quality(TRITON_DEVICE_CORE *dev, DXGI_FORMAT format,
                                       UINT sample_count, BOOL *answered)
{
    const DXGI_FORMAT *group = triton_msaa_group(format);
    if (!group)
        return triton_native_msaa_quality(dev, format, sample_count, answered);
    UINT fam_max = 0;
    for (unsigned j = 0; j < 7 && group[j] != DXGI_FORMAT_UNKNOWN; j++) {
        if (triton_msaa_forbidden(group[j]))
            continue;
        UINT m = triton_native_msaa_quality(dev, group[j], sample_count, answered);
        if (m > fam_max)
            fam_max = m;
    }
    return fam_max;
}

/* Translate matching support bits here. Derive MULTISAMPLE_RENDERTARGET from
 * the quality query below. Keep UAV_READS consistent with
 * TYPED_UAV_LOAD_ADDITIONAL_FORMATS in triton_get_caps. */
static UINT triton_translate_format_support(UINT s1, UINT s2)
{
    UINT caps, caps2;
    CONVERT_DISPATCH(FORMAT_SUPPORT, D3D11, D3D10_DDI, &s1, &caps);
    CONVERT_DISPATCH(FORMAT_SUPPORT2, D3D11, D3D10_DDI, &s2, &caps2);
    caps |= caps2;

    /* BLENDABLE requires a colour RENDERTARGET, so drop it when RENDERTARGET
     * is absent. */
    if (!(caps & D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET))
        caps &= ~(UINT)D3D10_DDI_FORMAT_SUPPORT_BLENDABLE;
    return caps;
}

void APIENTRY
triton_check_format_support(D3D10DDI_HDEVICE device, DXGI_FORMAT format, UINT *out)
{
    TRITON_DEVICE_CORE *dev = (TRITON_DEVICE_CORE *)device.pDrvPrivate;
    if (!out) return;
    *out = 0;
    if ((UINT)format < 256u) {
        const int64_t e = triton_cache_load(&fmt_cache[format]);
        if (e & TRITON_CACHE_VALID) { *out = (UINT)e; return; }
    }
    const DXGI_FORMAT *family = triton_msaa_group(format);
    const BOOL parent = family && family[0] == format;
    UINT s1 = 0;
    HRESULT cfs_hr = triton_host_format_support(dev, format, &s1);
    if (FAILED(cfs_hr)) {
        /* E_FAIL for an unsupported format is normal; anything else during
         * device finalization is a transport/host failure worth seeing. */
        TR_LOG_HOT("CheckFormatSupport fmt=%u: host CFS failed 0x%08lx",
               (UINT)format, (unsigned long)cfs_hr);
        /* Even an unsupported typeless parent must agree with its family's
         * MSAA results. */
        if (!parent || !triton_host_answered(cfs_hr)) {
            /* Cache negative results too. The runtime can query unsupported
             * formats repeatedly. */
            if (triton_host_answered(cfs_hr) && (UINT)format < 256u)
                p_atomic_set(&fmt_cache[format], TRITON_CACHE_VALID);
            return;
        }
        s1 = 0;
    }
    /* FORMAT_SUPPORT2 carries the typed UAV load/store and OM logic-op
     * per-format claims, translated above. */
    BOOL answered = TRUE;
    UINT s2 = 0;
    D3D11_FEATURE_DATA_FORMAT_SUPPORT2 fs2 = { format, 0 };
    HRESULT fs2_hr = ID3D11Device5_CheckFeatureSupport(dev->device,
            D3D11_FEATURE_FORMAT_SUPPORT2, &fs2, sizeof(fs2));
    if (SUCCEEDED(fs2_hr))
        s2 = fs2.OutFormatSupport2;
    else if (!triton_host_answered(fs2_hr))
        answered = FALSE;
    *out = triton_translate_format_support(s1, s2);

    /* Derive the typeless parent's capabilities from its typed targets. A
     * direct host query can omit MSAA because applications render through
     * typed views. */
    BOOL family_targetable = FALSE;
    if (parent) {
        for (unsigned j = 1; j < 7 && family[j] != DXGI_FORMAT_UNKNOWN; j++) {
            if (triton_msaa_read_only_depth_view(family[j]))
                continue;
            UINT m = 0;
            triton_check_format_support(device, family[j], &m);
            if (m & (D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET |
                     D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET))
                family_targetable = TRUE;
            *out |= m & ~(UINT)(D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET |
                                D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD);
        }
    }

    /* Use the same normalized quality as CheckMultisampleQualityLevels.
     * Feature level 10.1 and later require the 4x query. */
    if (triton_msaa_quality(dev, format, 4, &answered) > 0)
        *out |= D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET;
    else
        *out &= ~(UINT)D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET;

    /* Require color or depth-stencil target support. A mask containing only
     * MULTISAMPLE_RENDERTARGET causes device creation to fail with
     * DXGI_ERROR_DRIVER_INTERNAL_ERROR. Check standalone formats here because
     * they skip family validation. */
    {
        const BOOL msaa_targetable =
            (*out & D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET) ||
            (s1 & D3D11_FORMAT_SUPPORT_DEPTH_STENCIL) || family_targetable;
        if (!msaa_targetable)
            *out &= ~(UINT)D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET;
    }

    /* WDDM 2.x validates depth families using format bits alone. Advertise
     * MULTISAMPLE_LOAD on MSAA targets and their read-only depth views even
     * though the views cannot serve as targets. */
    if (*out & D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET)
        *out |= D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD;
    else if (triton_msaa_read_only_depth_view(format) &&
             triton_msaa_family_quality(dev, format, 4, &answered) > 0)
        *out |= D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD;

    TR_LOG_HOT("CheckFormatSupport fmt=%u -> ddi=0x%08x (host s1=0x%08x s2=0x%08x)",
           (UINT)format, *out, s1, s2);
    if (answered && (UINT)format < 256u)
        p_atomic_set(&fmt_cache[format],
                              TRITON_CACHE_VALID | (int64_t)*out);
}

static void APIENTRY
triton_check_multisample_quality_levels_impl(D3D10DDI_HDEVICE device, DXGI_FORMAT format,
                                    UINT sample_count, UINT *num_quality_levels)
{
    TRITON_DEVICE_CORE *dev = (TRITON_DEVICE_CORE *)device.pDrvPrivate;
    if (!num_quality_levels) return;
    /* Check the cached support mask even for one sample. D3DMetal can report
     * nonzero quality for unsupported R10G10B10_XR_BIAS_A2_UNORM, which the
     * runtime rejects. Zero samples always gives zero quality. */
    UINT support = 0;
    triton_check_format_support(device, format, &support);
    if (!(support & D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET))
        *num_quality_levels = (sample_count == 1 && support) ? 1 : 0;
    else {
        BOOL answered = TRUE;
        *num_quality_levels = triton_msaa_quality(dev, format, sample_count, &answered);
    }
    TR_LOG_HOT("CheckMSQL fmt=%u samples=%u -> q=%u",
           (UINT)format, sample_count, *num_quality_levels);
}

void APIENTRY
triton_check_multisample_quality_levels(D3D10DDI_HDEVICE device, DXGI_FORMAT format,
                                        UINT sample_count, UINT flags,
                                        UINT *num_quality_levels)
{
    TRITON_DEVICE_CORE *dev = (TRITON_DEVICE_CORE *)device.pDrvPrivate;
    if (!num_quality_levels) return;
    /* Use the normalized legacy query when flags are zero. Only the tiled
     * resource variant needs Device3. */
    if (flags == 0) {
        triton_check_multisample_quality_levels_impl(device, format, sample_count, num_quality_levels);
        return;
    }
    /* Cache one answer per format and sample count. */
    const BOOL cacheable =
        flags == D3D11_CHECK_MULTISAMPLE_QUALITY_LEVELS_TILED_RESOURCE &&
        (UINT)format < 256u && sample_count <= 32u;
    if (cacheable) {
        const int64_t e = triton_cache_load(&msaa_tiled_cache[format][sample_count]);
        if (e & TRITON_CACHE_VALID) {
            *num_quality_levels = (UINT)e;
            return;
        }
    }
    UINT n = 0;
    HRESULT hr = ID3D11Device5_CheckMultisampleQualityLevels1(
        dev->device, format, sample_count, flags, &n);
    if (FAILED(hr))
        n = 0;
    *num_quality_levels = n;
    if (cacheable && triton_host_answered(hr))
        p_atomic_set(&msaa_tiled_cache[format][sample_count],
                              TRITON_CACHE_VALID | (int64_t)n);
}
