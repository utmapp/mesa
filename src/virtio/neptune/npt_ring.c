/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#include "npt_ring.h"
#include "npt_workaround.h"
#include "npt_device.h"
#include "npt_profile.h"
#include "npt_recorder.h"
#include "npt_com.h"
#include "npt_event.h"
#include "neptune-protocol/npt_protocol_guest_id3d11devicecontext.h"

#include "util/os_misc.h"
#ifndef _WIN32
#include <errno.h>
#include <sys/resource.h>
#include "util/os_time.h"
#endif

static_assert(ATOMIC_INT_LOCK_FREE >= 1 && sizeof(atomic_uint) == 4,
              "npt_ring requires lock-free 32-bit atomic_uint");

static void
npt_ring_notify(struct npt_ring *ring);

#define NPT_RING_IDLE_TIMEOUT_NS (1000000) /* 1ms */

/* The host monitor's heartbeat period; the watchdog's checks are spaced
 * well beyond it so a healthy host isn't killed. */
#define NPT_RING_WATCHDOG_REPORT_PERIOD_US (3 * 1000 * 1000)

/* buffer_size >> NPT_RING_DIRECT_ORDER threshold. */
#define NPT_RING_DIRECT_ORDER 4u

/* Grows on demand. */
#define NPT_RING_UPLOAD_INITIAL_SIZE (1u << 20)
/* The largest command payload: one of the upload buffer's sizes, which
 * double from the initial one and stay within 32 bits.  No resource a
 * command carries data for is larger. */
#define NPT_RING_UPLOAD_MAX (1u << 30)

/* Grows on demand. */
#define NPT_RING_REPLY_POOL_MIN_SIZE (1u << 20)

/*
 * Adaptive backoff with watchdog.  Once a wait sleeps, check the
 * ring's heartbeat counter (the host stamps it at CREATE_RING and its ring
 * monitor advances it every NPT_RING_WATCHDOG_REPORT_PERIOD_US); too many
 * misses = host worker gone.  `ring` may be NULL when the watchdog isn't
 * wanted (pre-shmem-map paths).
 */
/* Two heartbeat report periods of the host: with max_misses checks, a worker
 * whose counter stands still for ~18 s is gone.  The event thread checks an
 * idle device too, so a monitor thread which the host merely starved for a
 * period or two (load, timer coalescing) must not count. */
#define NPT_RING_WATCHDOG_PERIOD_NS (2ull * NPT_RING_WATCHDOG_REPORT_PERIOD_US * 1000)

/* How often a waiting thread asks the kernel whether its device was
 * removed: a kernel call, so not at every relax. */
#define NPT_RING_DEVICE_STATE_PERIOD_NS (250ull * 1000 * 1000)

/* A removed kernel device ends every wait on the ring, whether or not its
 * host worker still beats: the kernel answers nothing of the device's any
 * more. */
static bool
npt_ring_check_device_state(struct npt_ring *ring, uint64_t now)
{
   struct npt_renderer *renderer = ring->renderer;
   if (!renderer || !renderer->ops.get_device_state)
      return true;
   uint64_t last = atomic_load_explicit(&ring->device_state_checked_ns,
                                        memory_order_relaxed);
   if (now - last < NPT_RING_DEVICE_STATE_PERIOD_NS ||
       !atomic_compare_exchange_strong(&ring->device_state_checked_ns, &last,
                                       now))
      return true;
   if (renderer->ops.get_device_state(renderer))
      return true;
   npt_log("watchdog: ring %llu: the kernel device was removed; marking "
           "renderer lost", (unsigned long long)ring->id);
   npt_renderer_set_lost(renderer);
   return false;
}

void
npt_ring_watchdog_tick(struct npt_ring *ring, bool in_call)
{
   const uint32_t max_misses = 3;

   if (!ring || !ring->status)
      return;
   /* Found already: the renderer stays lost. */
   if (ring->renderer && npt_renderer_is_lost(ring->renderer))
      return;

   const uint64_t now = npt_profile_now_ns();
   if (in_call && !npt_ring_check_device_state(ring, now))
      return;

   /* One check per period for the ring, whichever thread makes it:
    * several threads waiting at once would otherwise each count the
    * same beat as a miss. */
   uint64_t last = atomic_load_explicit(&ring->watchdog_checked_ns,
                                        memory_order_relaxed);
   if (now - last < NPT_RING_WATCHDOG_PERIOD_NS ||
       !atomic_compare_exchange_strong(&ring->watchdog_checked_ns, &last,
                                       now))
      return;
   const uint32_t status =
      atomic_load_explicit(ring->status, memory_order_seq_cst);
   if (status & NPT_RING_STATUS_FATAL_BIT)
      return;
   const uint32_t beat = status >> NPT_RING_STATUS_HEARTBEAT_SHIFT;
   /* Only a counter seen moving off zero is judged (as the host expects): a
    * host which does not monitor the ring leaves it at 0.  A mapping torn
    * down to the zero page later still counts: the counter changes to 0
    * first and then stands still. */
   if (beat)
      ring->heartbeat_moved = true;
   if (!ring->heartbeat_moved)
      return;
   /* The monitor ticks the counter from its own host thread, so it
    * keeps moving while the ring thread sits in a long command and
    * stops only when the worker process is gone or frozen.  Checks
    * here are at least three report periods apart, so a counter that
    * stands still across max_misses checks is a dead worker: mark the
    * renderer lost so every wait bails and the runtime removes the
    * device, instead of waiting forever for a reply nobody will write.
    * A counter which moved and then reads 0 counts too: a mapping torn
    * down to the zero page (WDDM TDR removed the D3DKMT device).  A ring
    * whose CREATE_RING never reached the host loses the renderer where
    * it was refused (npt_renderer_submit_cmd). */
   if (beat != ring->heartbeat_seen) {
      ring->heartbeat_seen = beat;
      ring->watchdog_misses = 0;
   } else if (++ring->watchdog_misses >= max_misses) {
      const uint32_t head =
         atomic_load_explicit(ring->head, memory_order_acquire);
      const uint32_t tail =
         atomic_load_explicit(ring->tail, memory_order_acquire);
      npt_log("watchdog: ring %llu heartbeat stopped at %u for %u "
              "checks, status=0x%x head=%u tail=%u cur=%u -- "
              "host worker gone; marking renderer lost",
              (unsigned long long)ring->id, beat, ring->watchdog_misses,
              status, head, tail, ring->cur);
      if (ring->renderer)
         npt_renderer_set_lost(ring->renderer);
      ring->watchdog_misses = 0;
   }
}

/* The thread is outside any call of the driver: the event thread for its
 * life (npt_ring_thread_outside_calls), and a thread flushing its stage on
 * its way out (npt_ring_stage_thread_exit). */
static NPT_TLS bool npt_tl_outside_call;

void
npt_ring_thread_outside_calls(void)
{
   npt_tl_outside_call = true;
}

bool
npt_ring_thread_may_ask_kernel(void)
{
   return !npt_tl_outside_call;
}

static void
npt_ring_relax(struct npt_ring *ring, uint32_t *iter)
{
   /* busy_wait_order=8 (256 yields) hides a virtio-gpu HOST3D blob
    * page-staleness race: each yield is a scheduler slice for the
    * kernel to reconcile the guest VMA with the host memfd pages.  A
    * shorter budget lets reply reads see stale pre-submission bytes. */
   const uint32_t busy_wait_order = 8;
   const uint32_t base_sleep_us = 160;
   (*iter)++;
   if (*iter < (1u << busy_wait_order)) {
      thrd_yield();
      return;
   }
   const uint32_t shift = util_last_bit(*iter) - busy_wait_order - 1;
   npt_relax_sleep_us(base_sleep_us << shift);

   /* Once the wait sleeps: the watchdog's checks are a period apart, and
    * the kernel's answer on the device a fraction of one, whatever the
    * thread asks.  The waits on a ring are made inside a call of the
    * driver, but on the event thread and in the flush of an exiting
    * thread's stage. */
   npt_ring_watchdog_tick(ring, !npt_tl_outside_call);
}

void
npt_ring_get_layout(size_t buf_size, size_t extra_size,
                    struct npt_ring_layout *layout)
{
   assert(buf_size && util_is_power_of_two_nonzero(buf_size));

   /* Explicit constants instead of alignas for MinGW portability. */
   layout->head_offset = 0;
   layout->tail_offset = 64;
   layout->status_offset = 128;
   layout->buffer_offset = 192;
   layout->buffer_size = buf_size;
   layout->extra_offset = layout->buffer_offset + buf_size;
   layout->extra_size = extra_size;
   layout->shmem_size = layout->extra_offset + extra_size;
}

static inline uint32_t
npt_ring_load_head(const struct npt_ring *ring)
{
   return atomic_load_explicit(ring->head, memory_order_acquire);
}

static inline void
npt_ring_store_tail(struct npt_ring *ring)
{
   /* Ring shmem is mapped WC (virglrenderer returns
    * VIRGL_RENDERER_MAP_CACHE_WC for the ring blob), so x86 TSO does
    * not order the cmd-data stores against the tail store -- without
    * a drain the consumer can see a new tail value while earlier cmd
    * bytes are still in the producer's WC store buffer.
    *
    * x86: SFENCE drains the WC store buffer, after which a relaxed mov
    * publishes the tail (it cannot reorder ahead of the SFENCE).  A
    * seq_cst store lowers to LOCK/MFENCE instead, and on a WC mapping
    * that MFENCE is far more than the textbook ~30 cycles: it must both
    * drain the WC buffers and fence for global visibility, so SFENCE is
    * the cheaper primitive here.
    *
    * The GCC/Clang SFENCE builtin is gated on __x86_64__/__i386__, which
    * the guest's MSVC (cl.exe) toolchain does not define, so MSVC uses the
    * _mm_sfence() intrinsic (from <intrin.h>, pulled in via windows.h;
    * same intrinsic family as the __rdtsc/_BitScanReverse used elsewhere).
    *
    * ARM64 (and other non-x86): seq_cst lowers to STLR, which is already
    * cheap and is the correct primitive for ordering Normal Non-cacheable
    * stores -- keep seq_cst there.
    *
    * arm64ec must not take the MSVC x86 branch: MSVC defines _M_X64 for it
    * (it uses the x64 ABI for source compatibility) while emitting ARM64
    * code, so that branch would publish the tail with a plain relaxed store
    * on ARM, where nothing would then order it ahead of the submit path's
    * later loads.  seq_cst (STLR) publishes it promptly. */
#if (defined(__x86_64__) || defined(__i386__)) && \
    !defined(_M_ARM64EC) && !defined(__arm64ec__) && \
    __has_builtin(__builtin_ia32_sfence)
   __builtin_ia32_sfence();
   atomic_store_explicit(ring->tail, ring->cur, memory_order_relaxed);
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86)) && \
    !defined(_M_ARM64EC) && !defined(__arm64ec__)
   _mm_sfence();
   atomic_store_explicit(ring->tail, ring->cur, memory_order_relaxed);
#else
   atomic_store_explicit(ring->tail, ring->cur, memory_order_seq_cst);
#endif
   /* Make the tail globally visible before the submit path goes on: a
    * host deciding whether to park reads it, and the doorbell rule only
    * covers work published after that decision (npt_ring_doorbell_locked).
    * The store buffer is already SFENCE-drained on x86, so this is cheap
    * there. */
   atomic_thread_fence(memory_order_seq_cst);
}

static inline uint32_t
npt_ring_load_status(const struct npt_ring *ring)
{
   /* acquire is enough: the producer side only reads status to test
    * IDLE / FATAL bits; release-on-write from host pairs with this. */
   return atomic_load_explicit(ring->status, memory_order_acquire);
}

