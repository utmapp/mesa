/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Device-level kernel context for the present path.  Presentable resources themselves are ordinary
 * exportable textures bound to virtio-gpu blob resources
 * (tritonResourceKm.c); the KMD scans them out directly, so there is no
 * host swapchain or per-present host command.
 */

#ifndef TRITON_PRESENT_H_INCLUDED
#define TRITON_PRESENT_H_INCLUDED

#include "tritonDevice.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Create the device's kernel context.  Called once, by tritonCreateDevice
 * after the present locks exist. */
void tritonPresentCreateKernelContext(PTRITON_DEVICE pD);
/* The device's order context (hKMOrderContext), made the device's
 * transport's order context.  FALSE when it cannot be: the device would run
 * work which follows a wait of the runtime's before the wait ends. */
BOOL tritonPresentCreateOrderContext(PTRITON_DEVICE pD);

/* Flush what the device has recorded and order its kernel context behind
 * the GPU's completion of it (tritonDxgi.c): what the caller then has the
 * kernel do on that context -- a present, the release of a shared surface
 * to another device -- happens when the rendering is done.
 * D3DDDIERR_DEVICEREMOVED when the device is lost, which it is when the
 * frame cannot be gated. */
HRESULT tritonPresentSync(PTRITON_DEVICE pD);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_PRESENT_H_INCLUDED */
