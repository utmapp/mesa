/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The guest publishes commands through the tail of a shared circular buffer.
 * The host advances the head after decoding them. Guest writers serialize
 * publication so the host sees a single producer.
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

/* Whether ExitProcess has terminated all other threads. A lock that one of
 * them held stays locked. */
bool
npt_process_exiting(void);

/* Call this from DllMain before npt_process_exiting. Each DLL with this code
 * needs its own call, because it can use a ring that another one created. */
void
npt_process_exiting_init(void);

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

   /* Take over the lock of a terminated thread. A DLL can release its device
    * while the process exits. */
   if (npt_process_exiting())
      return;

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
 * Batch command list recording and CPU descriptor writes per thread to avoid
 * locking and publishing the ring for every command. The owner flushes before
 * an immediate submission, when its buffer fills and at thread exit.
 *
 * ExecuteCommandLists consumes work from every thread and flushes all stages.
 * When a command list moves to another thread or a descriptor is reused,
 * publish the previous owner's stage before appending dependent work.
 *
 * Take the stage lock before ring->lock. Never hold one stage lock while
 * acquiring another.
 */
#define NPT_RING_STAGE_SIZE (16u * 1024u)
/* Bounded by the reader masks in the descriptor tracking (one bit per
 * stage); a thread past the limit submits immediately. */
#define NPT_RING_STAGE_MAX  64u
/* How many commands such a thread submits before it looks for a stage again. */
#define NPT_RING_STAGE_RETRY 1000u

struct npt_ring_stage {
   struct npt_ring_lock lock;
   /* The ring that receives the commands, or NULL after its destruction.
    * Guarded by lock, but the owner reads it without the lock. */
   struct npt_ring *ring;
   uint32_t index;
   /* Bytes staged; read racily by other threads to skip empty stages. */
   _Atomic uint32_t used;
   /* Flushes completed.  A command appended while epoch == e is
    * published by flush e + 1.  Never rewinds, across adoption too. */
   _Atomic uint64_t epoch;
   /* Whether a thread owns the stage. Only the owner appends commands. After
    * its exit another thread adopts the stage. Guarded by lock. */
   bool live;
   /* Whether a thread-specific slot names the stage, so that the destructor
    * reports the owner's exit. DeleteFiber can delete that slot while the
    * owner runs. From then on, `owner` shows whether the thread has exited.
    * Guarded by lock. */
   bool slot;
   npt_thread_ref owner;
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

/* The runtime queues fence and keyed mutex waits directly on kernel contexts.
 * To order GPU work after those waits, start each dependent segment with
 * ID3D11DeviceContext4::Wait and send the matching EVENT_FENCE11_SIGNAL
 * through the kernel. The host can decode ahead while the GPU waits for the
 * scheduler to release the signal.
 *
 * A frame gate carries the signal for its segment. Other flushes submit it
 * separately. Close the segment before waiting for a synchronous reply or
 * ring space because host progress may depend on that GPU work. */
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

   /* Last submission time in npt_ring_ticks() units under ring->lock. Only
    * gaps at least as long as the idle timeout require a doorbell. */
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

   /* Reserve a separate reply window for each synchronous call so concurrent
    * callers can decode independently. */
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

/* Check the worker heartbeat at most once per period across all callers.
 * Three missed checks mark the renderer lost. The event thread checks even
 * when no thread waits on a ring. Only callers inside the driver may query
 * kernel device removal. */
void
npt_ring_watchdog_tick(struct npt_ring *ring, bool in_call);

/* The calling thread makes no call of the driver's, for the rest of its
 * life (the event thread, npt_event.c): its waits on a ring do not ask the
 * kernel, whose callbacks the runtime takes only inside a call. */
void
npt_ring_thread_outside_calls(void);

/* Check whether the thread can issue optional kernel calls. See
 * npt_ring_thread_outside_calls. */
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

/* Make the host resource ID visible once per shared memory object and ring.
 * Pair a synchronous virtqueue submission with a sequence wait on the ring.
 * Skip this step when creation already waits for host registration. Call
 * outside ring->lock.
 *
 * A flag on the first pool allocation is insufficient. A second thread can
 * submit another allocation from the same pool before the first reaches the
 * ring. */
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

/* On queued renderers, defer publishing the tail until a flush, a request for
 * a reply, a wait for space or the publication watermark. Callers waiting for
 * host progress outside the ring must flush first. */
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

/* Submit the published stream and written primary allocations on the
 * asynchronous queue. The progress fence *out_sync reaches *out_value after
 * host decoding. Other contexts can queue a wait for that value.
 *
 * Return false after a normal flush on transports without queues. A queued
 * submission failure also returns false and marks the renderer lost. */
bool
npt_ring_flush_submit(struct npt_ring *ring, const uint32_t *primaries,
                      unsigned primary_count, uint32_t *out_sync,
                      uint64_t *out_value);

/* The ring's position, which every command recorded on it moves. */
uint32_t
npt_ring_position(struct npt_ring *ring);

/* Order the immediate context's GPU work after kernel waits. Keep the
 * CPU-signallable fence alive until npt_ring_order_fini. Only segments with a
 * shared resource or outstanding acquire need a wait. Return false on
 * allocation failure. */
bool
npt_ring_order_init(struct npt_ring *ring, struct npt_device *dev,
                    uint64_t context_id, void *fence);

/* No more of it; the stream recorded so far is raised past first. */
void
npt_ring_order_fini(struct npt_ring *ring);

/* Enable waits for every segment. Keyed mutex operations on shared resources
 * can block the kernel queues without a call to this driver. */
void
npt_ring_order_shared(struct npt_ring *ring);

/* Signal preceding work before the runtime acquires its sync token. The next
 * segment waits for a signal ordered after acquisition through
 * npt_renderer_order_point. */
void
npt_ring_order_acquire(struct npt_ring *ring);
void
npt_ring_order_acquired(struct npt_ring *ring);

/* Pass the closing signal and its order point to submit with the frame gate.
 * An empty segment supplies NULL and zero. Preserve signal order and return
 * the callback's result. */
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

/* WAIT_PEER blocks host decoding on this ring without blocking the guest
 * thread. Target only positions already published by the peer so dependencies
 * remain acyclic. Skip waits covered by an earlier dependency. */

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
 * (staging off on the ring, before the first staged command, a stage on
 * another ring, or more than NPT_RING_STAGE_MAX threads).  Read it again for
 * each command: a thread gets a stage when it submits a command, and can lose
 * it when it deletes a fiber. */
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
