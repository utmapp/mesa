/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Buffer D3D12 commands between Reset and execution. Publish references to
 * shared chunks on the device ring and retain their storage until the host
 * has consumed them.
 */

#ifndef NPT_RECORDER_H
#define NPT_RECORDER_H

#include <stdbool.h>
#include <stdint.h>

struct npt_device;
struct npt_ring;

#define NPT_RECORDER_CHUNK_SIZE (64u * 1024u)
#define NPT_RECORDER_BLOB_SIZE  (4u * 1024u * 1024u)

/* NULL when the device's lists are not recorded (its renderer is not a
 * queued one) or there is no memory. */
struct npt_ring *
npt_recorder_create(struct npt_device *dev);

void
npt_recorder_destroy(struct npt_ring *recorder);

/* Discard unpublished recordings on reset. If the host already has a prefix,
 * publish the remainder first. */
void
npt_recorder_begin(struct npt_ring *recorder);

/* An allocation failure invalidates the entire recording and returns false.
 */
bool
npt_recorder_append(struct npt_ring *recorder, const void *data,
                    uint32_t size);

bool
npt_recorder_failed(const struct npt_ring *recorder);

/* Publish only new chunks to the device ring. Repeated execution reuses the
 * same recording. An incomplete recording causes device loss. */
void
npt_recorder_hand_over(struct npt_ring *recorder);

/* The ring a recorder's references go to, and which stands in for it
 * wherever a position on a ring is meant; `ring` itself when it is no
 * recorder. */
struct npt_ring *
npt_recorder_wire_ring(struct npt_ring *ring);

/* Device teardown: the pool's memory. */
void
npt_recorder_pool_fini(struct npt_device *dev);

#endif /* NPT_RECORDER_H */
