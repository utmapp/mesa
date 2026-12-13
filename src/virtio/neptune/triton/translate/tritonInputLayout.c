/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The vertex shader and the element layout the runtime has bound: the host's
 * input layout is made of the two, so each bind resolves it.
 */

#include "tritonCore.h"
#include "tritonWa.h"
#include "triton_log.h"
#include "tritonNeptune.h"
#include "tritonDxbc.h"
#include "tritonDdiGen.h"     /* tritonHsSetShader, tritonCsSetShader */

void APIENTRY
tritonVsSetShader(D3D10DDI_HDEVICE hDevice, D3D10DDI_HSHADER hShader)
{
    TRITON_DEVICE_CORE *pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    PTRITON_SHADER s  = (PTRITON_SHADER)(hShader.pDrvPrivate);
    if (!pD) return;
    pD->pWa->pBoundReconVS = NULL;
    pD->pCurrentVS = s;
    /* The resolver binds the VS itself (or its format-reconciled copy)
     * whenever it binds a layout. */
    if (!tritonResolveInputLayout(pD))
        ID3D11DeviceContext4_VSSetShader(pD->pCtx,
            (s && s->core.u.pVS) ? s->core.u.pVS : NULL, NULL, 0);
    tritonBindSoOnlyGS(pD);
}

void APIENTRY
tritonCreateElementLayout(D3D10DDI_HDEVICE hDevice,
                          const D3D10DDIARG_CREATEELEMENTLAYOUT *pArgs,
                          D3D10DDI_HELEMENTLAYOUT hLayout,
                          D3D10DDI_HRTELEMENTLAYOUT hRTLayout)
{
    TRITON_DEVICE_CORE *       pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    PTRITON_ELEMENTLAYOUT e  = (PTRITON_ELEMENTLAYOUT)(hLayout.pDrvPrivate);
    if (!e) return;
    e->NumElements     = pArgs->NumElements;
    memset(e->aIl, 0, sizeof(e->aIl));
    e->IlClock         = 0;
    /* The runtime may free pArgs->pVertexElements after this returns. */
    const SIZE_T cb = pArgs->NumElements * sizeof(D3D10DDIARG_INPUT_ELEMENT_DESC);
    e->pElements = (D3D10DDIARG_INPUT_ELEMENT_DESC *)(
        HeapAlloc(GetProcessHeap(), 0, cb));
    if (e->pElements) {
        memcpy(e->pElements, pArgs->pVertexElements, cb);
    } else {
        e->NumElements = 0;
        tritonSetCreateError(pD, E_OUTOFMEMORY);
    }
}

void APIENTRY
tritonDestroyElementLayout(D3D10DDI_HDEVICE hDevice, D3D10DDI_HELEMENTLAYOUT hLayout)
{
    TRITON_DEVICE_CORE *       pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    PTRITON_ELEMENTLAYOUT e  = (PTRITON_ELEMENTLAYOUT)(hLayout.pDrvPrivate);
    if (!e) return;
    if (pD && pD->pCurrentLayout == e) pD->pCurrentLayout = NULL;
    for (UINT i = 0; i < TRITON_IL_CACHE_SIZE; ++i) {
        TRITON_IL_ENTRY *ent = &e->aIl[i];
        if (ent->pLayout)  { ID3D11InputLayout_Release(ent->pLayout); ent->pLayout = NULL; }
        if (ent->pReconVS) { ID3D11VertexShader_Release(ent->pReconVS); ent->pReconVS = NULL; }
        ent->VsCookie = 0;
    }
    if (e->pElements) { HeapFree(GetProcessHeap(), 0, e->pElements); e->pElements = NULL; }
    e->NumElements      = 0;
}

void APIENTRY
tritonIaSetInputLayout(D3D10DDI_HDEVICE hDevice, D3D10DDI_HELEMENTLAYOUT hLayout)
{
    TRITON_DEVICE_CORE *       pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    PTRITON_ELEMENTLAYOUT e  = (PTRITON_ELEMENTLAYOUT)(hLayout.pDrvPrivate);
    pD->pCurrentLayout = e;
    /* Layout unbound: propagate immediately so a previous layout stays
     * unbound; the resolver below early-returns on NULL. */
    if (!e) {
        ID3D11DeviceContext4_IASetInputLayout(pD->pCtx, NULL);
        tritonUnbindReconVs(pD);
        return;
    }
    /* Resolve eagerly if a VS is already bound; otherwise the next
     * tritonVsSetShader will trigger the resolver. */
    if (pD->pCurrentVS) {
        tritonResolveInputLayout(pD);
    } else {
        ID3D11DeviceContext4_IASetInputLayout(pD->pCtx, NULL);
        tritonUnbindReconVs(pD);
    }
}
