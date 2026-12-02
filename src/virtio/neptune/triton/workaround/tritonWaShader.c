/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The shader workarounds of a D3D11 device.  The coverage patch
 * (TRITON_WA_FILL_PS_INPUT_COVERAGE_UNDER_TIR): the entry points which keep
 * the pixel shader a draw needs bound under target-independent
 * rasterization, its fixed-coverage copy where the back end rasterizes such
 * a draw at one sample.  And the keyed decisions of the translation's
 * shader code (tritonWaConfig.h), for both APIs.
 */

#include "tritonWa.h"
#include "triton_log.h"
#include "tritonWaConfig.h"
#include "tritonDxbc.h"

/* Target-independent rasterization: a ForcedSampleCount N > 1 with render
 * targets bound (single-sample, by the D3D11.1 rules) gives the pixel shader
 * an N-bit vCoverage, but the host rasterizes such a draw at one sample, so
 * under that state a PS reading vCoverage is replaced by a copy reading the
 * full N-bit mask (tritonDxbcFixInputCoverage).
 * Without render targets it is UAV-only rendering, which keeps the PS. */
static BOOL tritonTirActive(const TRITON_DEVICE_CORE *pD)
{
    return pD->pWa->rsForcedSampleCount > 1 && pD->pWa->omHasTargets &&
           pD->pCurrentPS && pD->pCurrentPS->fReadsCoverage;
}

/* The fixed-coverage copy of s for the bound ForcedSampleCount and sample
 * mask, made on the first request for that count and made again when the
 * mask changes; NULL when it could not be made, or for a count D3D11 does
 * not allow. */
static ID3D11PixelShader *tritonTirPixelShader(TRITON_DEVICE_CORE *pD, PTRITON_SHADER s)
{
    const UINT n = pD->pWa->rsForcedSampleCount;
    if (n < 2 || n > 16 || (n & (n - 1)))
        return NULL;
    UINT slot = 0;
    while ((2u << slot) != n)
        ++slot;
    /* The input coverage is the rasterized coverage under the sample mask. */
    const UINT coverage = ((1u << n) - 1u) & ~pD->pWa->tirSampleMaskOff;
    if (s->TirTried & (1u << slot)) {
        if (s->TirCoverage[slot] == coverage)
            return s->apTirPS[slot];
        if (s->apTirPS[slot]) {
            /* Compared by address: what is made next may be given it. */
            if (pD->pWa->pSentPS == s->apTirPS[slot])
                pD->pWa->pSentPS = NULL;
            ID3D11PixelShader_Release(s->apTirPS[slot]);
            s->apTirPS[slot] = NULL;
        }
    }
    s->TirTried |= 1u << slot;
    s->TirCoverage[slot] = coverage;
    SIZE_T cb = 0;
    void *p = tritonDxbcFixInputCoverage(s->pBytecode, s->cbBytecode,
                                         coverage, &cb);
    if (!p) {
        TR_LOG("TIR: fixed-coverage copy of PS failed (ForcedSampleCount %u)", n);
        return NULL;
    }
    HRESULT hr = ID3D11Device5_CreatePixelShader(pD->pDev, p, cb, NULL,
                                                 &s->apTirPS[slot]);
    HeapFree(GetProcessHeap(), 0, p);
    if (FAILED(hr)) {
        TR_LOG("TIR: CreatePixelShader for the fixed-coverage copy failed 0x%08lx", hr);
        s->apTirPS[slot] = NULL;
    }
    return s->apTirPS[slot];
}

/* The host PS the next draw needs: the tracked PS, or its fixed-coverage
 * copy under TIR. */
static ID3D11PixelShader *tritonWantedPixelShader(TRITON_DEVICE_CORE *pD)
{
    PTRITON_SHADER s = pD->pCurrentPS;
    if (!s)
        return NULL;
    if (tritonTirActive(pD)) {
        ID3D11PixelShader *tir = tritonTirPixelShader(pD, s);
        if (tir)
            return tir;
    }
    return s->core.u.pPS;
}

static void tritonSendPixelShader(TRITON_DEVICE_CORE *pD, ID3D11PixelShader *ps)
{
    pD->pWa->pSentPS = ps;
    ID3D11DeviceContext4_PSSetShader(pD->pCtx, ps, NULL, 0);
}

/* After the pixel shader, the rasterizer state or the render targets
 * change: rebind only when that changes which form of the PS the draw
 * needs. */
static void tritonUpdateTirPixelShader(TRITON_DEVICE_CORE *pD)
{
    ID3D11PixelShader *ps = tritonWantedPixelShader(pD);
    if (ps != pD->pWa->pSentPS)
        tritonSendPixelShader(pD, ps);
}

/* The entry points after which the form of the PS a draw needs may have
 * changed, for a device whose host asks for the coverage patch.  A device
 * whose host does not ask has the plain ones in its table and runs none of
 * this. */
static void APIENTRY
tritonWaTirPsSetShader(D3D10DDI_HDEVICE hDevice, D3D10DDI_HSHADER hShader)
{
    TRITON_DEVICE_CORE *pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    pD->pCurrentPS = (PTRITON_SHADER)(hShader.pDrvPrivate);
    /* The form the draw needs, in one send; always sent, as
     * tritonPsSetShader does, for the DXGI blit's replay of this DDI. */
    tritonSendPixelShader(pD, tritonWantedPixelShader(pD));
}

