/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef NPT_WDDM_NODE_H
#define NPT_WDDM_NODE_H

/* The virtual contexts, which have no DMA buffer, are on the kernel
 * driver's paging engine: node 1 of virtio_wddm_rs.  The engine ranges of
 * its adapter info describe the engines of hardware queues only, which the
 * contexts with hardware queues are on. */
#define NPT_WDDM_VIRTUAL_NODE 1

#endif /* NPT_WDDM_NODE_H */
