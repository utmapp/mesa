/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Renderer backend abstraction (virtgpu DRM / vtest / ...).  Shmem
 * regions are refcounted so per-call reply windows survive across
 * ring submissions.
 */

#ifndef NPT_RENDERER_H
#define NPT_RENDERER_H

#include "npt_common.h"
#include "npt_display.h"
#include "nptunix/npt_unixlib.h"

#ifndef _WIN32
#include <unistd.h>
#endif

struct npt_renderer;

struct npt_refcount {
   atomic_int count;
};

static inline void
npt_refcount_init(struct npt_refcount *ref)
{
   atomic_init(&ref->count, 1);
}

static inline void
npt_refcount_inc(struct npt_refcount *ref)
{
   atomic_fetch_add_explicit(&ref->count, 1, memory_order_relaxed);
}

/* True at 0; caller destroys. */
static inline bool
npt_refcount_dec(struct npt_refcount *ref)
{
   int old = atomic_fetch_sub_explicit(&ref->count, 1, memory_order_release);
   assert(old >= 1);
   if (old == 1)
      atomic_thread_fence(memory_order_acquire);
   return old == 1;
}

struct npt_renderer_shmem {
   struct npt_refcount refcount;
   uint32_t res_id;
   size_t size;
   void *mmap_ptr;
   /* The backend can return this shmem's CPU window to its store and
    * re-establish it later (shmem_ops.window_release/window_restore).
    * Set only where releasing the window actually recovers store
    * capacity: the WDDM2 KMD's BAR windows.  Guest-side unmap of a
    * memfd (vtest), a DRM vram mapping (wine virtgpu, whose kernel
    * frees the hostmem carveout only at object destroy), or a VidMm
    * lock (WDDM 1.3) frees nothing, so those windows are permanent and
    * the flag stays clear. */
   bool window_reclaimable;
   /* Id of a ring that has already been ordered after this shmem's
    * create (a WAIT_VIRTQUEUE_SEQNO the host decodes before anything
    * later on that ring), or 0.  See npt_ring_ensure_shmem_visible. */
   _Atomic uint64_t visible_ring;
};

/* The two hardware queues of submit_ring, by what a submission to them
 * waits for. */
enum npt_ring_submit_kind {
   NPT_RING_SUBMIT_SYNC,
   NPT_RING_SUBMIT_ASYNC,
};

struct npt_renderer_info {
   uint32_t wire_format_version;
   /* NPT_CAPSET_CAP_* bits from the host capset (vtest: all set --
    * it's a dev transport talking to a full renderer). */
   uint32_t caps_flags;
   uint32_t max_timeline_count;
   /* Virtio context id of this transport's context (0 when the
    * backend has no KMD-visible context).  Lets a WDDM device target
    * this context for cross-device submits (flip presents). */
   uint32_t virtio_ctx_id;
   /* The most bytes a submit_ring payload may have (0 without
    * submit_ring): what the kernel driver takes in one command. */
   uint32_t ring_submit_max;
};

/* Timeline partition.  Every backend creates its context with
 * NPT_MAX_TIMELINES; slot 0 is the CPU timeline and the upper half is
 * Win32 event proxies.  [1, event_ring_base) is reserved, matching the
 * host's NPT_EVENT_RING_BASE, which retires fences there immediately. */
static inline uint32_t
npt_renderer_event_ring_base(const struct npt_renderer_info *info)
{
   return info->max_timeline_count / 2;
}

static inline uint32_t
npt_renderer_event_ring_end(const struct npt_renderer_info *info)
{
   return info->max_timeline_count;
}

struct npt_renderer_shmem_ops {
   struct npt_renderer_shmem *(*create)(struct npt_renderer *renderer,
                                        size_t size);
   void (*destroy)(struct npt_renderer *renderer,
                   struct npt_renderer_shmem *shmem);

   /* Occupancy of the store shmems are carved from (the hostmem BAR on
    * virtgpu-win32).  false = no accounting available. */
   bool (*info)(struct npt_renderer *renderer, uint64_t *out_total,
                uint64_t *out_used);

