/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#include <assert.h>
#include <inttypes.h>
#include "npt_env.h"
#include "npt_event.h"
#include "npt_com.h"
#include "npt_device.h"
#include "npt_dispatch.h"
#include "npt_renderer.h"
#include "npt_ring.h"
#include "neptune-protocol/npt_protocol_client_id3d11fence.h"
#include "util/os_time.h"
#include "nptunix/npt_unixlib.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <unistd.h>
#endif

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

struct event_pending {
   int    sync_fd;
   void  *handle;
   uint64_t token;     /* single-use host proxy token; released on completion */
   uint32_t ring_idx;  /* event ring the arm occupies until completion */
   bool   direct;      /* KMD signals `handle` itself from its completion
                        * DPC; the waiter only releases the token */
   struct event_pending *next;
   /* NPT_EVENT_WAITER_TRACE: push_us == 0 means tracing was off at
    * enqueue.  pop_us keeps the FIRST pop so round-robin re-queues
    * still measure head-of-line time, not the last hop. */
   int64_t  push_us;
   int64_t  pop_us;
   uint32_t pop_depth; /* entries still queued at first pop */
};

static int64_t
event_now_us(void)
{
   return os_time_get_nano() / 1000;
}

/* Upper bound on waiter threads.  Sized for the concurrent presents a
 * compositor drives through one device; past it arms queue rather than
 * spawn, since each extra thread only pays off while an arm is outstanding. */
#define NPT_EVENT_WAITER_MAX 8

/* Wait-slice granularity: bounds both shutdown latency at join and how
 * long a slow arm holds its pool thread before yielding to queued work. */
#define NPT_EVENT_WAIT_SLICE_MS 2000

/* Frames whose GPU completion can be outstanding as kernel fence values at
 * once.  Far above what a present queue holds; a host which stops retiring
 * fills it and the callers go back to waiting themselves. */
#define NPT_EVENT_SYNC_PENDING_MAX 64

struct npt_event_state {
   /* Half-open [base, end) carving the upper portion of the host's
    * sync_queues table; sized from the renderer's
    * max_timeline_count so we don't collide with Present rings.
    * See npt_renderer_event_ring_base in npt_renderer.h. */
   uint32_t                       ring_base;
   uint32_t                       ring_end;
   /* The first arm_ring_count of them carry the arms whose fence reaches
    * the host at once (event_pick_ring); the rest, if a device set them
    * aside (npt_event_reserve_gate_rings), the gates.  The host pairs a
    * ring's arms and fences in arrival order: a gate travels with its fence
    * in one submission, which can arrive between an arm and its fence, so
    * the two kinds must not meet on a ring; gates may share one. */
   uint32_t                       arm_ring_count;
   _Atomic uint32_t               next_event_ring_idx;
   /* App-event arms outstanding per event ring (index - ring_base).
    * Each host ring retires its fences in order, and an app may arm an
    * event for a value that is reached much later, so every later fence
    * on that ring waits behind it.  Arms go to the least-occupied ring;
    * present arms are short and are not counted (gates have rings of
    * their own). */
   _Atomic uint32_t               app_arms[NPT_MAX_TIMELINES];

   /* Holds ARM + submit_present_fence back-to-back on the same ring. */
   mtx_t                          arm_mutex;

   /* npt_event_d3d11_fence_sync: the tokens whose kernel fence value has not
    * been reached yet, oldest first (the values rise).  Under arm_mutex. */
   struct {
      uint64_t token;
      uint64_t sync_value;
   }                              sync_pending[NPT_EVENT_SYNC_PENDING_MAX];
   uint32_t                       sync_head;
   uint32_t                       sync_count;


