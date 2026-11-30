/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The output merger's blend state as the runtime set it.  The host applies
 * the sample mask where D3D11 ignores it (no render target or depth stencil
 * view bound), so what the host is given follows the binding.
 */

#include "tritonWa.h"
#include "tritonDdiMacros.h"
#include "tritonConvert.h"
#include "triton_log.h"

/* ---------- The sample mask without targets ----------
 *
 * A host which ignores the output merger's sample mask while no target is
 * bound is sent a full one for as long as that lasts, and the app's when
 * a target comes.  The blend state is tracked for that: these entry
 * points take the place of the plain ones (tritonState.c, tritonView.c)
 * in the table of a device whose host asks for it. */

static void APIENTRY
tritonWaOmDestroyBlendState(D3D10DDI_HDEVICE hDev, D3D10DDI_HBLENDSTATE hState)
{
    TRITON_DEVICE_CORE *pD = (TRITON_DEVICE_CORE *)(hDev.pDrvPrivate);
    PTRITON_BLENDSTATE s = (PTRITON_BLENDSTATE)(hState.pDrvPrivate);
    if (pD && s && pD->pWa->pOmBlend == (ID3D11BlendState *)s->pState) pD->pWa->pOmBlend = NULL;
    if (s && s->pState) { ID3D11BlendState1_Release(s->pState); s->pState = NULL; }
}

static void APIENTRY
tritonWaOmSetBlendState(D3D10DDI_HDEVICE hDevice,
                        D3D10DDI_HBLENDSTATE hState,
                        const FLOAT BlendFactor[4],
                        UINT SampleMask)
{
    TRITON_DEVICE_CORE *pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    PTRITON_BLENDSTATE s = (PTRITON_BLENDSTATE)(hState.pDrvPrivate);
    pD->pWa->pOmBlend = s ? (ID3D11BlendState *)s->pState : NULL;
    memcpy(pD->pWa->omBlendFactor, BlendFactor, sizeof(pD->pWa->omBlendFactor));
    pD->pWa->omSampleMask = SampleMask;
    pD->pWa->omBlendSet = TRUE;
    tritonApplyBlendState(pD);
}

void
tritonApplyBlendState(TRITON_DEVICE_CORE *pD)
{
    ID3D11DeviceContext4_OMSetBlendState(
        pD->pCtx, pD->pWa->pOmBlend, pD->pWa->omBlendFactor,
        pD->pWa->omHasTargets ? pD->pWa->omSampleMask : 0xFFFFFFFFu);
}

/* The targets, bound, and whether there is one remembered: for the sample
 * mask (omBlendSet is set by the tracking above alone) and for the
 * coverage patch. */
void APIENTRY
tritonWaOmSetRenderTargets(D3D10DDI_HDEVICE hDevice,
                           const D3D10DDI_HRENDERTARGETVIEW *phRTVs,
                           UINT NumRTVs, UINT ClearSlots,
                           D3D10DDI_HDEPTHSTENCILVIEW hDSV,
                           const D3D11DDI_HUNORDEREDACCESSVIEW *phUAVs,
                           const UINT *pUAVInitialCounts, UINT UAVStartSlot,
                           UINT NumUAVs, UINT UAVRangeStart,
                           UINT UAVRangeSize)
{
    TRITON_DEVICE_CORE *pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    BOOL hasTargets;
    if (!tritonOmBindTargets(hDevice, phRTVs, NumRTVs, ClearSlots, hDSV, phUAVs,
                             pUAVInitialCounts, UAVStartSlot, NumUAVs,
                             UAVRangeStart, UAVRangeSize, &hasTargets))
        return;
    if (hasTargets != pD->pWa->omHasTargets) {
        pD->pWa->omHasTargets = hasTargets;
        if (pD->pWa->omBlendSet && pD->pWa->omSampleMask != 0xFFFFFFFFu)
            tritonApplyBlendState(pD);
    }
}

/* Put the entry points of the workarounds the host asks for into a
 * device's table, in place of the plain ones it was filled with.  A device
 * whose host asks for none keeps the plain ones and runs none of this. */
void
triton_wa_patch_device_funcs(const struct triton_wa_config *cfg,
                             D3DWDDM2_0DDI_DEVICEFUNCS *pFuncs)
{
    const bool mask =
        triton_wa_enabled(cfg, TRITON_WA_ID_OM_SAMPLE_MASK_WITHOUT_TARGETS);
    const bool tir = triton_wa_enabled(cfg, TRITON_WA_ID_TIR_FIXED_COVERAGE_PS);
    if (mask) {
        pFuncs->pfnSetBlendState     = tritonWaOmSetBlendState;
        pFuncs->pfnDestroyBlendState = tritonWaOmDestroyBlendState;
    }
    if (mask || tir)
        pFuncs->pfnSetRenderTargets  = tritonWaOmSetRenderTargets;
    /* Last: its own entry point for the targets calls the one above. */
    if (tir)
        tritonWaTirInstall(pFuncs);
}
