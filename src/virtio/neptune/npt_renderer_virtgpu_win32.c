/*
 * Copyright 2026 Turing Software, LLC
 * SPDX-License-Identifier: MIT
 */

/**
 * Neptune transport for Windows on the VirtIO GPU WDDM kernel driver
 * (virtio-drivers-windows-rs), through util/wddm and its escapes
 * (wddm_virtgpu).
 *
 * The device is either the D3D runtime's (the UMD passes its callbacks) or,
 * for a standalone d3d11.dll/d3d12.dll, one this file opens with D3DKMT.
 * Either way there is one kernel device and its one virtio context, so the
 * scheduler orders this transport's work with everything else submitted on
 * that device.
 *
 * Shared memory is a host blob (id 0) which the kernel driver maps into the
 * process with the cache attribute the host asks for.  Commands for the
 * context reach the host in one of two ways:
 *
 *  - exec: an escape that puts the command on the virtqueue at once.  The
 *    scheduler is not involved; commands arrive in call order.
 *  - sync: a submission to a hardware queue (the sync queue), whose progress
 *    fence reaches the submission's id once the host has completed it; the
 *    caller waits for that value in the kernel.
 *
 * Fences the host holds until the GPU is done go to a hardware queue of their
 * own (the frame queue), so they never stand in front of a sync command.
 */

#include "npt_workaround.h"
#include "npt_renderer.h"

#include "npt_env.h"
#include "npt_event.h"
#include "npt_ring.h"
#include "neptune-protocol/npt_protocol_defs.h"
#include "neptune-protocol/npt_protocol_transport.h"
#include "virtio/wddm/wddm_virtgpu.h"
#include "util/u_atomic.h"
#include "npt_wddm.h"

#define NPT_VIRTGPU_PCI_VENDOR_ID 0x1af4
#define NPT_VIRTGPU_PCI_DEVICE_ID 0x1050

#define NPT_DRM_FORMAT_MOD_INVALID 0x00ffffffffffffffull

/* A hardware queue and the context it is on.  A queue completes its
 * submissions in order, so one the host holds is in front of everything
 * behind it: what has to be answered at once and what waits for the GPU go
 * to queues of their own.  (The kernel driver counts submissions by context,
 * hence a context each.) */
struct npt_vgw32_queue {
   struct wddm_exec_context_virtual ctx;
   bool has_ctx;
   struct wddm_virtgpu_hw_queue q;
   bool has_queue;
   /* Submissions take it: their ids go up by one in the order they reach
    * the kernel. */
   CRITICAL_SECTION cs;
   /* The last order point the queue was made to wait for (under cs). */
   uint64_t ordered;
};

struct npt_virtgpu {
   struct npt_renderer base;

   struct wddm_device *wddm;
   bool opened;
   /* The device's paging queue: residency of its allocations and of the
    * driver's on the same runtime device. */
   struct wddm_paging_queue paging;
   /* The node of the hardware queues: the kernel driver's first graphics
    * engine (its adapter info's engine ranges). */
   uint32_t hw_node;

   /* Commands which are answered when the host has run them; its context
    * is also the one the escapes name.  With `queued` its submissions are
    * on a timeline of their own, which the host answers in order: a ring
    * submission's when the ring has run its command, any other at once
    * behind those.  One timeline for every ring of the device: a command
    * whose ring is slow to get to it (a Map behind GPU work) holds up the
    * answers of the other rings' synchronous commands behind it. */
   struct npt_vgw32_queue sync;
   /* submit_ring, asynchronous: submissions the host answers when a ring
    * has got as far as they say. */
   struct npt_vgw32_queue async;
   /* The host takes ring submissions and this is a device of the
    * runtime's: synchronous commands and flushes are kernel submissions. */
   bool queued;
   /* submit_gate: commands the host holds until the GPU is done. */
   struct npt_vgw32_queue frame;

   /* order_point: the context the runtime queues its waits on, the lock
    * its kernel calls take, the fence it signals and the last value it
    * was given; all under order_cs.  The fence is made with the first
    * context and lives as long as the renderer, so a queue's wait for a
    * value of it needs no lock. */
   CRITICAL_SECTION order_cs;
   struct wddm_exec_context_virtual order_ctx;
   CRITICAL_SECTION *order_lock;
   struct wddm_sync order_fence;
   uint64_t order_next;
};

struct npt_virtgpu_shmem {
   struct npt_renderer_shmem base;
   struct wddm_bo bo;
   /* The CPU window is given back (mmap_ptr NULL): the KMD unmapped the
    * blob from the hostmem BAR and freed its pages there, while the blob
    * and whatever the host imported over it live on. */
   bool window_released;
};

