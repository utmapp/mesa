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
   /* The D3D12 runtime's stand-ins for callbacks it gives in its core
    * layer's (wddm_device_set_d3dddi_hooks); zero for D3D10/11. */
   struct wddm_d3dddi_hooks hooks;
};

#endif /* NPT_WDDM_H */