static inline bool
npt_ring_has_space(const struct npt_ring *ring, uint32_t size)
{
   const uint32_t head = npt_ring_load_head(ring);
   return ring->cur + size - head <= ring->buffer_size;
}

/* A cheap monotonic tick for the doorbell rule, which runs on every
 * submit.  QueryPerformanceCounter is a syscall under Wine on FEX, which
 * a busy recording thread would pay on every submit, so x86/x64 builds
 * read the TSC, its rate calibrated once against QPC.  Native arm64
 * Windows reads QPC in user mode, so keeps it. */
#if defined(_WIN32) && !defined(_M_ARM64EC) && !defined(__arm64ec__) && \
    (defined(__x86_64__) || defined(__i386__) || defined(_M_IX86) || \
     defined(_M_X64))
#define NPT_RING_TICKS_TSC 1
#ifdef _MSC_VER
#include <intrin.h>
#else
#include <x86intrin.h>
#endif
#endif

static inline uint64_t
npt_ring_ticks(void)
{
#if defined(NPT_RING_TICKS_TSC)
   return __rdtsc();
#elif defined(_WIN32)
   LARGE_INTEGER c;
   QueryPerformanceCounter(&c);
   return (uint64_t)c.QuadPart;
#else
   return (uint64_t)os_time_get_nano();
#endif
}

/* npt_ring_ticks() per second. */
static uint64_t
npt_ring_tick_hz(void)
{
   static uint64_t hz;
   if (hz)
      return hz;
#if defined(NPT_RING_TICKS_TSC)
   LARGE_INTEGER f, q0, q1;
   QueryPerformanceFrequency(&f);
   QueryPerformanceCounter(&q0);
   const uint64_t t0 = __rdtsc();
   do {
      QueryPerformanceCounter(&q1);
   } while (q1.QuadPart - q0.QuadPart < f.QuadPart / 500); /* 2 ms */
   const uint64_t t1 = __rdtsc();
   hz = (t1 - t0) * (uint64_t)f.QuadPart / (uint64_t)(q1.QuadPart - q0.QuadPart);
#elif defined(_WIN32)
   LARGE_INTEGER f;
   QueryPerformanceFrequency(&f);
   hz = (uint64_t)f.QuadPart;
#else
   hz = 1000000000ull;
#endif
   return hz;
}

/* A deferred ring shows the host its stream at least this often, so that
 * the host decodes a long stream while the rest of it is recorded. */
#define NPT_RING_PUBLISH_WATERMARK (256u * 1024u)

static void
npt_ring_request_notify_locked(struct npt_ring *ring);

/* Caller holds ring->lock, after recording.  Whether the tail is to be
 * stored now: always, unless the ring is deferred and has recorded less
 * than the watermark since the host was last shown it. */
static inline bool
npt_ring_publish_due(const struct npt_ring *ring)
{
   return !ring->deferred ||
          ring->cur - ring->published >= NPT_RING_PUBLISH_WATERMARK;
}

/* Caller holds ring->lock, after publishing the tail.  The host parks only
 * after the ring's idle timeout without work, and it saw this ring's
 * previous submit no earlier than that submit was made, so it can be
 * parked only if this submit follows the previous one by at least the idle
 * timeout: ring exactly then.  One doorbell per idle gap, and nothing here
 * depends on host-written state reaching this side in time. */
static inline void
npt_ring_doorbell_locked(struct npt_ring *ring)
{
   const uint64_t now = npt_ring_ticks();
   if (now - ring->doorbell_last_submit >= ring->doorbell_idle_ticks)
      npt_ring_request_notify_locked(ring);
   ring->doorbell_last_submit = now;
}

/* Caller holds ring->lock.  Shows the host everything recorded.  kick:
 * ring the doorbell if the host may be parked.  A caller which hands the
 * host a submission of this ring next passes false: that wakes the ring's
 * thread, and it reads the tail then. */
static void
npt_ring_publish_locked(struct npt_ring *ring, bool kick)
{
   if (ring->published == ring->cur ||
       (ring->renderer && npt_renderer_runtime_gone(ring->renderer)))
      return;
   npt_ring_store_tail(ring);
   ring->published = ring->cur;
   if (kick)
      npt_ring_doorbell_locked(ring);
   else
      ring->doorbell_last_submit = npt_ring_ticks();
}

/* Caller holds ring->lock.  Defer the doorbell to unlock: the escape
 * ioctl behind npt_ring_notify (and the renderer CS it takes) must not
 * run under the ring lock on the submit fast path, where waiters spin.
 * The profile count stays here -- it equals doorbells delivered, since
 * each pending transition fires exactly one notify (flush or unlock),
 * and ring->profile is only written under the lock. */
static void
npt_ring_request_notify_locked(struct npt_ring *ring)
{
   if (ring->notify_pending)
      return;
   ring->notify_pending = true;
   npt_profile_record_notify(&ring->profile);
}

/* Caller holds ring->lock.  A parked host advances head only after
 * the doorbell, so deliver a deferred one before any lock-held wait
 * on host progress. */
static void
npt_ring_flush_notify_locked(struct npt_ring *ring)
{
   if (ring->notify_pending) {
      ring->notify_pending = false;
      npt_ring_notify(ring);
   }
}

static struct npt_ring_order *
npt_ring_order_due_locked(struct npt_ring *ring);
static bool
npt_ring_order_submit(struct npt_ring_order *o, struct npt_renderer *renderer,
                      bool (*gate)(void *data, const void *raise,
                                   size_t raise_size, uint64_t order),
                      void *data);

/* Drop ring->lock, then deliver any deferred doorbell.  Late delivery
 * is safe: the host re-reads the tail before it parks and takes
 * ring->mutex to do so, so a doorbell that lands after its decision
 * still finds it in the wait. */
static void
npt_ring_unlock_and_notify(struct npt_ring *ring)
{
   const bool notify = ring->notify_pending;
   ring->notify_pending = false;
   struct npt_ring_order *raise = npt_ring_order_due_locked(ring);
   npt_ring_lock_release(&ring->lock);
   if (notify)
      npt_ring_notify(ring);
   /* A raise taken under the lock (npt_ring_order_raise_locked) goes now:
    * its kernel calls are not made under the lock the stream's recording
    * takes. */
   if (unlikely(raise))
      npt_ring_order_submit(raise, ring->renderer, NULL, NULL);
}

/* ---------- per-thread staging (npt_ring.h, "Per-thread staging") ---------- */

static NPT_TLS struct npt_ring_stage *npt_tl_stage;

static tss_t npt_stage_key;
static bool npt_stage_key_ok;
static _Atomic int npt_stage_key_state;

static void
npt_ring_stage_flush_locked(struct npt_ring_stage *stage);

static bool
npt_ring_submit_locked(struct npt_ring *ring, const void *data,
                       uint32_t size);

static void
npt_ring_stage_thread_exit(void *data);

#ifdef _WIN32
typedef BOOLEAN(WINAPI *npt_shutdown_fn)(void);
/* ntdll's RtlDllShutdownInProgress, looked up with the stage key: the
 * destructor runs only on a thread that made a stage, so the lookup is
 * done by then, and never at exit, where the loader's locks may belong
 * to a thread which is already gone. */
static npt_shutdown_fn npt_shutdown_in_progress;
#endif

/* Create the stage key, and on Windows find what tells its destructor that
 * the process is exiting. */
static bool
npt_ring_stage_key_init(void)
{
#ifdef _WIN32
   HMODULE ntdll = GetModuleHandleA("ntdll.dll");
   if (ntdll)
      npt_shutdown_in_progress = (npt_shutdown_fn)(void *)GetProcAddress(
         ntdll, "RtlDllShutdownInProgress");
#endif
   return tss_create(&npt_stage_key, npt_ring_stage_thread_exit) ==
          thrd_success;
}

/* Whether the process is exiting.  ExitProcess kills every other thread
 * before the exiting one runs the thread-exit destructors, so a lock one
 * of them held stays held for good; nothing may wait on one then. */
static inline bool
npt_process_exiting(void)
{
#ifdef _WIN32
   return npt_shutdown_in_progress && npt_shutdown_in_progress();
#else
   return false;
#endif
}

/* A try that fails only when the lock is held: npt_ring_lock_try's weak
 * compare-exchange may also fail spuriously. */
static bool
npt_ring_lock_try_strong(struct npt_ring_lock *l)
{
   while (atomic_load_explicit(&l->v, memory_order_relaxed) == 0u) {
      if (npt_ring_lock_try(l))
         return true;
   }
   return false;
}

/* Process exit: publish what the thread staged, where nothing has to wait
 * for it -- both locks free, and room in the ring now.  A lock still held
 * belongs to a thread ExitProcess killed, and the host may never make
 * room.  The stage itself goes with the process.  What it writes is the
 * stage alone: no Wait of the device's order goes before it, outside a
 * call of the driver (npt_ring_order_open_locked). */
static void
npt_ring_stage_exit_flush(struct npt_ring_stage *stage)
{
   if (!npt_ring_lock_try_strong(&stage->lock))
      return;
   struct npt_ring *ring = stage->ring;
   const uint32_t used =
      atomic_load_explicit(&stage->used, memory_order_relaxed);
   if (ring && used && npt_ring_lock_try_strong(&ring->lock)) {
      /* Nothing after this publishes the tail: show the host all of it.
       * Without a doorbell: that is a kernel call under the renderer's
       * lock, which may belong to a thread ExitProcess killed.  A host
       * which does not read it before the process's context goes drops
       * it with the context. */
      bool sent = false;
      if (npt_ring_has_space(ring, used) &&
          npt_ring_submit_locked(ring, stage->buf, used)) {
         npt_ring_publish_locked(ring, false);
         sent = true;
      }
      ring->notify_pending = false;
      npt_ring_lock_release(&ring->lock);
      /* As npt_ring_stage_flush_locked: code that still runs on this
       * thread (another DLL's detach) must not send the bytes again. */
      if (sent) {
         atomic_store_explicit(&stage->used, 0, memory_order_relaxed);
         atomic_store_explicit(
            &stage->epoch,
            atomic_load_explicit(&stage->epoch, memory_order_relaxed) + 1,
            memory_order_release);
      }
   }
   npt_ring_lock_release(&stage->lock);
}

/* Thread exit: publish what the thread still holds and hand the stage
 * over for adoption -- or free it, when the ring went first.  At process
 * exit the stage or ring lock may belong to a thread which is already
 * gone, so it publishes only what it can without waiting. */
static void
npt_ring_stage_thread_exit(void *data)
{
   struct npt_ring_stage *stage = data;
   /* Under the loader's lock, in no call of the driver: no segment of the
    * stream is opened or raised from here (npt_ring_order_open_locked). */
   npt_tl_outside_call = true;
   if (npt_process_exiting()) {
      npt_ring_stage_exit_flush(stage);
      return;
   }
   npt_ring_lock_acquire(&stage->lock);
   if (stage->ring) {
      npt_ring_stage_flush_locked(stage);
      stage->live = false;
      npt_ring_lock_release(&stage->lock);
   } else {
      npt_ring_lock_release(&stage->lock);
      free(stage);
   }
   npt_tl_stage = NULL;
   npt_tl_outside_call = false;
}

/* Dynamic unload of the driver: the stage key's destructor is code in this
 * DLL, and the loader does not drop it with the image -- process exit
 * would call it after FreeLibrary.  Freeing the key runs the destructor
 * for every thread's stage now, while the code is still mapped. */
void
npt_ring_unload(void)
{
   if (!npt_stage_key_ok)
      return;
   npt_stage_key_ok = false;
   tss_delete(npt_stage_key);
}

