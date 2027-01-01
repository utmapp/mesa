/*
 * Copyright 2026 Turing Software, LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef VIRTIO_WDDM_NEPTUNE_UAPI_H
#define VIRTIO_WDDM_NEPTUNE_UAPI_H

/*
 * Parts of the kernel driver's interface that are not in virtio_wddm_uapi.h.
 *
 * virtio_wddm_uapi.h is generated from the kernel driver's
 * gpu-wddm/src/uapi.rs and only contains the stable interface.  The structures
 * here are not part of that yet, so the generator leaves them out and this
 * copy is written by hand.  It has to match uapi.rs.  The asserts check the
 * size and the field offsets that the kernel driver uses.
 */

#include <stddef.h>

#include "virtio_wddm_uapi.h"

#define VIRTIO_WDDM_ESCAPE_SHMEM_INFO_TAG 5281957460424475990ull

/**
 * Monitor the shared hostmem mapping window so callers can reclaim unused
 * mappings before a large request.
 */
typedef struct __attribute__((packed)) {
    uint64_t tag;
    /** The window's size, in bytes. */
    uint64_t total_bytes;
    /** Bytes occupied by existing blob mappings. */
    uint64_t used_bytes;
    /** Largest available contiguous range in bytes. */
    uint64_t largest_free_bytes;
} VIRTIO_WDDM_ShmemInfo;

_Static_assert(sizeof(VIRTIO_WDDM_ShmemInfo) == 32 &&
               offsetof(VIRTIO_WDDM_ShmemInfo, used_bytes) == 16 &&
               offsetof(VIRTIO_WDDM_ShmemInfo, largest_free_bytes) == 24,
               "uapi.rs ShmemInfo");

#endif /* VIRTIO_WDDM_NEPTUNE_UAPI_H */
