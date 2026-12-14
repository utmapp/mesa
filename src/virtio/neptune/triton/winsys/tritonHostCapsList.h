/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The host caps snapshots of a Neptune host (tritonHostCapsList.c).
 */

#ifndef TRITON_HOST_CAPS_LIST_H
#define TRITON_HOST_CAPS_LIST_H

#include "tritonHostCaps.h"

#ifdef __cplusplus
extern "C" {
#endif

/* enum triton_backend (tritonNeptune.h) as a word for the log. */
const char *tritonHostBackendName(UINT backend);

/* Fill \p out from the host's published list of D3D capabilities (the
 * D3D12 entries; npt_capset_d3d_entry).  An entry is taken only when its
 * size is the one of the structure here: one of another size is as absent,
 * and the handler keeps its zero fill for that field.  out->probed is
 * whether the host made a D3D12 device to answer from; what the list does
 * not carry of a back end a Neptune host offers D3D12 on (its feature
 * level, how it lays out a ROW_MAJOR texture) is filled in as such a
 * back end is. */
void tritonHostCaps12FromList(struct triton_host_caps12 *out, UINT backend,
                              const void *list, UINT listSize);

/* D3D11 twin: the D3D11 entries, and the feature level the host's device
 * reached. */
void tritonHostCaps11FromList(struct triton_host_caps11 *out, UINT backend,
                              const void *list, UINT listSize);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_HOST_CAPS_LIST_H */
