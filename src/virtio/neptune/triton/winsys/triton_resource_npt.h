/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Host resource creation and export helpers for the Windows allocation and
 * presentation paths.
 */

#ifndef TRITON_RESOURCE_NPT_H
#define TRITON_RESOURCE_NPT_H

#include "triton_device12.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Reject creation locally if the host cannot create this texture format. */
BOOL triton_npt_refuses_format(PTRITON_DEVICE dev, DXGI_FORMAT format);

/* The description of the host texture a D3D11 display primary of r is
 * made of. */
void triton_npt_primary_desc(const TRITON_RESOURCE_CORE *r, D3D11_TEXTURE2D_DESC *d);

/* The heap flags of a D3D12 resource the host is to export, a presentable
 * one or a companion. */
D3D12_HEAP_FLAGS t12_npt_export_heap_flags(void);

/* The private data of an allocation of the host texture behind
 * resource_wrapper (a Neptune COM wrapper), which it exports as its
 * context's pending blob; FALSE when the export fails.  primary marks a
 * flippable scanout primary. */
BOOL triton_npt_fill_shared_alloc(TRITON_ALLOC_PRIVATE *ap,
                                  void *resource_wrapper,
                                  const TRITON_KM_SHARED_DESC *d, BOOL primary);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TRITON_RESOURCE_NPT_H */
