/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * What the workaround code offers the rest of the driver: the places where
 * something is done for the host's sake, each behind one call.
 */

#ifndef TRITON_WA_H
#define TRITON_WA_H

#include "tritonCore.h"
#include "tritonWaConfig.h"

#ifdef __cplusplus
extern "C" {
#endif

/* What working around the host's back end keeps. */
typedef struct TRITON_WA_DEVICE {
    /* What the host asks for, as the device found it when it was created. */
    struct triton_wa_config         cfg;


    /* The reconciled VS currently bound on the context, or NULL when the app's
     * own VS is bound.  A reconciled VS belongs to one layout; if a resolve
     * does not complete, the previous layout's copy would otherwise stay bound
     * and feed the draw mistyped vertex data. */
    ID3D11VertexShader             *pBoundReconVS;

    /* Target-independent rasterization, for a host which asks for the
     * coverage patch (TRITON_WA_FILL_PS_INPUT_COVERAGE_UNDER_TIR, latched in
     * waTirCoverage when the device is created; tritonWaShader.c).  The
     * bound rasterizer's ForcedSampleCount, and the host PS the context last
     * received, the bound PS's own object or its fixed-coverage copy (weak,
     * compared only).  tirSampleMaskOff: the samples the bound blend
     * state's sample mask leaves out, which the copy's coverage leaves out
     * too (zero, all samples, until a blend state is set). */
    BOOL                            waTirCoverage;
    UINT                            rsForcedSampleCount;
    ID3D11PixelShader              *pSentPS;
    UINT                            tirSampleMaskOff;

    /* Blend state as the runtime last set it, and whether a render target or
     * depth-stencil view is bound.  D3D11 ignores the sample mask while
     * neither is (UAV-only rendering); D3DMetal applies it to coverage, so
     * the mask sent to the host follows the binding, and with the coverage
     * patch the forced sample count (tritonApplyBlendState).
     * pOmBlend is weak: the runtime keeps a bound state alive. */
    ID3D11BlendState               *pOmBlend;
    FLOAT                           omBlendFactor[4];
    UINT                            omSampleMask;
    BOOL                            omBlendSet;
    BOOL                            omHasTargets;
} TRITON_WA_DEVICE;

/* The device's workaround flags, or NULL (nothing asked for) on a device
 * whose winsys keeps no workaround state. */
static inline const struct triton_wa_config *
tritonWaDeviceConfig(const TRITON_DEVICE_CORE *pD)
{
    return pD && pD->pWa ? &pD->pWa->cfg : NULL;
}


/* Send the tracked blend state to the host, with the sample mask the host
 * is to apply for the binding (tritonOmSampleMask; tritonWaOm.c). */
void tritonApplyBlendState(TRITON_DEVICE_CORE *pD);
UINT tritonOmSampleMask(const TRITON_DEVICE_CORE *pD);

/* The entry points of the workarounds the host of `cfg` asks for, put
 * into a device's table in place of the plain ones (tritonWaOm.c). */
void triton_wa_patch_device_funcs(const struct triton_wa_config *cfg,
                                  D3DWDDM2_0DDI_DEVICEFUNCS *pFuncs);

/* The targets bound and whether there is one remembered (tritonWaOm.c). */
void APIENTRY tritonWaOmSetRenderTargets(D3D10DDI_HDEVICE hDevice,
                                         const D3D10DDI_HRENDERTARGETVIEW *phRTVs,
                                         UINT NumRTVs, UINT ClearSlots,
                                         D3D10DDI_HDEPTHSTENCILVIEW hDSV,
                                         const D3D11DDI_HUNORDEREDACCESSVIEW *phUAVs,
                                         const UINT *pUAVInitialCounts,
                                         UINT UAVStartSlot, UINT NumUAVs,
                                         UINT UAVRangeStart, UINT UAVRangeSize);

/* The blend state and its sample mask, tracked (tritonWaOm.c). */
void APIENTRY tritonWaOmSetBlendState(D3D10DDI_HDEVICE hDevice,
                                      D3D10DDI_HBLENDSTATE hState,
                                      const FLOAT BlendFactor[4],
                                      UINT SampleMask);

/* The part of that for the coverage patch for target-independent
 * rasterization: the entry points which keep the patched pixel shader
 * bound (tritonShader.c), over the output merger's tracking ones. */
void tritonWaTirInstall(D3DWDDM2_0DDI_DEVICEFUNCS *pFuncs);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_WA_H */
