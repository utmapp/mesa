/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * BRING-UP: the DXGI DDI (present, blt, rotation, residency) is being rebuilt
 * on the new kernel driver.  Until then nothing can be presented: the
 * entry points exist so that a device can be created and rendered with
 * offscreen.
 */

#include "tritonDxgi.h"
#include "triton_log.h"

static HRESULT APIENTRY tritonDxgiPresent(DXGI_DDI_ARG_PRESENT *pArgs)
{
    (void)pArgs;
    TR_LOG("dxgi: Present is not implemented yet");
    return E_NOTIMPL;
}

static HRESULT APIENTRY tritonDxgiGetGammaCaps(DXGI_DDI_ARG_GET_GAMMA_CONTROL_CAPS *pArgs)
{
    (void)pArgs;
    return E_NOTIMPL;
}

static HRESULT APIENTRY tritonDxgiSetDisplayMode(DXGI_DDI_ARG_SETDISPLAYMODE *pArgs)
{
    (void)pArgs;
    return E_NOTIMPL;
}

static HRESULT APIENTRY tritonDxgiSetResourcePriority(DXGI_DDI_ARG_SETRESOURCEPRIORITY *pArgs)
{
    (void)pArgs;
    return S_OK;
}

static HRESULT APIENTRY tritonDxgiQueryResourceResidency(DXGI_DDI_ARG_QUERYRESOURCERESIDENCY *pArgs)
{
    for (SIZE_T i = 0; i < pArgs->Resources; i++)
        pArgs->pStatus[i] = DXGI_DDI_RESIDENCY_FULLY_RESIDENT;
    return S_OK;
}

static HRESULT APIENTRY tritonDxgiRotateResourceIdentities(DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES *pArgs)
{
    (void)pArgs;
    return E_NOTIMPL;
}

static HRESULT APIENTRY tritonDxgiBlt(DXGI_DDI_ARG_BLT *pArgs)
{
    (void)pArgs;
    return E_NOTIMPL;
}

void tritonInstallDXGIFuncs(PTRITON_DEVICE pD,
                            const D3D10DDIARG_CREATEDEVICE *pArgs)
{
    (void)pD;
    if (!pArgs->DXGIBaseDDI.pDXGIDDIBaseFunctions)
        return;

    DXGI_DDI_BASE_FUNCTIONS *f = pArgs->DXGIBaseDDI.pDXGIDDIBaseFunctions;
    f->pfnPresent                  = tritonDxgiPresent;
    f->pfnGetGammaCaps             = tritonDxgiGetGammaCaps;
    f->pfnSetDisplayMode           = tritonDxgiSetDisplayMode;
    f->pfnSetResourcePriority      = tritonDxgiSetResourcePriority;
    f->pfnQueryResourceResidency   = tritonDxgiQueryResourceResidency;
    f->pfnRotateResourceIdentities = tritonDxgiRotateResourceIdentities;
    f->pfnBlt                      = tritonDxgiBlt;
}
