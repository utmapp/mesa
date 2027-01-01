/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Backend identifiers and workaround flags shared with the Neptune host. Keep
 * the bit assignments synchronized with the transport header.
 */
#ifndef NPT_WORKAROUND_H
#define NPT_WORKAROUND_H

#include <stdint.h>

/* The transport header defines NPT_WA_* for both peers. Keep it out of this
 * header because Triton includes SDK definitions of the same Direct3D and
 * DXGI types. Include it directly where the flag values are needed. */

/* Backend IDs from the host capset. Keep these in sync with neptune_hw.h. */
#define NPT_HOST_BACKEND_UNKNOWN      0u
#define NPT_HOST_BACKEND_D3DMETAL     1u
#define NPT_HOST_BACKEND_DXMT         2u
#define NPT_HOST_BACKEND_DXVK         3u
#define NPT_HOST_BACKEND_VKD3D_PROTON 4u

/* A word of the host's back ends, D3D11's in the low byte and D3D12's in
 * the next. */
#define NPT_HOST_BACKEND_D3D11(w) ((w) & 0xffu)
#define NPT_HOST_BACKEND_D3D12(w) (((w) >> 8) & 0xffu)

/* Fixed byte offset within every ring blob's header (head@0, tail@64,
 * status@128, buffer@192) at which the host writes the workaround-flags word.
 * Lands in the free 132..192 gap, 4-aligned and disjoint from the other
 * host-owned words. */
#define NPT_RING_WORKAROUND_OFFSET 160u

#endif /* NPT_WORKAROUND_H */