/* Whether the kernel device is removed, asked only by a thread which may
 * ask (npt_ring_thread_may_ask_kernel): the state query is a runtime
 * callback, which a D3D10/11 runtime takes only inside a call of the
 * driver. */
static bool
npt_vgw32_device_removed(struct npt_virtgpu *gpu)
{
   return npt_ring_thread_may_ask_kernel() &&
          wddm_get_device_state(gpu->wddm) == STATUS_DEVICE_REMOVED;
}

static void
npt_vgw32_check_lost(struct npt_virtgpu *gpu, NTSTATUS status)
{
   if (status == STATUS_DEVICE_REMOVED || npt_vgw32_device_removed(gpu))
      npt_renderer_set_lost(&gpu->base);
}

/* A queue's progress fence: 64 bits, which a 32-bit process reads with an
 * interlocked operation (the kernel maps it read-write there for that).  An
 * acquire: what the host wrote before answering (a reply, the ring's head)
 * is read after the fence says it is there. */
static inline uint64_t
npt_vgw32_progress(const struct npt_vgw32_queue *queue)
{
#if defined(_M_IX86)
   return (uint64_t)InterlockedCompareExchange64(
      (volatile LONG64 *)queue->q.hw.progress_fence.value_map, 0, 0);
#else
   return (uint64_t)ReadAcquire64(
      (const volatile LONG64 *)queue->q.hw.progress_fence.value_map);
#endif
}

static NTSTATUS
npt_vgw32_queue_init(struct npt_virtgpu *gpu, struct npt_vgw32_queue *queue)
{
   NTSTATUS status =
      wddm_create_context_virtual(gpu->wddm, gpu->hw_node, true, false,
                                  &queue->ctx);
   if (!NT_SUCCESS(status))
      return status;
   queue->has_ctx = true;

   /* Without the GPU timeout: how long a submission takes is the host's
    * business (GPU work in front of it, a frame to be shown), and the
    * scheduler's two seconds are for the whole node (wddm.h). */
   status = wddm_create_hw_queue(gpu->wddm, &queue->ctx, true, &queue->q.hw);
   if (NT_SUCCESS(status))
      queue->has_queue = true;
   /* Every wait reads the progress fence through its CPU mapping. */
   if (NT_SUCCESS(status) && !queue->q.hw.progress_fence.value_map)
      status = STATUS_NOT_SUPPORTED;
   return status;
}

static void
npt_vgw32_queue_fini(struct npt_virtgpu *gpu, struct npt_vgw32_queue *queue)
{
   if (npt_renderer_runtime_gone(&gpu->base)) {
      queue->has_queue = queue->has_ctx = false;
      return;
   }
   if (queue->has_queue)
      wddm_destroy_hw_queue(gpu->wddm, NULL, &queue->q.hw);
   if (queue->has_ctx)
      wddm_destroy_context_virtual(gpu->wddm, &queue->ctx);
   queue->has_queue = queue->has_ctx = false;
}

/* Submit a command on a ring; *id is the value the queue's progress fence
 * takes when the host has signalled the fence the kernel driver sent it
 * with.  order: an order point (npt_vgw32_order_point) the queue waits for
 * first, unless it has already; 0 for none. */
static NTSTATUS
npt_vgw32_queue_submit(struct npt_virtgpu *gpu, struct npt_vgw32_queue *queue,
                       uint8_t ring_idx, const void *data, size_t size,
                       const D3DKMT_HANDLE *primaries, unsigned primary_count,
                       uint64_t order, uint64_t *id)
{
   if (npt_renderer_runtime_gone(&gpu->base))
      return STATUS_DEVICE_REMOVED;
   EnterCriticalSection(&queue->cs);
   NTSTATUS status = 0;
   if (order > queue->ordered) {
      status = wddm_submit_wait_syncs_to_hw_queue(gpu->wddm, &queue->q.hw, 1,
                                                  &gpu->order_fence.handle, &order);
      if (NT_SUCCESS(status))
         queue->ordered = order;
   }
   if (NT_SUCCESS(status))
      status = wddm_virtgpu_submit_hw(gpu->wddm, &queue->q, true, ring_idx,
                                      data, size, primaries, primary_count,
                                      id);
   LeaveCriticalSection(&queue->cs);
   return status;
}