   /* Arms waiting for a waiter thread, oldest first.  Each entry occupies a
    * waiter for as long as its fence takes to retire, so the queue is FIFO
    * and serviced by a pool: one thread would make every arm wait out the
    * one ahead of it, and the present gate arms once per frame per
    * swapchain, with several swapchains presenting concurrently. */
   mtx_t                          pending_mutex;
   cnd_t                          pending_cond;
   struct event_pending         *pending_head;
   struct event_pending         *pending_tail;
   uint32_t                       pending_count;
   _Atomic bool                   waiter_join;
   /* Threads alive, and of those the ones blocked in cnd_wait with no entry.
    * Both under pending_mutex; waiter_count is also the used length of
    * waiter_thread. */
   uint32_t                       waiter_count;
   uint32_t                       waiter_idle;
#if defined(_WIN32)
   HANDLE                         waiter_thread[NPT_EVENT_WAITER_MAX];
#else
   pthread_t                      waiter_thread[NPT_EVENT_WAITER_MAX];
#endif
};

/* Pick an event ring: the first with no outstanding app arm, starting
 * from a rotating position, else the least occupied. */
static uint32_t
event_pick_ring(struct npt_event_state *st)
{
   const uint32_t span = st->arm_ring_count;
   const uint32_t start = atomic_fetch_add(&st->next_event_ring_idx, 1) % span;
   uint32_t best = start;
   uint32_t best_load = UINT32_MAX;
   for (uint32_t i = 0; i < span; i++) {
      const uint32_t r = (start + i) % span;
      const uint32_t load = atomic_load(&st->app_arms[r]);
      if (load < best_load) {
         best = r;
         best_load = load;
         if (!load)
            break;
      }
   }
   return st->ring_base + best;
}

#if defined(__WINE__)
static void
do_set_event(void *handle)
{
   if (handle)
      SetEvent((HANDLE)handle);
}
/* PE has no poll(); route through the unixlib. */
static int
wait_one(int fd, int timeout_ms)
{
   if (npt_unixlib_ensure_init() != 0)
      return -1;
   struct npt_unix_wait_fd_params p = {
      .fd = fd, .timeout_ms = timeout_ms, .result = -1,
   };
   if (npt_wine_unix_call(npt_unix_wait_fd, &p) != 0)
      return -1;
   return p.result;
}
static void
close_fd(int fd)
{
   if (fd < 0 || npt_unixlib_ensure_init() != 0)
      return;
   struct npt_unix_close_params p = { .fd = fd };
   npt_wine_unix_call(npt_unix_close, &p);
}
#elif defined(_WIN32)
static void
do_set_event(void *handle)
{
   if (handle)
      SetEvent((HANDLE)handle);
}
static int
wait_one(int fd, int timeout_ms)
{
   /* fd carries a Win32 auto-reset event HANDLE from the transport's
    * submit_present_fence, signalled when the host retires the event-ring
    * fence, i.e. at GPU completion.  The transport of the Rust kernel
    * driver has none: there no arm is made (npt_event_arm returns 0). */
   HANDLE h = (HANDLE)(ULONG_PTR)(ULONG)fd;
   DWORD rc = WaitForSingleObject(h, (DWORD)timeout_ms);
   return rc == WAIT_OBJECT_0 ? 1 : (rc == WAIT_TIMEOUT ? 0 : -1);
}
static void
close_fd(int fd)
{
   if (fd >= 0)
      CloseHandle((HANDLE)(ULONG_PTR)(ULONG)fd);
}
#else
static void
do_set_event(void *handle)
{
   (void)handle;
}
static int
wait_one(int fd, int timeout_ms)
{
   struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
   int ret;
   do { ret = poll(&pfd, 1, timeout_ms); } while (ret < 0 && errno == EINTR);
   return ret;
}
static void
close_fd(int fd)
{
   if (fd >= 0) close(fd);
}
#endif

#if defined(_WIN32) || defined(__WINE__)
/* See npt_event.h.  Deliberately never closed: a late-firing arm from a
 * previous wait must SetEvent a handle we still own -- CloseHandle
 * followed by kernel handle-value reuse would signal a stranger's
 * object.  One event per thread that ever blocks is a bounded leak. */