static inline npt_ring_stage_ref
npt_ring_stage_ref_pack(const struct npt_ring_stage *stage, uint64_t epoch)
{
   return ((uint64_t)(stage->index + 1) << 48) | epoch;
}

static inline uint64_t
npt_ring_stage_ref_epoch(npt_ring_stage_ref ref)
{
   return ref & ((1ull << 48) - 1);
}

static struct npt_ring_stage *
npt_ring_stage_at(struct npt_ring *ring, uint32_t index)
{
   if (index >= atomic_load_explicit(&ring->stage_count, memory_order_acquire))
      return NULL;
   return atomic_load_explicit(&ring->stages[index], memory_order_acquire);
}

/* The calling thread's stage on `ring`, created on first use; NULL when
 * the ring does not stage or the thread cannot get one. */
static struct npt_ring_stage *
npt_ring_stage_get(struct npt_ring *ring)
{
   struct npt_ring_stage *stage = npt_tl_stage;
   if (likely(stage && stage->ring == ring))
      return stage;
   if (!ring->staging)
      return NULL;
   if (stage) {
      /* A thread stages on one ring only. */
      if (stage->ring)
         return NULL;
      /* Left over from a destroyed ring: the destroy left it to us.  The
       * slot is cleared too, or the exit destructor frees it again. */
      free(stage);
      npt_tl_stage = NULL;
      if (npt_stage_key_ok)
         tss_set(npt_stage_key, NULL);
      stage = NULL;
   }

   NPT_CALL_ONCE(npt_stage_key_state,
                 npt_stage_key_ok = npt_ring_stage_key_init());

   mtx_lock(&ring->stages_mutex);
   const uint32_t count =
      atomic_load_explicit(&ring->stage_count, memory_order_relaxed);
   /* Adopt the stage of a thread that has exited: its index (and so the
    * bit readers may still hold for it) and epoch carry on, which keeps
    * every reference to it conservative. */
   for (uint32_t i = 0; i < count && !stage; i++) {
      struct npt_ring_stage *old =
         atomic_load_explicit(&ring->stages[i], memory_order_relaxed);
      npt_ring_lock_acquire(&old->lock);
      if (!old->live) {
         old->live = true;
         old->last_ref = 0;
         stage = old;
      }
      npt_ring_lock_release(&old->lock);
   }
   if (!stage && count < NPT_RING_STAGE_MAX) {
      stage = malloc(sizeof(*stage));
      if (stage) {
         npt_ring_lock_init(&stage->lock);
         stage->ring = ring;
         stage->index = count;
         atomic_store_explicit(&stage->used, 0, memory_order_relaxed);
         atomic_store_explicit(&stage->epoch, 0, memory_order_relaxed);
         stage->live = true;
         stage->last_ref = 0;
         atomic_store_explicit(&ring->stages[count], stage,
                               memory_order_release);
         atomic_store_explicit(&ring->stage_count, count + 1,
                               memory_order_release);
      }
   }
   mtx_unlock(&ring->stages_mutex);

   if (stage) {
      npt_tl_stage = stage;
      if (npt_stage_key_ok)
         tss_set(npt_stage_key, stage);
   }
   return stage;
}

/* Caller holds stage->lock. */
static void
npt_ring_stage_flush_locked(struct npt_ring_stage *stage)
{
   const uint32_t used =
      atomic_load_explicit(&stage->used, memory_order_relaxed);
   if (!used)
      return;
   struct npt_ring *ring = stage->ring;
   if (ring) {
      npt_ring_lock_acquire(&ring->lock);
      npt_ring_submit_locked(ring, stage->buf, used);
      npt_profile_record_stage_flush(&ring->profile, used);
      npt_ring_unlock_and_notify(ring);
   }
   atomic_store_explicit(&stage->used, 0, memory_order_relaxed);
   /* Release: a thread that sees the new epoch appends behind the bytes
    * just published (ring positions are handed out under ring->lock). */
   atomic_store_explicit(&stage->epoch,
                         atomic_load_explicit(&stage->epoch,
                                              memory_order_relaxed) + 1,
                         memory_order_release);
}

/* Stage the command; false when it must go straight to the ring. */
static bool
npt_ring_stage_append(struct npt_ring *ring, const void *data, uint32_t size)
{
   if (size > NPT_RING_STAGE_SIZE)
      return false;
   struct npt_ring_stage *stage = npt_ring_stage_get(ring);
   if (!stage)
      return false;
   npt_ring_lock_acquire(&stage->lock);
   if (unlikely(!stage->ring)) {
      npt_ring_lock_release(&stage->lock);
      return false;
   }
   uint32_t used = atomic_load_explicit(&stage->used, memory_order_relaxed);
   if (used + size > NPT_RING_STAGE_SIZE) {
      npt_ring_stage_flush_locked(stage);
      used = 0;
   }
   memcpy(stage->buf + used, data, size);
   atomic_store_explicit(&stage->used, used + size, memory_order_release);
   stage->last_ref = npt_ring_stage_ref_pack(
      stage, atomic_load_explicit(&stage->epoch, memory_order_relaxed));
   npt_ring_lock_release(&stage->lock);
   return true;
}

/* Publish the calling thread's own stage on `ring` -- before every
 * immediate submit, so the thread's wire stream stays in program order. */
static void
npt_ring_stage_flush_self(struct npt_ring *ring)
{
   struct npt_ring_stage *stage = npt_tl_stage;
   if (!stage || stage->ring != ring ||
       !atomic_load_explicit(&stage->used, memory_order_relaxed))
      return;
   npt_ring_lock_acquire(&stage->lock);
   npt_ring_stage_flush_locked(stage);
   npt_ring_lock_release(&stage->lock);
}

static void
npt_ring_stage_flush(struct npt_ring_stage *stage)
{
   if (!atomic_load_explicit(&stage->used, memory_order_acquire))
      return;
   npt_ring_lock_acquire(&stage->lock);
   npt_ring_stage_flush_locked(stage);
   npt_ring_lock_release(&stage->lock);
}

uint32_t
npt_ring_stage_self_index(struct npt_ring *ring)
{
   struct npt_ring_stage *stage = npt_ring_stage_get(ring);
   return stage ? stage->index + 1 : 0;
}

npt_ring_stage_ref
npt_ring_stage_last_ref(struct npt_ring *ring)
{
   struct npt_ring_stage *stage = npt_tl_stage;
   return stage && stage->ring == ring ? stage->last_ref : 0;
}

void
npt_ring_stage_ensure_flushed(struct npt_ring *ring, npt_ring_stage_ref ref)
{
   const uint32_t index = npt_ring_stage_ref_index(ref);
   if (!index)
      return;
   struct npt_ring_stage *stage = npt_ring_stage_at(ring, index - 1);
   if (!stage || stage == npt_tl_stage)
      return;
   if (atomic_load_explicit(&stage->epoch, memory_order_acquire) >
       npt_ring_stage_ref_epoch(ref))
      return;
   npt_ring_lock_acquire(&stage->lock);
   if (atomic_load_explicit(&stage->epoch, memory_order_relaxed) <=
       npt_ring_stage_ref_epoch(ref))
      npt_ring_stage_flush_locked(stage);
   npt_ring_lock_release(&stage->lock);
}

void
npt_ring_stage_flush_index(struct npt_ring *ring, uint32_t index)
{
   if (!index)
      return;
   struct npt_ring_stage *stage = npt_ring_stage_at(ring, index - 1);
   if (stage && stage != npt_tl_stage)
      npt_ring_stage_flush(stage);
}

void
npt_ring_stage_flush_mask(struct npt_ring *ring, uint64_t mask)
{
   for (uint32_t i = 0; mask; i++, mask >>= 1) {
      if (!(mask & 1))
         continue;
      struct npt_ring_stage *stage = npt_ring_stage_at(ring, i);
      if (stage && stage != npt_tl_stage)
         npt_ring_stage_flush(stage);
   }
}

void
npt_ring_stage_flush_all(struct npt_ring *ring)
{
   const uint32_t count =
      atomic_load_explicit(&ring->stage_count, memory_order_acquire);
   for (uint32_t i = 0; i < count; i++) {
      struct npt_ring_stage *stage =
         atomic_load_explicit(&ring->stages[i], memory_order_acquire);
      if (stage)
         npt_ring_stage_flush(stage);
   }
}

/* Ring teardown: detach every stage; a stage whose thread is gone is
 * freed here, a live one by its thread at exit.  Whatever is still
 * staged is dropped with the ring. */
static void
npt_ring_stages_destroy(struct npt_ring *ring)
{
   mtx_lock(&ring->stages_mutex);
   const uint32_t count =
      atomic_load_explicit(&ring->stage_count, memory_order_relaxed);
   for (uint32_t i = 0; i < count; i++) {
      struct npt_ring_stage *stage =
         atomic_load_explicit(&ring->stages[i], memory_order_relaxed);
      npt_ring_lock_acquire(&stage->lock);
      stage->ring = NULL;
      atomic_store_explicit(&stage->used, 0, memory_order_relaxed);
      const bool live = stage->live;
      npt_ring_lock_release(&stage->lock);
      if (!live)
         free(stage);
      atomic_store_explicit(&ring->stages[i], NULL, memory_order_relaxed);
   }
   atomic_store_explicit(&ring->stage_count, 0, memory_order_relaxed);
   mtx_unlock(&ring->stages_mutex);
   mtx_destroy(&ring->stages_mutex);
}

static void
npt_ring_sync_to_locked(struct npt_ring *ring, uint32_t seqno);

static bool
npt_ring_wait_space(struct npt_ring *ring, uint32_t size)
{
   assert(size <= ring->buffer_size);

   /* The ring's memory went with the runtime device: nothing is written
    * into it any more (npt_device_unref_runtime_destroyed). */
   if (unlikely(ring->renderer && npt_renderer_runtime_gone(ring->renderer)))
      return false;

   if (likely(npt_ring_has_space(ring, size)))
      return true;

   /* A full ring converges only if the host has all of it and is awake:
    * wait for the head to be where there is room. */
   npt_ring_sync_to_locked(ring, ring->cur + size - ring->buffer_size);

   /* Wait with adaptive backoff -- raw thrd_yield burns CPU when the
    * host falls behind. */
   uint32_t iter = 0;
   while (!npt_ring_has_space(ring, size)) {
      if (npt_ring_load_status(ring) & NPT_RING_STATUS_FATAL_BIT)
         return false;
      if (ring->renderer && npt_renderer_is_lost(ring->renderer))
         return false;
      if (iter && (iter & 0x7fff) == 0) {
         const uint32_t head =
            atomic_load_explicit(ring->head, memory_order_acquire);
         const uint32_t tail =
            atomic_load_explicit(ring->tail, memory_order_acquire);
         npt_log("wait_space: ring %llu size=%u head=%u tail=%u cur=%u iter=%u",
                 (unsigned long long)ring->id, size, head, tail, ring->cur, iter);
      }
      npt_ring_relax(ring, &iter);
   }

   npt_profile_record_full_wait(&ring->profile, iter);
   return true;
}

/* Wrap-aware write of `size` bytes from `data` starting at `cur`.
 * Does NOT advance ring->cur. */
static void
npt_ring_write_buffer_at(struct npt_ring *ring, uint32_t cur,
                         const void *data, uint32_t size)
{
   const uint32_t offset = cur & ring->buffer_mask;

   if (offset + size <= ring->buffer_size) {
      memcpy((uint8_t *)ring->buffer + offset, data, size);
   } else {
      const uint32_t s = ring->buffer_size - offset;
      memcpy((uint8_t *)ring->buffer + offset, data, s);
      memcpy(ring->buffer, (const uint8_t *)data + s, size - s);
   }
}