/* Wait for a queue's progress fence to reach id, which it has not yet.
 *
 * In slices, so that a host worker which died under the command (the
 * watchdog marks the renderer lost) ends the wait.  The event is the
 * thread's auto-reset one, which its other waits arm as well, and an arm
 * fires once: a signal left on it by one of those, or by the registration
 * of an earlier slice, wakes a slice with the fence short of id, and that
 * registration is then spent.  So the event is drained before every
 * registration and every slice has one of its own.  Without an event a
 * kernel wait would end only on the fence or a removed device, so the
 * fence is polled instead. */
static NTSTATUS
npt_vgw32_wait(struct npt_virtgpu *gpu, struct npt_vgw32_queue *queue,
               uint64_t id)
{
   HANDLE ev = (HANDLE)npt_event_thread_temp_event();
   NTSTATUS status = 0;
   while (NT_SUCCESS(status) && npt_vgw32_progress(queue) < id) {
      if (ev) {
         WaitForSingleObject(ev, 0);
         status = wddm_wait_syncs_from_cpu(gpu->wddm, 1,
                                           &queue->q.hw.progress_fence.handle,
                                           &id, false, (uintptr_t)ev);
         if (NT_SUCCESS(status))
            WaitForSingleObject(ev, 100);
      } else {
         npt_relax_sleep_us(1000);
      }
      /* Lost first: once the runtime device is gone, so is the mapping
       * of its queue's progress fence. */
      if (NT_SUCCESS(status) &&
          (npt_renderer_is_lost(&gpu->base) ||
           (npt_vgw32_progress(queue) < id && npt_vgw32_device_removed(gpu))))
         status = STATUS_DEVICE_REMOVED;
   }
   return status;
}

/* A submission the kernel refused: what it carried is lost, and so is the
 * device, as a refused submission loses a Venus device. */
static void
npt_vgw32_submit_refused(struct npt_virtgpu *gpu, const char *what,
                         NTSTATUS status)
{
   npt_log("virtgpu: %s failed 0x%lx; the device is lost", what, status);
   npt_renderer_set_lost(&gpu->base);
}

/* renderer order_point: the order context signals the next value of the
 * order fence once everything queued on it so far has run. */
static uint64_t
npt_vgw32_order_point(struct npt_renderer *r)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;
   if (npt_renderer_runtime_gone(r))
      return 0;
   uint64_t value = 0;
   EnterCriticalSection(&gpu->order_cs);
   if (gpu->order_ctx.d3d) {
      const uint64_t next = gpu->order_next + 1;
      EnterCriticalSection(gpu->order_lock);
      const NTSTATUS status =
         wddm_signal_syncs_from_gpu(gpu->wddm, &gpu->order_ctx, 1,
                                    &gpu->order_fence.handle, &next, false,
                                    false);
      LeaveCriticalSection(gpu->order_lock);
      if (NT_SUCCESS(status))
         value = gpu->order_next = next;
      else
         npt_vgw32_submit_refused(gpu, "order point", status);
   }
   LeaveCriticalSection(&gpu->order_cs);
   return value;
}

/* Make an allocation resident and wait for the paging operation.  Without
 * MustSucceed: one that cannot be made resident fails alone, where
 * MustSucceed would put the whole device in error. */
static NTSTATUS
npt_vgw32_make_resident(struct npt_virtgpu *gpu, D3DKMT_HANDLE alloc)
{
   const struct wddm_bo bo = { .allocation = alloc };
   uint64_t value = 0;
   NTSTATUS status =
      wddm_make_resident(gpu->wddm, &gpu->paging, &bo, false, &value);
   if (status == STATUS_PENDING)
      status = wddm_wait_syncs_from_cpu(gpu->wddm, 1,
                                        &gpu->paging.paging_fence.handle,
                                        &value, false, 0);
   return status;
}

/* The KMD returns an unmapped blob's BAR pages when the host has answered
 * the unmap, so for a moment after this process unmapped one (a window the
 * trimmer released, a shmem destroyed) a map can still find them taken.
 * GetTickCount of the last such unmap. */
static uint32_t npt_vgw32_last_unmap_ms;

/* Longer than the host takes to answer an unmap. */
#define NPT_VGW32_UNMAP_SETTLE_MS 100

static void
npt_vgw32_blob_unmapped(void)
{
   p_atomic_set(&npt_vgw32_last_unmap_ms, (uint32_t)GetTickCount());
}

/* Map a blob into the BAR.  On want of memory, retry briefly: another
 * process's unmap may be about to give pages back, and some allocations
 * (ring growth, the map-shadow pool) have no other way out.  Soon after an
 * unmap of our own, whose pages come back once the host has answered it,
 * keep trying a little longer.  A BAR that is really full costs a few
 * milliseconds, and the caller's own way out (trim, degrade) follows. */