   /* Release / re-establish a shmem's CPU window while the blob and the
    * host memory behind it stay untouched (the host GPU reaches the blob
    * through its own mapping, never the window).  Legal only for shmems
    * marked window_reclaimable and only while nothing reads or writes
    * mmap_ptr: release NULLs mmap_ptr and returns the window to the
    * store; restore repoints mmap_ptr, possibly at a DIFFERENT address.
    * Renderers whose create never sets window_reclaimable leave the ops
    * NULL and every window is permanent. */
   bool (*window_release)(struct npt_renderer *renderer,
                          struct npt_renderer_shmem *shmem);
   bool (*window_restore)(struct npt_renderer *renderer,
                          struct npt_renderer_shmem *shmem);
};

struct npt_renderer_ops {
   void (*destroy)(struct npt_renderer *renderer);

   /* Fire-and-forget on virtgpu (returns once descriptor is queued). */
   bool (*submit_cmd)(struct npt_renderer *renderer,
                      const void *data, size_t size);

   /*
    * Blocks until the host has finished processing.  vtest: aliased
    * to submit_cmd (TCP recv blocks anyway).  virtgpu: submits with
    * EXECBUF_FENCE_FD_OUT and poll(2)s the returned fd.
    */
   bool (*submit_cmd_sync)(struct npt_renderer *renderer,
                           const void *data, size_t size);

   /* Returns dmabuf FD or -1.  Used to import host-created resources. */
   int (*create_host_blob)(struct npt_renderer *renderer,
                           uint64_t blob_id, uint64_t size);

   /* One WSI instance per swapchain: init returns *out_wsi, which the
    * other wsi_* ops take, until wsi_destroy.
    * Implementation takes ownership (dups) the FDs.
    * virgl_format is an enum virgl_formats value; backends translate
    * to their target namespace (DRM fourcc, Vulkan format, ...).
    * hwnd is the swapchain's OutputWindow that the backend resolves to
    * its native window handle (Wine: X11 Window via winex11.drv's
    * __wine_x11_whole_window property).  Init fails if hwnd is 0 or
    * has no native backing. */
   bool (*wsi_init)(struct npt_renderer *renderer,
                    uint32_t num_images,
                    const int *fds,
                    const uint32_t *strides,
                    uint32_t virgl_format,
                    uint32_t width, uint32_t height,
                    uint64_t hwnd, uint64_t *out_wsi);

   /*
    * wait_fence_fd: sync_file (or -1) signalling host GPU done for
    * this Present.  Passed to xcb_present_pixmap as wait_fence
    * (DRI3 >= 1.2); on older DRI3 the unixlib polls it before
    * presenting.  Unixlib owns the fd and must close it.
    */
   void (*wsi_present)(struct npt_renderer *renderer, uint64_t wsi,
                       uint32_t image_index,
                       int wait_fence_fd);

   void (*wsi_destroy)(struct npt_renderer *renderer, uint64_t wsi);

   /*
    * Per-image release COUNTS (NOT a bitmask): a fast client can
    * idle_notify the same image multiple times between drains, and
    * a bitmask would collapse them so the host's pending_presents
    * counter never drops to zero.  Must run on a dedicated forwarder
    * thread, not the calling app's render thread (which blocks in the
    * host library's frame-latency sync; only an off-thread drain
    * can unwind onAcquireImage backpressure).
    */
   int (*wsi_drain)(struct npt_renderer *renderer, uint64_t wsi,
                    uint32_t timeout_ms,
                    uint32_t out_released_count[NPT_WSI_MAX_IMAGES]);

   /*
    * Returns a sync_file fd (caller-owned) that signals when the
    * host's sync-queue worker for ring_idx retires the next fence.
    * -1 if the backend doesn't support fence-FD passing.
    */
   int (*submit_present_fence)(struct npt_renderer *renderer,
                               uint32_t ring_idx);

   /*
    * Like submit_present_fence, but additionally asks the transport to
    * signal `direct_event` (a Win32 event HANDLE) itself at completion
    * -- on Windows the KMD KeSetEvents it straight from the completion
    * DPC, sparing the app the waiter-thread hop.  *direct_ok reports
    * whether the transport took over signalling; when false the caller
    * must signal the event itself (Wine/vtest, old KMD,
    * unreferenceable handle).  Optional: absent falls back to
    * submit_present_fence with *direct_ok = false.
    */
   int (*submit_present_fence_direct)(struct npt_renderer *renderer,
                                      uint32_t ring_idx,
                                      void *direct_event, bool *direct_ok);

