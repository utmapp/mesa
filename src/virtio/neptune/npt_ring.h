/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Guest-side ring buffer.  Single-producer (guest writes tail) /
 * single-consumer (host writes head) circular buffer over a shmem
 * blob.  A device has one.
 */

#ifndef NPT_RING_H
#define NPT_RING_H

#include "npt_common.h"
#include "npt_cs.h"
#include "npt_profile.h"
#include "npt_renderer.h"
#include "npt_shmem_pool.h"
#include "neptune-protocol/npt_protocol_transport.h"

#include "util/futex.h"

/*
 * Shmem layout (64-byte aligned):
 *   0:   head (host writes, guest reads)
 *   64:  tail (guest writes, host reads)
 *   128: status (host writes, guest reads; NPT_RING_STATUS_*_BIT)
 *   192: circular buffer
 *   192 + buffer_size: extra region
 */

/*
 * Ring lock: bounded test-and-test-and-set spin, then futex park.
 *
 * The common critical section is tens of instructions (space check +
 * two bounded memcpys + tail publish) and every recording thread takes
 * the lock for every wire command -- hundreds of thousands of
 * acquisitions per second.  A kernel-arbitrated mutex convoys at that
 * rate: each contended handoff parks and wakes a thread, and under x64
 * emulation that cost dominates the submit path.
 * The spin phase resolves those handoffs in user space.
 *
 * The lock is NOT bounded-hold, so spinning cannot be the last resort:
 * the holder can sit in npt_ring_wait_space's escalating-sleep backoff
 * (ring full), an upload-drain or virtqueue-seqno wait, or be
 * descheduled (vCPU preemption).  Guest vCPUs share host cores with
 * the render server, so unbounded spinning steals CPU from the very
 * consumer the holder is waiting on.  Past the spin budget, waiters
 * park on the lock word (futex; WaitOnAddress on Windows) and cost
 * nothing until release.
 *
 * States: 0 free, 1 held, 2 held with possible waiters (Drepper
 * "mutex3").  Release wakes one waiter only from state 2, so the
 * uncontended and spin-resolved paths never enter the kernel.
 *
 * The word lives in the heap-allocated npt_ring, not the WC-mapped
 * shmem: ARM64 atomics (and x86 translators lowering LOCK RMWs onto
 * them) fault on write-combining memory.
 */
struct npt_ring_lock {
   atomic_uint v;
};

#define NPT_RING_LOCK_YIELD() thrd_yield()
#if defined(_WIN32)
#  define NPT_RING_LOCK_RELAX() YieldProcessor()
#elif defined(__x86_64__) || defined(__i386__)
#  define NPT_RING_LOCK_RELAX() __builtin_ia32_pause()
#elif defined(__aarch64__)
#  define NPT_RING_LOCK_RELAX() __asm__ __volatile__("isb" ::: "memory")
#else
#  define NPT_RING_LOCK_RELAX() ((void)0)
#endif

static inline void
npt_ring_lock_init(struct npt_ring_lock *l)
{
   atomic_store_explicit(&l->v, 0u, memory_order_relaxed);
}

static inline bool
npt_ring_lock_try(struct npt_ring_lock *l)
{
   unsigned expected = 0u;
   return atomic_compare_exchange_weak_explicit(&l->v, &expected, 1u,
                                                memory_order_acquire,
                                                memory_order_relaxed);
}

static inline void
npt_ring_lock_acquire(struct npt_ring_lock *l)
{
   if (likely(npt_ring_lock_try(l)))
      return;

   /* Spin budget sized for several queued short handoffs; the yield
    * between rounds gives an off-cpu holder a slice to finish. */
   for (unsigned round = 0; round < 4u; round++) {
      for (unsigned spins = 0; spins < 128u; spins++) {
         if (atomic_load_explicit(&l->v, memory_order_relaxed) == 0u &&
             npt_ring_lock_try(l))
            return;
         NPT_RING_LOCK_RELAX();
      }
      NPT_RING_LOCK_YIELD();
   }

#if UTIL_FUTEX_SUPPORTED
   /* Park: advertise waiters with state 2, sleep while it stays 2.
    * The xchg on wake re-asserts 2 because this waiter cannot know it
    * was the last; the cost is one spurious wake on the final release
    * of a contended episode. */
   while (atomic_exchange_explicit(&l->v, 2u, memory_order_acquire) != 0u)
      futex_wait((uint32_t *)(void *)&l->v, 2, NULL);
#else
   for (;;) {
      while (atomic_load_explicit(&l->v, memory_order_relaxed) != 0u)
         NPT_RING_LOCK_YIELD();
      if (npt_ring_lock_try(l))
         return;
   }
#endif
}

