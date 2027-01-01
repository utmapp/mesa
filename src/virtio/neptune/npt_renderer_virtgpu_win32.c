/*
 * Copyright 2026 Turing Software, LLC
 * SPDX-License-Identifier: MIT
 */

/**
 * Submit Neptune commands through the VirtIO GPU WDDM driver. Use the
 * runtime's callbacks for a UMD device or D3DKMT for standalone clients. A
 * single kernel device and virtio context let the scheduler order work across
 * queues.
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
   /* Serialize submission IDs in the order commands reach the kernel. */
   mtx_t cs;
   /* Latest order point queued under cs. */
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

   /* Synchronous commands complete after host execution. */
   struct npt_vgw32_queue sync;
   /* Asynchronous submissions complete when the host reaches the requested
    * ring position. */
   struct npt_vgw32_queue async;
   /* Route synchronous calls and flushes through WDDM when the runtime owns
    * the device and the host supports ring submissions. */
   bool queued;
   /* Dedicated frame queue for gates waiting on GPU completion. */
   struct npt_vgw32_queue frame;

   /* The runtime queues its waits on this context. Signal a fence here to
    * propagate their ordering to the submission queues. */
   struct wddm_exec_context_virtual order_ctx;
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

/* Read the 64-bit progress fence atomically, using an interlocked operation
 * on 32-bit Windows. Acquire ordering makes the host's reply and ring head
 * visible after completion. */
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

   /* GPU work can outlast the scheduler's progress timeout. Use the kernel
    * driver's engine responsiveness check. */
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
   mtx_lock(&queue->cs);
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
   mtx_unlock(&queue->cs);
   return status;
}

/* Wait in bounded intervals so the watchdog can detect worker loss. The
 * thread reuses an auto-reset event. Drain it before each registration, rearm
 * for each interval and recheck the fence after every wake because an earlier
 * wait may have signaled the event. Poll if the event is unavailable. */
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
      /* Check for device loss before reading a fence mapping that teardown
       * can invalidate. */
      if (NT_SUCCESS(status) &&
          (npt_renderer_is_lost(&gpu->base) ||
           (npt_vgw32_progress(queue) < id && npt_vgw32_device_removed(gpu))))
         status = STATUS_DEVICE_REMOVED;
   }
   return status;
}

/* A rejected submission loses its commands. Fail the renderer so callers stop
 * waiting for them. */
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
   if (gpu->order_ctx.d3d) {
      const uint64_t next = gpu->order_next + 1;
      const NTSTATUS status =
         wddm_signal_syncs_from_gpu(gpu->wddm, &gpu->order_ctx, 1,
                                    &gpu->order_fence.handle, &next, false,
                                    false);
      if (NT_SUCCESS(status))
         value = gpu->order_next = next;
      else
         npt_vgw32_submit_refused(gpu, "order point", status);
   }
   return value;
}

/* Wait for residency without MustSucceed. This lets the caller handle
 * allocation failure without losing the device. */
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

/* The kernel returns BAR pages only after the host acknowledges unmap. */
static uint32_t npt_vgw32_last_unmap_ms;

/* Longer than the host takes to answer an unmap. */
#define NPT_VGW32_UNMAP_SETTLE_MS 100

static void
npt_vgw32_blob_unmapped(void)
{
   p_atomic_set(&npt_vgw32_last_unmap_ms, (uint32_t)GetTickCount());
}

/* Retry briefly on allocation failure because other processes may have unmaps
 * in flight. */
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

/* Hostmem BAR usage across all processes. */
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

/* Restore a released window. Its address may change. */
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

   /* The runtime already destroyed the allocation and mapping with its
    * device. */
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
   /* Serialize escapes on the synchronous context. The runtime permits only
    * one thread at a time to use a context's callbacks. */
   mtx_lock(&gpu->sync.cs);
   NTSTATUS status = wddm_virtgpu_exec(gpu->wddm, &gpu->sync.ctx, true, 0,
                                       data, size, NULL);
   mtx_unlock(&gpu->sync.cs);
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
   /* Use the synchronous timeline to preserve hardware queue completion
    * order. */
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
   /* Close only the util/wddm wrapper for runtime-owned devices. Destroy
    * devices opened by this transport. */
   wddm_close_device(gpu->wddm);
   mtx_destroy(&gpu->frame.cs);
   mtx_destroy(&gpu->async.cs);
   mtx_destroy(&gpu->sync.cs);
   free(gpu);
}

static bool
npt_vgw32_open(struct npt_virtgpu *gpu, const struct npt_wddm_runtime *rt,
               struct npt_capset *capset)
{
   /* Use the runtime adapter when available. Otherwise enumerate adapters by
    * PCI ID. */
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
   mtx_init(&gpu->sync.cs, mtx_plain);
   mtx_init(&gpu->async.cs, mtx_plain);
   mtx_init(&gpu->frame.cs, mtx_plain);

   struct npt_capset capset;
   if (!npt_vgw32_open(gpu, rt, &capset))
      goto fail;

   /* Supply the guest executable name so the backend selects the correct
    * application profile. */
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

   /* Runtime devices use ring submissions to expose synchronous calls and
    * flushes to the scheduler. Standalone clients have no dependent kernel
    * work. */
   gpu->queued = rt && (capset.caps_flags & NPT_CAPSET_CAP_RING_SUBMIT);
   if (rt && !gpu->queued) {
      /* A driver's synchronous calls and flushes are ring submissions and
       * nothing else: there is no device on a host which takes none. */
      npt_log("virtgpu: host does not support ring submissions (caps=0x%08x)",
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

   /* D3D11 presents need a dedicated frame queue to wait for GPU completion.
    * Standalone clients do not submit kernel presents. D3D12 uses its own
    * command queues. */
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
   /* Completion of RESOURCE_MAP_BLOB also confirms the preceding resource
    * creation. */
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
npt_renderer_set_order_context(struct npt_renderer *renderer, HANDLE ctx)
{
   if (!renderer || renderer->ops.destroy != npt_vgw32_destroy)
      return false;
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)renderer;
   if (!gpu->queued)
      return false;
   /* Create the ordering fence with the first context. */
   NTSTATUS status = 0;
   if (ctx && !gpu->order_fence.handle) {
      /* The ordering context signals this fence and submission queues wait on
       * it. Packet operations require no GPU access to fence memory. */
      status = wddm_create_sync(gpu->wddm, 0, false, &gpu->order_fence);
      if (!NT_SUCCESS(status)) {
         npt_log("virtgpu: creating the order fence failed 0x%lx", status);
         memset(&gpu->order_fence, 0, sizeof(gpu->order_fence));
      }
   }
   gpu->order_ctx.d3d = (uintptr_t)(NT_SUCCESS(status) ? ctx : NULL);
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