   /* Windows kernel driver, on a host which takes ring submissions (the
    * renderer is `queued`): a RING_SUBMIT command to one of two hardware
    * queues of the kernel device the renderer runs on.  The synchronous
    * queue's submissions are answered when the host has run the command
    * which came with them, the asynchronous queue's when the ring has got
    * as far as they say; each queue's are answered in the order they were
    * made, and *out_id is the value its progress fence takes.  primaries
    * are the allocation handles of the primaries the stream wrote, for the
    * asynchronous queue; a submission the kernel refuses loses the
    * renderer.  Callers serialise the submissions of a ring. */
   bool (*submit_ring)(struct npt_renderer *renderer,
                       enum npt_ring_submit_kind kind, const void *payload,
                       size_t size, const uint32_t *primaries,
                       unsigned primary_count, uint64_t *out_id);

   /* Waits for a submission of submit_ring to be answered: for a moment on
    * the queue's progress value, which is mapped, then in the kernel.
    * False when the renderer is lost first. */
   bool (*ring_wait)(struct npt_renderer *renderer,
                     enum npt_ring_submit_kind kind, uint64_t id);

   /* The progress fence of a submit_ring queue and its value now: what
    * another kernel context is made to wait on for an id. */
   bool (*ring_progress)(struct npt_renderer *renderer,
                         enum npt_ring_submit_kind kind, uint32_t *out_sync,
                         uint64_t *out_value);

   /* Windows kernel driver: a command to the frame queue -- a hardware
    * queue of the kernel device the renderer runs on, of its own, so a
    * command the host holds does not hold up submit_cmd_sync -- with a
    * payload the host runs when the scheduler lets the command through: a
    * gate wait, which names its own fence, so the command is answered when
    * that fence is reached and nothing has to be paired with it.
    * primaries are the allocation handles of the primaries the frame ends
    * in, as for submit_ring.  *out_sync, the queue's progress fence, reaches *out_value when the
    * command is answered.  A wait for that value which is queued on another
    * kernel context (a present context) orders that context behind the
    * frame without a thread having to wait. */
   bool (*submit_gate)(struct npt_renderer *renderer, uint32_t ring_idx,
                       const void *cmd, size_t size,
                       const uint32_t *primaries, unsigned primary_count,
                       uint64_t order, uint32_t *out_sync,
                       uint64_t *out_value);

   /* Windows kernel driver, on a device of the runtime: a point in the
    * order of the kernel context the runtime queues its own waits on
    * (npt_renderer_set_order_context) -- the value of a fence that context
    * signals once everything queued on it before has run, the runtime's
    * waits among it.  A submission made with that value as its `order`
    * then reaches the host no earlier.  0 when there is no such context;
    * the renderer is lost when the kernel refuses the signal. */
   uint64_t (*order_point)(struct npt_renderer *renderer);

   /* Windows kernel driver: whether the kernel device the renderer runs on
    * still executes (false: removed), as Venus asks while it waits
    * (vn_relax).  A runtime callback on a runtime device, so only a thread
    * inside a call of the driver may ask (npt_ring_watchdog_tick).
    * Optional. */
   bool (*get_device_state)(struct npt_renderer *renderer);

};

struct npt_renderer {
   struct npt_renderer_info info;
   struct npt_renderer_ops ops;
   struct npt_renderer_shmem_ops shmem_ops;

   /* Releases CPU windows nothing has mapped (npt_d3d12_heap.c registers
    * its trimmer) so a full store can serve a new allocation.  Returns
    * the bytes returned to the store.  MUST NOT enter the renderer's
    * submission lock: it runs under it when a transport allocation
    * retries (see npt_renderer_shmem_create). */
   uint64_t (*shmem_trim)(struct npt_renderer *renderer, uint64_t want);

   /* True when shmem_ops.create only returns after the HOST has processed
    * the resource's RESOURCE_CREATE_BLOB -- i.e. the res_id is already in
    * the render server's resource table, and a ring command may name the
    * fresh res_id with no ordering roundtrip.  The Windows KMD transport
    * qualifies: every mappable blob create waits for a fenced MAP_BLOB
    * whose acknowledgement rides the FIFO control queue behind the create
    * -- synchronously inside the RES_INFO escape where the KMD owns the
    * window, otherwise through the drained MAP_BLOB packet.
    * Transports that only queue the create leave this false and pay
    * npt_ring_ensure_shmem_visible. */
   bool shmem_create_host_visible;