static inline void
npt_ring_lock_release(struct npt_ring_lock *l)
{
#if UTIL_FUTEX_SUPPORTED
   if (unlikely(atomic_exchange_explicit(&l->v, 0u,
                                         memory_order_release) == 2u))
      futex_wake((uint32_t *)(void *)&l->v, 1);
#else
   atomic_store_explicit(&l->v, 0u, memory_order_release);
#endif
}

/*
 * Per-thread staging (single-ring model).
 *
 * Submitting a command straight into the ring costs ring->lock plus a
 * tail publish (store-buffer drain, tail store, full fence, status
 * load) and one lock hand-off between every recording thread, per
 * command.  A command whose effects other threads can only
 * observe through a later ordering point -- D3D12 list recording, CPU
 * descriptor writes (registry: staged) -- is instead appended to the
 * calling thread's staging buffer with no shared state touched, and the
 * buffer is copied into the ring under the lock as one burst.  The
 * wire format and the host are unchanged: the host sees the same bytes
 * arrive in bursts.
 *
 * What publishes a stage:
 *  - the owner, before every immediate submit it makes (program order),
 *    when the buffer is full, and at thread exit;
 *  - ExecuteCommandLists, which flushes every stage (the FIFO a single
 *    ring gives at that point: the submission consumes descriptor
 *    writes and recordings from every thread);
 *  - a thread continuing a list another thread recorded
 *    (npt_com_self_ring), and the descriptor-slot tracking in
 *    npt_overrides_d3d12_device.c, which publish the other thread's
 *    stage before appending a dependent command.
 * Everything else a thread submits is immediate and goes through
 * ring->lock as before, after its own stage.
 *
 * A stage is owned by one thread; its lock is taken by the owner for
 * every append and by other threads only to force a flush, so it is
 * uncontended in the common case.  Lock order is stage -> ring; no
 * thread holds its own stage lock while taking another's.
 */
#define NPT_RING_STAGE_SIZE (16u * 1024u)
/* Bounded by the reader masks in the descriptor tracking (one bit per
 * stage); a thread past the limit submits immediately. */
#define NPT_RING_STAGE_MAX  64u

struct npt_ring_stage {
   struct npt_ring_lock lock;
   /* NULL once the ring is destroyed; the owner then frees the stage at
    * exit.  Guarded by lock. */
   struct npt_ring *ring;
   uint32_t index;
   /* Bytes staged; read racily by other threads to skip empty stages. */
   _Atomic uint32_t used;
   /* Flushes completed.  A command appended while epoch == e is
    * published by flush e + 1.  Never rewinds, across adoption too. */
   _Atomic uint64_t epoch;
   /* Cleared by the owning thread at exit; a later thread adopts the
    * stage.  Guarded by lock. */
   bool live;
   /* The owner's latest append (npt_ring_stage_ref); owner-private. */
   uint64_t last_ref;
   uint8_t buf[NPT_RING_STAGE_SIZE];
};

/* Names one staged append: (index + 1) << 48 | epoch at the append.
 * 0 = nothing staged (the command went straight to the ring). */
typedef uint64_t npt_ring_stage_ref;

static inline uint32_t
npt_ring_stage_ref_index(npt_ring_stage_ref ref)
{
   return (uint32_t)(ref >> 48);
}

struct npt_ring_layout {
   size_t head_offset;
   size_t tail_offset;
   size_t status_offset;

   size_t buffer_offset;
   size_t buffer_size;

   size_t extra_offset;
   size_t extra_size;

   size_t shmem_size;
};

struct npt_device;

#define NPT_RING_EDGE_SEEN_SLOTS 8u

/* A peer ring's published position, as snapshotted for an ordering
 * edge. */
struct npt_ring_edge {
   uint64_t ring_id;
   uint32_t seqno;
};

/* What a D3D11 device's ring needs to put its GPU work behind the waits its
 * runtime queues on the kernel, which the driver never sees (a keyed
 * mutex's acquire, a fence's Wait).  The stream is cut into segments; the
 * first command recorded in one is preceded by an
 * ID3D11DeviceContext4::Wait(fence, value), and the segment is closed by a
 * raise of the fence to that value (EVENT_FENCE11_SIGNAL) carried in a
 * kernel submission, which the kernel lets through only behind those
 * waits.  The host decodes the stream as it comes; the GPU runs a
 * segment's work when the raise arrives.  A segment is closed by the frame
 * gate, which carries its raise (npt_ring_order_gate; the flush before it
 * leaves the segment open, npt_ring_publish_for_gate), and, by a
 * submission of its own, at any other flush (npt_ring_flush: the caller
 * then waits for progress, in an event, a query or a fence's value) and
 * before anything that waits for the host (a synchronous command, a full
 * ring): the host could be waiting for the work it holds. */
