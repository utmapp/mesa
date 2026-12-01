/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * DXGI DDI table installer.  The Microsoft DXGI runtime ships with the
 * OS; the user-mode driver only provides function pointers that the
 * runtime calls for Present, Blt, residency / priority, and the related
 * surface-management hooks.  tritonInstallDXGIFuncs fills whichever
 * DXGI*_DDI_BASE_FUNCTIONS struct the requested interface version asks
 * for, selected with the IS_DXGI*_BASE_FUNCTIONS macros from dxgiddi.h.
 */

#ifndef TRITON_DXGI_H_INCLUDED
#define TRITON_DXGI_H_INCLUDED

#include "tritonDevice.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Install Triton's DXGI DDI handlers into the DXGIBaseDDI union of the
 * incoming CREATEDEVICE arguments based on Interface / Version.  Logs
 * which tier was wired through TR_LOG. */
void tritonInstallDXGIFuncs(PTRITON_DEVICE pD,
                            const D3D10DDIARG_CREATEDEVICE *pArgs);

/* tritonSubmit.c.  Flush1 of the immediate context as a submission to the
 * kernel which names the primaries written since the last one; called as
 * the context is used.  TRUE when the submission was made, with the fence
 * and the value which say that the host has read the stream. */
UINT tritonSubmitTakePrimaries(PTRITON_DEVICE pD, D3DKMT_HANDLE *handles);
BOOL tritonSubmitFlush(PTRITON_DEVICE pD, D3D11_CONTEXT_TYPE Type, UINT *pSync,
                       UINT64 *pSyncValue);
/* The stream to the host, and the device's kernel context ordered behind
 * the GPU's completion of it; FALSE when there is no gate (the device is
 * gone). */
BOOL tritonSubmitGate(PTRITON_DEVICE pD);
/* The Flush DDI: tritonSubmitGate. */
void tritonFlushOrdered(PTRITON_DEVICE pD, D3D11_CONTEXT_TYPE Type);
void tritonSubmitFlushWritten(TRITON_DEVICE_CORE *pCore);

/* Whether the host back end's own blit takes the pair (tritonBltExt.c). */
BOOL triton_blt_back_end_takes(const TRITON_RESOURCE_CORE *dst,
                               const TRITON_RESOURCE_CORE *src);

void tritonPresentLock(PTRITON_DEVICE pD);
void tritonPresentUnlock(PTRITON_DEVICE pD);
#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TRITON_DXGI_H_INCLUDED */