void *
npt_event_thread_temp_event(void)
{
   static NPT_TLS HANDLE tls_ev;
   if (!tls_ev)
      tls_ev = CreateEventW(NULL, FALSE /* auto-reset */, FALSE, NULL);
   return (void *)tls_ev;
}

/* Value-poll cadence for the blocking wait.  The armed wake is the fast
 * path (the host publishes the value before it signals); the slice only
 * bounds the cost of a lost wake or a failed arm. */
#define NPT_BLOCK_SLICE_MS 20
/* Slices between authoritative cross-checks, and between stall reports. */
#define NPT_BLOCK_SYNC_SLICES 50
#define NPT_BLOCK_STALL_SLICES 500

void
npt_event_block_until_value(struct npt_device *dev,
                            const struct npt_event_block_ops *ops,
                            void *self, uint64_t value)
{
   HANDLE ev = (HANDLE)npt_event_thread_temp_event();
   uint64_t token = 0;
   if (ev) {
      /* Drain a stale wake left by a previous wait on this thread whose
       * arm fired after that wait had already exited on the value. */
      WaitForSingleObject(ev, 0);
      token = npt_event_arm(dev, (void *)ev);
      if (token)
         ops->arm(self, value, token);
   }

   uint32_t slices = 0;
   while (!ops->reached(self, value)) {
      /* A removed device's waits end (see event_waiter_thread). */
      if (npt_device_lost(dev))
         return;
      if (ev)
         WaitForSingleObject(ev, NPT_BLOCK_SLICE_MS);
      else
         npt_relax_sleep_us(1000);
      slices++;
      if (slices % NPT_BLOCK_SYNC_SLICES == 0 &&
          ops->reached_sync(self, value))
         return;
      if (slices % NPT_BLOCK_STALL_SLICES == 0) {
         npt_log("%s fence: SetEventOnCompletion(%" PRIu64 ", NULL) still "
                 "waiting after ~%us (armed=%d)", ops->name, value,
                 slices * NPT_BLOCK_SLICE_MS / 1000u, token != 0);
      }
   }
}
#endif