static NTSTATUS
npt_vgw32_blob_map(struct npt_virtgpu *gpu, D3DKMT_HANDLE alloc, void **ptr)
{
   NTSTATUS status = wddm_virtgpu_blob_map(gpu->wddm, alloc, ptr);
   for (int i = 0; i < 4 && status == STATUS_NO_MEMORY; i++) {
      if (i >= 2 &&
          (uint32_t)GetTickCount() - p_atomic_read(&npt_vgw32_last_unmap_ms) >=
             NPT_VGW32_UNMAP_SETTLE_MS)
         break;
      Sleep(1u << i);
      status = wddm_virtgpu_blob_map(gpu->wddm, alloc, ptr);
   }
   return status;
}

static struct npt_renderer_shmem *
npt_vgw32_shmem_create(struct npt_renderer *r, size_t size)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;
   if (npt_renderer_runtime_gone(r))
      return NULL;

   struct npt_virtgpu_shmem *s = calloc(1, sizeof(*s));
   if (!s)
      return NULL;

   VIRTIO_WDDM_CreateResource res_priv = {
      .tag = VIRTIO_WDDM_CREATE_RESOURCE_TAG,
   };
   VIRTIO_WDDM_CreateAllocation alloc_priv = {
      .base.blob = {
         .tag = VIRTIO_WDDM_ALLOCATE_BLOB_TAG,
         .id = 0,
         .mem = VIRTIO_WDDM_BLOB_MEM_HOST3D,
         .flags = VIRTIO_WDDM_BLOB_FLAG_MAPPABLE,
         .size = ((uint64_t)size + 4095) & ~4095ull,
      },
      .modifier = NPT_DRM_FORMAT_MOD_INVALID,
   };
   NTSTATUS status =
      wddm_allocate_bo(gpu->wddm, &res_priv, sizeof(res_priv), &alloc_priv,
                       sizeof(alloc_priv), NULL, false, false, &s->bo);
   if (NT_SUCCESS(status)) {
      status = npt_vgw32_make_resident(gpu, s->bo.allocation);
      if (!NT_SUCCESS(status))
         wddm_destroy_bo(gpu->wddm, &s->bo);
   }
   if (!NT_SUCCESS(status)) {
      npt_log("virtgpu: blob create (%zu bytes) failed 0x%lx", size, status);
      npt_vgw32_check_lost(gpu, status);
      free(s);
      return NULL;
   }

   void *ptr = NULL;
   status = npt_vgw32_blob_map(gpu, s->bo.allocation, &ptr);
   if (!NT_SUCCESS(status) || !ptr) {
      npt_log("virtgpu: blob map (res %u, %zu bytes) failed 0x%lx",
              alloc_priv.res_id, size, status);
      npt_vgw32_check_lost(gpu, status);
      wddm_destroy_bo(gpu->wddm, &s->bo);
      free(s);
      return NULL;
   }

   npt_refcount_init(&s->base.refcount);
   s->base.res_id = alloc_priv.res_id;
   s->base.size = alloc_priv.base.blob.size;
   s->base.mmap_ptr = ptr;
   /* The KMD takes BAR pages at map and returns them at unmap, so a
    * window can be released and restored. */
   s->base.window_reclaimable = true;

   return &s->base;
}

/* Occupancy of the hostmem BAR, which every process's blobs share. */
static bool
npt_vgw32_shmem_info(struct npt_renderer *r, uint64_t *out_total,
                     uint64_t *out_used)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;
   uint64_t total = 0, used = 0, largest = 0;
   if (npt_renderer_runtime_gone(r) ||
       !NT_SUCCESS(wddm_virtgpu_shmem_info(gpu->wddm, &total, &used, &largest)) ||
       !total)
      return false;
   *out_total = total;
   *out_used = used;
   return true;
}

/* Give the shmem's BAR window back while the blob lives on.  The caller
 * guarantees nothing touches mmap_ptr meanwhile. */
static bool
npt_vgw32_shmem_window_release(struct npt_renderer *r,
                               struct npt_renderer_shmem *_s)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;
   struct npt_virtgpu_shmem *s = (struct npt_virtgpu_shmem *)_s;
   if (s->window_released || !s->base.mmap_ptr || npt_renderer_runtime_gone(r))
      return false;
   NTSTATUS status = wddm_virtgpu_blob_unmap(gpu->wddm, s->bo.allocation,
                                             s->base.mmap_ptr);
   if (!NT_SUCCESS(status)) {
      npt_log("virtgpu: window release (res %u) failed 0x%lx",
              s->base.res_id, status);
      npt_vgw32_check_lost(gpu, status);
      return false;
   }
   npt_vgw32_blob_unmapped();
   s->base.mmap_ptr = NULL;
   s->window_released = true;
   return true;
}