static void
npt_ring_write_buffer(struct npt_ring *ring,
                      const void *data, uint32_t size)
{
   npt_ring_write_buffer_at(ring, ring->cur, data, size);
   ring->cur += size;
}

static void
npt_ring_order_open_locked(struct npt_ring *ring);
static void
npt_ring_order_close_locked(struct npt_ring *ring);
static void
npt_ring_order_raise_locked(struct npt_ring *ring);

/* Caller holds ring->lock. */
static bool
npt_ring_submit_locked(struct npt_ring *ring,
                       const void *data, uint32_t size)
{
   if (unlikely(ring->order))
      npt_ring_order_open_locked(ring);
   if (!npt_ring_wait_space(ring, size))
      return false;
   npt_ring_write_buffer(ring, data, size);
   const bool publish = npt_ring_publish_due(ring);
   if (publish) {
      npt_ring_store_tail(ring);
      ring->published = ring->cur;
   }

   const uint32_t status = npt_ring_load_status(ring);
   if (unlikely(status & NPT_RING_STATUS_FATAL_BIT)) {
      npt_log("ring fatal error (ring %llu status=0x%x head=%u tail=%u cur=%u)",
              (unsigned long long)ring->id, status,
              atomic_load_explicit(ring->head, memory_order_relaxed),
              atomic_load_explicit(ring->tail, memory_order_relaxed),
              ring->cur);
      return false;
   }

   if (publish)
      npt_ring_doorbell_locked(ring);

   return true;
}

static bool
npt_ring_submit_dispatch_locked(struct npt_ring *ring, const void *data,
                                uint32_t size);

void
npt_ring_send_com_release(struct npt_device *dev, uint64_t host_id)
{
   if (!dev || !dev->ring || !host_id)
      return;

   /* The last release follows every use of the object in program order,
    * but a use another thread staged (a list recorded on one thread and
    * released from another) is not on the ring yet, and the release
    * would decode ahead of it.  Publish every stage first. */
   npt_ring_stage_flush_all(dev->ring);
   npt_ring_send_com_release_immediate(dev, host_id);
}

void
npt_ring_send_com_release_immediate(struct npt_device *dev, uint64_t host_id)
{
   if (!dev || !dev->ring || !host_id)
      return;

   struct npt_ring *ring = dev->ring;

   struct npt_cmd_com_release header;
   memset(&header, 0, sizeof(header));
   header.header.cmd_type =
      NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_COM,
                             NPT_TRANSPORT_COM_RELEASE);
   header.header.cmd_size = sizeof(header);
   header.header.object_id = host_id;
   npt_ring_submit_raw_with_payload(ring, &header, sizeof(header), NULL, 0, 0);
}

static inline uint64_t
npt_ring_edge_pack(uint64_t ring_id, uint32_t seqno)
{
   assert(ring_id && ring_id <= UINT32_MAX);
   return (ring_id << 32) | seqno;
}

/* Lock-free pre-check: true when `ring` was already ordered after
 * target_id at or beyond seqno. */
static bool
npt_ring_edge_covered(const struct npt_ring *ring, uint64_t target_id,
                      uint32_t seqno)
{
   for (uint32_t i = 0; i < NPT_RING_EDGE_SEEN_SLOTS; i++) {
      const uint64_t e =
         atomic_load_explicit(&ring->edge_seen[i], memory_order_relaxed);
      if ((e >> 32) != target_id)
         continue;
      return (int32_t)((uint32_t)e - seqno) >= 0;
   }
   return false;
}

/* Caller holds ring->lock. */
static void
npt_ring_edge_note_locked(struct npt_ring *ring, uint64_t target_id,
                          uint32_t seqno)
{
   const uint64_t packed = npt_ring_edge_pack(target_id, seqno);
   for (uint32_t i = 0; i < NPT_RING_EDGE_SEEN_SLOTS; i++) {
      if ((atomic_load_explicit(&ring->edge_seen[i], memory_order_relaxed) >>
           32) == target_id) {
         atomic_store_explicit(&ring->edge_seen[i], packed,
                               memory_order_relaxed);
         return;
      }
   }
   /* Evict round-robin: a lost entry only costs a redundant edge. */
   const uint32_t i = ring->edge_seen_next++ % NPT_RING_EDGE_SEEN_SLOTS;
   atomic_store_explicit(&ring->edge_seen[i], packed, memory_order_relaxed);
}

/* Caller holds ring->lock. */
static void
npt_ring_order_after_locked(struct npt_ring *ring, uint64_t target_id,
                            uint32_t seqno)
{
   if (target_id == ring->id || npt_ring_edge_covered(ring, target_id, seqno))
      return;

   struct npt_cmd_wait_peer_ring cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type =
      NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                             NPT_TRANSPORT_RING_WAIT_PEER);
   cmd.header.cmd_size = sizeof(cmd);
   cmd.ring_id = target_id;
   cmd.seqno = seqno;
   if (npt_ring_submit_locked(ring, &cmd, sizeof(cmd)))
      npt_ring_edge_note_locked(ring, target_id, seqno);
}

void
npt_ring_order_after(struct npt_ring *ring, uint64_t target_id,
                     uint32_t target_seqno)
{
   if (!ring || target_id == ring->id ||
       npt_ring_edge_covered(ring, target_id, target_seqno))
      return;
   npt_ring_lock_acquire(&ring->lock);
   npt_ring_order_after_locked(ring, target_id, target_seqno);
   npt_ring_unlock_and_notify(ring);
}

void
npt_ring_order_after_ring(struct npt_ring *ring, const struct npt_ring *target,
                          uint32_t target_seqno)
{
   if (target)
      npt_ring_order_after(ring, target->id, target_seqno);
}

void
npt_ring_order_after_edges(struct npt_ring *ring,
                           const struct npt_ring_edge *edges, uint32_t count)
{
   if (!ring || !count)
      return;
   bool any = false;
   for (uint32_t i = 0; i < count && !any; i++) {
      any = edges[i].ring_id != ring->id &&
            !npt_ring_edge_covered(ring, edges[i].ring_id, edges[i].seqno);
   }
   if (!any)
      return;
   npt_ring_lock_acquire(&ring->lock);
   for (uint32_t i = 0; i < count; i++)
      npt_ring_order_after_locked(ring, edges[i].ring_id, edges[i].seqno);
   npt_ring_unlock_and_notify(ring);
}

/* Wakes the ring's thread on the host.  A queued renderer hands the host a
 * submission of the ring which it answers at once (the head is past the
 * place it names, or will be without anything more from here): the kernel
 * is then told of a ring by its submissions alone, and what the scheduler
 * has of a device is all it was given.  Any other renderer has a command of
 * its own for it, which is also what a queued one falls back to when the
 * kernel refuses the submission.  When neither reaches the host nothing
 * wakes the ring, and a wait for its head would never end: the renderer is
 * lost. */
static void
npt_ring_notify(struct npt_ring *ring)
{
   if (ring->renderer && npt_renderer_queued(ring->renderer)) {
      struct npt_cmd_submit_ring submit;
      uint64_t id;
      memset(&submit, 0, sizeof(submit));
      submit.header.cmd_type =
         NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                NPT_TRANSPORT_RING_SUBMIT);
      submit.header.cmd_size = sizeof(submit);
      submit.ring_id = ring->id;
      submit.seqno = npt_ring_load_head(ring);
      submit.ring_idx = NPT_RING_TIMELINE_ASYNC;
      if (npt_renderer_submit_ring(ring->renderer, NPT_RING_SUBMIT_ASYNC,
                                   &submit, sizeof(submit), NULL, 0, &id))
         return;
   }

   struct npt_cmd_notify_ring cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                                NPT_TRANSPORT_RING_NOTIFY);
   cmd.header.cmd_size = sizeof(cmd);
   cmd.ring_id = ring->id;

   if (!npt_renderer_submit_cmd(ring->renderer, &cmd, sizeof(cmd)) &&
       ring->renderer && npt_renderer_queued(ring->renderer) &&
       !npt_renderer_is_lost(ring->renderer)) {
      npt_log("ring %llu: the kernel took neither a submission nor the "
              "doorbell; the renderer is lost", (unsigned long long)ring->id);
      npt_renderer_set_lost(ring->renderer);
   }
}

static inline bool
npt_ring_seqno_status(const struct npt_ring *ring, uint32_t seqno)
{
   /* The int32 wrap-safe comparison is only valid for a half-counter
    * (~2GB).  A long-lived slot tracker can hold a pending_seqno the
    * ring has long since pumped past, so the gap exceeds INT32_MAX
    * and the comparison wraps to "not reached".  Use the physical
    * invariant (head lags the write pointer by at most buffer_size):
    * if the unsigned distance from seqno to cur is one buffer's
    * worth, head has unconditionally passed it. */
   /* Relaxed read of a non-atomic field: volatile suppresses MSVC's
    * load-hoisting without requiring full atomic semantics. */
   const uint32_t cur = *(const volatile uint32_t *)&ring->cur;
   if ((uint32_t)(cur - seqno) >= ring->buffer_size)
      return true;
   return (int32_t)(npt_ring_load_head(ring) - seqno) >= 0;
}

bool
npt_ring_seqno_passed(const struct npt_ring *ring, uint32_t seqno)
{
   return npt_ring_seqno_status(ring, seqno);
}

static uint32_t
npt_ring_wait_seqno(struct npt_ring *ring, uint32_t seqno)
{
   /* Each yield is a kernel scheduler slice for virtio-gpu page
    * bookkeeping that reconciles the guest VMA with the host memfd
    * pages -- without that, reads after head-advance can see stale
    * bytes. */
   uint32_t iter = 0;
   while (!npt_ring_seqno_status(ring, seqno)) {
      if (npt_ring_load_status(ring) & NPT_RING_STATUS_FATAL_BIT)
         return iter;
      if (ring->renderer && npt_renderer_is_lost(ring->renderer))
         return iter;
      /* Log once per ~32k iters so a wedged caller's target seqno is
       * recoverable from the log alongside the ring's own watchdog. */
      if (iter && (iter & 0x7fff) == 0) {
         const uint32_t head =
            atomic_load_explicit(ring->head, memory_order_acquire);
         const uint32_t tail =
            atomic_load_explicit(ring->tail, memory_order_acquire);
         npt_log("wait_seqno: ring %llu target=%u head=%u tail=%u cur=%u iter=%u",
                 (unsigned long long)ring->id, seqno, head, tail, ring->cur, iter);
      }
      npt_ring_relax(ring, &iter);
   }
   return iter;
}

/* Caller holds ring->lock.  Shows the host the stream and, on a queued
 * renderer, hands it a submission it answers when its head is at seqno;
 * true with that submission's id.  False: the head is to be polled, and the
 * doorbell is owed (requested here, or rung by the publish). */
static bool
npt_ring_sync_submit_locked(struct npt_ring *ring, uint32_t seqno,
                            const uint32_t *primaries, unsigned primary_count,
                            uint64_t *out_id)
{
   if (ring->renderer && npt_renderer_queued(ring->renderer)) {
      if (unlikely(ring->order))
         npt_ring_order_close_locked(ring);
      npt_ring_publish_locked(ring, false);

      struct npt_cmd_submit_ring cmd;
      memset(&cmd, 0, sizeof(cmd));
      cmd.header.cmd_type =
         NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                NPT_TRANSPORT_RING_SUBMIT);
      cmd.header.cmd_size = sizeof(cmd);
      cmd.ring_id = ring->id;
      cmd.seqno = seqno;
      cmd.ring_idx = NPT_RING_TIMELINE_ASYNC;
      if (npt_renderer_submit_ring(ring->renderer, NPT_RING_SUBMIT_ASYNC,
                                   &cmd, sizeof(cmd), primaries,
                                   primary_count, out_id))
         return true;
      /* Not handed over: the publish above rang nothing, so the host hears
       * of the tail by the doorbell (npt_ring_notify), or the renderer is
       * lost and the caller's wait for the head ends on that. */
      npt_ring_request_notify_locked(ring);
      return false;
   }
   npt_ring_publish_locked(ring, true);
   return false;
}

