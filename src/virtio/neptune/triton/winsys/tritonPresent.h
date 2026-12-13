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

#ifdef __cplusplus
}
#endif

#endif /* TRITON_PRESENT_H_INCLUDED */