#if defined(_WIN32)
static DWORD WINAPI event_waiter_thread(LPVOID arg)
#else
static void *event_waiter_thread(void *arg)
#endif
{
   struct npt_device *dev = arg;
   struct npt_event_state *st = dev->event;

   for (;;) {
      mtx_lock(&st->pending_mutex);
      st->waiter_idle++;
      while (!st->pending_head && !atomic_load(&st->waiter_join)) {
         /* Wake once a second to look after the host worker: a worker
          * which died while no thread waits on a ring is otherwise found
          * by no one, and the app keeps waiting out timeouts on a device
          * which is gone. */
         if (npt_cnd_wait_ms(&st->pending_cond, &st->pending_mutex,
                             1000) == thrd_timedout)
            npt_ring_watchdog_tick(dev->ring);
      }
      st->waiter_idle--;
      if (atomic_load(&st->waiter_join) && !st->pending_head) {
         mtx_unlock(&st->pending_mutex);
         break;
      }
      struct event_pending *p = st->pending_head;
      st->pending_head = p->next;
      if (!st->pending_head)
         st->pending_tail = NULL;
      st->pending_count--;
      if (p->push_us && !p->pop_us) {
         p->pop_us = event_now_us();
         p->pop_depth = st->pending_count;
      }
      mtx_unlock(&st->pending_mutex);

      /* Wait a slice at a time (each slice caps shutdown latency at
       * join).  An arm is never dropped on timeout -- a fence that
       * takes longer than one slice, or whose host-side signal is
       * delayed, would otherwise silently lose the SetEvent and hang
       * the app on its Win32 event.  But a slow arm must not
       * monopolize its pool thread while other arms are queued (the
       * pool is small and D3D12 apps leave many events armed for
       * later values): on timeout, if other work is waiting, re-queue
       * this arm to the tail and service the next, so the pool
       * round-robins instead of starving.  Only when this arm is the
       * sole outstanding one does the thread wait it out in place. */
      int rc = wait_one(p->sync_fd, NPT_EVENT_WAIT_SLICE_MS);
      bool lost = false;
      while (rc == 0 && !atomic_load(&st->waiter_join)) {
         npt_ring_watchdog_tick(dev->ring);
         /* The host worker is gone and the fence will never be reached: a
          * removed device's waits end (D3D12 fences read UINT64_MAX). */
         if (npt_device_lost(dev)) {
            lost = true;
            break;
         }
         mtx_lock(&st->pending_mutex);
         bool others_waiting = st->pending_head != NULL;
         if (others_waiting) {
            p->next = NULL;
            if (st->pending_tail)
               st->pending_tail->next = p;
            else
               st->pending_head = p;
            st->pending_tail = p;
            st->pending_count++;
            /* Wake an idle peer so the re-queued arm keeps a servicer. */
            cnd_signal(&st->pending_cond);
            mtx_unlock(&st->pending_mutex);
            p = NULL;
            break;
         }
         mtx_unlock(&st->pending_mutex);
         rc = wait_one(p->sync_fd, NPT_EVENT_WAIT_SLICE_MS);
      }
      if (!p)
         continue; /* re-queued for a round-robin turn */

      if (lost) {
         if (!p->direct)
            do_set_event(p->handle);
      } else if (rc > 0) {
         /* When the KMD signalled the app event directly from its DPC
          * this thread's only job left is the token release. */
         if (!p->direct)
            do_set_event(p->handle);
      } else if (rc == 0) {
         /* Device teardown with the fence still pending.  The event may
          * be the app's own, and signalling it would claim a completion
          * that never happened. */
         npt_log("event: dropping arm for handle %p at shutdown", p->handle);
      } else {
         /* The wait itself failed, so this arm can never complete.  A
          * lost SetEvent parks the app on its event forever, which is
          * worse than an early one; signal and log loudly. */
         npt_log("event: wait failed for handle %p (rc=%d) -- signaling "
                 "anyway", p->handle, rc);
         do_set_event(p->handle);
      }
      if (p->push_us) {
         /* queued_us is time spent waiting for a pool thread (head-of-
          * line pressure); wait_us is the fence itself.  A large
          * queued_us localises the latency to this pool, not the host. */
         const int64_t done_us = event_now_us();
         if (done_us - p->push_us >=
             (int64_t)npt_env.event_waiter_trace_ms * 1000)
            npt_log("event-waiter SLOW queued_us=%" PRId64
                    " wait_us=%" PRId64 " depth=%u handle=%p",
                    p->pop_us - p->push_us, done_us - p->pop_us,
                    p->pop_depth, p->handle);
      }
      close_fd(p->sync_fd);
      atomic_fetch_sub(&st->app_arms[p->ring_idx - st->ring_base], 1);
      /* Single-use proxy: release after completion (the host firing
       * necessarily preceded the KMD signal we just consumed). */
      npt_dispatch_event_release_ring(npt_device_method_ring(dev), p->token);
      free(p);
   }
#if defined(_WIN32)
   return 0;
#else
   return NULL;
#endif
}

/* Add one thread to the pool.  Caller holds pending_mutex except at init,
 * where no other thread can see the state yet. */
static void
event_waiter_spawn(struct npt_device *dev, struct npt_event_state *st)
{
   if (st->waiter_count >= NPT_EVENT_WAITER_MAX)
      return;
#if defined(_WIN32)
   HANDLE t = CreateThread(NULL, 0, event_waiter_thread, dev, 0, NULL);
   if (!t)
      return;
   st->waiter_thread[st->waiter_count++] = t;
#else
   if (pthread_create(&st->waiter_thread[st->waiter_count], NULL,
                      event_waiter_thread, dev) != 0)
      return;
   st->waiter_count++;
#endif
}

