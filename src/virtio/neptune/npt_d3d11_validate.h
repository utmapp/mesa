/*
 * Copyright 2026 Turing Software, LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef NPT_D3D11_VALIDATE_H
#define NPT_D3D11_VALIDATE_H

#include <stdbool.h>

#include "npt_cs.h"

/* A NULL output requests argument validation only. Return S_FALSE on success
 * or E_INVALIDARG for invalid input. Validate locally because a backend can
 * write through a NULL pointer and initial data normally travels in a
 * separate upload. */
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