/* Map a released window again; the address may differ from the last one. */
static bool
npt_vgw32_shmem_window_restore(struct npt_renderer *r,
                               struct npt_renderer_shmem *_s)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;
   struct npt_virtgpu_shmem *s = (struct npt_virtgpu_shmem *)_s;
   if (!s->window_released)
      return true;
   if (npt_renderer_runtime_gone(r))
      return false;
   void *ptr = NULL;
   NTSTATUS status = npt_vgw32_blob_map(gpu, s->bo.allocation, &ptr);
   if (!NT_SUCCESS(status) || !ptr) {
      npt_log("virtgpu: window restore (res %u) failed 0x%lx",
              s->base.res_id, status);
      npt_vgw32_check_lost(gpu, status);
      return false;
   }
   s->base.mmap_ptr = ptr;
   s->window_released = false;
   return true;
}

static void
npt_vgw32_shmem_destroy(struct npt_renderer *r, struct npt_renderer_shmem *_s)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;
   struct npt_virtgpu_shmem *s = (struct npt_virtgpu_shmem *)_s;
   if (!s)
      return;

   /* The allocation and its mapping went with the runtime device. */
   if (npt_renderer_runtime_gone(r)) {
      free(s);
      return;
   }
   if (s->base.mmap_ptr &&
       NT_SUCCESS(wddm_virtgpu_blob_unmap(gpu->wddm, s->bo.allocation,
                                          s->base.mmap_ptr)))
      npt_vgw32_blob_unmapped();
   wddm_destroy_bo(gpu->wddm, &s->bo);
   free(s);
}

static bool
npt_vgw32_submit_cmd(struct npt_renderer *r, const void *data, size_t size)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;

   if (npt_renderer_runtime_gone(r))
      return false;
   /* The escape names the sync queue's context, which only one thread may
    * use at a time (the D3D runtime's rule for a context's callbacks). */
   EnterCriticalSection(&gpu->sync.cs);
   NTSTATUS status = wddm_virtgpu_exec(gpu->wddm, &gpu->sync.ctx, true, 0,
                                       data, size, NULL);
   LeaveCriticalSection(&gpu->sync.cs);
   if (!NT_SUCCESS(status)) {
      npt_log("virtgpu: submit_cmd (%zu bytes) failed 0x%lx", size, status);
      npt_vgw32_check_lost(gpu, status);
      return false;
   }
   return true;
}

static bool
npt_vgw32_submit_cmd_sync(struct npt_renderer *r, const void *data,
                          size_t size)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;

   uint64_t id = 0;
   /* On the synchronous timeline when the host answers that in order:
    * the queue's ring submissions are there, and a queue's submissions
    * have to be answered in the order they were made. */
   NTSTATUS status =
      npt_vgw32_queue_submit(gpu, &gpu->sync,
                             gpu->queued ? NPT_RING_TIMELINE_SYNC : 0, data,
                             size, NULL, 0, 0, &id);
   if (!NT_SUCCESS(status)) {
      npt_vgw32_submit_refused(gpu, "submit_cmd_sync", status);
      return false;
   }
   if (npt_vgw32_progress(&gpu->sync) < id)
      status = npt_vgw32_wait(gpu, &gpu->sync, id);
   if (!NT_SUCCESS(status)) {
      npt_log("virtgpu: submit_cmd_sync (%zu bytes) failed 0x%lx", size,
              status);
      npt_vgw32_check_lost(gpu, status);
      return false;
   }
   return true;
}

static struct npt_vgw32_queue *
npt_vgw32_ring_queue(struct npt_virtgpu *gpu, enum npt_ring_submit_kind kind)
{
   return kind == NPT_RING_SUBMIT_SYNC ? &gpu->sync : &gpu->async;
}

static bool
npt_vgw32_submit_ring(struct npt_renderer *r, enum npt_ring_submit_kind kind,
                      const void *payload, size_t size,
                      const uint32_t *primaries, unsigned primary_count,
                      uint64_t *out_id)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;
   const uint8_t ring_idx = kind == NPT_RING_SUBMIT_SYNC
                               ? NPT_RING_TIMELINE_SYNC : NPT_RING_TIMELINE_ASYNC;

   uint64_t id = 0;
   NTSTATUS status =
      npt_vgw32_queue_submit(gpu, npt_vgw32_ring_queue(gpu, kind), ring_idx,
                             payload, size, (const D3DKMT_HANDLE *)primaries,
                             primary_count, 0, &id);
   if (!NT_SUCCESS(status)) {
      npt_vgw32_submit_refused(gpu, kind == NPT_RING_SUBMIT_SYNC
                                       ? "submit_ring (sync)"
                                       : "submit_ring (async)", status);
      return false;
   }
   *out_id = id;
   return true;
}

