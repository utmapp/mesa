/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Use the optional Neptune context blit for backend-assisted presentation.
 */

#include "triton_device.h"
#include "triton_log.h"
#include "triton_submit.h"

/* A colour format the back end's blit both samples and draws into: typed,
 * filterable and renderable.  Anything else (typeless, integer, depth,
 * block-compressed, video, shared-exponent ...) is drawn by the driver. */
static BOOL
triton_blt_colour_format(DXGI_FORMAT f)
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

/* The back end draws into the destination as a colour attachment and samples
 * the source, and refuses anything else without a word back, so a pair it
 * would refuse is left to Triton. */
BOOL
triton_npt_blt(TRITON_DEVICE_CORE *dev,
               TRITON_RESOURCE_CORE *dst, UINT dst_subresource, const RECT *dst_rect,
               TRITON_RESOURCE_CORE *src, UINT src_subresource, const RECT *src_rect,
               DXGI_DDI_MODE_ROTATION rotation)
{
   void *ext = ((PTRITON_DEVICE)dev)->km.blt_ext;
   if (!ext || !(dst->bind_flags & D3D10_DDI_BIND_RENDER_TARGET) ||
       !(src->bind_flags & D3D10_DDI_BIND_SHADER_RESOURCE) ||
       !triton_blt_colour_format(dst->format) || !triton_blt_colour_format(src->format))
      return FALSE;
   npt_d3d11_ext_blt(ext, dst->resource, dst_subresource, dst_rect,
                     src->resource, src_subresource, src_rect,
                     1u /* linear */, (UINT)rotation);
   return TRUE;
}