/* Caller holds ring->lock, and keeps it: nothing else is recorded while
 * the host catches up. */
static void
npt_ring_sync_to_locked(struct npt_ring *ring, uint32_t seqno)
{
   if (npt_ring_seqno_status(ring, seqno))
      return;
   uint64_t id = 0;
   const bool submitted =
      npt_ring_sync_submit_locked(ring, seqno, NULL, 0, &id);
   npt_ring_flush_notify_locked(ring);
   /* The host may be held behind a raise taken and not yet submitted: it
    * goes before the wait, which keeps the lock. */
   struct npt_ring_order *raise = npt_ring_order_due_locked(ring);
   if (unlikely(raise))
      npt_ring_order_submit(raise, ring->renderer, NULL, NULL);
   if (submitted)
      npt_renderer_ring_wait(ring->renderer, NPT_RING_SUBMIT_ASYNC, id);
   /* The answer says the head was there; this also ends on a ring or a
    * renderer which is lost. */
   npt_ring_wait_seqno(ring, seqno);
}

void
npt_ring_sync_to(struct npt_ring *ring, uint32_t seqno)
{
   if (npt_ring_seqno_status(ring, seqno))
      return;
   uint64_t id = 0;
   npt_ring_lock_acquire(&ring->lock);
   const bool submitted =
      npt_ring_sync_submit_locked(ring, seqno, NULL, 0, &id);
   npt_ring_unlock_and_notify(ring);
   if (submitted)
      npt_renderer_ring_wait(ring->renderer, NPT_RING_SUBMIT_ASYNC, id);
   npt_ring_wait_seqno(ring, seqno);
}

void
npt_ring_set_deferred(struct npt_ring *ring)
{
   if (!ring || !ring->renderer || !npt_renderer_queued(ring->renderer))
      return;
   npt_ring_lock_acquire(&ring->lock);
   ring->deferred = true;
   npt_ring_lock_release(&ring->lock);
}

void
npt_ring_flush(struct npt_ring *ring)
{
   if (!ring)
      return;
   npt_ring_stage_flush_self(ring);
   npt_ring_lock_acquire(&ring->lock);
   /* A flush is how the caller has the host make progress it then waits
    * for, in an event, a query or a fence's value: what was recorded is
    * not to stay held for a raise. */
   if (unlikely(ring->order))
      npt_ring_order_close_locked(ring);
   npt_ring_publish_locked(ring, true);
   npt_ring_unlock_and_notify(ring);
}

void
npt_ring_publish_for_gate(struct npt_ring *ring)
{
   if (!ring)
      return;
   npt_ring_stage_flush_self(ring);
   npt_ring_lock_acquire(&ring->lock);
   /* The open segment stays open: the gate which follows raises it, so
    * the raise costs no submission of its own (npt_ring_order_gate). */
   npt_ring_publish_locked(ring, true);
   npt_ring_unlock_and_notify(ring);
}

uint32_t
npt_ring_position(struct npt_ring *ring)
{
   npt_ring_lock_acquire(&ring->lock);
   const uint32_t cur = ring->cur;
   npt_ring_lock_release(&ring->lock);
   return cur;
}

bool
npt_ring_flush_submit(struct npt_ring *ring, const uint32_t *primaries,
                      unsigned primary_count, uint32_t *out_sync,
                      uint64_t *out_value)
{
   if (!ring)
      return false;
   npt_ring_stage_flush_self(ring);
   uint64_t id = 0;
   npt_ring_lock_acquire(&ring->lock);
   /* Position, primaries and the submission's place in its queue are taken
    * together: the kernel is told of the streams in the order the host is
    * shown them. */
   const bool submitted =
      npt_ring_sync_submit_locked(ring, ring->cur, primaries, primary_count,
                                  &id);
   npt_ring_unlock_and_notify(ring);
   if (submitted && out_sync && out_value) {
      uint64_t now = 0;
      if (!npt_renderer_ring_progress(ring->renderer, NPT_RING_SUBMIT_ASYNC,
                                      out_sync, &now))
         return false;
      *out_value = id;
   }
   return submitted;
}

/* Wait for the host to consume past the last EXECUTE on this ring
 * (i.e. done reading upload_shmem).  Caller holds ring->lock. */
static void
npt_ring_wait_upload_drained_locked(struct npt_ring *ring)
{
   npt_ring_sync_to_locked(ring, ring->upload_horizon_seqno);
}

/* Caller holds ring->lock.  *out_fresh = a new upload_shmem was
 * just created => caller must roundtrip before the host consumes
 * its res_id (same reason as the reply-pool fresh flag). */
static bool
npt_ring_upload_reserve_locked(struct npt_ring *ring, uint32_t size,
                               uint32_t *out_offset, bool *out_fresh)
{
   *out_fresh = false;
   /* The buffer doubles up to the size: past NPT_RING_UPLOAD_MAX it would
    * not fit 32 bits. */
   if (size > NPT_RING_UPLOAD_MAX)
      return false;
   const uint32_t aligned = (size + 7u) & ~7u;

   if (!ring->upload_shmem || aligned > ring->upload_size) {
      if (ring->upload_shmem) {
         npt_ring_wait_upload_drained_locked(ring);
         npt_renderer_shmem_unref(ring->renderer, ring->upload_shmem);
         ring->upload_shmem = NULL;
      }
      uint32_t new_size = ring->upload_size ? ring->upload_size
                                            : NPT_RING_UPLOAD_INITIAL_SIZE;
      while (new_size < aligned)
         new_size <<= 1;
      ring->upload_shmem = npt_renderer_shmem_create(ring->renderer, new_size);
      if (!ring->upload_shmem) {
         ring->upload_size = 0;
         ring->upload_used = 0;
         return false;
      }
      ring->upload_size = new_size;
      ring->upload_used = 0;
      *out_fresh = true;
   } else if (ring->upload_used + aligned > ring->upload_size) {
      /* Wrap: wait for indirect commands to retire, then reset. */
      npt_ring_wait_upload_drained_locked(ring);
      ring->upload_used = 0;
   }

   *out_offset = ring->upload_used;
   ring->upload_used += aligned;
   return true;
}

/*
 * SUBMIT goes via the sync path so it blocks until QEMU has handed
 * the command to the render server -- which, because the virtqueue
 * preserves order, happens only after any preceding
 * RESOURCE_CREATE_BLOB has reached the resource table.  Takes no ring
 * lock: the wait it pairs with does.
 *
 * The submit must be synchronous: the wait must already be satisfied
 * when the host ring thread reaches it.  An asynchronous submit lets
 * the ring thread genuinely block in WAIT_VIRTQUEUE_SEQNO -- blocking
 * EVERY client of that ring -- while the packet carrying the seqno
 * queues behind the KMD scheduler's bounded set of running commands,
 * whose completions can themselves need the ring to advance.  Where the
 * transport already orders the create, the whole roundtrip is skipped
 * instead (shmem_create_host_visible).
 */
static uint64_t
npt_ring_roundtrip_submit(struct npt_ring *ring)
{
   /* acq_rel: a thread minting a later seqno is thereby ordered after
    * this thread's create submission, which the out-of-order wait
    * argument in npt_ring_ensure_shmem_visible relies on. */
   const uint64_t seqno =
      atomic_fetch_add_explicit(&ring->roundtrip_next, 1,
                                memory_order_acq_rel) + 1;

   struct npt_cmd_submit_virtqueue_seqno submit_cmd;
   memset(&submit_cmd, 0, sizeof(submit_cmd));
   submit_cmd.header.cmd_type =
      NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                             NPT_TRANSPORT_RING_SUBMIT_VQ_SEQNO);
   submit_cmd.header.cmd_size = sizeof(submit_cmd);
   submit_cmd.ring_id = ring->id;
   submit_cmd.seqno = seqno;
   npt_renderer_submit_cmd_sync(ring->renderer, &submit_cmd,
                                sizeof(submit_cmd));
   return seqno;
}

/*
 * WAIT goes on the ring so the ring thread stops before processing the
 * EXECUTE / SET_REPLY_STREAM that references the fresh res_id.  Caller
 * holds ring->lock.
 */
static void
npt_ring_roundtrip_wait_locked(struct npt_ring *ring, uint64_t seqno)
{
   npt_profile_record_roundtrip(&ring->profile);

   struct npt_cmd_wait_virtqueue_seqno wait_cmd;
   memset(&wait_cmd, 0, sizeof(wait_cmd));
   wait_cmd.header.cmd_type =
      NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                             NPT_TRANSPORT_RING_WAIT_VQ_SEQNO);
   wait_cmd.header.cmd_size = sizeof(wait_cmd);
   wait_cmd.ring_id = ring->id;
   wait_cmd.seqno = seqno;
   npt_ring_submit_locked(ring, &wait_cmd, sizeof(wait_cmd));
}

/* A transport that publishes the create to the host before shmem_create
 * returns has already established what the roundtrip establishes. */
static inline bool
npt_ring_needs_create_roundtrip(const struct npt_ring *ring)
{
   return !ring->renderer->shmem_create_host_visible;
}

/* Caller holds ring->lock (upload-shmem growth, mid-reservation). */
static void
npt_ring_roundtrip_locked(struct npt_ring *ring)
{
   if (!npt_ring_needs_create_roundtrip(ring))
      return;
   npt_ring_roundtrip_wait_locked(ring, npt_ring_roundtrip_submit(ring));
}

/*
 * Indirect EXECUTE_COMMAND_STREAM: copy bytes to upload_shmem and
 * place a small reference in the ring.  On fresh upload_shmem, force
 * a virtqueue-seqno roundtrip so the ring thread sees the
 * RESOURCE_CREATE_BLOB before it reads our res_id.  Caller holds
 * ring->lock.
 */
static bool
npt_ring_submit_indirect_locked(struct npt_ring *ring, const void *data,
                                uint32_t size)
{
   uint32_t offset = 0;
   bool upload_fresh = false;
   if (!npt_ring_upload_reserve_locked(ring, size, &offset, &upload_fresh))
      return false;

   memcpy((uint8_t *)ring->upload_shmem->mmap_ptr + offset, data, size);

   if (upload_fresh)
      npt_ring_roundtrip_locked(ring);

   struct npt_cmd_execute_command_stream cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type =
      NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RESOURCE,
                             NPT_TRANSPORT_RESOURCE_EXECUTE_CMD_STREAM);
   cmd.header.cmd_size = sizeof(cmd);
   cmd.res_id = ring->upload_shmem->res_id;
   cmd.offset = offset;
   cmd.size = size;

   if (!npt_ring_submit_locked(ring, &cmd, sizeof(cmd)))
      return false;

   /* Once head passes here, bytes through offset+size are reusable. */
   ring->upload_horizon_seqno = ring->cur;
   return true;
}

/* Caller holds ring->lock. */
static bool
npt_ring_submit_dispatch_locked(struct npt_ring *ring, const void *data,
                                uint32_t size)
{
   if (size > ring->direct_size)
      return npt_ring_submit_indirect_locked(ring, data, size);
   return npt_ring_submit_locked(ring, data, size);
}

bool
npt_ring_submit_raw(struct npt_ring *ring, const void *data, uint32_t size)
{
   return npt_ring_submit_raw_seqno(ring, data, size, NULL);
}

/* Direct path twin of npt_ring_submit_locked that takes
 * [header || payload || padding]. */
