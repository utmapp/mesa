/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Guest half of virglrenderer's npt_event.  Pipeline:
 *
 *   override -> npt_event_arm:
 *     REGISTER_EVENT + ARM_EVENT_FENCE + submit_present_fence;
 *     enqueues (sync_fd, hEvent) on the waiter
 *   -> generated thunk; host's _replace swaps in the proxy eventfd
 *   -> host SetEvent(eventfd) -> retire_fence
 *   -> waiter thread's poll() returns -> SetEvent(hEvent) ->
 *      RELEASE_EVENT
 *
 * Tokens are single-use: each arm mints its own, so each wait gets its
 * own host proxy, and the waiter releases it once that arm completes.
 * See npt_event_arm for why keying the proxy by HANDLE cannot work.
 */

#ifndef NPT_EVENT_H
#define NPT_EVENT_H

#include "npt_common.h"

struct npt_device;

/*
 * INVARIANT (stack-wide): any wait loop in this stack must exit on the
 * VALUE, never on the wake alone.  The wake (event/eventfd/KMD fence)
 * and the value (feedback slot / GetCompletedValue) travel independent
 * paths; a wake can be stale (recycled event, sibling gate, earlier
 * arm) and a value can arrive without its wake (lost SetEvent).  Every
 * waiter re-checks the value on wakeup and treats the wake as a hint.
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

/* Windows kernel driver: makes `value` of `fence`, an ID3D11Fence of dev,
 * a value of a kernel monitored fence.  *out_sync reaches *out_sync_value
 * when the host's GPU has reached `value`; see submit_fence_sync in
 * npt_renderer.h.  The caller must have flushed the Signal of `value`, or
 * the kernel fence waits for a frame the host has not been given.  false:
 * the transport has no such fence, or too many are outstanding; the caller
 * then waits for the D3D fence itself. */
bool npt_event_d3d11_fence_sync(struct npt_device *dev, void *fence,
                                uint64_t value, uint32_t *out_sync,
                                uint64_t *out_sync_value);

/* The gate of a D3D11 frame: one submission to the transport's frame queue
 * whose payload is a gate wait on (fence, value), so the submission is
 * answered when the GPU has reached the value -- no reply to wait for and
 * no token to pair.  *out_sync reaches *out_sync_value then; a kernel
 * context made to wait for that is held behind the frame.  primaries are
 * the allocation handles of the primaries the frame ends in.  False where
 * the host's gate does not take a D3D11 fence (NPT_CAPSET_CAP_GATE_D3D11),
 * the transport has no frame queue, or the device kept no gate rings
 * (npt_event_reserve_gate_rings). */
bool npt_event_d3d11_gate(struct npt_device *dev, void *fence, uint64_t value,
                          const uint32_t *primaries, unsigned primary_count,
                          uint32_t *out_sync, uint64_t *out_sync_value);

/* Sets the upper half of the device's event rings aside for gates, before
 * its first arm, and returns how many there are (0: no gates).  Callers may
 * share a gate ring: a gate carries its own arm. */
uint32_t npt_event_reserve_gate_rings(struct npt_device *dev);

/* The gate as one hardware-queue submission whose payload lets the work
 * start and arms the gate (npt_event.c), on the caller's gate ring
 * (npt_event_reserve_gate_rings; queues share them). */
bool
npt_event_gate_submit(struct npt_device *dev, uint32_t gate_ring,
                      const void *start, size_t start_size,
                      uint64_t drain_fence_id, uint64_t drain_value,
                      bool (*submit)(void *data, uint32_t ring_idx,
                                     const void *cmd, size_t size),
                      void *data);

/* Monitored-fence gate (see npt_event.c): has `submit` send, as one fenced
 * submission on gate ring `gate_ring`, a GATE_WAIT on the drain fence
 * reaching `value` as its payload; the host answers the submission when the
 * GPU got there.  The host must know the drain fence before (it does not
 * travel on its ring).  The caller serialises the submissions of one of its
 * queues.  False on failure. */
bool npt_event_gate_arm(struct npt_device *dev, uint32_t gate_ring,
                        uint64_t fence_obj_id, uint64_t value,
                        bool (*submit)(void *data, uint32_t ring_idx,
                                       const void *cmd, size_t size),
                        void *data);

#if defined(_WIN32) || defined(__WINE__)
/* Per-thread cached auto-reset Win32 event (HANDLE) for guest-local
 * blocking waits (the SetEventOnCompletion(v, NULL) form).  Never
 * closed: an arm from a previous wait on this thread may still be
 * outstanding when the wait exits on the value, and its late firing
 * must hit a live handle we own, not a recycled one.  Callers drain
 * it (WaitForSingleObject(h, 0)) before each arm.  NULL on OOM. */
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

/* Block the calling thread until the fence reaches `value`: the
 * SetEventOnCompletion(value, NULL) form, served guest-side.  Never
 * forward that form to the host, which would service it with the
 * backend's own blocking SEOC(NULL) on the ring's dispatch thread --
 * head-of-line for every other guest thread on that ring, and a deadlock
 * when the Signal that satisfies it is queued behind the blocked ring
 * (unwedged only by TDR).  The arm is a wake hint; the value ends the
 * wait, per the invariant above. */
void npt_event_block_until_value(struct npt_device *dev,
                                 const struct npt_event_block_ops *ops,
                                 void *self, uint64_t value);
#endif

#endif /* NPT_EVENT_H */