static bool
npt_vgw32_ring_wait(struct npt_renderer *r, enum npt_ring_submit_kind kind,
                    uint64_t id)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;
   struct npt_vgw32_queue *queue = npt_vgw32_ring_queue(gpu, kind);

   if (npt_renderer_runtime_gone(r))
      return false;
   /* Most answers come within the time a kernel wait takes to set up. */
   for (unsigned spin = 0; spin < 2000; spin++) {
      if (npt_vgw32_progress(queue) >= id)
         return true;
      YieldProcessor();
   }

   const NTSTATUS status = npt_vgw32_wait(gpu, queue, id);
   if (!NT_SUCCESS(status)) {
      npt_log("virtgpu: ring_wait (%s, id %llu) failed 0x%lx",
              kind == NPT_RING_SUBMIT_SYNC ? "sync" : "async",
              (unsigned long long)id, status);
      npt_vgw32_check_lost(gpu, status);
      return false;
   }
   return true;
}

static bool
npt_vgw32_ring_progress(struct npt_renderer *r, enum npt_ring_submit_kind kind,
                        uint32_t *out_sync, uint64_t *out_value)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;
   struct npt_vgw32_queue *queue = npt_vgw32_ring_queue(gpu, kind);
   if (npt_renderer_runtime_gone(r) || !queue->has_queue)
      return false;
   *out_sync = queue->q.hw.progress_fence.handle;
   *out_value = npt_vgw32_progress(queue);
   return true;
}

static bool
npt_vgw32_submit_gate(struct npt_renderer *r, uint32_t ring_idx,
                      const void *cmd, size_t size,
                      const uint32_t *primaries, unsigned primary_count,
                      uint64_t order, uint32_t *out_sync, uint64_t *out_value)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;

   uint64_t id = 0;
   NTSTATUS status =
      npt_vgw32_queue_submit(gpu, &gpu->frame, (uint8_t)ring_idx, cmd, size,
                             (const D3DKMT_HANDLE *)primaries, primary_count,
                             order, &id);
   if (!NT_SUCCESS(status)) {
      npt_vgw32_submit_refused(gpu, "submit_gate", status);
      return false;
   }
   *out_sync = gpu->frame.q.hw.progress_fence.handle;
   *out_value = id;
   return true;
}


/* renderer get_device_state: the device's execution state, as the kernel
 * says (wddm_get_device_state). */
static bool
npt_vgw32_get_device_state(struct npt_renderer *r)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;
   if (npt_renderer_runtime_gone(r))
      return false;
   return wddm_get_device_state(gpu->wddm) != STATUS_DEVICE_REMOVED;
}

static void
npt_vgw32_destroy(struct npt_renderer *r)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;

   if (gpu->opened && !npt_renderer_runtime_gone(r)) {
      npt_vgw32_queue_fini(gpu, &gpu->frame);
      npt_vgw32_queue_fini(gpu, &gpu->async);
      npt_vgw32_queue_fini(gpu, &gpu->sync);
      if (gpu->order_fence.handle)
         wddm_destroy_sync(gpu->wddm, &gpu->order_fence);
      if (gpu->paging.handle)
         wddm_destroy_paging_queue(gpu->wddm, &gpu->paging);
   }
   /* The runtime's device is the runtime's: closing it frees what util/wddm
    * keeps of it.  A device of our own is destroyed. */
   wddm_close_device(gpu->wddm);
   DeleteCriticalSection(&gpu->frame.cs);
   DeleteCriticalSection(&gpu->async.cs);
   DeleteCriticalSection(&gpu->sync.cs);
   DeleteCriticalSection(&gpu->order_cs);
   free(gpu);
}

static bool
npt_vgw32_open(struct npt_virtgpu *gpu, const struct npt_wddm_runtime *rt,
               struct npt_capset *capset)
{
   /* With the runtime's device, the runtime's; without, the adapter with
    * these PCI ids, found by enumeration (which also works in session 0,
    * where no display device exists to open by name). */
   gpu->wddm = rt ? wddm_open_device_d3dddi(&rt->callbacks)
                  : wddm_open_device_by_pci_id(NPT_VIRTGPU_PCI_VENDOR_ID,
                                               NPT_VIRTGPU_PCI_DEVICE_ID);
   if (!gpu->wddm) {
      npt_log("virtgpu: no VirtIO GPU device");
      return false;
   }
   if (rt)
      wddm_device_set_d3dddi_hooks(gpu->wddm, &rt->hooks);
   gpu->opened = true;