/* How long a segment which waits for an acquire alone records before it is
 * raised by itself, rather than by the frame gate which closes it: a frame
 * which presents within this of its swap chain's buffer acquire raises it
 * with its gate, at no submission of its own; longer work starts on the
 * GPU this long after the acquire at the latest. */
#define NPT_RING_ORDER_RAISE_AFTER_US 500

struct npt_ring_order {
   struct npt_device *dev;
   uint64_t context_id;   /* the immediate context's host id */
   void *fence;           /* the fence's wrapper, which the device keeps */
   uint64_t value;        /* of the last Wait recorded */
   uint64_t raised;       /* of the last raise taken */
   uint32_t open_end;     /* the ring's position after that Wait */
   uint64_t open_tick;    /* when a segment waiting for an acquire alone
                           * opened (npt_ring_ticks; 0: none open) */
   uint64_t raise_after_ticks; /* NPT_RING_ORDER_RAISE_AFTER_US */
   bool always;           /* every segment waits (a shared resource) */
   bool acquired;         /* an acquire since the last raise: the next one
                           * waits for an order point */
   bool recording;        /* the Wait itself is being recorded */
   /* The fields above are under the ring's lock.  A raise is taken under
    * it and submitted after it, by the thread which took it, under
    * raise_mutex: the frame queue gets the raises in the order of their
    * values.  due: the last raise taken (written under the ring's lock);
    * point_due: one taken since the last submission waits for an order
    * point; sent: the last submitted (written under raise_mutex). */
   mtx_t raise_mutex;
   _Atomic uint64_t due;
   _Atomic bool point_due;
   _Atomic uint64_t sent;
};

struct npt_ring {
   uint64_t id;
   struct npt_renderer *renderer;
   struct npt_renderer_shmem *shmem;

   uint32_t buffer_size;
   uint32_t buffer_mask;

   const volatile atomic_uint *head;
   volatile atomic_uint *tail;
   volatile atomic_uint *status;
   /* Host-written once at ring create: the backend workaround flags word
    * (NPT_WA_* | NPT_WA_FLAGS_PRESENT). Read by npt_device_workaround_flags(). */
   const volatile atomic_uint *wa_word;
   void *buffer;
   void *extra;

   uint32_t cur;

   struct npt_ring_lock lock;

   /* Doorbell rule (npt_ring_doorbell_locked): the host parks only after
    * the ring's idle timeout without work, so it can be parked only when a
    * submit follows the previous one by at least that long.  In
    * npt_ring_ticks() units, under ring->lock. */
   uint64_t doorbell_last_submit;
   uint64_t doorbell_idle_ticks;

   /* Set under lock when a submit may find the host parked; the doorbell
    * itself (a kernel escape through the renderer) fires after the
    * lock is dropped.  Lock-held waits on host progress must flush it
    * first or a parked host never wakes to make that progress. */
   bool notify_pending;

   /* A deferred ring (npt_ring_set_deferred) stores its tail when the
    * stream is flushed and not at every command: published is the
    * position the host has been shown, which is cur on any other ring.
    * Under lock. */
   bool deferred;
   uint32_t published;
   /* A D3D11 device's ring whose GPU work runs behind the waits its
    * runtime queues on the kernel (npt_ring_order_init); NULL on any other.
    * Under lock. */
   struct npt_ring_order *order;
   /* Non-NULL: not a ring but a D3D12 command list's recorder
    * (npt_recorder.h); only id, renderer and this field are set.  Every
    * entry point which may be given one checks this first.  Under no
    * lock: the list's one recording thread. */
   struct npt_recorder *recorder;

   /* Bump allocator for per-call reply windows.  Each sync submission
    * carves a region and SET_REPLY_STREAMs it just before the command,
    * so concurrent sync calls don't fight over a fixed slot. */
   struct npt_shmem_pool reply_pool;

