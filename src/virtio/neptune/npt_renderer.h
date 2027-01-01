/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Transport operations shared by the virtgpu and vtest backends.
 * Reference-counted memory keeps each reply window alive across submissions.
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
   /* The backend can reclaim this CPU mapping and restore it without
    * destroying the underlying blob. */
   bool window_reclaimable;
   /* Id of a ring that has already been ordered after this shmem's
    * create (a WAIT_VIRTQUEUE_SEQNO the host decodes before anything
    * later on that ring), or 0.  See npt_ring_ensure_shmem_visible. */
   _Atomic uint64_t visible_ring;
};

/* Select a hardware queue according to the submission's completion condition.
 */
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
   /* Maximum inline submit_ring payload in bytes, or zero when unavailable.
    */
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
    * Count releases per image. Multiple idle events for one image can arrive
    * before the next poll.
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
    * Let the kernel signal direct_event from its completion DPC. If direct_ok
    * is false the caller must signal the event. Transports without this
    * callback use submit_present_fence and leave direct_ok false.
    */
   int (*submit_present_fence_direct)(struct npt_renderer *renderer,
                                      uint32_t ring_idx,
                                      void *direct_event, bool *direct_ok);

   /* Submit RING_SUBMIT on a WDDM hardware queue. Synchronous submissions
    * complete after the attached command runs. Asynchronous ones complete
    * when the host reaches the requested ring position. Each queue retires in
    * order. Return its progress fence value in *out_id.
    *
    * For asynchronous work, primaries lists the written scanout allocations.
    * Serialize submissions per ring. A kernel rejection marks the renderer
    * lost. */
   bool (*submit_ring)(struct npt_renderer *renderer,
                       enum npt_ring_submit_kind kind, const void *payload,
                       size_t size, const uint32_t *primaries,
                       unsigned primary_count, uint64_t *out_id);

   /* Waits for a submission of submit_ring to be answered: for a moment on
    * the queue's progress value, which is mapped, then in the kernel.
    * False when the renderer is lost first. */
   bool (*ring_wait)(struct npt_renderer *renderer,
                     enum npt_ring_submit_kind kind, uint64_t id);

   /* Return the queue's progress fence and current value for cross-context
    * waits. */
   bool (*ring_progress)(struct npt_renderer *renderer,
                         enum npt_ring_submit_kind kind, uint32_t *out_sync,
                         uint64_t *out_value);

   /* Submit the frame gate on a dedicated hardware queue so a pending GPU
    * wait cannot delay synchronous commands. The payload identifies the fence
    * to wait for and primaries lists the written allocations. Queue a wait
    * for *out_value on *out_sync to order another context after the frame
    * without blocking the CPU. */
   bool (*submit_gate)(struct npt_renderer *renderer, uint32_t ring_idx,
                       const void *cmd, size_t size,
                       const uint32_t *primaries, unsigned primary_count,
                       uint64_t order, uint32_t *out_sync,
                       uint64_t *out_value);

   /* Signal a fence after the runtime's queued waits. Pass the returned value
    * as order to delay host submission until those waits complete. Return
    * zero without an ordering context. A failed kernel signal marks the
    * renderer lost. */
   uint64_t (*order_point)(struct npt_renderer *renderer);

   /* Check whether the WDDM device can still execute commands. */
   bool (*get_device_state)(struct npt_renderer *renderer);

};

struct npt_renderer {
   struct npt_renderer_info info;
   struct npt_renderer_ops ops;
   struct npt_renderer_shmem_ops shmem_ops;

   /* Reclaim unused CPU mappings when the mapping window fills. The D3D12
    * heap allocator registers this callback. */
   uint64_t (*shmem_trim)(struct npt_renderer *renderer, uint64_t want);

   /* Set this only when shmem_ops.create returns after the host registers the
    * resource ID. The Windows KMD waits for a fenced MAP_BLOB on the same
    * control queue as RESOURCE_CREATE_BLOB. Other transports must call
    * npt_ring_ensure_shmem_visible if they queue creation asynchronously. */
   bool shmem_create_host_visible;

   /* Destroy shmem on the thread which drops the last reference instead of
    * the reaper thread: the destroy is a runtime callback, which this
    * renderer's runtime device allows only inside a DDI call
    * (npt_wddm_runtime.callbacks_in_ddi_calls_only). */
   bool shmem_destroy_on_caller;

   /* Device removal can leave the ring mapped to zero pages. Mark the
    * renderer permanently lost so waiters stop polling and further
    * submissions fail. */
   _Atomic uint32_t lost;

   /* The runtime destroyed its kernel device while wrappers still hold
    * references. Stop kernel calls and progress fence reads because the
    * mappings are invalid. This state implies device loss. */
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

/* Attach through runtime callbacks. D3D11 requests a separate frame queue
 * with frames. D3D12 submits gates through its own queues. */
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
 * fence's Wait): order_point is taken there.  NULL for none, which
 * the driver sets before it destroys the context.  False when the
 * renderer cannot order its submissions so (it does not submit to the
 * kernel, or the kernel refused its fence). */
bool
npt_renderer_set_order_context(struct npt_renderer *renderer, HANDLE ctx);
#endif

#ifdef _WIN32
/* UTF-8 guest executable name. Host backends select application profiles
 * using the context debug name. */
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
   /* A rejected command cannot produce a reply. Wake waiters by marking the
    * renderer lost. */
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
   /* Close the fence fd when no backend consumes it. */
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

/* Use hardware queue submissions for synchronous calls and flushes when
 * submit_ring is available. */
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
