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

/* A blit which a copy cannot do: the source box drawn into the destination
 * rectangle, stretched and converted (tritonBlt.c).  What the caller
 * knows of the two textures and the description does not say: */
/* its host texture has the host's format of a shared texture, not its own */
#define TRITON_BLT_SRC_SHARED_FORMAT (1u << 0)
#define TRITON_BLT_DST_SHARED_FORMAT (1u << 1)
/* the destination's storage takes a view of its format's sRGB twin */
#define TRITON_BLT_DST_MUTABLE       (1u << 2)

HRESULT triton_blt_stretch(PTRITON_DEVICE pD,
                           TRITON_RESOURCE_CORE *dst, UINT DstSubresource,
                           const RECT *pDst,
                           TRITON_RESOURCE_CORE *src, UINT SrcSubresource,
                           const RECT *pSrc, UINT flags);

void tritonPresentLock(PTRITON_DEVICE pD);
void tritonPresentUnlock(PTRITON_DEVICE pD);
#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TRITON_DXGI_H_INCLUDED */