   /* Indirect ("upload") shmem: commands larger than direct_size are
    * copied here and referenced by EXECUTE_COMMAND_STREAM (res_id,
    * offset, size).  Keeps the ring small while allowing multi-MiB
    * RESOURCE_UPDATE.  Doubles on demand; resets to offset 0 once the
    * host has caught up past upload_horizon_seqno. */
   struct npt_renderer_shmem *upload_shmem;
   uint32_t upload_size;
   uint32_t upload_used;
   uint32_t upload_horizon_seqno;

   /* buffer_size >> NPT_RING_DIRECT_ORDER. */
   uint32_t direct_size;

   /* Bumped each time npt_ring_relax finds the host heartbeat
    * unchanged; reset when it moves.  At the threshold the renderer is marked lost so a
    * dead host worker fails the device instead of spinning forever. */
   uint32_t watchdog_misses;
   /* When a waiting thread last checked the heartbeat (npt_ring_relax). */
   _Atomic uint64_t watchdog_checked_ns;
   /* When a waiting thread last asked the renderer whether its kernel
    * device is removed (renderer get_device_state). */
   _Atomic uint64_t device_state_checked_ns;
   /* Heartbeat counter (status bits 8..31) as of the last watchdog
    * check. */
   uint32_t heartbeat_seen;
   bool heartbeat_moved;

   /* Virtqueue-seqno roundtrip counter.  Minted outside ring->lock, so
    * seqnos can enter the ring out of order; the host stores the maximum
    * and a wait for an older seqno is already satisfied by a newer one. */
   _Atomic uint64_t roundtrip_next;
   /* Highest peer seqno this ring has already been ordered after, per
    * peer ring: an edge at or below it is redundant (a decode position
    * only advances).  Each slot packs (peer ring id << 32 | seqno) into
    * one word so the lock-free covered-check can never pair one peer's
    * id with another peer's seqno; ring ids are small device-local
    * counters, and 0 is never a ring id.  Written under ring->lock; a
    * stale read only costs a redundant edge. */
   _Atomic uint64_t edge_seen[NPT_RING_EDGE_SEEN_SLOTS];
   uint32_t edge_seen_next;

   struct npt_profile_ring profile;

   /* Global list of live rings for the profile dump walker. */
   struct list_head profile_head;

   /* Per-thread staging (see "Per-thread staging" above).  `staging` is
    * set on a device's ring.  stages[] holds
    * every stage created for this ring, at its index; it only grows
    * (entries and stage_count are published with release, read with
    * acquire) and stages_mutex guards the growth. */
   bool staging;
   mtx_t stages_mutex;
   _Atomic uint32_t stage_count;
   _Atomic(struct npt_ring_stage *) stages[NPT_RING_STAGE_MAX];
};

/* The watchdog of the ring's host worker: at most one check per period
 * (whichever thread calls), and after three checks without a heartbeat the
 * renderer is marked lost.  npt_ring's waits call it; so does the event
 * thread, so that a worker which dies while no thread waits on a ring is
 * found too (npt_event.c).  in_call: the caller is a thread inside a call
 * of the driver, which may also ask the kernel whether the device was
 * removed (at most every NPT_RING_DEVICE_STATE_PERIOD_NS), as Venus does
 * while it waits; a removed device marks the renderer lost. */
void
npt_ring_watchdog_tick(struct npt_ring *ring, bool in_call);

/* The calling thread makes no call of the driver's, for the rest of its
 * life (the event thread, npt_event.c): its waits on a ring do not ask the
 * kernel, whose callbacks the runtime takes only inside a call. */
void
npt_ring_thread_outside_calls(void);

/* Whether the calling thread may ask the kernel what it does not have to:
 * not one npt_ring_thread_outside_calls marked. */
bool
npt_ring_thread_may_ask_kernel(void);

void
npt_ring_get_layout(size_t buf_size, size_t extra_size,
                    struct npt_ring_layout *layout);

struct npt_ring *
npt_ring_create(struct npt_device *device,
                const struct npt_ring_layout *layout,
                uint64_t ring_id);

void
npt_ring_destroy(struct npt_ring *ring);

/* DLL_PROCESS_DETACH on a dynamic unload: free the per-thread stage key. */
void
npt_ring_unload(void);


/* Used for transport commands that must stay ordered with ring
 * commands (notably RESOURCE_UPDATE, which must precede any Draw
 * that reads the buffer); going via submit_cmd would race the ring
 * thread on a different host thread. */
bool
npt_ring_submit_raw(struct npt_ring *ring, const void *data, uint32_t size);

