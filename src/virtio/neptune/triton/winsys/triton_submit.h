/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D10 and D3D11 submission helpers and the optional host blit.
 */

#ifndef TRITON_SUBMIT_H_INCLUDED
#define TRITON_SUBMIT_H_INCLUDED

#include "triton_device.h"

#ifdef __cplusplus
extern "C" {
#endif

/* triton_submit.c.  Flush1 of the immediate context as a submission to the
 * kernel which names the primaries written since the last one; called as
 * the context is used.  TRUE when the submission was made, with the fence
 * and the value which say that the host has read the stream. */
UINT triton_submit_take_primaries(PTRITON_DEVICE dev, D3DKMT_HANDLE *handles);
BOOL triton_submit_flush(PTRITON_DEVICE dev, D3D11_CONTEXT_TYPE type, UINT *sync,
                         UINT64 *sync_value);
/* The stream to the host, and the device's kernel context ordered behind
 * the GPU's completion of it; FALSE when there is no gate (the device is
 * gone). */
BOOL triton_submit_gate(PTRITON_DEVICE dev);
/* The Flush DDI: triton_submit_gate. */
void triton_flush_ordered(PTRITON_DEVICE dev, D3D11_CONTEXT_TYPE type);

/* TRITON_WINSYS.blt: through the context blit extension, where the host has
 * it and takes the pair. */
BOOL triton_npt_blt(TRITON_DEVICE_CORE *dev,
                    TRITON_RESOURCE_CORE *dst, UINT dst_subresource, const RECT *dst_rect,
                    TRITON_RESOURCE_CORE *src, UINT src_subresource, const RECT *src_rect,
                    DXGI_DDI_MODE_ROTATION rotation);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TRITON_SUBMIT_H_INCLUDED */
