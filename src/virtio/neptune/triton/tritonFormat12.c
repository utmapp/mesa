/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * What the host can do with a format, as the D3D12 runtime is told: format
 * support and multisample quality levels, cached, and made consistent with
 * each other the way the runtime checks them when it finalizes a device.
 */

#include "triton12.h"
#include "triton_log.h"
#include "tritonCallbacks.h"
#include "tritonSharedBridge.h"
#include "tritonHostCaps.h"
#include "tritonNeptuneKm.h"
#include "npt_env.h"

/* ---------- device core (table type 0) ----------
 *
 * Format and multisample answers forward to the inner device and then
 * obey the same three rules as the D3D11 path in tritonQuery.c: report
 * the minimal DDI bit set, keep MULTISAMPLE_RENDERTARGET exactly
 * consistent with the quality-level query, and strip colour caps from
 * typed depth formats.  The runtime cross-checks all three during
 * device finalization. */

/* Cap-query results are constant per host device but re-queried at
 * arbitrary frequency, and each query is a synchronous host round trip;
 * answer re-queries from a local cache (same rationale as the D3D11
 * caches in tritonQuery.c).
 *
 * Validity lives in bit 32 of a single 64-bit entry so a reader
 * observes value and validity through one aligned load.  Split
 * valid/value arrays would need the publish's two stores ordered
 * against the read's two loads: on ARM64 the validity store may become
 * visible first and hand back a zero mask, which the runtime then
 * latches.  The D3D11 caches keep validity in bit 31 of a 32-bit entry
 * instead, but the D3D12 value half must carry
 * D3D12DDI_FORMAT_SUPPORT_NOT_SUPPORTED (0x80000000), so bit 31 is not
 * free here. */
#define T12_QCACHE_VALID (1ll << 32)

/* Whether a host query's result is the host's answer.  E_FAIL and
 * E_INVALIDARG are how the API reports an unsupported format or sample
 * count, and the runtime asks for such a one again and again; anything
 * else (device removed, transport failure) is no answer, and a zero cached
 * from it would outlive the failure. */
static BOOL
t12HostAnswered(HRESULT hr)
{
    return SUCCEEDED(hr) || hr == E_FAIL || hr == E_INVALIDARG;
}
static volatile LONG64 s_fmt12Cache[256];
static volatile LONG64 s_msaa12Cache[256][33];

/* Formats whose MSAA-rendertarget class is NEVER in the runtime's own
 * static format table, indexed by DXGI_FORMAT.  The finalization
 * cast-set walk throws DXGI_ERROR_DRIVER_INTERNAL_ERROR -- usually with
 * no journal string -- whenever a driver claims the
 * MULTISAMPLE_RENDERTARGET bit or a nonzero quality ladder on one of
 * them, and the host does report quality levels for several, so its
 * answer has to be gated here.
 *
 * Mirrored from D3D12Core's per-feature-level format tables (bits 13:12
 * of each 12-byte record; NEVER in any one table counts), so it must be
 * rechecked when the target runtime version moves. */
static const UINT8 s_msaa12Never[192] = {
    1, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 1, 1, 1, 0, 0, 0, 1, 0, 0, 0, 0,
    0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 1, 1, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0,
    0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 0, 1, 0, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0,
};