   /* Destroy shmem on the thread which drops the last reference instead of
    * the reaper thread: the destroy is a runtime callback, which this
    * renderer's runtime device allows only inside a DDI call
    * (npt_wddm_runtime.callbacks_in_ddi_calls_only). */
   bool shmem_destroy_on_caller;

   /* Set (never cleared) when a ring blob CPU mapping is observed torn
    * down in place -- a guest WDDM TDR removes the whole D3DKMT device
    * and every blob mapping of it reads as the zero page from then on.
    * Every ring wait loop bails on it instead of spinning forever on
    * zeros; submits fail; the runtime's own device-removed handling
    * tears the device down. */
   _Atomic uint32_t lost;

   /* Set (never cleared) when the D3D runtime destroyed the device this
    * renderer runs on while wrappers still held it
    * (npt_device_unref_runtime_destroyed).  Its kernel objects and their
    * CPU mappings went with that device: the renderer makes no kernel call
    * and reads no progress fence from then on.  Implies lost. */
   _Atomic uint32_t runtime_gone;
};

static inline bool
npt_renderer_is_lost(struct npt_renderer *renderer)
{
   return atomic_load_explicit(&renderer->lost, memory_order_relaxed) != 0;
}

static inline void
npt_renderer_set_lost(struct npt_renderer *renderer)
{
   atomic_store_explicit(&renderer->lost, 1, memory_order_relaxed);
}

static inline bool
npt_renderer_runtime_gone(struct npt_renderer *renderer)
{
   return atomic_load_explicit(&renderer->runtime_gone,
                               memory_order_acquire) != 0;
}

struct npt_renderer *
npt_renderer_create_vtest(void);

struct npt_renderer *
npt_renderer_create_virtgpu(void);

#if defined(_WIN32) && !defined(__WINE__)
struct npt_wddm_runtime;

/* On the D3D runtime's kernel device, through its callbacks.  frames: the
 * device gates its frames on a queue of their own (submit_gate), as a D3D11
 * device does; a D3D12 device's queues carry its own. */
struct npt_renderer *
npt_renderer_create_virtgpu_ddi(const struct npt_wddm_runtime *rt,
                                bool frames);

struct wddm_device;
struct wddm_paging_queue;
/* The kernel connection of a Windows kernel driver renderer and the
 * device's paging queue: the ones a driver on the same runtime device makes
 * its kernel calls on, so that the device has one, as upstream's drivers
 * do.  They live as long as the renderer; NULL for another renderer. */
struct wddm_device *
npt_renderer_virtgpu_wddm(struct npt_renderer *renderer);
struct wddm_paging_queue *
npt_renderer_virtgpu_paging_queue(struct npt_renderer *renderer);

/* The kernel context the D3D runtime queues the waits it makes for the
 * driver on, which the driver does not see (a keyed mutex's acquire, a
 * fence's Wait): order_point is taken there.  `lock` serialises the
 * context's kernel calls with the driver's own.  NULL for none, which
 * the driver sets before it destroys the context.  False when the
 * renderer cannot order its submissions so (it does not submit to the
 * kernel, or the kernel refused its fence). */
bool
npt_renderer_set_order_context(struct npt_renderer *renderer, HANDLE ctx,
                               CRITICAL_SECTION *lock);
#endif

#ifdef _WIN32
/* The running program's .exe file name in UTF-8, sent as the host context's
 * debug name: the host's D3D backend picks its per-application profile
 * from it.  False (and `out` empty) when it does not fit in `size`. */
static inline bool
npt_renderer_exe_name(char *out, size_t size)
{
   WCHAR path[1024];
   DWORD n = GetModuleFileNameW(NULL, path, sizeof(path) / sizeof(path[0]));
   out[0] = '\0';
   if (!n || n >= sizeof(path) / sizeof(path[0]))
      return false;
   const WCHAR *base = path;
   for (const WCHAR *p = path; *p; p++) {
      if (*p == L'\\' || *p == L'/')
         base = p + 1;
   }
   if (WideCharToMultiByte(CP_UTF8, 0, base, -1, out, (int)size, NULL, NULL) <= 0) {
      out[0] = '\0';
      return false;
   }
   return true;
}
#endif

static inline void
npt_renderer_destroy(struct npt_renderer *renderer)
{
   renderer->ops.destroy(renderer);
}