void
npt_event_init(struct npt_device *dev)
{
   /* The trace reads npt_env directly from arm/waiter paths; init here
    * so a process that reaches them first doesn't read a zeroed env. */
   npt_env_init();

   struct npt_event_state *st = calloc(1, sizeof(*st));
   if (!st) return;

   mtx_init(&st->arm_mutex, mtx_plain);
   mtx_init(&st->pending_mutex, mtx_plain);
   cnd_init(&st->pending_cond);
   const struct npt_renderer_info *info = &dev->renderer->info;
   st->ring_base = npt_renderer_event_ring_base(info);
   st->ring_end  = npt_renderer_event_ring_end(info);
   assert(st->ring_end > st->ring_base);
   st->arm_ring_count = st->ring_end - st->ring_base;
   atomic_init(&st->next_event_ring_idx, 0);
   atomic_init(&st->waiter_join, false);
   st->pending_head = NULL;

   /* Set dev->event before thread create so the waiter can read it. */
   dev->event = st;

   event_waiter_spawn(dev, st);
}

/* Host proxies are single-use: release those whose fence has been reached.
 * Caller holds arm_mutex. */
static void
event_sync_reap(struct npt_device *dev, struct npt_event_state *st,
                uint64_t completed)
{
   while (st->sync_count &&
          st->sync_pending[st->sync_head].sync_value <= completed) {
      npt_dispatch_event_release_ring(npt_device_method_ring(dev),
                                      st->sync_pending[st->sync_head].token);
      st->sync_head = (st->sync_head + 1) % NPT_EVENT_SYNC_PENDING_MAX;
      st->sync_count--;
   }
}

void
npt_event_fini(struct npt_device *dev)
{
   struct npt_event_state *st = dev->event;
   if (!st) return;

   /* Wake every waiter so they observe the flag immediately.  The count is
    * stable here: only npt_event_arm grows the pool, and the device is being
    * destroyed. */
   mtx_lock(&st->pending_mutex);
   atomic_store(&st->waiter_join, true);
   cnd_broadcast(&st->pending_cond);
   const uint32_t waiters = st->waiter_count;
   mtx_unlock(&st->pending_mutex);

   for (uint32_t i = 0; i < waiters; i++) {
#if defined(_WIN32)
      WaitForSingleObject(st->waiter_thread[i], INFINITE);
      CloseHandle(st->waiter_thread[i]);
#else
      pthread_join(st->waiter_thread[i], NULL);
#endif
   }

   event_sync_reap(dev, st, UINT64_MAX);

   while (st->pending_head) {
      struct event_pending *p = st->pending_head;
      st->pending_head = p->next;
      close_fd(p->sync_fd);
      free(p);
   }
   st->pending_tail  = NULL;
   st->pending_count = 0;

   cnd_destroy(&st->pending_cond);
   mtx_destroy(&st->pending_mutex);
   mtx_destroy(&st->arm_mutex);
   free(st);
   dev->event = NULL;
}

static uint64_t
event_arm_abort(struct npt_device *dev, struct npt_event_state *st,
                uint32_t ring_idx, uint64_t token)
{
   atomic_fetch_sub(&st->app_arms[ring_idx - st->ring_base], 1);
   npt_dispatch_event_release_ring(npt_device_method_ring(dev), token);
   return 0;
}

