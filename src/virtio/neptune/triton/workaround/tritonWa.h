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

    /* Signature entries for input-layout resolution and stream-output
     * declarations (TRITON_SIG_SCRATCH of them, tritonSigScratch): too big
     * for the stack of an application thread, and the device is not
     * free-threaded, so one per device does. */
    struct TritonDxbcSig           *pSigScratch;
    /* Bound GS and DS, for a stream-output-only GS (tritonShader.c): its
     * host object is made from the DS's, else the VS's, bytecode, so a change
     * of either stage rebinds it. Weak refs, cleared from the destroy path. */
    struct TRITON_SHADER           *pCurrentGS;
    struct TRITON_SHADER           *pCurrentDS;

    /* The reconciled VS currently bound on the context, or NULL when the app's
     * own VS is bound.  A reconciled VS belongs to one layout; if a resolve
     * does not complete, the previous layout's copy would otherwise stay bound
     * and feed the draw mistyped vertex data. */
    ID3D11VertexShader             *pBoundReconVS;

    /* Target-independent rasterization, for a host which asks for the
     * coverage patch (TRITON_WA_FILL_PS_INPUT_COVERAGE_UNDER_TIR, latched in
     * waTirCoverage when the device is created; tritonShader.c).  The bound
     * PS (weak, cleared from its destroy path), the bound rasterizer's
     * ForcedSampleCount, and the host PS the context last received, the
     * PS's own object or its fixed-coverage copy (weak, compared only).
     * Without the bit only pCurrentPS is kept. */
    BOOL                            waTirCoverage;
    struct TRITON_SHADER           *pCurrentPS;
    UINT                            rsForcedSampleCount;
    ID3D11PixelShader              *pSentPS;

    /* Blend state as the runtime last set it, and whether a render target or
     * depth-stencil view is bound.  D3D11 ignores the sample mask while
     * neither is (UAV-only rendering); D3DMetal applies it to coverage, so
     * the mask sent to the host follows the binding (tritonApplyBlendState).
     * pOmBlend is weak: the runtime keeps a bound state alive. */
    ID3D11BlendState               *pOmBlend;
    FLOAT                           omBlendFactor[4];
    UINT                            omSampleMask;
    BOOL                            omBlendSet;
    BOOL                            omHasTargets;

    /* Monotonic per-device shader-instance counter. Each shader gets a
     * unique cookie at create; the input-layout cache keys on it so a
     * freed VS bytecode pointer reused at the same heap address cannot
     * alias a layout built against the old VS's input signature. */
    UINT64                          nextShaderCookie;
} TRITON_WA_DEVICE;

/* Binds the geometry shader the host makes of the bound vertex or domain
 * shader when stream output is bound with none (tritonShader.c). */
void tritonBindSoOnlyGS(TRITON_DEVICE_CORE *pD);

typedef struct TRITON_SHADER {
    TRITON_SHADER_CORE           core;
    void                  *pBytecode;   /* heap copy; freed on destroy */
    SIZE_T                 cbBytecode;
    UINT64                 cookie;       /* unique instance id; input-layout cache key */
    /* Stream-output-only GS (created without bytecode): no GS runs, the
     * bound VS/DS output is streamed. The DDI declaration is kept as given;
     * the host object is made from the source stage's bytecode once both are
     * bound and remade when the source changes (SoSourceCookie). */
    BOOL                   fSoOnly;
    D3D11DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *pSoDecl;
    UINT                   cSoDecl;
    UINT                   SoStrides[D3D11_SO_BUFFER_SLOT_COUNT];
    UINT                   cSoStrides;
    UINT                   SoRasterizedStream;
    ID3D11GeometryShader  *pSoOnlyGS;
    UINT64                 SoSourceCookie;
    /* A PS that reads vCoverage keeps its bytecode for the copies bound under
     * target-independent rasterization, one per ForcedSampleCount N in slot
     * log2(N) - 1 (N = 2, 4, 8, 16).  TirTried marks the slots attempted; a
     * tried slot left NULL keeps the original PS. */
    BOOL                   fReadsCoverage;
    ID3D11PixelShader     *apTirPS[4];
    UINT                   TirTried;
} TRITON_SHADER, *PTRITON_SHADER;

/* Send the tracked blend state to the host (tritonState.c). */
void tritonApplyBlendState(TRITON_DEVICE_CORE *pD);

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

/* The part of that for the coverage patch for target-independent
 * rasterization: the entry points which keep the patched pixel shader
 * bound (tritonShader.c). */
void tritonWaTirInstall(D3DWDDM2_0DDI_DEVICEFUNCS *pFuncs);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_WA_H */
