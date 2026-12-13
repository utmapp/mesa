/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Guest-side constants of the host backend's workaround flags.  The host
 * reports the NPT_WA_* bits for the loaded backend once at ring create, in
 * the ring blob at NPT_RING_WORKAROUND_OFFSET; a device reads them there
 * (npt_device_workaround_flags), and a driver maps them to its own keys.
 */
#ifndef NPT_WORKAROUND_H
#define NPT_WORKAROUND_H

#include <stdint.h>

/* The host back end's workaround flag bits (NPT_WA_*, and
 * NPT_WA_FLAGS_PRESENT, the mark of the ring's word) are the protocol's,
 * defined once in neptune-protocol/npt_protocol_transport.h for both ends.
 * This header deliberately includes nothing but <stdint.h>: the Triton
 * translation units include the real Windows DXGI/D3D11 headers, and
 * pulling in the neptune protocol here would redefine DXGI_FORMAT et al.
 * Its users which test the bits include the transport header themselves. */

/* Which D3D implementation the host has behind an API, as its capset says.
 * Mirrors VIRGL_RENDERER_CAPSET_NEPTUNE_BACKEND_* (neptune_hw.h).  Unknown:
 * what is done for one back end's sake is done as for any. */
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