uint64_t
npt_event_arm(struct npt_device *dev, void *hEvent)
{
   if (!dev || !hEvent || !dev->event)
      return 0;

   struct npt_event_state *st = dev->event;

   /* SINGLE-USE token, minted per arm.  Keying the host proxy by the
    * raw HANDLE value reused one proxy pipe across every wait on the
    * same Win32 event -- and, as npt_event_arm_token_fd documents,
    * "the host eventfd proxy is never drained, so a signaled proxy
    * can't be re-armed for a second wait": after the first firing,
    * every later wait on that event completed instantly.  Apps reuse
    * one event across frames for fence pacing, so every such wait
    * observed the PREVIOUS operation's completion.  A fresh token
    * per arm gives each wait its own proxy; the waiter releases it
    * after the KMD-signalled completion, which the host firing
    * necessarily precedes. */
   uint64_t token = npt_com_allocate_next_id();
   npt_dispatch_event_register_ring(npt_device_method_ring(dev), token);

   const uint32_t ring_idx = event_pick_ring(st);
   atomic_fetch_add(&st->app_arms[ring_idx - st->ring_base], 1);

   /* Same dispatch thread as the SetEventOnCompletion that follows
    * and the DC::Signal that triggers the fence.  Pre-DC fallback
    * to primary is safe (nothing's racing yet). */
   mtx_lock(&st->arm_mutex);
   bool arm_ok = npt_dispatch_event_arm_fence(npt_device_method_ring(dev),
                                              token, ring_idx);
   if (!arm_ok) {
      mtx_unlock(&st->arm_mutex);
      return event_arm_abort(dev, st, ring_idx, token);
   }
   /* Hand the app's own event to the transport so the KMD can
    * KeSetEvent it straight from the completion DPC; the waiter then
    * only does token bookkeeping for that arm. */
   bool direct_ok = false;
   int sync_fd = npt_renderer_submit_present_fence_direct(dev->renderer,
                                                          ring_idx, hEvent,
                                                          &direct_ok);
   mtx_unlock(&st->arm_mutex);

   /* The host pairs a ring's arms and fences in order: an arm recorded
    * without its fence would pair with the next arm's.  The renderer is
    * lost instead. */
   if (sync_fd < 0) {
      npt_renderer_set_lost(dev->renderer);
      return event_arm_abort(dev, st, ring_idx, token);
   }

   struct event_pending *p = calloc(1, sizeof(*p));
   if (!p) {
      close_fd(sync_fd);
      return event_arm_abort(dev, st, ring_idx, token);
   }
   p->sync_fd = sync_fd;
   p->handle  = hEvent;
   p->token   = token;
   p->ring_idx = ring_idx;
   p->direct  = direct_ok;
   if (npt_env.event_waiter_trace_ms)
      p->push_us = event_now_us();

   mtx_lock(&st->pending_mutex);
   p->next = NULL;
   if (st->pending_tail)
      st->pending_tail->next = p;
   else
      st->pending_head = p;
   st->pending_tail = p;
   st->pending_count++;
   /* Grow the pool when the queue outruns the waiters still unclaimed: an
    * idle waiter that has been signalled but not yet woken is still counted
    * idle, so comparing against the depth avoids piling a second arm onto it.
    * Each arm gates a present and holds its waiter until the fence retires. */
   if (st->pending_count > st->waiter_idle)
      event_waiter_spawn(dev, st);
   cnd_signal(&st->pending_cond);
   mtx_unlock(&st->pending_mutex);
   return token;
}

/*
 * Single-use token arm for callers that consume the sync_file
 * themselves (the guest swapchain's per-Present GPU-done fence)
 * instead of routing through the waiter thread.  Shares the ring
 * allocator and arm_mutex with npt_event_arm so ARM +
 * submit_present_fence pairs from both users can never cross-match on
 * a ring's host-side FIFO.
 *
 * The caller owns the returned fd (or -1) and must pair a successful
 * arm with npt_event_release_token once the wait is over -- tokens
 * are single-use: the host eventfd proxy is never drained, so a
 * signaled proxy can't be re-armed for a second wait.
 */
int
npt_event_arm_token_fd(struct npt_device *dev, uint64_t token)
{
   struct npt_event_state *st = dev->event;
   if (!st || !token)
      return -1;

   npt_dispatch_event_register_ring(npt_device_method_ring(dev), token);

   const uint32_t ring_idx = event_pick_ring(st);

   mtx_lock(&st->arm_mutex);
   bool arm_ok = npt_dispatch_event_arm_fence(npt_device_method_ring(dev),
                                              token, ring_idx);
   int sync_fd = arm_ok
      ? npt_renderer_submit_present_fence(dev->renderer, ring_idx) : -1;
   mtx_unlock(&st->arm_mutex);

   if (sync_fd < 0) {
      /* As npt_event_arm: an arm without its fence loses the renderer. */
      if (arm_ok)
         npt_renderer_set_lost(dev->renderer);
      npt_dispatch_event_release_ring(npt_device_method_ring(dev), token);
   }
   return sync_fd;
}