static void APIENTRY
tritonWaTirPsSetShaderWithIfaces(D3D10DDI_HDEVICE hDevice,
                                 D3D10DDI_HSHADER hShader,
                                 UINT NumClassInstances, const UINT *pIfaces,
                                 const D3D11DDIARG_POINTERDATA *pPtrs)
{
    (void)pIfaces; (void)pPtrs;
    if (NumClassInstances)
        TR_STUB("PsSetShaderWithIfaces: class instances ignored");
    tritonWaTirPsSetShader(hDevice, hShader);
}

static void APIENTRY
tritonWaTirSetRasterizerState(D3D10DDI_HDEVICE hDevice,
                              D3D10DDI_HRASTERIZERSTATE hState)
{
    TRITON_DEVICE_CORE *pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    PTRITON_RASTERIZERSTATE s = (PTRITON_RASTERIZERSTATE)(hState.pDrvPrivate);
    tritonSetRasterizerState(hDevice, hState);
    pD->pWa->rsForcedSampleCount = s ? s->ForcedSampleCount : 0;
    tritonUpdateTirPixelShader(pD);
}

/* The sample mask is part of the blend state: tracked by the entry point of
 * the sample-mask workaround where the table has it, by the plain one's
 * wrapper otherwise. */
static void
tritonWaTirAfterBlendState(D3D10DDI_HDEVICE hDevice, UINT SampleMask)
{
    TRITON_DEVICE_CORE *pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    pD->pWa->tirSampleMaskOff = ~SampleMask;
    tritonUpdateTirPixelShader(pD);
}

static void APIENTRY
tritonWaTirSetBlendState(D3D10DDI_HDEVICE hDevice, D3D10DDI_HBLENDSTATE hState,
                         const FLOAT BlendFactor[4], UINT SampleMask)
{
    tritonSetBlendState(hDevice, hState, BlendFactor, SampleMask);
    tritonWaTirAfterBlendState(hDevice, SampleMask);
}

static void APIENTRY
tritonWaTirOmSetBlendState(D3D10DDI_HDEVICE hDevice,
                           D3D10DDI_HBLENDSTATE hState,
                           const FLOAT BlendFactor[4], UINT SampleMask)
{
    tritonWaOmSetBlendState(hDevice, hState, BlendFactor, SampleMask);
    tritonWaTirAfterBlendState(hDevice, SampleMask);
}

static void APIENTRY
tritonWaTirSetRenderTargets(D3D10DDI_HDEVICE hDevice,
                            const D3D10DDI_HRENDERTARGETVIEW *phRTVs,
                            UINT NumRTVs, UINT ClearSlots,
                            D3D10DDI_HDEPTHSTENCILVIEW hDSV,
                            const D3D11DDI_HUNORDEREDACCESSVIEW *phUAVs,
                            const UINT *pUAVInitialCounts, UINT UAVStartSlot,
                            UINT NumUAVs, UINT UAVRangeStart,
                            UINT UAVRangeSize)
{
    tritonWaOmSetRenderTargets(hDevice, phRTVs, NumRTVs, ClearSlots, hDSV, phUAVs,
                               pUAVInitialCounts, UAVStartSlot, NumUAVs,
                               UAVRangeStart, UAVRangeSize);
    tritonUpdateTirPixelShader((TRITON_DEVICE_CORE *)hDevice.pDrvPrivate);
}

void tritonWaTirInstall(D3DWDDM2_0DDI_DEVICEFUNCS *pFuncs, BOOL omSampleMask)
{
    pFuncs->pfnSetBlendState      = omSampleMask ? tritonWaTirOmSetBlendState
                                                 : tritonWaTirSetBlendState;
    pFuncs->pfnPsSetShader        = tritonWaTirPsSetShader;
    pFuncs->pfnPsSetShaderWithIfaces = tritonWaTirPsSetShaderWithIfaces;
    pFuncs->pfnSetRasterizerState = tritonWaTirSetRasterizerState;
    pFuncs->pfnSetRenderTargets   = tritonWaTirSetRenderTargets;
}

unsigned
tritonWaDxbcEdits(const struct triton_wa_config *cfg)
{
    unsigned edits = 0;
    if (triton_wa_enabled(cfg, TRITON_WA_ID_WIDEN_SCALAR_VS_INPUT_MASK))
        edits |= TRITON_DXBC_EDIT_WIDEN_SCALAR_VS_INPUT_MASK;
    if (triton_wa_enabled(cfg, TRITON_WA_ID_LINEARIZE_NOPERSPECTIVE_PS_INPUT))
        edits |= TRITON_DXBC_EDIT_LINEARIZE_NOPERSPECTIVE_PS_INPUT;
    return edits;
}

bool
tritonWaRefusesSoGap(const struct triton_wa_config *cfg)
{
    return triton_wa_enabled(cfg, TRITON_WA_ID_STREAM_OUTPUT_GAPS);
}

void *
tritonWaVsForLayout(const struct triton_wa_config *cfg, const void *pDxbc,
                    size_t cbDxbc, const unsigned char compReg[32],
                    size_t *pcbOut)
{
    *pcbOut = 0;
    if (!triton_wa_enabled(cfg, TRITON_WA_ID_TYPE_VS_INPUT_FROM_VERTEX_FORMAT))
        return NULL;
    SIZE_T cb = 0;
    void *p = tritonReconcileVsInputSig(pDxbc, (SIZE_T)cbDxbc, compReg, &cb);
    *pcbOut = (size_t)cb;
    return p;
}