   VIRTIO_WDDM_AdapterInfo info;
   if (!wddm_virtgpu_adapter_info(gpu->wddm, &info)) {
      npt_log("virtgpu: the adapter's kernel driver is not the VirtIO GPU "
              "WDDM driver");
      return false;
   }
   if (!(info.capset_mask & (1ull << NPT_CAPSET_ID))) {
      npt_log("virtgpu: kernel driver does not advertise the Neptune capset "
              "(mask 0x%llx)", (unsigned long long)info.capset_mask);
      return false;
   }
   gpu->hw_node = info.graphics.start;

   memset(capset, 0, sizeof(*capset));
   NTSTATUS status = wddm_virtgpu_get_caps(gpu->wddm, NPT_CAPSET_ID, 0,
                                           capset,
                                  sizeof(*capset));
   if (!NT_SUCCESS(status)) {
      npt_log("virtgpu: reading the Neptune capset failed 0x%lx", status);
      return false;
   }
   if (capset->wire_format_version != NPT_PROTOCOL_WIRE_VERSION) {
      npt_log("virtgpu: wire format mismatch host=0x%08x guest=0x%08x",
              capset->wire_format_version,
              (unsigned)NPT_PROTOCOL_WIRE_VERSION);
      return false;
   }

   return true;
}

static struct npt_renderer *
npt_vgw32_create(const struct npt_wddm_runtime *rt, bool frames)
{
   struct npt_virtgpu *gpu = calloc(1, sizeof(*gpu));
   if (!gpu)
      return NULL;
   InitializeCriticalSection(&gpu->sync.cs);
   InitializeCriticalSection(&gpu->async.cs);
   InitializeCriticalSection(&gpu->frame.cs);
   InitializeCriticalSection(&gpu->order_cs);

   struct npt_capset capset;
   if (!npt_vgw32_open(gpu, rt, &capset))
      goto fail;

   /* The host's D3D backend picks its per-application profile from the
    * context's debug name. */
   char name[64] = "neptune-win32";
   char exe[64];
   if (npt_renderer_exe_name(exe, sizeof(exe)))
      memcpy(name, exe, sizeof(name));
   NTSTATUS status = wddm_virtgpu_context_init(gpu->wddm, NPT_CAPSET_ID,
                                               NPT_MAX_TIMELINES, name);
   if (!NT_SUCCESS(status)) {
      npt_log("virtgpu: creating the virtio context failed 0x%lx", status);
      goto fail;
   }

   npt_env_init();

   status = npt_vgw32_queue_init(gpu, &gpu->sync);
   if (!NT_SUCCESS(status)) {
      npt_log("virtgpu: creating the hardware queue failed 0x%lx", status);
      goto fail;
   }

   status = wddm_create_paging_queue(gpu->wddm, &gpu->paging);
   if (!NT_SUCCESS(status)) {
      npt_log("virtgpu: creating the paging queue failed 0x%lx", status);
      goto fail;
   }

   /* A device of the runtime on a host which takes ring submissions sends
    * its synchronous commands and its flushes as such: the kernel then
    * knows when the host has run them.  The client's own device, which
    * nothing in the kernel waits on, stays as it was. */
   gpu->queued = rt && (capset.caps_flags & NPT_CAPSET_CAP_RING_SUBMIT);
   if (rt && !gpu->queued) {
      /* A driver's synchronous calls and flushes are ring submissions and
       * nothing else: there is no device on a host which takes none. */
      npt_log("virtgpu: the host takes no ring submissions (caps=0x%08x)",
              capset.caps_flags);
      goto fail;
   }
   if (gpu->queued) {
      status = npt_vgw32_queue_init(gpu, &gpu->async);
      if (!NT_SUCCESS(status)) {
         npt_log("virtgpu: creating the asynchronous queue failed 0x%lx",
                 status);
         goto fail;
      }
   }

   /* The queue a D3D11 frame's completion is submitted to.  A D3D11
    * device of the runtime has to have it: its presents are ordered behind
    * the frame by a submission to it and by nothing else, so a driver
    * without it would show frames the GPU has not finished.  A device of
    * our own (no runtime, no presents of the kernel's) goes on without,
    * and has no submit_gate; a D3D12 device, whose presents its own queues
    * order, makes none. */
   if (frames) {
      status = npt_vgw32_queue_init(gpu, &gpu->frame);
      if (!NT_SUCCESS(status)) {
         npt_log("virtgpu: no frame queue (0x%lx)", status);
         npt_vgw32_queue_fini(gpu, &gpu->frame);
         if (rt)
            goto fail;
      }
   }

   gpu->base.info.wire_format_version = capset.wire_format_version;
   gpu->base.info.caps_flags = capset.caps_flags;
   gpu->base.info.max_timeline_count = NPT_MAX_TIMELINES;

   gpu->base.ops.destroy = npt_vgw32_destroy;
   gpu->base.ops.submit_cmd = npt_vgw32_submit_cmd;
   gpu->base.ops.submit_cmd_sync = npt_vgw32_submit_cmd_sync;
   if (gpu->queued) {
      gpu->base.info.ring_submit_max = WDDM_VIRTGPU_MAX_COMMAND_SIZE;
      gpu->base.ops.submit_ring = npt_vgw32_submit_ring;
      gpu->base.ops.ring_wait = npt_vgw32_ring_wait;
      gpu->base.ops.ring_progress = npt_vgw32_ring_progress;
      gpu->base.ops.order_point = npt_vgw32_order_point;
   }
   if (gpu->frame.has_queue) {
      gpu->base.ops.submit_gate = npt_vgw32_submit_gate;
   }

   gpu->base.ops.get_device_state = npt_vgw32_get_device_state;
   gpu->base.shmem_ops.create = npt_vgw32_shmem_create;
   gpu->base.shmem_ops.destroy = npt_vgw32_shmem_destroy;
   gpu->base.shmem_ops.info = npt_vgw32_shmem_info;
   gpu->base.shmem_ops.window_release = npt_vgw32_shmem_window_release;
   gpu->base.shmem_ops.window_restore = npt_vgw32_shmem_window_restore;
   /* The map escape returns once the host has answered RESOURCE_MAP_BLOB,
    * which follows the blob's create and attach on the same virtqueue. */
   gpu->base.shmem_create_host_visible = true;
   gpu->base.shmem_destroy_on_caller =
      rt && rt->callbacks_in_ddi_calls_only;

   npt_log("virtgpu: renderer ready (%s, wire=0x%08x, caps=0x%08x)",
           rt ? "runtime device" : "own device",
           capset.wire_format_version, capset.caps_flags);
   return &gpu->base;

fail:
   npt_vgw32_destroy(&gpu->base);
   return NULL;
}