/* `out_seqno` is the value `head` must reach for the bytes to be
 * fully consumed -- the N-slot rename ring uses it to decide when a
 * shmem slot is safe to reuse. */
bool
npt_ring_submit_raw_seqno(struct npt_ring *ring, const void *data,
                          uint32_t size, uint32_t *out_seqno);

/* Submit [header || payload || padding] without forcing the caller to
 * first coalesce into one malloc'd buffer.  Reserves
 * header_size + payload_padded_size bytes in the ring (so the host
 * parser advances correctly), but only memcpy's payload_size bytes
 * from `payload` -- padding tail bytes are left as whatever was
 * already in the ring/upload_shmem.  Used by RESOURCE_UPDATE where
 * payload_size can be multi-MB; saves a malloc + memcpy per
 * subresource on texture initial-data uploads. */
bool
npt_ring_submit_raw_with_payload(struct npt_ring *ring,
                                 const void *header, uint32_t header_size,
                                 const void *payload, uint32_t payload_size,
                                 uint32_t payload_padded_size);

/* Order `ring` after the host's create of `shmem`, once per shmem and
 * ring: every later command on `ring` may name shmem->res_id.  A
 * virtqueue-seqno roundtrip (SUBMIT via the renderer's sync path +
 * matching WAIT through the ring) blocks the ring thread until the
 * host's virtqueue dispatcher has registered the resource.  Call
 * outside ring->lock.  No-op where creates are host-visible on return
 * (npt_renderer::shmem_create_host_visible).
 *
 * Use this rather than a "fresh" flag handed to the first allocation of
 * a new pool shmem: a second thread allocating from the same shmem can
 * reach the ring before the first thread's roundtrip does. */
void
npt_ring_ensure_shmem_visible(struct npt_ring *ring,
                              struct npt_renderer_shmem *shmem);

/* Returns when the host has read the ring as far as seqno, a position
 * already recorded.  The stream is published that far first.  On a queued
 * renderer the wait is in the kernel, on a submission the host answers
 * when its head is there; otherwise, and when that submission cannot be
 * made, the head is polled. */
void
npt_ring_sync_to(struct npt_ring *ring, uint32_t seqno);

/* From now on the ring's tail is stored when something needs the host to
 * have the stream -- npt_ring_flush, a command with a reply, a wait for
 * the host, and every NPT_RING_PUBLISH_WATERMARK bytes recorded -- and
 * not at every command.  Only on a queued renderer; a no-op elsewhere.
 * What the host does with a command is then seen no earlier than the next
 * of those, so everything which waits for the host outside the ring's own
 * waits calls npt_ring_flush first. */
void
npt_ring_set_deferred(struct npt_ring *ring);

/* Shows the host everything this thread has recorded on the ring, and
 * wakes it if it may be parked.  Costs a lock on a ring which is not
 * deferred. */
void
npt_ring_flush(struct npt_ring *ring);

/* npt_ring_flush right before a frame gate (npt_ring_order_gate) on the
 * same thread: the open segment of the ring's order is left for the gate
 * to raise. */
void
npt_ring_publish_for_gate(struct npt_ring *ring);

/* npt_ring_flush as a submission to the kernel, on a queued renderer: the
 * stream recorded so far, with the allocation handles of the primaries it
 * wrote, on the asynchronous queue; the host answers it when it has read
 * the stream.  False when it was not made: on a queued renderer the
 * kernel device is then gone, and the stream is published without waking
 * the host; on any other the ring was flushed as npt_ring_flush
 * does.  *out_sync, the asynchronous queue's progress fence, reaches
 * *out_value when the submission is answered: a wait for it queued on
 * another kernel context orders that context behind the stream. */
bool
npt_ring_flush_submit(struct npt_ring *ring, const uint32_t *primaries,
                      unsigned primary_count, uint32_t *out_sync,
                      uint64_t *out_value);

/* The ring's position, which every command recorded on it moves. */
uint32_t
npt_ring_position(struct npt_ring *ring);

/* Put the GPU work of the ring's stream behind the runtime's waits from
 * now on (struct npt_ring_order): `context_id` is the immediate context's
 * host id, `fence` a fence the host can raise (EVENT_FENCE11_SIGNAL),
 * kept by the caller until npt_ring_order_fini.  Segments wait only when
 * there is something to wait for (npt_ring_order_shared,
 * npt_ring_order_acquired).  False without memory. */
bool
npt_ring_order_init(struct npt_ring *ring, struct npt_device *dev,
                    uint64_t context_id, void *fence);

