/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * A recorder: where a D3D12 command list's calls go between its Reset and
 * the time the host is to run them.
 *
 * A recorder keeps a list's calls in memory shared with the host; they
 * reach the ring as references to that memory (EXECUTE_CMD_STREAM) when the
 * list is executed -- or, for a bundle, when it is closed, since its
 * parent's ExecuteBundle is replayed later.  The ring carries one reference
 * per 64 KiB of recording, recording threads never take the ring's lock,
 * and a recording which is never executed never reaches the host.
 *
 * The recorder is a struct npt_ring of its own kind, set as the list
 * wrapper's instance ring, so the generated thunks need nothing: what they
 * submit to it is appended (npt_ring_submit_command).  A command with a
 * reply cannot wait for an answer from memory the host has not been shown;
 * the recording so far is handed over first and the command goes to the
 * device's ring.
 *
 * One thread records a list at a time, so a recorder has no lock.  Its
 * memory comes from the device's pool of chunks and goes back there when
 * the ring has read past the last reference to it.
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

/* A new recording.  One which was never handed over is dropped; one of
 * which the host has a part gets the rest first. */
void
npt_recorder_begin(struct npt_ring *recorder);

/* Appends one command.  False when there was no memory for it: the
 * recording is then lost, and npt_recorder_failed says so until the next
 * npt_recorder_begin. */
bool
npt_recorder_append(struct npt_ring *recorder, const void *data,
                    uint32_t size);

bool
npt_recorder_failed(const struct npt_ring *recorder);

/* Writes references to what was recorded and not yet handed over onto the
 * device's ring; the host runs it when it decodes them.  Nothing to write:
 * no-op, so a list executed twice is handed over once.  A recording which
 * was lost loses the device. */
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
