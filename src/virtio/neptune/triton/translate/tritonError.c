/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The errors of the DDIs which return nothing: reported to the runtime
 * through pfnSetErrorCb, and logged.
 */

#include "tritonCore.h"
#include "triton_log.h"

void
tritonSetErrorIn(TRITON_DEVICE_CORE *pD, HRESULT hr, const char *fn)
{
    /* WASSTILLDRAWING answers a poll (Map or GetData with DO_NOT_WAIT), and
     * a lost device answers every call with DEVICEREMOVED: logged at the
     * rate of a trace, the loss once. */
    if (hr == DXGI_DDI_ERR_WASSTILLDRAWING) {
        TR_LOG_HOT("%s: still drawing", fn);
    } else if (hr == D3DDDIERR_DEVICEREMOVED) {
        static LONG once;
        if (!InterlockedExchange(&once, 1))
            TR_LOG("%s: device removed", fn);
        else
            TR_LOG_HOT("%s: device removed", fn);
    } else {
        TR_LOG("%s: error 0x%08lx", fn, (unsigned long)hr);
    }
    pD->pUMCallbacks->pfnSetErrorCb(pD->hRTCoreLayer, hr);
}

void
tritonSetCreateErrorIn(TRITON_DEVICE_CORE *pD, HRESULT hr, const char *fn)
{
    if (hr != D3DDDIERR_DEVICEREMOVED && hr != E_OUTOFMEMORY)
        TR_LOG("%s: create failed 0x%08lx, reported as E_OUTOFMEMORY", fn,
               (unsigned long)hr);
    tritonSetErrorIn(pD, hr == D3DDDIERR_DEVICEREMOVED ? hr : E_OUTOFMEMORY, fn);
}
