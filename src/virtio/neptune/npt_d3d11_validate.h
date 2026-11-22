/*
 * Copyright 2026 Turing Software, LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef NPT_D3D11_VALIDATE_H
#define NPT_D3D11_VALIDATE_H

#include <stdbool.h>

#include "npt_cs.h"

/* The answer to a D3D11 buffer or texture create with a NULL output pointer,
 * which only validates its other arguments: S_FALSE when they pass,
 * E_INVALIDARG when they do not.  The guest answers it itself.  The protocol
 * carries a NULL output as guest id 0, which reaches the back end as a NULL
 * output pointer, and a back end may store through it (DXMT does); the
 * initial data could not travel either, as only a create's upload carries
 * pSysMem.  What is checked is what MSDN documents of the initial data and
 * the usage: IMMUTABLE needs initial data and is neither CPU-accessible nor
 * GPU-written (D3D11_USAGE: no output binding), and a multisampled texture
 * takes none (CreateTexture2D).  The rest of the description is not checked:
 * the real create does not check it in the guest either (an async create the
 * host refuses fails the device later). */
static inline HRESULT
npt_d3d11_validate_create(D3D11_USAGE usage, UINT bind_flags,
                          UINT cpu_access_flags, UINT sample_count,
                          bool has_initial_data)
{
   if (usage == D3D11_USAGE_IMMUTABLE &&
       (!has_initial_data || cpu_access_flags ||
        (bind_flags & (D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_RENDER_TARGET |
                       D3D11_BIND_DEPTH_STENCIL |
                       D3D11_BIND_UNORDERED_ACCESS))))
      return NPT_E_INVALIDARG;
   if (has_initial_data && sample_count > 1)
      return NPT_E_INVALIDARG;
   return NPT_S_FALSE;
}

#endif
