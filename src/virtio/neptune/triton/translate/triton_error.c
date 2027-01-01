/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Report failures from void DDI entry points through the runtime's
 * pfnSetErrorCb callback.
 */

#include "triton_core.h"
#include "triton_log.h"

void
triton_set_error_in(TRITON_DEVICE_CORE *dev, HRESULT hr, const char *fn)
{
    /* WASSTILLDRAWING answers a poll (Map or GetData with DO_NOT_WAIT), and
     * a lost device answers every call with DEVICEREMOVED: logged at the
     * rate of a trace, the loss once. */
    if (hr == DXGI_DDI_ERR_WASSTILLDRAWING) {
        TR_LOG_HOT("%s: still drawing", fn);
    } else if (hr == D3DDDIERR_DEVICEREMOVED) {
        TR_LOG_ONCE("%s: device removed", fn);
        TR_LOG_HOT("%s: device removed", fn);
    } else {
        TR_LOG("%s: error 0x%08lx", fn, (unsigned long)hr);
    }
    dev->um_callbacks->pfnSetErrorCb(dev->rt_core_layer, hr);
}

void
triton_set_create_error_in(TRITON_DEVICE_CORE *dev, HRESULT hr, const char *fn)
{
    if (hr != D3DDDIERR_DEVICEREMOVED && hr != E_OUTOFMEMORY)
        TR_LOG("%s: create failed 0x%08lx, reported as E_OUTOFMEMORY", fn,
               (unsigned long)hr);
    triton_set_error_in(dev, hr == D3DDDIERR_DEVICEREMOVED ? hr : E_OUTOFMEMORY, fn);
}
