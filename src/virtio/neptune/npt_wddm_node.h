/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef NPT_WDDM_NODE_H
#define NPT_WDDM_NODE_H

#include <stdint.h>

/* The virtual contexts, which have no DMA buffer, are on the kernel
 * driver's paging engine: node 1 of virtio_wddm_rs.  The engine ranges of
 * its adapter info describe the engines of hardware queues only, which the
 * contexts with hardware queues are on. */
#define NPT_WDDM_VIRTUAL_NODE 1

/* A fence the host holds until the GPU is done is a command which stays in
 * flight on its node, and the scheduler runs each node's queue by itself:
 * whatever else is queued on that node waits behind it.  So a context which
 * submits such fences (a D3D11 device's frames, a D3D12 queue's gates) takes
 * a node from this range, and no two processes start at the same one while
 * there are enough.  On one node for all, a process which renders slowly
 * holds back the presents of every other one.  The range is the kernel
 * driver's other engines, nodes 8 to 62 of virtio_wddm_rs, which its adapter
 * info does not describe either. */
#define NPT_WDDM_HELD_NODE_FIRST 8
#define NPT_WDDM_HELD_NODE_COUNT (63 - 8)

/* The node for the next such context of this process. */
uint32_t
npt_wddm_held_node(void);

#endif /* NPT_WDDM_NODE_H */