struct wddm_device *
npt_renderer_virtgpu_wddm(struct npt_renderer *renderer)
{
   if (!renderer || renderer->ops.destroy != npt_vgw32_destroy)
      return NULL;
   return ((struct npt_virtgpu *)renderer)->wddm;
}

struct wddm_paging_queue *
npt_renderer_virtgpu_paging_queue(struct npt_renderer *renderer)
{
   if (!renderer || renderer->ops.destroy != npt_vgw32_destroy)
      return NULL;
   return &((struct npt_virtgpu *)renderer)->paging;
}

bool
npt_renderer_set_order_context(struct npt_renderer *renderer, HANDLE ctx,
                               CRITICAL_SECTION *lock)
{
   if (!renderer || renderer->ops.destroy != npt_vgw32_destroy)
      return false;
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)renderer;
   if (!gpu->queued)
      return false;
   EnterCriticalSection(&gpu->order_cs);
   /* The fence order_point signals, made with the first context. */
   NTSTATUS status = 0;
   if (ctx && !gpu->order_fence.handle) {
      /* Signalled from the order context, waited on by the queues: packet
       * signals and waits, which a fence without GPU access takes. */
      status = wddm_create_sync(gpu->wddm, 0, false, &gpu->order_fence);
      if (!NT_SUCCESS(status)) {
         npt_log("virtgpu: creating the order fence failed 0x%lx", status);
         memset(&gpu->order_fence, 0, sizeof(gpu->order_fence));
      }
   }
   gpu->order_ctx.d3d = (uintptr_t)(NT_SUCCESS(status) ? ctx : NULL);
   gpu->order_lock = lock;
   LeaveCriticalSection(&gpu->order_cs);
   return NT_SUCCESS(status);
}

struct npt_renderer *
npt_renderer_create_virtgpu(void)
{
   return npt_vgw32_create(NULL, true);
}

struct npt_renderer *
npt_renderer_create_virtgpu_ddi(const struct npt_wddm_runtime *rt, bool frames)
{
   return npt_vgw32_create(rt, frames);
}

struct npt_renderer *
npt_renderer_create_vtest(void)
{
   return NULL;
}
