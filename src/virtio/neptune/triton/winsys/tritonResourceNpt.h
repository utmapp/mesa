/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The Neptune half of resource creation (tritonResourceNpt.c), which the
 * kernel half (tritonResourceKm.c, tritonResourceKm12.c, tritonPresent12.c)
 * asks what to ask of the host and how the host's export of a texture
 * reads as an allocation's private data.
 */

#ifndef TRITON_RESOURCE_NPT_H
#define TRITON_RESOURCE_NPT_H

#include "tritonDevice12.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Whether the host cannot make a texture of Format, which a create must
 * then refuse itself. */
BOOL tritonNptRefusesFormat(PTRITON_DEVICE pD, DXGI_FORMAT Format);

/* The description of the host texture a D3D11 display primary of r is
 * made of. */
void tritonNptPrimaryDesc(const TRITON_RESOURCE_CORE *r, D3D11_TEXTURE2D_DESC *d);

/* The heap flags of a D3D12 resource the host is to export, a presentable
 * one or a companion. */
D3D12_HEAP_FLAGS t12NptExportHeapFlags(void);

/* The private data of an allocation of the host texture behind
 * pResourceWrapper (a Neptune COM wrapper), which it exports as its
 * context's pending blob; FALSE when the export fails.  primary marks a
 * flippable scanout primary. */
BOOL tritonNptFillSharedAlloc(TRITON_ALLOC_PRIVATE *ap,
                              void *pResourceWrapper,
                              const TRITON_KM_SHARED_DESC *d, BOOL primary);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TRITON_RESOURCE_NPT_H */