static bool
npt_ring_submit_locked_split(struct npt_ring *ring,
                             const void *header, uint32_t header_size,
                             const void *payload, uint32_t payload_size,
                             uint32_t payload_padded_size)
{
   const uint32_t total = header_size + payload_padded_size;
   if (unlikely(ring->order))
      npt_ring_order_open_locked(ring);
   if (!npt_ring_wait_space(ring, total))
      return false;
   const uint32_t cur = ring->cur;
   npt_ring_write_buffer_at(ring, cur,               header,  header_size);
   if (payload_size)
      npt_ring_write_buffer_at(ring, cur + header_size, payload, payload_size);
   ring->cur = cur + total;
   const bool publish = npt_ring_publish_due(ring);
   if (publish) {
      npt_ring_store_tail(ring);
      ring->published = ring->cur;
   }

   const uint32_t status = npt_ring_load_status(ring);
   if (unlikely(status & NPT_RING_STATUS_FATAL_BIT)) {
      npt_log("ring fatal error (ring %llu status=0x%x head=%u tail=%u cur=%u)",
              (unsigned long long)ring->id, status,
              atomic_load_explicit(ring->head, memory_order_relaxed),
              atomic_load_explicit(ring->tail, memory_order_relaxed),
              ring->cur);
      return false;
   }
   if (publish)
      npt_ring_doorbell_locked(ring);
   return true;
}

/* Indirect path twin of npt_ring_submit_indirect_locked that takes
 * [header || payload || padding] -- skips the caller-side concatenation
 * copy. */
static bool
npt_ring_submit_indirect_locked_split(struct npt_ring *ring,
                                      const void *header, uint32_t header_size,
                                      const void *payload, uint32_t payload_size,
                                      uint32_t payload_padded_size)
{
   const uint32_t total = header_size + payload_padded_size;
   uint32_t offset = 0;
   bool upload_fresh = false;
   if (!npt_ring_upload_reserve_locked(ring, total, &offset, &upload_fresh))
      return false;

   uint8_t *dst = (uint8_t *)ring->upload_shmem->mmap_ptr + offset;
   memcpy(dst,               header,  header_size);
   if (payload_size)
      memcpy(dst + header_size, payload, payload_size);

   if (upload_fresh)
      npt_ring_roundtrip_locked(ring);

   struct npt_cmd_execute_command_stream cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type =
      NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RESOURCE,
                             NPT_TRANSPORT_RESOURCE_EXECUTE_CMD_STREAM);
   cmd.header.cmd_size = sizeof(cmd);
   cmd.res_id = ring->upload_shmem->res_id;
   cmd.offset = offset;
   cmd.size = total;

   if (!npt_ring_submit_locked(ring, &cmd, sizeof(cmd)))
      return false;

   ring->upload_horizon_seqno = ring->cur;
   return true;
}

bool
npt_ring_submit_raw_with_payload(struct npt_ring *ring,
                                 const void *header, uint32_t header_size,
                                 const void *payload, uint32_t payload_size,
                                 uint32_t payload_padded_size)
{
   if (!ring || !header || !header_size)
      return false;
   if (payload_size && !payload)
      return false;
   if (payload_size > payload_padded_size ||
       payload_padded_size > NPT_RING_UPLOAD_MAX - header_size)
      return false;

   const uint32_t total = header_size + payload_padded_size;
   npt_ring_stage_flush_self(ring);
   npt_ring_lock_acquire(&ring->lock);
   bool ok;
   if (total > ring->direct_size) {
      ok = npt_ring_submit_indirect_locked_split(ring, header, header_size,
                                                 payload, payload_size,
                                                 payload_padded_size);
   } else {
      ok = npt_ring_submit_locked_split(ring, header, header_size,
                                        payload, payload_size,
                                        payload_padded_size);
   }
   npt_ring_unlock_and_notify(ring);
   return ok;
}

void
npt_ring_ensure_shmem_visible(struct npt_ring *ring,
                              struct npt_renderer_shmem *shmem)
{
   if (!ring || !shmem || !npt_ring_needs_create_roundtrip(ring) ||
       atomic_load_explicit(&shmem->visible_ring, memory_order_acquire) ==
          ring->id)
      return;
   /* Mint and submit outside ring->lock -- every recording thread takes
    * that lock for every wire command, and the submit is a kernel
    * transition.  Seqnos can then enter the ring out of order, which is
    * sound: a seqno is minted only after its own resource create is
    * queued on the FIFO control queue, so the host observing ANY seqno
    * >= mine proves my create reached the resource table. */
   npt_ring_stage_flush_self(ring);
   const uint64_t seqno = npt_ring_roundtrip_submit(ring);
   npt_ring_lock_acquire(&ring->lock);
   npt_ring_roundtrip_wait_locked(ring, seqno);
   /* Under the lock, after the WAIT: a thread that sees this id takes
    * the lock later and so lands behind the WAIT. */
   atomic_store_explicit(&shmem->visible_ring, ring->id, memory_order_release);
   npt_ring_unlock_and_notify(ring);
}

bool
npt_ring_submit_raw_seqno(struct npt_ring *ring, const void *data,
                          uint32_t size, uint32_t *out_seqno)
{
   if (!ring || !data || !size)
      return false;

   npt_ring_stage_flush_self(ring);
   npt_ring_lock_acquire(&ring->lock);
   const bool ok = npt_ring_submit_dispatch_locked(ring, data, size);
   if (out_seqno)
      *out_seqno = ring->cur;
   npt_ring_unlock_and_notify(ring);
   return ok;
}

struct npt_cs_encoder *
npt_ring_submit_command_init(struct npt_ring *ring,
                             struct npt_ring_submit_command *submit,
                             void *cmd_data, size_t cmd_size,
                             size_t reply_size)
{
   (void)ring;
   submit->cmd_data = cmd_data;
   submit->cmd_size = cmd_size;
   submit->reply_size = reply_size;
   submit->enc.cur = (uint8_t *)cmd_data;
   submit->enc.end = (uint8_t *)cmd_data + cmd_size;
   memset(&submit->dec, 0, sizeof(submit->dec));
   submit->reply_shmem = NULL;
   submit->reply_offset = 0;
   submit->seqno = 0;
   submit->prof_cmd_type = 0;
   submit->staged = false;
   submit->queued = false;
   submit->queued_id = 0;
   submit->cmd_shmem = NULL;
   return &submit->enc;
}

/* submit->reply_shmem is the reply window, visible to the host.  On
 * failure the window is given back and the submit left with no reply, as
 * a failed submit to the ring leaves it. */
static void
npt_ring_submit_command_queued(struct npt_ring *ring,
                               struct npt_ring_submit_command *submit)
{
   /* What travels with the submission: as much as the renderer's kernel
    * takes in one command, less the submission's own structure, and no
    * more than a host takes inline. */
   uint8_t buf[sizeof(struct npt_cmd_submit_ring) + NPT_RING_SUBMIT_INLINE_MAX];
   const size_t payload_max =
      ring->renderer->info.ring_submit_max < sizeof(buf)
         ? ring->renderer->info.ring_submit_max : sizeof(buf);
   const size_t inline_max = payload_max > sizeof(struct npt_cmd_submit_ring)
                                ? payload_max - sizeof(struct npt_cmd_submit_ring)
                                : 0;
   struct npt_cmd_submit_ring cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                                NPT_TRANSPORT_RING_SUBMIT);
   cmd.ring_id = ring->id;
   cmd.ring_idx = NPT_RING_TIMELINE_SYNC;
   cmd.cmd_size = (uint32_t)submit->cmd_size;
   cmd.reply_res_id = submit->reply_shmem->res_id;
   cmd.reply_offset = submit->reply_offset;
   cmd.reply_size = (uint32_t)submit->reply_size;

   size_t size = sizeof(cmd);
   bool ok = true;
   if (submit->cmd_size <= inline_max) {
      memcpy(buf + sizeof(cmd), submit->cmd_data, submit->cmd_size);
      size += submit->cmd_size;
   } else {
      /* Too large to travel with the submission: in a window of its own,
       * which the reply pool gives as well as any.  The pool takes a new
       * blob for a request which does not fit, so a run of large commands
       * costs a blob each; commands that large are rare with a reply
       * (a D3D11 create with data is recorded without one). */
      size_t off = 0;
      submit->cmd_shmem = npt_shmem_pool_alloc(ring->renderer, &ring->reply_pool,
                                               submit->cmd_size, &off);
      ok = submit->cmd_shmem != NULL;
      if (ok) {
         npt_ring_ensure_shmem_visible(ring, submit->cmd_shmem);
         memcpy((uint8_t *)submit->cmd_shmem->mmap_ptr + off, submit->cmd_data,
                submit->cmd_size);
         cmd.res_id = submit->cmd_shmem->res_id;
         cmd.cmd_offset = (uint32_t)off;
      }
   }
   cmd.header.cmd_size = (uint32_t)size;

   if (ok) {
      /* Under the ring's lock: the position and the submission's place in
       * the queue are taken together, so the host is handed the ring's
       * submissions in the order of their positions. */
      npt_ring_lock_acquire(&ring->lock);
      /* The host may wait for the GPU in this command: the work it would
       * wait for is not to be held for a raise that has not left. */
      if (unlikely(ring->order))
         npt_ring_order_close_locked(ring);
      /* The command runs when the host has read the ring to here, so the
       * ring is shown to it that far; the submission wakes it. */
      npt_ring_publish_locked(ring, false);
      cmd.seqno = ring->cur;
      memcpy(buf, &cmd, sizeof(cmd));
      ok = npt_renderer_submit_ring(ring->renderer, NPT_RING_SUBMIT_SYNC, buf,
                                    size, NULL, 0, &submit->queued_id);
      submit->seqno = ring->cur;
      struct npt_ring_order *raise = npt_ring_order_due_locked(ring);
      npt_ring_lock_release(&ring->lock);
      /* Before the caller waits for the reply. */
      if (unlikely(raise))
         npt_ring_order_submit(raise, ring->renderer, NULL, NULL);
   }
   if (!ok) {
      npt_log("submit_command: ring submission failed (%zu bytes)",
              submit->cmd_size);
      npt_renderer_shmem_unref(ring->renderer, submit->reply_shmem);
      submit->reply_shmem = NULL;
      if (submit->cmd_shmem) {
         npt_renderer_shmem_unref(ring->renderer, submit->cmd_shmem);
         submit->cmd_shmem = NULL;
      }
      return;
   }
   submit->queued = true;
}

void
npt_ring_submit_command(struct npt_ring *ring,
                        struct npt_ring_submit_command *submit)
{
   if (!submit->cmd_size || !submit->cmd_data)
      return;

   /* A command list's recorder.  What needs no answer is recorded.  What
    * does cannot be answered from memory the host has not been shown: the
    * host is given the recording so far and the command goes to the ring
    * behind it. */
   if (ring->recorder) {
      if (!submit->reply_size) {
         npt_recorder_append(ring, submit->cmd_data,
                             (uint32_t)submit->cmd_size);
         return;
      }
      npt_recorder_hand_over(ring);
      ring = npt_recorder_wire_ring(ring);
   }

   /* prof_cmd_type stashes cmd_type so get_command_reply can attribute
    * reply_ns -- sync thunks free cmd_data before the reply arrives. */
   struct npt_profile_submit_state prof;
   npt_profile_submit_begin(submit, ring->direct_size, &prof);

   if (submit->staged && !submit->reply_size && ring->staging &&
       npt_ring_stage_append(ring, submit->cmd_data,
                             (uint32_t)submit->cmd_size)) {
      npt_profile_submit_finalize(&ring->profile, &prof);
      return;
   }

   /* Immediate: behind everything this thread has staged. */
   npt_ring_stage_flush_self(ring);

