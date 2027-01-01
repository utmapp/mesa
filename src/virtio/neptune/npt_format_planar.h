/*
 * Copyright 2026 Turing Software, LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef NPT_FORMAT_PLANAR_H
#define NPT_FORMAT_PLANAR_H

#include <stdint.h>

#include "neptune-protocol/npt_protocol_directx_types.h"

/* Count chroma rows after the luma plane at the same pitch. For 4:2:0 use one
 * chroma row per two luma rows. NV11 uses one per luma row. Apply the same
 * rule to partial updates. */
static inline uint32_t
npt_dxgi_format_chroma_rows(DXGI_FORMAT fmt, uint32_t luma_rows)
{
   switch ((int)fmt) {
   case DXGI_FORMAT_NV12:
   case DXGI_FORMAT_P010:
   case DXGI_FORMAT_P016:
   case DXGI_FORMAT_420_OPAQUE:
      return (luma_rows + 1u) / 2u;
   case DXGI_FORMAT_NV11:
      return luma_rows;
   default:
      return 0;
   }
}

#endif /* NPT_FORMAT_PLANAR_H */
