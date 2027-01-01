/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Translate D3D12 format and multisample support for the runtime's capability
 * queries.
 */

#include "triton_core12.h"
#include "triton_log.h"
#include "triton_host_caps.h"

#include "util/u_atomic.h"

/* Match the D3D11 format rules during device creation. Report only required
 * DDI bits, keep MULTISAMPLE_RENDERTARGET consistent with the quality levels
 * and remove color capabilities from typed depth formats. The runtime
 * cross-checks all three. */

/* Cache format and sample count queries per device to avoid repeated
 * synchronous host calls. */
#define T12_QCACHE_VALID (1ll << 32)

static int64_t
t12_cache_load(int64_t *slot)
{
    return p_atomic_read(slot);
}

/* Cache E_FAIL and E_INVALIDARG as unsupported combinations. A transport
 * failure or device removal leaves the query unanswered. */
static BOOL
t12_host_answered(HRESULT hr)
{
    return SUCCEEDED(hr) || hr == E_FAIL || hr == E_INVALIDARG;
}
static int64_t fmt12_cache[256];
static int64_t msaa12_cache[256][33];

/* D3D12Core rejects device creation with DXGI_ERROR_DRIVER_INTERNAL_ERROR if
 * the driver advertises MSAA render targets or nonzero quality levels for
 * these formats. A host can report nonzero levels even then.
 *
 * Index by DXGI_FORMAT. Recheck bits 13:12 of each 12-byte format record when
 * updating D3D12Core. Include any format marked NEVER in at least one
 * feature-level table. */
static const UINT8 msaa12_never[192] = {
    1, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 1, 1, 1, 0, 0, 0, 1, 0, 0, 0, 0,
    0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 1, 1, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0,
    0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 0, 1, 0, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0,
};

static UINT
t12_msaa_quality(TRITON12_DEVICE_CORE *p, DXGI_FORMAT format, UINT sample_count)
{
    if ((UINT)format < 256u && sample_count <= 32u) {
        const int64_t e = t12_cache_load(&msaa12_cache[format][sample_count]);
        if (e & T12_QCACHE_VALID)
            return (UINT)e;
    }

    /* D3D12Core compares each MSAA-capable format's quality levels with its
     * typeless parent. Report the family's levels for that parent even when
     * the parent itself cannot be a render target. Keep BC*_TYPELESS at zero
     * because no family member supports MSAA. */
    switch (format) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        break;
    default:
        if ((UINT)format < 192u && msaa12_never[format])
            return sample_count == 1 ? 1 : 0;
        break;
    }

    UINT n = 0;
    BOOL from_host = FALSE;
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q;
    q.Format = format;
    q.SampleCount = sample_count;
    q.Flags = D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE;
    q.NumQualityLevels = 0;
    HRESULT hr = ID3D12Device14_CheckFeatureSupport(
        p->device, D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof(q));
    if (SUCCEEDED(hr))
        n = q.NumQualityLevels;
    from_host = t12_host_answered(hr);

    /* Typeless depth parents map to plain host formats with no depth
     * MSAA, so take the typed depth member's answer instead. */
    DXGI_FORMAT typed_depth = DXGI_FORMAT_UNKNOWN;
    switch (format) {
    case DXGI_FORMAT_R32G8X24_TYPELESS: typed_depth = DXGI_FORMAT_D32_FLOAT_S8X24_UINT; break;
    case DXGI_FORMAT_R32_TYPELESS:      typed_depth = DXGI_FORMAT_D32_FLOAT;            break;
    case DXGI_FORMAT_R24G8_TYPELESS:    typed_depth = DXGI_FORMAT_D24_UNORM_S8_UINT;    break;
    case DXGI_FORMAT_R16_TYPELESS:      typed_depth = DXGI_FORMAT_D16_UNORM;            break;
    default: break;
    }
    if (typed_depth != DXGI_FORMAT_UNKNOWN) {
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS qd;
        qd.Format = typed_depth;
        qd.SampleCount = sample_count;
        qd.Flags = D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE;
        qd.NumQualityLevels = 0;
        hr = ID3D12Device14_CheckFeatureSupport(
            p->device, D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &qd, sizeof(qd));
        if (SUCCEEDED(hr) && qd.NumQualityLevels > n)
            n = qd.NumQualityLevels;
        if (!t12_host_answered(hr))
            from_host = FALSE;
    }

    /* Cache zero for an unsupported combination. Retry failed round trips. */
    if (from_host && (UINT)format < 256u && sample_count <= 32u)
        p_atomic_set(&msaa12_cache[format][sample_count],
                              T12_QCACHE_VALID | (int64_t)n);
    return n;
}

VOID APIENTRY t12_get_mip_packing(D3D12DDI_HDEVICE, D3D12DDI_HRESOURCE,
                                    UINT *, UINT *); /* triton_resource_km12.c */