   /* Reply window must be carved BEFORE ring->lock: the pool's growth
    * path takes its own lock and may call shmem_create. */
   if (submit->reply_size) {
      size_t off = 0;
      submit->reply_shmem = npt_shmem_pool_alloc(
         ring->renderer, &ring->reply_pool, submit->reply_size, &off);
      if (!submit->reply_shmem) {
         npt_log("submit_command: reply pool alloc failed (%zu bytes)",
                 submit->reply_size);
         return;
      }
      submit->reply_offset = (uint32_t)off;
      /* The host must know the window's res_id before the ring thread
       * decodes SET_REPLY_STREAM, or the ring goes fatal. */
      npt_ring_ensure_shmem_visible(ring, submit->reply_shmem);
   }

   /* A command with a reply on a queued renderer: one submission to the
    * kernel, which the host answers when the ring's thread has run the
    * command behind everything recorded so far.  The kernel can then be
    * waited in, and nothing watches the ring. */
   if (submit->reply_size && npt_renderer_queued(ring->renderer)) {
      npt_ring_submit_command_queued(ring, submit);
      npt_profile_submit_finalize(&ring->profile, &prof);
      return;
   }

   npt_ring_lock_acquire(&ring->lock);

   if (submit->reply_size) {
      struct npt_cmd_set_reply_stream set_cmd;
      memset(&set_cmd, 0, sizeof(set_cmd));
      set_cmd.header.cmd_type =
         NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_CORE,
                                NPT_TRANSPORT_CORE_SET_REPLY_STREAM);
      set_cmd.header.cmd_size = sizeof(set_cmd);
      set_cmd.res_id = submit->reply_shmem->res_id;
      set_cmd.offset = submit->reply_offset;
      set_cmd.size = (uint32_t)submit->reply_size;
      npt_ring_submit_locked(ring, &set_cmd, sizeof(set_cmd));
   }

   /* SET_REPLY + (EXECUTE_)CMD stay back-to-back under ring->lock,
    * so the host writes its reply into our window before any peer
    * SET_REPLY can re-target the stream. */
   if (!npt_ring_submit_dispatch_locked(ring, submit->cmd_data,
                                        (uint32_t)submit->cmd_size)) {
      npt_ring_unlock_and_notify(ring);
      if (submit->reply_shmem) {
         npt_renderer_shmem_unref(ring->renderer, submit->reply_shmem);
         submit->reply_shmem = NULL;
      }
      return;
   }

   submit->seqno = ring->cur;

   npt_ring_unlock_and_notify(ring);

   npt_profile_submit_finalize(&ring->profile, &prof);
}

struct npt_cs_decoder *
npt_ring_get_command_reply(struct npt_ring *ring,
                           struct npt_ring_submit_command *submit)
{
   if (!submit->reply_size)
      return NULL;

   if (!submit->reply_shmem)
      return NULL;

   ring = npt_recorder_wire_ring(ring);

   const bool prof_enabled = npt_profile_enabled();
   const uint64_t prof_t0 = prof_enabled ? npt_profile_now_ns() : 0;

   if (submit->queued) {
      /* The kernel says when the host has run the command; nothing reads
       * the ring's head for it. */
      const bool answered = npt_renderer_ring_wait(
         ring->renderer, NPT_RING_SUBMIT_SYNC, submit->queued_id);
      if (prof_enabled) {
         const uint64_t prof_wait_ns = npt_profile_now_ns() - prof_t0;
         ring->profile.total_reply_ns += prof_wait_ns;
         npt_profile_record_reply_ns(submit->prof_cmd_type, prof_wait_ns);
         npt_profile_record_thread_reply_ns(prof_wait_ns);
      }
      if (npt_ring_load_status(ring) & NPT_RING_STATUS_FATAL_BIT) {
         npt_log("ring fatal while waiting for reply");
         npt_ring_free_command_reply(ring, submit);
         return NULL;
      }
      /* A lost renderer ends the wait with no reply written: the window
       * stays held, as below. */
      if (!answered) {
         npt_log("no reply: renderer lost");
         return NULL;
      }
      const uint8_t *queued_base =
         (const uint8_t *)submit->reply_shmem->mmap_ptr + submit->reply_offset;
      submit->dec.cur = queued_base;
      submit->dec.end = queued_base + submit->reply_size;
      submit->dec.fatal = false;
      return &submit->dec;
   }

   const bool prof_was_ready =
      prof_enabled && npt_ring_seqno_status(ring, submit->seqno);
   const uint32_t wait_iters = npt_ring_wait_seqno(ring, submit->seqno);
   if (prof_enabled) {
      const uint64_t prof_wait_ns = npt_profile_now_ns() - prof_t0;
      ring->profile.total_reply_ns += prof_wait_ns;
      if (!prof_was_ready)
         npt_profile_record_reply_wait(&ring->profile, wait_iters);
      /* prof_cmd_type was captured at submit; sync thunks free
       * cmd_data before this runs (would be UAF). */
      npt_profile_record_reply_ns(submit->prof_cmd_type, prof_wait_ns);
      npt_profile_record_thread_reply_ns(prof_wait_ns);
   }
   if (npt_ring_load_status(ring) & NPT_RING_STATUS_FATAL_BIT) {
      npt_log("ring fatal while waiting for reply");
      /* The host reads and writes nothing on a fatal ring: the reply
       * buffer can go back. */
      npt_ring_free_command_reply(ring, submit);
      return NULL;
   }
   /* The wait also gives up on a lost renderer, with no reply written:
    * reading the window would take its zeroes for S_OK.  The buffer stays
    * held, since a host which is only slow may still write into it. */
   if (!npt_ring_seqno_status(ring, submit->seqno)) {
      npt_log("no reply: renderer lost");
      return NULL;
   }

   const uint8_t *reply_base = (const uint8_t *)submit->reply_shmem->mmap_ptr
                               + submit->reply_offset;
   submit->dec.cur = reply_base;
   submit->dec.end = reply_base + submit->reply_size;
   submit->dec.fatal = false;
   return &submit->dec;
}

void
npt_ring_free_command_reply(struct npt_ring *ring,
                            struct npt_ring_submit_command *submit)
{
   npt_cs_decoder_fini_temp_pool(&submit->dec);
   submit->dec.cur = NULL;
   submit->dec.end = NULL;
   ring = npt_recorder_wire_ring(ring);

   if (submit->reply_shmem) {
      npt_renderer_shmem_unref(ring->renderer, submit->reply_shmem);
      submit->reply_shmem = NULL;
   }
   if (submit->cmd_shmem) {
      npt_renderer_shmem_unref(ring->renderer, submit->cmd_shmem);
      submit->cmd_shmem = NULL;
   }
}

/* ---- Ordering behind the runtime's waits (struct npt_ring_order) -------- */

/* Caller holds ring->lock, before recording: the segment's Wait first, when
 * one is due and none is open.
 *
 * Not on a thread outside a call of the driver -- the event thread writing
 * a token's release, a thread flushing its stage at exit, under the
 * loader's lock: a raise is made with the runtime's callbacks, under the
 * device's kernel-context lock, which the runtime allows only inside a
 * call, and the exit flush counts the room it needs before it writes.
 * What such a thread writes has no GPU work of its own (a release), or was
 * recorded in a call that ended without a flush: it goes into the open
 * segment, held as the rest of it, or, when none is open, unordered. */
static void
npt_ring_order_open_locked(struct npt_ring *ring)
{
   struct npt_ring_order *o = ring->order;
   if (o->recording || npt_tl_outside_call)
      return;
   if (o->value > o->raised) {
      /* A segment which waits for an acquire alone and is still recording
       * NPT_RING_ORDER_RAISE_AFTER_US after it opened is raised now, with
       * its next command: its GPU work need not wait for the frame's gate
       * to start. */
      if (o->open_tick &&
          npt_ring_ticks() - o->open_tick >= o->raise_after_ticks)
         npt_ring_order_raise_locked(ring);
      return;
   }
   if (!(o->always || o->acquired))
      return;
   uint8_t buf[64];
   struct npt_cs_encoder enc = { buf, buf + sizeof(buf) };
   npt_encode_ID3D11DeviceContext4_Wait(&enc, 0, o->context_id,
                                        (ID3D11Fence *)o->fence,
                                        o->value + 1);
   o->recording = true;
   const bool recorded =
      npt_ring_submit_locked(ring, buf, (uint32_t)(enc.cur - buf));
   o->recording = false;
   if (!recorded)
      return;
   o->value++;
   o->open_end = ring->cur;
   /* Raised when it closes, or, waiting for an acquire alone, once it has
    * been recording for NPT_RING_ORDER_RAISE_AFTER_US: a raise as it opens
    * would be a kernel submission of its own in every frame of a flip-model
    * swap chain, whose buffer acquire opens a segment in each, where the
    * frame's gate carries it at no cost (npt_ring_publish_for_gate).  A
    * device which shares a resource raises only as it closes: a keyed
    * mutex's acquire may come in between, unseen. */
   if (!o->always)
      o->open_tick = npt_ring_ticks();
}

/* Caller holds ring->lock.  Takes the raise which closes the open segment:
 * the caller's unlock submits it (npt_ring_order_submit).  After an
 * acquire its submission waits for an order point first, so that the
 * kernel lets it through behind the runtime's wait. */
static void
npt_ring_order_raise_locked(struct npt_ring *ring)
{
   struct npt_ring_order *o = ring->order;
   if (o->value <= o->raised)
      return;
   /* Before the value: a submitter which reads the value sees the need,
    * unless an earlier submission took a point after this one's acquire
    * already, which the frame queue's later submissions are behind. */
   if (o->acquired)
      atomic_store_explicit(&o->point_due, true, memory_order_relaxed);
   o->acquired = false;
   o->open_tick = 0;
   o->raised = o->value;
   atomic_store_explicit(&o->due, o->value, memory_order_release);
}

/* Caller holds ring->lock.  The ring's order when the caller, inside a call
 * of the driver, has a raise to submit: npt_ring_order_submit then, after
 * the lock, or before a wait the caller makes under it. */
static struct npt_ring_order *
npt_ring_order_due_locked(struct npt_ring *ring)
{
   struct npt_ring_order *o = ring->order;
   if (likely(!o) || npt_tl_outside_call)
      return NULL;
   return atomic_load_explicit(&o->due, memory_order_relaxed) >
             atomic_load_explicit(&o->sent, memory_order_relaxed)
          ? o : NULL;
}

/* Submit the last raise taken, unless one as high has gone, behind an order
 * point when a raise taken since the last submission needs one; or, with
 * `gate`, the frame gate, carrying that raise as its start.  Under
 * raise_mutex, whose holder takes no ring lock: the frame queue gets the
 * stream's raises in the order of their values, and one taken later cannot
 * overtake the order point an earlier one waits for.  The kernel calls are
 * made after the ring's lock, but where the caller then waits for the host
 * under it (npt_ring_sync_to_locked). */
