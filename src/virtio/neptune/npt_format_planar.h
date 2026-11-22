/*
 * Copyright 2026 Turing Software, LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef NPT_FORMAT_PLANAR_H
#define NPT_FORMAT_PLANAR_H

#include <stdint.h>

#include "neptune-protocol/npt_protocol_directx_types.h"

/* Rows of memory a planar YUV format stores after luma_rows rows of its luma
 * plane, at the same pitch: the 4:2:0 formats' interleaved chroma plane has a
 * row for every two luma rows, NV11's (4:1:1) one for every luma row.  This
 * holds for a box of a texture as for a whole subresource: a box's data is
 * its luma rows followed by its chroma rows, which is where a back end (dxvk)
 * reads them; a box of odd height has a last chroma row of its own.  0 for a
 * format of one plane. */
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
