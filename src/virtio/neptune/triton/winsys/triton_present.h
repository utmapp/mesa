/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Device-level kernel context for the present path.  Presentable resources themselves are ordinary
 * exportable textures bound to virtio-gpu blob resources
 * (triton_resource_km.c); the KMD scans them out directly, so there is no
 * host swapchain or per-present host command.
 */

#ifndef TRITON_PRESENT_H_INCLUDED
#define TRITON_PRESENT_H_INCLUDED

#include "triton_device.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Create the device's kernel context.  Called once, by triton_create_device
 */
void triton_present_create_kernel_context(PTRITON_DEVICE dev);
/* The device's order context (km_order_context), made the device's
 * transport's order context.  FALSE when it cannot be: the device would run
 * work which follows a wait of the runtime's before the wait ends. */
BOOL triton_present_create_order_context(PTRITON_DEVICE dev);

/* Order the kernel context after completion of all recorded device work. */
HRESULT triton_present_sync(TRITON_DEVICE_CORE *core);

extern const TRITON_WINSYS triton_npt_winsys;

#ifdef __cplusplus
}
#endif

#endif /* TRITON_PRESENT_H_INCLUDED */
