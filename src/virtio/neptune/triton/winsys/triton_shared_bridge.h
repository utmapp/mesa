/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Bridge between Triton's shared/presentable-texture path and the
 * Neptune transport internals.  Triton owns the WDDM side (the shared
 * kernel allocation whose private data conveys the texture description
 * to the opening process) and the COM side it reaches with COBJMACROS;
 * the SHARED transport commands and host-object wrapping that need
 * Neptune-layer internals live here behind a stdint-only interface, so
 * the Triton TUs need not include the npt headers and this TU need not
 * include the WDDM ones.
 */

#ifndef TRITON_SHARED_BRIDGE_H
#define TRITON_SHARED_BRIDGE_H

#include <stdbool.h>
#include <stdint.h>

#include "triton_neptune.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TRITON_SHARED_MAX_PLANES 4


/* Wire-neutral texture description; Triton converts to/from the WDDM
 * private-data struct (VIOGPU_RESOURCE_SHARED_TEXTURE_OPTIONS). */
struct triton_shared_texture_desc {
   /* Filled by triton_shared_bridge_export_blob. */
   uint64_t blob_id;
   uint32_t create_ctx_id;
   uint32_t plane_count;
   uint32_t texture_layout;
   uint64_t modifier;
   uint64_t allocation_size;
   struct {
      uint64_t offset;
      uint64_t pitch;
   } planes[TRITON_SHARED_MAX_PLANES];
   /* Owned by the caller (D3D11 description of the host texture). */
   uint32_t width;
   uint32_t height;
   uint32_t mip_levels;
   uint32_t array_size;
   uint32_t format;           /* DXGI_FORMAT */
   uint32_t sample_count;
   uint32_t usage;            /* D3D11_USAGE */
   uint32_t bind_flags;
   uint32_t cpu_access_flags;
   uint32_t misc_flags;
};

/* Exporter: export the host texture behind \p resource_wrapper (an
 * ID3D11Texture2D* Neptune COM wrapper) as a dmabuf and stage it as
 * this context's pending blob.  Fills the export half of \p desc. */
bool triton_shared_bridge_export_blob(void *resource_wrapper,
                                      struct triton_shared_texture_desc *desc);

/* Consumer: open the texture backed by the VM-global resource \p res_id
 * on the device behind \p device_wrapper (an ID3D11Device* Neptune COM
 * wrapper), by a command to the host which names the resource and
 * rebuilds the texture from \p desc; returns its ID3D11Texture2D* COM
 * wrapper (NULL on failure). */
void *triton_shared_bridge_open_res(void *device_wrapper, uint32_t res_id,
                                    const struct triton_shared_texture_desc *desc);

/* The same on an ID3D12Device* wrapper; returns the ID3D12Resource*
 * wrapper. */
void *triton_shared_bridge_open_res12(void *device_wrapper, uint32_t res_id,
                                      const struct triton_shared_texture_desc *desc);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_SHARED_BRIDGE_H */