static inline bool
npt_renderer_submit_cmd(struct npt_renderer *renderer,
                        const void *data, size_t size)
{
   /* A command the transport refuses never reaches the host, and what
    * waits for its effect (a ring it creates, a reply, a seqno) would wait
    * forever: the renderer is lost, so every wait ends instead. */
   const bool ok = renderer->ops.submit_cmd(renderer, data, size);
   if (!ok)
      npt_renderer_set_lost(renderer);
   return ok;
}

static inline bool
npt_renderer_submit_cmd_sync(struct npt_renderer *renderer,
                             const void *data, size_t size)
{
   /* As npt_renderer_submit_cmd. */
   const bool ok = renderer->ops.submit_cmd_sync(renderer, data, size);
   if (!ok)
      npt_renderer_set_lost(renderer);
   return ok;
}

static inline struct npt_renderer_shmem *
npt_renderer_shmem_create(struct npt_renderer *renderer, size_t size)
{
   struct npt_renderer_shmem *s = renderer->shmem_ops.create(renderer, size);
   if (s != NULL || renderer->shmem_trim == NULL)
      return s;
   /* The store ran dry: reclaim unmapped heap windows and retry.  A
    * second pass releases everything releasable -- the first pass frees
    * `size` bytes but not necessarily `size` CONTIGUOUS bytes. */
   if (renderer->shmem_trim(renderer, size) > 0)
      s = renderer->shmem_ops.create(renderer, size);
   if (s == NULL && renderer->shmem_trim(renderer, UINT64_MAX) > 0)
      s = renderer->shmem_ops.create(renderer, size);
   return s;
}

static inline bool
npt_renderer_shmem_info(struct npt_renderer *renderer, uint64_t *out_total,
                        uint64_t *out_used)
{
   return renderer->shmem_ops.info != NULL &&
          renderer->shmem_ops.info(renderer, out_total, out_used);
}

static inline bool
npt_renderer_shmem_window_release(struct npt_renderer *renderer,
                                  struct npt_renderer_shmem *shmem)
{
   return renderer->shmem_ops.window_release != NULL &&
          renderer->shmem_ops.window_release(renderer, shmem);
}

static inline bool
npt_renderer_shmem_window_restore(struct npt_renderer *renderer,
                                  struct npt_renderer_shmem *shmem)
{
   return renderer->shmem_ops.window_restore != NULL &&
          renderer->shmem_ops.window_restore(renderer, shmem);
}

static inline void
npt_renderer_shmem_destroy(struct npt_renderer *renderer,
                           struct npt_renderer_shmem *shmem)
{
   renderer->shmem_ops.destroy(renderer, shmem);
}

static inline struct npt_renderer_shmem *
npt_renderer_shmem_ref(struct npt_renderer *renderer,
                       struct npt_renderer_shmem *shmem)
{
   (void)renderer;
   npt_refcount_inc(&shmem->refcount);
   return shmem;
}

static inline void
npt_renderer_shmem_unref(struct npt_renderer *renderer,
                         struct npt_renderer_shmem *shmem)
{
   if (npt_refcount_dec(&shmem->refcount))
      npt_renderer_shmem_destroy(renderer, shmem);
}

/* Drops a reference without waiting for the transport teardown: the last
 * unref hands the shmem to the reaper thread (npt_resource.c), which
 * destroys queued shmems in batches.  For shmem whose host-side user is
 * released asynchronously anyway (D3D12 heaps: COM_RELEASE is queued
 * first and the host keeps the import alive until it lands). */
void
npt_renderer_shmem_unref_async(struct npt_renderer *renderer,
                               struct npt_renderer_shmem *shmem);

/* Retires every reaper entry that names \p renderer, on the calling
 * thread, and waits for a batch the reaper is already running.  Must
 * precede npt_renderer_destroy: an entry left behind would call
 * shmem_ops.destroy through the freed renderer. */
void
npt_renderer_shmem_reaper_drain(struct npt_renderer *renderer);

static inline int
npt_renderer_create_host_blob(struct npt_renderer *renderer,
                              uint64_t blob_id, uint64_t size)
{
   if (renderer->ops.create_host_blob)
      return renderer->ops.create_host_blob(renderer, blob_id, size);
   return -1;
}