/* No more of it; the stream recorded so far is raised past first. */
void
npt_ring_order_fini(struct npt_ring *ring);

/* Every segment waits from now on: the device shares a resource, whose
 * keyed mutex holds the device's kernel queues where the driver does not
 * see it. */
void
npt_ring_order_shared(struct npt_ring *ring);

/* Before the runtime acquires a sync token for the device (a fence's Wait):
 * what was recorded so far is raised past first, so it is not held behind
 * the token.  After: the next segment waits, and its raise waits for an
 * order point (npt_renderer_order_point). */
void
npt_ring_order_acquire(struct npt_ring *ring);
void
npt_ring_order_acquired(struct npt_ring *ring);

/* For the frame gate: `submit` is called with the raise which closes the
 * open segment (an EVENT_FENCE11_SIGNAL; NULL and 0 when no segment is
 * open) and the order point its submission waits for (0: none), and
 * submits the gate with it, in the order of the stream's other raises.
 * Returns what `submit` does. */
bool
npt_ring_order_gate(struct npt_ring *ring,
                    bool (*submit)(void *data, const void *raise,
                                   size_t raise_size, uint64_t order),
                    void *data);

/* True once the host's head is past seqno (it has run everything
 * recorded before it). */
bool
npt_ring_seqno_passed(const struct npt_ring *ring, uint32_t seqno);

/* The seqno `head` must reach for everything published on this ring so
 * far to have been decoded.  Reads the shared tail, so it is safe to use
 * as a peer edge target: every byte below it is already visible to the
 * host.  A value racing a concurrent submitter names a later point in
 * the same stream, never an earlier one. */
static inline uint32_t
npt_ring_seqno_now(const struct npt_ring *ring)
{
   return atomic_load_explicit(ring->tail, memory_order_acquire);
}

/* Cross-ring ordering.  Every routine below places a WAIT_PEER edge on
 * `ring` so the HOST decodes nothing further on it until the named peer
 * ring has decoded past the named seqno; the calling guest thread never
 * blocks.  Targets are always positions already published on the peer
 * (its tail, or the seqno a completed submit returned), which keeps
 * the host's waits satisfiable and the edge graph acyclic.  A target at
 * or below the position `ring` was last ordered after is dropped. */

/* Order `ring` after peer `target_id` reaching `target_seqno`.  No-op
 * when target_id is `ring` itself. */
void
npt_ring_order_after(struct npt_ring *ring, uint64_t target_id,
                     uint32_t target_seqno);

/* Same, naming the peer by pointer (for Triton, which cannot see the
 * struct). */
void
npt_ring_order_after_ring(struct npt_ring *ring, const struct npt_ring *target,
                          uint32_t target_seqno);

/* Order `ring` after each listed edge. */
void
npt_ring_order_after_edges(struct npt_ring *ring,
                           const struct npt_ring_edge *edges, uint32_t count);

/* The calling thread's stage index + 1 on `ring`, or 0 when it has none
 * (staging off on the ring, or more than NPT_RING_STAGE_MAX threads). */
uint32_t
npt_ring_stage_self_index(struct npt_ring *ring);

/* The calling thread's latest staged append on `ring`, or 0. */
npt_ring_stage_ref
npt_ring_stage_last_ref(struct npt_ring *ring);

/* Publish the append `ref` names if it is still staged.  A ref on the
 * calling thread's own stage needs nothing: program order covers it. */
void
npt_ring_stage_ensure_flushed(struct npt_ring *ring, npt_ring_stage_ref ref);

/* Publish everything stage `index` (1-based) holds. */
void
npt_ring_stage_flush_index(struct npt_ring *ring, uint32_t index);

/* Publish everything the stages in `mask` hold (bit i = index i + 1). */
void
npt_ring_stage_flush_mask(struct npt_ring *ring, uint64_t mask);

/* Publish everything every stage of `ring` holds, the caller's included. */
void
npt_ring_stage_flush_all(struct npt_ring *ring);

/*
 * Queue a COM_RELEASE for host_id on the device's ring, behind what
 * every thread has staged.  Ring FIFO orders it after every use of the
 * object.
 */
void
npt_ring_send_com_release(struct npt_device *dev, uint64_t host_id);

/* COM_RELEASE for a registration no command names: the surplus one a
 * canonical reply adds to an id whose wrapper the guest already holds.
 * Nothing staged names it, so no stage is published first. */
void
npt_ring_send_com_release_immediate(struct npt_device *dev, uint64_t host_id);

#endif /* NPT_RING_H */