static UINT
t12MsaaQuality(PTRITON12_DEVICE p, DXGI_FORMAT Format, UINT SampleCount)
{
    if ((UINT)Format < 256u && SampleCount <= 32u) {
        const LONG64 e = s_msaa12Cache[Format][SampleCount];
        if (e & T12_QCACHE_VALID)
            return (UINT)e;
    }

    /* Gate by the runtime's static NEVER-MSAA class (s_msaa12Never above),
     * EXCEPT the typeless family parents: the cast-set walk uses the
     * TYPELESS format as the root whose quality ladder every claiming
     * member must match ("MSAA quality for parent != child" throws when a
     * gated root answers 0 while R32G32B32A32_FLOAT answers 1 -- seen the
     * moment the gate covered fmt 1).  Typeless parents of MSAA-capable
     * families must therefore answer the FAMILY ladder (the host answers
     * typeless queries family-consistently; depth-typeless lifts below).
     * BC*_TYPELESS stay gated: their whole family is NEVER, so a zero
     * root and zero members stay consistent. */
    switch (Format) {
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
        if ((UINT)Format < 192u && s_msaa12Never[Format])
            return SampleCount == 1 ? 1 : 0;
        break;
    }

    UINT n = 0;
    BOOL fromHost = FALSE;
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q;
    q.Format = Format;
    q.SampleCount = SampleCount;
    q.Flags = D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE;
    q.NumQualityLevels = 0;
    HRESULT hr = ID3D12Device14_CheckFeatureSupport(
        p->core.pDev, D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof(q));
    if (SUCCEEDED(hr))
        n = q.NumQualityLevels;
    fromHost = t12HostAnswered(hr);

    /* Typeless depth parents map to plain host formats with no depth
     * MSAA, so take the typed depth member's answer instead. */
    DXGI_FORMAT typedDepth = DXGI_FORMAT_UNKNOWN;
    switch (Format) {
    case DXGI_FORMAT_R32G8X24_TYPELESS: typedDepth = DXGI_FORMAT_D32_FLOAT_S8X24_UINT; break;
    case DXGI_FORMAT_R32_TYPELESS:      typedDepth = DXGI_FORMAT_D32_FLOAT;            break;
    case DXGI_FORMAT_R24G8_TYPELESS:    typedDepth = DXGI_FORMAT_D24_UNORM_S8_UINT;    break;
    case DXGI_FORMAT_R16_TYPELESS:      typedDepth = DXGI_FORMAT_D16_UNORM;            break;
    default: break;
    }
    if (typedDepth != DXGI_FORMAT_UNKNOWN) {
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS qd;
        qd.Format = typedDepth;
        qd.SampleCount = SampleCount;
        qd.Flags = D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE;
        qd.NumQualityLevels = 0;
        hr = ID3D12Device14_CheckFeatureSupport(
            p->core.pDev, D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &qd, sizeof(qd));
        if (SUCCEEDED(hr) && qd.NumQualityLevels > n)
            n = qd.NumQualityLevels;
        if (!t12HostAnswered(hr))
            fromHost = FALSE;
    }

    /* The host's refusal is an answer, kept as zero; a round trip which
     * failed is not (t12HostAnswered). */
    if (fromHost && (UINT)Format < 256u && SampleCount <= 32u)
        InterlockedExchange64(&s_msaa12Cache[Format][SampleCount],
                              T12_QCACHE_VALID | (LONG64)n);
    return n;
}

VOID APIENTRY triton12GetMipPacking(D3D12DDI_HDEVICE, D3D12DDI_HRESOURCE,
                                    UINT *, UINT *); /* tritonResource12.c */

VOID APIENTRY
triton12CheckFormatSupport(D3D12DDI_HDEVICE hDevice, DXGI_FORMAT Format,
                           UINT *pOut)
{
    PTRITON12_DEVICE p = (PTRITON12_DEVICE)hDevice.pDrvPrivate;
    if (!pOut)
        return;
    *pOut = 0;
    if ((UINT)Format < 256u) {
        const LONG64 e = s_fmt12Cache[Format];
        if (e & T12_QCACHE_VALID) {
            *pOut = (UINT)e;
            return;
        }
    }

    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs;
    fs.Format = Format;
    fs.Support1 = 0;
    fs.Support2 = 0;
    HRESULT hr = ID3D12Device14_CheckFeatureSupport(
        p->core.pDev, D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs));

    UINT caps = 0;
    if (SUCCEEDED(hr)) {
        /* Minimal accepted DDI bit set (see tritonTranslateFormatSupport:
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
        switch (Format) {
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
        if (t12MsaaQuality(p, Format, 4) > 0)
            caps |= D3D12DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET;
    } else if (Format == DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM) {
        /* The only format allowed to carry the NOT_SUPPORTED bit. */
        caps = D3D12DDI_FORMAT_SUPPORT_NOT_SUPPORTED;
    }

    *pOut = caps;
    /* The host's refusal of a format is an answer and is kept with the
     * rest; a query which failed in the transport is not. */
    if (t12HostAnswered(hr) && (UINT)Format < 256u)
        InterlockedExchange64(&s_fmt12Cache[Format],
                              T12_QCACHE_VALID | (LONG64)caps);
}

VOID APIENTRY
triton12CheckMultisampleQualityLevels(D3D12DDI_HDEVICE hDevice,
                                      DXGI_FORMAT Format,
                                      UINT SampleCount,
                                      D3D12DDI_MULTISAMPLE_QUALITY_LEVEL_FLAGS Flags,
                                      UINT *pNumQualityLevels)
{
    PTRITON12_DEVICE p = (PTRITON12_DEVICE)hDevice.pDrvPrivate;
    if (!pNumQualityLevels)
        return;
    *pNumQualityLevels = 0;
    if (Flags & D3D12DDI_MULTISAMPLE_QUALITY_LEVEL_FLAG_TILED_RESOURCE)
        return; /* no multisampled reserved resources */
    *pNumQualityLevels = t12MsaaQuality(p, Format, SampleCount);
}