static inline bool
npt_renderer_wsi_init(struct npt_renderer *renderer,
                      uint32_t num_images,
                      const int *fds,
                      const uint32_t *strides,
                      uint32_t virgl_format,
                      uint32_t width, uint32_t height,
                      uint64_t hwnd, uint64_t *out_wsi)
{
   if (renderer->ops.wsi_init)
      return renderer->ops.wsi_init(renderer, num_images, fds, strides,
                                    virgl_format, width, height, hwnd,
                                    out_wsi);
   return false;
}

static inline void
npt_renderer_wsi_present(struct npt_renderer *renderer, uint64_t wsi,
                         uint32_t image_index,
                         int wait_fence_fd)
{
   if (renderer->ops.wsi_present) {
      renderer->ops.wsi_present(renderer, wsi, image_index, wait_fence_fd);
      return;
   }
   /* No backend: drop the fence fd so it doesn't leak. */
   if (wait_fence_fd >= 0) {
#ifndef _WIN32
      close(wait_fence_fd);
#endif
   }
}

static inline void
npt_renderer_wsi_destroy(struct npt_renderer *renderer, uint64_t wsi)
{
   if (renderer->ops.wsi_destroy)
      renderer->ops.wsi_destroy(renderer, wsi);
}

static inline int
npt_renderer_wsi_drain(struct npt_renderer *renderer, uint64_t wsi,
                       uint32_t timeout_ms,
                       uint32_t out_released_count[NPT_WSI_MAX_IMAGES])
{
   if (out_released_count) {
      for (uint32_t i = 0; i < NPT_WSI_MAX_IMAGES; i++)
         out_released_count[i] = 0;
   }
   if (renderer->ops.wsi_drain)
      return renderer->ops.wsi_drain(renderer, wsi, timeout_ms,
                                     out_released_count);
   return -1;
}

static inline int
npt_renderer_submit_present_fence(struct npt_renderer *renderer,
                                  uint32_t ring_idx)
{
   if (renderer->ops.submit_present_fence)
      return renderer->ops.submit_present_fence(renderer, ring_idx);
   return -1;
}

static inline int
npt_renderer_submit_present_fence_direct(struct npt_renderer *renderer,
                                         uint32_t ring_idx,
                                         void *direct_event, bool *direct_ok)
{
   *direct_ok = false;
   if (renderer->ops.submit_present_fence_direct) {
      return renderer->ops.submit_present_fence_direct(renderer, ring_idx,
                                                       direct_event,
                                                       direct_ok);
   }
   return npt_renderer_submit_present_fence(renderer, ring_idx);
}

/* Whether synchronous commands and flushes go to the kernel as ring
 * submissions (submit_ring) instead of being watched for on the ring. */
static inline bool
npt_renderer_queued(const struct npt_renderer *renderer)
{
   return renderer->ops.submit_ring != NULL;
}

static inline bool
npt_renderer_submit_ring(struct npt_renderer *renderer,
                         enum npt_ring_submit_kind kind, const void *payload,
                         size_t size, const uint32_t *primaries,
                         unsigned primary_count, uint64_t *out_id)
{
   return renderer->ops.submit_ring &&
          renderer->ops.submit_ring(renderer, kind, payload, size, primaries,
                                    primary_count, out_id);
}

static inline uint64_t
npt_renderer_order_point(struct npt_renderer *renderer)
{
   return renderer->ops.order_point ? renderer->ops.order_point(renderer) : 0;
}

static inline bool
npt_renderer_ring_wait(struct npt_renderer *renderer,
                       enum npt_ring_submit_kind kind, uint64_t id)
{
   return renderer->ops.ring_wait &&
          renderer->ops.ring_wait(renderer, kind, id);
}

static inline bool
npt_renderer_ring_progress(struct npt_renderer *renderer,
                           enum npt_ring_submit_kind kind, uint32_t *out_sync,
                           uint64_t *out_value)
{
   return renderer->ops.ring_progress &&
          renderer->ops.ring_progress(renderer, kind, out_sync, out_value);
}

static inline bool
npt_renderer_submit_gate(struct npt_renderer *renderer, uint32_t ring_idx,
                         const void *cmd, size_t size,
                         const uint32_t *primaries, unsigned primary_count,
                         uint64_t order, uint32_t *out_sync,
                         uint64_t *out_value)
{
   if (renderer->ops.submit_gate) {
      return renderer->ops.submit_gate(renderer, ring_idx, cmd, size,
                                       primaries, primary_count, order,
                                       out_sync, out_value);
   }
   return false;
}


#endif /* NPT_RENDERER_H */
