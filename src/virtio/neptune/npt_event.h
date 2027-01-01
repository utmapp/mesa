/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * A guest HANDLE cannot be signaled directly by the host. Allocate a token
 * and proxy event for each arm. The host retires the corresponding fence when
 * its proxy fires. The guest waiter then signals the original HANDLE and
 * releases the token.
 *
 * An application can reuse a HANDLE for overlapping waits. Each arm therefore
 * needs a distinct token.
 */

#ifndef NPT_EVENT_H
#define NPT_EVENT_H

#include "npt_common.h"

struct npt_device;

/*
 * Always recheck the fence value after waking. Event delivery and feedback
 * travel independently. A reused event can carry a stale signal, and a value
 * can advance without waking the waiter.
 */

void npt_event_init(struct npt_device *dev);
void npt_event_fini(struct npt_device *dev);

/* Call BEFORE the generated thunk so the host's _replace sees the
 * proxy eventfd.  Internally refcounted: the matching RELEASE is
 * driven by the waiter thread when the last in-flight arm completes. */
/* Arms a single-use host proxy for one wait on hEvent; returns the
 * minted token (nonzero) to embed in the wire call's HANDLE slot, or 0
 * on failure.  The waiter releases the token after completion. */
uint64_t npt_event_arm(struct npt_device *dev, void *hEvent);

/* Single-use token arm returning the caller-owned sync_file fd (-1 on
 * failure).  Pair a successful arm with npt_event_release_token after
 * the fd's wait completes; failures self-release.  The token must be
 * process-unique and never reused (host proxies are one-shot). */
int npt_event_arm_token_fd(struct npt_device *dev, uint64_t token);
void npt_event_release_token(struct npt_device *dev, uint64_t token);

/* Submit a D3D11 frame gate to the dedicated frame queue. */
bool npt_event_d3d11_gate(struct npt_device *dev, void *fence, uint64_t value,
                          const uint32_t *primaries, unsigned primary_count,
                          uint32_t *out_sync, uint64_t *out_sync_value);

/* Submit EVENT_FENCE11_SIGNAL on the frame queue's CPU timeline after the
 * optional order point. Return without waiting for completion. A device
 * without a gate cannot submit this signal. */
bool npt_event_d3d11_raise(struct npt_device *dev, void *fence,
                           uint64_t value, const void *raise,
                           size_t raise_size, uint64_t order);

/* Reserve the upper half of the event rings for gates before the first
 * submission. */
uint32_t npt_event_reserve_gate_rings(struct npt_device *dev);

/* Combine the start signal and completion wait in one hardware queue
 * submission on the caller's gate ring. */
bool
npt_event_gate_submit(struct npt_device *dev, uint32_t gate_ring,
                      const void *start, size_t start_size,
                      uint64_t drain_fence_id, uint64_t drain_value,
                      bool (*submit)(void *data, uint32_t ring_idx,
                                     const void *cmd, size_t size),
                      void *data);

/* Submit GATE_WAIT on gate_ring. The host retires the submission when the
 * drain fence reaches value. Register that fence with the host before
 * submission and serialize submissions per queue. */
bool npt_event_gate_arm(struct npt_device *dev, uint32_t gate_ring,
                        uint64_t fence_obj_id, uint64_t value,
                        bool (*submit)(void *data, uint32_t ring_idx,
                                       const void *cmd, size_t size),
                        void *data);

#if defined(_WIN32) || defined(__WINE__)
/* Return the calling thread's auto-reset Win32 event (HANDLE) for blocking
 * waits, or NULL if it cannot be created (npt_wait_win32.c). A late signal for
 * an earlier wait can still arrive, so drain the event with
 * WaitForSingleObject(h, 0) before each arm. */
void *npt_event_thread_temp_event(void);

/* Fence hooks for npt_event_block_until_value. */
struct npt_event_block_ops {
   /* Cheap completion test: the feedback slot where that is trustworthy,
    * the authoritative read otherwise. */
   bool (*reached)(void *self, uint64_t value);
   /* Authoritative (synchronous) completion test, used periodically to
    * cross-check a wedged feedback publish path. */
   bool (*reached_sync)(void *self, uint64_t value);
   /* Ask the host to signal `token` once the fence reaches `value`. */
   void (*arm)(void *self, uint64_t value, uint64_t token);
   /* Names the interface in the stall log ("d3d11" / "d3d12"). */
   const char *name;
};

/* Implement SetEventOnCompletion(value, NULL) on the guest. Blocking the host
 * dispatch thread would also block a Signal queued behind the wait on the
 * same ring. Recheck the fence value after every wakeup because an event
 * alone does not prove completion. */
void npt_event_block_until_value(struct npt_device *dev,
                                 const struct npt_event_block_ops *ops,
                                 void *self, uint64_t value);
#endif

#endif /* NPT_EVENT_H */
