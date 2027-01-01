/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The host caps snapshots of a Neptune host (triton_host_caps_list.c).
 */

#ifndef TRITON_HOST_CAPS_LIST_H
#define TRITON_HOST_CAPS_LIST_H

#include "triton_host_caps.h"

#ifdef __cplusplus
extern "C" {
#endif

/* enum triton_backend (triton_neptune.h) as a word for the log. */
const char *triton_host_backend_name(UINT backend);

/* Fill \p out from the host's published list of D3D capabilities (the
 * D3D12 entries; npt_capset_d3d_entry).  An entry is taken only when its
 * size is the one of the structure here: one of another size is as absent,
 * and the handler keeps its zero fill for that field.  out->probed is
 * whether the host made a D3D12 device to answer from; what the list does
 * not carry of a back end a Neptune host offers D3D12 on (its feature
 * level, how it lays out a ROW_MAJOR texture) is filled in as such a
 * back end is. */
void triton_host_caps12_from_list(struct triton_host_caps12 *out, UINT backend,
                                  const void *list, UINT list_size);

/* D3D11 twin: the D3D11 entries, and the feature level the host's device
 * reached. */
void triton_host_caps11_from_list(struct triton_host_caps11 *out, UINT backend,
                                  const void *list, UINT list_size);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_HOST_CAPS_LIST_H */
