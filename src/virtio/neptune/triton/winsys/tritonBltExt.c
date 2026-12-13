/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Whether the host back end's own blit (the context blit extension,
 * tritonDxgi.c) takes a pair of textures.
 */

#include "tritonDevice.h"
#include "triton_log.h"
#include "tritonDxgi.h"

/* A colour format the back end's blit both samples and draws into: typed,
 * filterable and renderable.  Anything else (typeless, integer, depth,
 * block-compressed, video, shared-exponent ...) is drawn by the driver. */
static BOOL
tritonBltColourFormat(DXGI_FORMAT f)
{
   switch (f) {
   case DXGI_FORMAT_R32G32B32A32_FLOAT:
   case DXGI_FORMAT_R16G16B16A16_FLOAT:
   case DXGI_FORMAT_R16G16B16A16_UNORM:
   case DXGI_FORMAT_R32G32_FLOAT:
   case DXGI_FORMAT_R10G10B10A2_UNORM:
   case DXGI_FORMAT_R11G11B10_FLOAT:
   case DXGI_FORMAT_R8G8B8A8_UNORM:
   case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
   case DXGI_FORMAT_R16G16_FLOAT:
   case DXGI_FORMAT_R16G16_UNORM:
   case DXGI_FORMAT_R32_FLOAT:
   case DXGI_FORMAT_R8G8_UNORM:
   case DXGI_FORMAT_R16_FLOAT:
   case DXGI_FORMAT_R16_UNORM:
   case DXGI_FORMAT_R8_UNORM:
   case DXGI_FORMAT_B5G6R5_UNORM:
   case DXGI_FORMAT_B5G5R5A1_UNORM:
   case DXGI_FORMAT_B8G8R8A8_UNORM:
   case DXGI_FORMAT_B8G8R8X8_UNORM:
   case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
   case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
   case DXGI_FORMAT_B4G4R4A4_UNORM:
      return TRUE;
   default:
      return FALSE;
   }
}

/* Whether the host back end's own blit takes this pair: it draws into the
 * destination as a colour attachment and samples the source, and refuses
 * anything else without a word back, so a pair it would refuse is drawn by
 * the driver instead. */
BOOL
triton_blt_back_end_takes(const TRITON_RESOURCE_CORE *dst,
                          const TRITON_RESOURCE_CORE *src)
{
   return (dst->BindFlags & D3D10_DDI_BIND_RENDER_TARGET) &&
          (src->BindFlags & D3D10_DDI_BIND_SHADER_RESOURCE) &&
          tritonBltColourFormat(dst->Format) && tritonBltColourFormat(src->Format);
}