static bool
npt_ring_order_submit(struct npt_ring_order *o, struct npt_renderer *renderer,
                      bool (*gate)(void *data, const void *raise,
                                   size_t raise_size, uint64_t order),
                      void *data)
{
   mtx_lock(&o->raise_mutex);
   const uint64_t value = atomic_load_explicit(&o->due, memory_order_acquire);
   struct npt_cmd_fence11_signal cmd;
   size_t size = 0;
   uint64_t point = 0;
   if (value > atomic_load_explicit(&o->sent, memory_order_relaxed)) {
      if (atomic_exchange_explicit(&o->point_due, false, memory_order_relaxed))
         point = npt_renderer_order_point(renderer);
      memset(&cmd, 0, sizeof(cmd));
      cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(
         NPT_TRANSPORT_SUBGROUP_EVENT, NPT_TRANSPORT_EVENT_FENCE11_SIGNAL);
      cmd.header.cmd_size = sizeof(cmd);
      cmd.header.object_id = npt_com_self_id(o->fence);
      cmd.value = value;
      size = sizeof(cmd);
   }
   bool ok = true;
   if (gate)
      ok = gate(data, size ? &cmd : NULL, size, point);
   else if (size)
      ok = npt_event_d3d11_raise(o->dev, o->fence, value, &cmd, size, point);
   /* A raise not submitted leaves its held work behind a Wait nothing
    * will end: the renderer is lost, and nothing is resent. */
   if (size) {
      if (!ok)
         npt_renderer_set_lost(renderer);
      atomic_store_explicit(&o->sent, value, memory_order_relaxed);
   }
   mtx_unlock(&o->raise_mutex);
   return ok;
}

/* Caller holds ring->lock, before something the host may answer only when
 * the GPU has run what was recorded: the open segment is closed by a raise
 * of its own, unless nothing was recorded in it.  Not waited for.  Not
 * outside a call of the driver (npt_ring_order_open_locked): the segment
 * stays open for the next call's close, or the host's let-go. */
static void
npt_ring_order_close_locked(struct npt_ring *ring)
{
   struct npt_ring_order *o = ring->order;
   if (o->recording || o->value <= o->raised || ring->cur == o->open_end ||
       npt_tl_outside_call)
      return;
   npt_ring_order_raise_locked(ring);
}

bool
npt_ring_order_init(struct npt_ring *ring, struct npt_device *dev,
                    uint64_t context_id, void *fence)
{
   struct npt_ring_order *o = npt_alloc(sizeof(*o));
   if (!o)
      return false;
   memset(o, 0, sizeof(*o));
   o->dev = dev;
   o->context_id = context_id;
   o->fence = fence;
   o->raise_after_ticks =
      NPT_RING_ORDER_RAISE_AFTER_US * npt_ring_tick_hz() / 1000000;
   if (mtx_init(&o->raise_mutex, mtx_plain) != thrd_success) {
      free(o);
      return false;
   }
   atomic_init(&o->due, 0);
   atomic_init(&o->sent, 0);
   atomic_init(&o->point_due, false);
   npt_ring_lock_acquire(&ring->lock);
   ring->order = o;
   npt_ring_lock_release(&ring->lock);
   return true;
}

static void
npt_ring_order_free(struct npt_ring_order *o)
{
   if (!o)
      return;
   mtx_destroy(&o->raise_mutex);
   free(o);
}

void
npt_ring_order_fini(struct npt_ring *ring)
{
   if (!ring)
      return;
   npt_ring_stage_flush_self(ring);
   npt_ring_lock_acquire(&ring->lock);
   struct npt_ring_order *o = ring->order;
   if (o) {
      /* The raise takes the order point an acquire asks for, and clears
       * the acquire itself. */
      o->always = false;
      npt_ring_order_raise_locked(ring);
   }
   /* Submits the raise; the order goes once it has (the device's calls
    * have ended, and the event thread submits none). */
   npt_ring_unlock_and_notify(ring);
   if (!o)
      return;
   npt_ring_lock_acquire(&ring->lock);
   ring->order = NULL;
   npt_ring_lock_release(&ring->lock);
   npt_ring_order_free(o);
}

void
npt_ring_order_shared(struct npt_ring *ring)
{
   if (!ring)
      return;
   npt_ring_lock_acquire(&ring->lock);
   /* The open segment, too, is now raised only as it closes: a keyed
    * mutex's acquire may come in between. */
   if (ring->order) {
      ring->order->always = true;
      ring->order->open_tick = 0;
   }
   npt_ring_lock_release(&ring->lock);
}

void
npt_ring_order_acquire(struct npt_ring *ring)
{
   if (!ring)
      return;
   npt_ring_stage_flush_self(ring);
   npt_ring_lock_acquire(&ring->lock);
   if (ring->order)
      npt_ring_order_close_locked(ring);
   npt_ring_publish_locked(ring, true);
   /* Submits the raise of what was recorded before, ahead of the token. */
   npt_ring_unlock_and_notify(ring);
}

void
npt_ring_order_acquired(struct npt_ring *ring)
{
   if (!ring)
      return;
   npt_ring_lock_acquire(&ring->lock);
   if (ring->order)
      ring->order->acquired = true;
   npt_ring_lock_release(&ring->lock);
}

bool
npt_ring_order_gate(struct npt_ring *ring,
                    bool (*submit)(void *data, const void *raise,
                                   size_t raise_size, uint64_t order),
                    void *data)
{
   if (!ring)
      return submit(data, NULL, 0, 0);
   npt_ring_lock_acquire(&ring->lock);
   struct npt_ring_order *o = ring->order;
   if (o)
      npt_ring_order_raise_locked(ring);
   npt_ring_lock_release(&ring->lock);
   /* With whatever raise is due, the frame's among it, in the order of the
    * stream's raises. */
   return o ? npt_ring_order_submit(o, ring->renderer, submit, data)
            : submit(data, NULL, 0, 0);
}

struct npt_ring *
npt_ring_create(struct npt_device *device,
                const struct npt_ring_layout *layout,
                uint64_t ring_id)
{
   struct npt_ring *ring = npt_alloc(sizeof(*ring));
   if (!ring)
      return NULL;

   struct npt_renderer *renderer = device->renderer;
   ring->id = ring_id;
   ring->renderer = renderer;

   ring->shmem = npt_renderer_shmem_create(renderer, layout->shmem_size);
   if (!ring->shmem) {
      free(ring);
      return NULL;
   }

   uint8_t *base = ring->shmem->mmap_ptr;
   ring->head = (volatile atomic_uint *)(base + layout->head_offset);
   ring->tail = (volatile atomic_uint *)(base + layout->tail_offset);
   ring->status = (volatile atomic_uint *)(base + layout->status_offset);
   /* Host writes the backend workaround-flags word here once at ring create. */
   ring->wa_word = (const volatile atomic_uint *)(base + NPT_RING_WORKAROUND_OFFSET);
   ring->buffer = base + layout->buffer_offset;
   ring->extra = base + layout->extra_offset;

   ring->buffer_size = layout->buffer_size;
   ring->buffer_mask = layout->buffer_size - 1;
   ring->cur = 0;
   ring->published = 0;
   ring->direct_size = layout->buffer_size >> NPT_RING_DIRECT_ORDER;
   assert(ring->direct_size);

   atomic_store_explicit((volatile atomic_uint *)ring->head, 0, memory_order_relaxed);
   atomic_store_explicit(ring->tail, 0, memory_order_relaxed);
   atomic_store_explicit(ring->status, 0, memory_order_relaxed);

   npt_ring_lock_init(&ring->lock);
   mtx_init(&ring->stages_mutex, mtx_plain);

   for (uint32_t i = 0; i < NPT_RING_EDGE_SEEN_SLOTS; i++)
      atomic_store_explicit(&ring->edge_seen[i], 0, memory_order_relaxed);
   ring->edge_seen_next = 0;

   npt_shmem_pool_init(&ring->reply_pool, NPT_RING_REPLY_POOL_MIN_SIZE);

   ring->upload_shmem = NULL;
   ring->upload_size = 0;
   ring->upload_used = 0;
   ring->upload_horizon_seqno = 0;

   npt_profile_register_ring(ring);

   struct npt_cmd_create_ring create_cmd;
   memset(&create_cmd, 0, sizeof(create_cmd));
   create_cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                                       NPT_TRANSPORT_RING_CREATE);
   create_cmd.header.cmd_size = sizeof(create_cmd);
   create_cmd.ring_id = ring_id;
   create_cmd.res_id = ring->shmem->res_id;
   create_cmd.head_offset = layout->head_offset;
   create_cmd.tail_offset = layout->tail_offset;
   create_cmd.status_offset = layout->status_offset;
   create_cmd.workaround_offset = NPT_RING_WORKAROUND_OFFSET;
   create_cmd.buffer_offset = layout->buffer_offset;
   create_cmd.buffer_size = layout->buffer_size;
   create_cmd.extra_offset = layout->extra_offset;
   create_cmd.extra_size = layout->extra_size;
   create_cmd.idle_timeout = NPT_RING_IDLE_TIMEOUT_NS;
   /* 10% early: a tick-rate error may cost a doorbell, never miss one. */
   ring->doorbell_idle_ticks =
      create_cmd.idle_timeout / 1000 * npt_ring_tick_hz() / 1000000 * 9 / 10;
   ring->doorbell_last_submit = 0;
   /* Monitor every ring so the guest watchdog covers each one. */
   create_cmd.monitor_report_period_us = NPT_RING_WATCHDOG_REPORT_PERIOD_US;

   /* Forward priority so the host doesn't starve under elevated
    * guest foreground load.  Win32 needs a different API. */
#if !defined(_WIN32)
   errno = 0;
   const int prio = getpriority(PRIO_PROCESS, 0);
   if (!(prio == -1 && errno)) {
      create_cmd.priority_valid = 1;
      create_cmd.priority = prio;
   }
#endif

   /* Async: device init masks the latency of the ring thread starting. */
   npt_renderer_submit_cmd(renderer, &create_cmd, sizeof(create_cmd));

   return ring;
}

void
npt_ring_destroy(struct npt_ring *ring)
{
   if (!ring)
      return;

   /* First: a thread flushing its stage at exit writes into the ring
    * buffer, which must still be mapped then. */
   npt_ring_stages_destroy(ring);
   npt_ring_order_free(ring->order);
   ring->order = NULL;

   /* What was recorded and never flushed -- the releases of a device
    * going away -- is shown to the host, which at DESTROY_RING decodes the
    * ring up to the tail published before it, for a bounded time; the
    * objects of what it does not reach go with the context.  It is not
    * waited for here: a ring parked on a wait nothing will end (a queue
    * waiting for a fence of a device which is gone) would hold this
    * teardown forever. */
   npt_ring_lock_acquire(&ring->lock);
   npt_ring_publish_locked(ring, true);
   npt_ring_unlock_and_notify(ring);

   /*
    * DESTROY_RING is synchronous via the renderer (not the ring) so
    * a ring stop-command isn't asked to wait on its own thread.  The
    * sync ensures the host has stopped reading the shmem before we
    * unref it.  Not once the runtime device is gone: the host context
    * and the ring's memory went with it.
    */
   bool answered = true;
   if (ring->shmem && npt_renderer_runtime_gone(ring->renderer)) {
      npt_renderer_shmem_unref(ring->renderer, ring->shmem);
   } else if (ring->shmem) {
      struct npt_cmd_destroy_ring cmd;
      memset(&cmd, 0, sizeof(cmd));
      cmd.header.cmd_type = NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RING,
                                                   NPT_TRANSPORT_RING_DESTROY);
      cmd.header.cmd_size = sizeof(cmd);
      cmd.ring_id = ring->id;
      /* Without the answer the host may still read the ring, and the
       * upload buffer and reply windows its commands name: they are left
       * mapped rather than freed under it. */
      if (npt_renderer_submit_cmd_sync(ring->renderer, &cmd, sizeof(cmd))) {
         npt_renderer_shmem_unref(ring->renderer, ring->shmem);
      } else {
         npt_log("ring %llu: DESTROY_RING unanswered, ring memory kept",
                 (unsigned long long)ring->id);
         answered = false;
      }
   }
   if (answered) {
      if (ring->upload_shmem)
         npt_renderer_shmem_unref(ring->renderer, ring->upload_shmem);
      npt_shmem_pool_fini(ring->renderer, &ring->reply_pool);
   }
   npt_profile_unregister_ring(ring);
   free(ring);
}