void
npt_event_release_token(struct npt_device *dev, uint64_t token)
{
   if (token)
      npt_dispatch_event_release_ring(npt_device_method_ring(dev), token);
}

bool
npt_event_d3d11_fence_sync(struct npt_device *dev, void *fence,
                           uint64_t value, uint32_t *out_sync,
                           uint64_t *out_sync_value)
{
   struct npt_event_state *st = dev ? dev->event : NULL;
   if (!st || !fence || !dev->renderer->ops.submit_fence_sync)
      return false;

   struct npt_ring *method = npt_device_method_ring(dev);

   mtx_lock(&st->arm_mutex);
   event_sync_reap(dev, st, npt_renderer_fence_sync_completed(dev->renderer));
   if (st->sync_count == NPT_EVENT_SYNC_PENDING_MAX) {
      mtx_unlock(&st->arm_mutex);
      return false;
   }

   /* As npt_event_arm_token_fd: the token's REGISTER and ARM go out on the
    * method ring, the ARM is answered before the fence is submitted, and the
    * SetEventOnCompletion which names the token follows on the same ring. */
   const uint64_t token = npt_com_allocate_next_id();
   npt_dispatch_event_register_ring(method, token);
   const uint32_t ring_idx = event_pick_ring(st);
   const bool ok =
      npt_dispatch_event_arm_fence(method, token, ring_idx) &&
      npt_renderer_submit_fence_sync(dev->renderer, ring_idx, out_sync,
                                     out_sync_value);
   if (ok) {
      const uint32_t slot =
         (st->sync_head + st->sync_count) % NPT_EVENT_SYNC_PENDING_MAX;
      st->sync_pending[slot].token = token;
      st->sync_pending[slot].sync_value = *out_sync_value;
      st->sync_count++;
      npt_async_ID3D11Fence_SetEventOnCompletion(
         method, npt_com_self_id(fence), value, (HANDLE)(uintptr_t)token);
   } else {
      npt_dispatch_event_release_ring(method, token);
   }
   mtx_unlock(&st->arm_mutex);
   return ok;
}

struct d3d11_gate_submit {
   struct npt_renderer *renderer;
   const uint32_t *primaries;
   unsigned primary_count;
   uint32_t *out_sync;
   uint64_t *out_sync_value;
};

static bool
d3d11_gate_submit(void *data, uint32_t ring_idx, const void *cmd, size_t size)
{
   const struct d3d11_gate_submit *g = data;
   return npt_renderer_submit_gate(g->renderer, ring_idx, cmd, size,
                                   g->primaries, g->primary_count,
                                   g->out_sync, g->out_sync_value);
}

bool
npt_event_d3d11_gate(struct npt_device *dev, void *fence, uint64_t value,
                     const uint32_t *primaries, unsigned primary_count,
                     uint32_t *out_sync, uint64_t *out_sync_value)
{
   if (!dev || !dev->event || !fence ||
       !(dev->renderer->info.caps_flags & NPT_CAPSET_CAP_GATE_D3D11))
      return false;

   struct d3d11_gate_submit g = {
      .renderer = dev->renderer,
      .primaries = primaries,
      .primary_count = primary_count,
      .out_sync = out_sync,
      .out_sync_value = out_sync_value,
   };
   /* One gate ring for the device's frames: they are submitted one at a
    * time, by the caller's lock, and a gate carries its own arm. */
   return npt_event_gate_arm(dev, 0, npt_com_self_id(fence), value,
                             d3d11_gate_submit, &g);
}