VOID APIENTRY
t12_check_format_support(D3D12DDI_HDEVICE device, DXGI_FORMAT format,
                           UINT *out)
{
    TRITON12_DEVICE_CORE *p = (TRITON12_DEVICE_CORE *)device.pDrvPrivate;
    if (!out)
        return;
    *out = 0;
    if ((UINT)format < 256u) {
        const int64_t e = t12_cache_load(&fmt12_cache[format]);
        if (e & T12_QCACHE_VALID) {
            *out = (UINT)e;
            return;
        }
    }

    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs;
    fs.Format = format;
    fs.Support1 = 0;
    fs.Support2 = 0;
    HRESULT hr = ID3D12Device14_CheckFeatureSupport(
        p->device, D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs));

    UINT caps = 0;
    if (SUCCEEDED(hr)) {
        /* Minimal accepted DDI bit set (see triton_translate_format_support:
         * forwarding the host's broad API-level set produced combinations
         * the runtime rejects; it infers the rest from feature level +
         * options caps). */
        if (fs.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE)
            caps |= D3D12DDI_FORMAT_SUPPORT_SHADER_SAMPLE;
        if (fs.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET)
            caps |= D3D12DDI_FORMAT_SUPPORT_RENDERTARGET;
        if (fs.Support1 & D3D12_FORMAT_SUPPORT1_BLENDABLE)
            caps |= D3D12DDI_FORMAT_SUPPORT_BLENDABLE;
        if (fs.Support1 & D3D12_FORMAT_SUPPORT1_IA_VERTEX_BUFFER)
            caps |= D3D12DDI_FORMAT_SUPPORT_VERTEX_BUFFER;
        if (!(caps & D3D12DDI_FORMAT_SUPPORT_RENDERTARGET))
            caps &= ~(UINT)D3D12DDI_FORMAT_SUPPORT_BLENDABLE;

        /* Bits the runtime grants per format only when the DDI sets them,
         * even though the feature itself is advertised in GetCaps:
         * typed UAV load/store behind TypedUAVLoadAdditionalFormats, and
         * logic ops behind OutputMergerLogicOp.  Left unset they
         * contradict the caps, and an app that consults both picks a
         * path the caps said it would not need. */
        if (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD)
            caps |= D3D12DDI_FORMAT_SUPPORT_UAV_READS;
        if (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)
            caps |= D3D12DDI_FORMAT_SUPPORT_UAV_WRITES;
        if ((caps & D3D12DDI_FORMAT_SUPPORT_RENDERTARGET) &&
            (fs.Support2 & D3D12_FORMAT_SUPPORT2_OUTPUT_MERGER_LOGIC_OP))
            caps |= D3D12DDI_FORMAT_SUPPORT_OUTPUT_MERGER_LOGIC_OP;
        /* ld2dms on a multisampled view, including the X-padded depth
         * read formats, which no other bit here covers. */
        if (fs.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_LOAD)
            caps |= D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD;

        /* Typed depth formats are not shader-sampleable or COLOUR render
         * targets at the DDI level. */
        switch (format) {
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            caps &= ~(UINT)(D3D12DDI_FORMAT_SUPPORT_SHADER_SAMPLE |
                            D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD |
                            D3D12DDI_FORMAT_SUPPORT_RENDERTARGET |
                            D3D12DDI_FORMAT_SUPPORT_BLENDABLE |
                            D3D12DDI_FORMAT_SUPPORT_OUTPUT_MERGER_LOGIC_OP);
            break;
        default:
            break;
        }

        /* MULTISAMPLE_RENDERTARGET must stay exactly consistent with
         * CheckMultisampleQualityLevels or the runtime throws during
         * finalization ("MSAA quality reported to be 0"). */
        if (t12_msaa_quality(p, format, 4) > 0)
            caps |= D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET;
    } else if (format == DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM) {
        /* The only format allowed to carry the NOT_SUPPORTED bit. */
        caps = D3D12DDI_FORMAT_SUPPORT_NOT_SUPPORTED;
    }

    *out = caps;
    /* The host's refusal of a format is an answer and is kept with the
     * rest; a query which failed in the transport is not. */
    if (t12_host_answered(hr) && (UINT)format < 256u)
        p_atomic_set(&fmt12_cache[format],
                              T12_QCACHE_VALID | (int64_t)caps);
}

VOID APIENTRY
t12_check_multisample_quality_levels(D3D12DDI_HDEVICE device,
                                      DXGI_FORMAT format,
                                      UINT sample_count,
                                      D3D12DDI_MULTISAMPLE_QUALITY_LEVEL_FLAGS flags,
                                      UINT *num_quality_levels)
{
    TRITON12_DEVICE_CORE *p = (TRITON12_DEVICE_CORE *)device.pDrvPrivate;
    if (!num_quality_levels)
        return;
    *num_quality_levels = 0;
    if (flags & D3D12DDI_MULTISAMPLE_QUALITY_LEVEL_FLAG_TILED_RESOURCE)
        return; /* no multisampled reserved resources */
    *num_quality_levels = t12_msaa_quality(p, format, sample_count);
}
