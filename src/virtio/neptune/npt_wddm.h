/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef NPT_WDDM_H
#define NPT_WDDM_H

#include <stdbool.h>

#include <windows.h>

#include "vulkan/util/vk_internal_d3dddi_ext.h"
#include "wddm.h"

/* The D3D runtime's kernel device, as a driver the runtime loaded hands it
 * to the Neptune client (npt_d3d11_create_device_ddi,
 * npt_d3d12_create_device_ddi).  It must outlive the client's device. */
struct npt_wddm_runtime {
   /* util/wddm opens the runtime's device from these
    * (wddm_open_device_d3dddi) and keeps a pointer to them. */
   VkD3DDDICallbacksMESA callbacks;
   /* Adapt D3D12 core layer callbacks to util/wddm. */
   struct wddm_d3dddi_hooks hooks;
   /* Without D3D11DDICAPS_FREETHREADED the runtime permits callbacks only
    * from threads currently inside the driver. Never invoke them on a client
    * worker thread. */
   bool callbacks_in_ddi_calls_only;
};

#endif /* NPT_WDDM_H */