uint32_t
npt_event_reserve_gate_rings(struct npt_device *dev)
{
   if (!dev || !dev->event)
      return 0;
   struct npt_event_state *st = dev->event;
   const uint32_t span = st->ring_end - st->ring_base;
   if (span < 2)
      return 0;
   st->arm_ring_count = span / 2;
   return span - st->arm_ring_count;
}

/*
 * The gate as one submission to a hardware queue (D3D12 DDI).  Its payload,
 * which the host runs when the scheduler lets the submission through, is the
 * arm of the gate followed by the caller's commands (`start`: what lets the
 * work start on the host, so that it starts in the scheduler's order); the
 * submission is answered when the drain fence reaches drain_value, so it
 * completes when the work has.  The arm arrives with its fence: no reply to
 * wait for, and nothing to pair across two channels.  `gate_ring` is the
 * caller's, as for npt_event_gate_arm (npt_event_reserve_gate_rings).
 */
bool
npt_event_gate_submit(struct npt_device *dev, uint32_t gate_ring,
                      const void *start,
                      size_t start_size, uint64_t drain_fence_id,
                      uint64_t drain_value,
                      bool (*submit)(void *data, uint32_t ring_idx,
                                     const void *cmd, size_t size),
                      void *data)
{
   if (!dev || !dev->event)
      return false;
   struct npt_event_state *st = dev->event;

   const uint32_t span = st->ring_end - st->ring_base;
   if (gate_ring >= span - st->arm_ring_count)
      return false;
   const uint32_t ring_idx = st->ring_base + st->arm_ring_count + gate_ring;

   struct npt_cmd_gate_wait cmd;
   uint8_t buf[256];
   if (start_size > sizeof(buf) - sizeof(cmd))
      return false;

   /* The arm travels in the submission whose fence it pairs with: the host
    * runs the payload, then takes the fence, so the two always arrive
    * together, whichever queues share the ring.  The arm first: it only
    * registers the wait, and a start command the host refuses must not
    * leave the submission's fence without one. */
   memset(&cmd, 0, sizeof(cmd));
   cmd.header.cmd_type =
      NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_EVENT,
                             NPT_TRANSPORT_EVENT_GATE_WAIT);
   cmd.header.cmd_size = sizeof(cmd);
   cmd.fence_id = drain_fence_id;
   cmd.value = drain_value;
   cmd.ring_idx = ring_idx;
   memcpy(buf, &cmd, sizeof(cmd));
   if (start_size)
      memcpy(buf + sizeof(cmd), start, start_size);

   /* No lock: the arm and its fence are one submission, and the caller
    * keeps a queue's submissions in order. */
   return submit(data, ring_idx, buf, sizeof(cmd) + start_size);
}

/*
 * Monitored-fence gate (D3D12 DDI): `submit` sends a fenced submission on the
 * gate's ring through the caller's hardware queue, with the GATE_WAIT as its
 * payload; the host runs the payload, takes the fence, and answers the
 * submission when the drain fence reaches `value`.  The caller makes its
 * kernel context wait for that submission's progress-fence value, which is
 * what gates dxgkrnl's monitored-fence packets behind the GPU work.
 *
 * The host side is a GATE_WAIT: SetEventOnCompletion(drain fence, value)
 * onto the ring's PERSISTENT gate eventfd, with value-checked
 * retirement (GetCompletedValue >= value re-verified on every wakeup).
 * Per-arm single-use eventfds were unsound: the host D3D library fires
 * callbacks asynchronously by NUMERIC fd, and fd reuse after retirement
 * lets a late fire signal the NEXT gate, which reads back stale by one.
 */
bool
npt_event_gate_arm(struct npt_device *dev, uint32_t gate_ring,
                   uint64_t fence_obj_id, uint64_t value,
                   bool (*submit)(void *data, uint32_t ring_idx,
                                  const void *cmd, size_t size),
                   void *data)
{
   return npt_event_gate_submit(dev, gate_ring, NULL, 0, fence_obj_id, value,
                                submit, data);
}
