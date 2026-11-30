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
#include "neptune-protocol/npt_protocol_defs.h"
#include "neptune-protocol/npt_protocol_transport.h"
#include "virtio/wddm/wddm_virtgpu.h"
#include "npt_wddm.h"
#include "util/u_atomic.h"
#include "npt_wddm_node.h"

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
};

struct npt_virtgpu {
   struct npt_renderer base;

   struct wddm_device *wddm;
   bool opened;
   /* The device's paging queue: residency of its allocations. */
   struct wddm_paging_queue paging;
   /* The node of the hardware queues: the kernel driver's first graphics
    * engine (its adapter info's engine ranges). */
   uint32_t hw_node;

   /* Commands which are answered at once; its context is also the one the
    * escapes name. */
   struct npt_vgw32_queue sync;
   /* submit_fence_sync: fences the host holds until the GPU is done. */
   struct npt_vgw32_queue frame;
};

struct npt_virtgpu_shmem {
   struct npt_renderer_shmem base;
   struct wddm_bo bo;
};

static void
npt_vgw32_check_lost(struct npt_virtgpu *gpu, NTSTATUS status)
{
   if (status == STATUS_DEVICE_REMOVED ||
       wddm_get_device_state(gpu->wddm) == STATUS_DEVICE_REMOVED)
      npt_renderer_set_lost(&gpu->base);
}

/* A queue's progress fence: 64 bits, which a 32-bit process reads with an
 * interlocked operation (the kernel maps it read-write there for that). */
static inline uint64_t
npt_vgw32_progress(const struct npt_vgw32_queue *queue)
{
#if defined(_M_IX86)
   return (uint64_t)InterlockedCompareExchange64(
      (volatile LONG64 *)queue->q.hw.progress_fence.value_map, 0, 0);
#else
   return p_atomic_read(queue->q.hw.progress_fence.value_map);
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
 * with. */
static NTSTATUS
npt_vgw32_queue_submit(struct npt_virtgpu *gpu, struct npt_vgw32_queue *queue,
                       uint8_t ring_idx, const void *data, size_t size,
                       const D3DKMT_HANDLE *primaries, unsigned primary_count,
                       uint64_t *id)
{
   if (npt_renderer_runtime_gone(&gpu->base))
      return STATUS_DEVICE_REMOVED;
   EnterCriticalSection(&queue->cs);
   NTSTATUS status = wddm_virtgpu_submit_hw(gpu->wddm, &queue->q, true,
                                            ring_idx, data, size, primaries,
                                            primary_count, id);
   LeaveCriticalSection(&queue->cs);
   return status;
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
   status = wddm_virtgpu_blob_map(gpu->wddm, s->bo.allocation, &ptr);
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

   return &s->base;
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
   if (s->base.mmap_ptr)
      wddm_virtgpu_blob_unmap(gpu->wddm, s->bo.allocation, s->base.mmap_ptr);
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
   NTSTATUS status =
      npt_vgw32_queue_submit(gpu, &gpu->sync, 0, data, size, NULL, 0, &id);
   if (NT_SUCCESS(status) && npt_vgw32_progress(&gpu->sync) < id) {
      /* In slices, so that a host worker which died under the command (the
       * watchdog marks the renderer lost) ends the wait. */
      HANDLE ev = (HANDLE)npt_event_thread_temp_event();
      if (ev)
         ResetEvent(ev);
      status = wddm_wait_syncs_from_cpu(gpu->wddm, 1,
                                        &gpu->sync.q.hw.progress_fence.handle,
                                        &id, false, (uintptr_t)ev);
      while (ev && NT_SUCCESS(status) && npt_vgw32_progress(&gpu->sync) < id) {
         if (npt_renderer_is_lost(r) ||
             wddm_get_device_state(gpu->wddm) == STATUS_DEVICE_REMOVED) {
            status = STATUS_DEVICE_REMOVED;
            break;
         }
         WaitForSingleObject(ev, 100);
      }
   }
   if (!NT_SUCCESS(status)) {
      npt_log("virtgpu: submit_cmd_sync (%zu bytes) failed 0x%lx", size,
              status);
      npt_vgw32_check_lost(gpu, status);
      return false;
   }
   return true;
}

/* The fence is the frame queue's progress fence and its value the id of an
 * empty submission on ring_idx, which the host answers when the GPU is done
 * with what the ring was armed for. */
static bool
npt_vgw32_submit_fence_sync(struct npt_renderer *r, uint32_t ring_idx,
                            uint32_t *out_sync, uint64_t *out_value)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;

   uint64_t id = 0;
   NTSTATUS status = npt_vgw32_queue_submit(gpu, &gpu->frame,
                                            (uint8_t)ring_idx, NULL, 0, NULL,
                                            0, &id);
   if (!NT_SUCCESS(status)) {
      npt_log("virtgpu: submit_fence_sync (ring %u) failed 0x%lx", ring_idx,
              status);
      npt_vgw32_check_lost(gpu, status);
      return false;
   }
   *out_sync = gpu->frame.q.hw.progress_fence.handle;
   *out_value = id;
   return true;
}

static bool
npt_vgw32_submit_gate(struct npt_renderer *r, uint32_t ring_idx,
                      const void *cmd, size_t size,
                      const uint32_t *primaries, unsigned primary_count,
                      uint32_t *out_sync, uint64_t *out_value)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;

   uint64_t id = 0;
   NTSTATUS status =
      npt_vgw32_queue_submit(gpu, &gpu->frame, (uint8_t)ring_idx, cmd, size,
                             (const D3DKMT_HANDLE *)primaries, primary_count,
                             &id);
   if (!NT_SUCCESS(status)) {
      npt_log("virtgpu: submit_gate (ring %u) failed 0x%lx", ring_idx, status);
      npt_vgw32_check_lost(gpu, status);
      return false;
   }
   *out_sync = gpu->frame.q.hw.progress_fence.handle;
   *out_value = id;
   return true;
}

static uint64_t
npt_vgw32_fence_sync_completed(struct npt_renderer *r)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;
   /* Its mapping went with the runtime device: nothing is pending. */
   if (npt_renderer_runtime_gone(r))
      return UINT64_MAX;
   /* 64 bits: an x86 process needs an atomic read. */
   return npt_vgw32_progress(&gpu->frame);
}

static bool
npt_vgw32_fence_sync_wait(struct npt_renderer *r, uint64_t value,
                          uint32_t timeout_ms)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;
   if (npt_renderer_runtime_gone(r) ||
       npt_vgw32_progress(&gpu->frame) >= value)
      return true;

   HANDLE ev = (HANDLE)npt_event_thread_temp_event();
   if (!ev)
      return false;
   ResetEvent(ev);
   NTSTATUS status =
      wddm_wait_syncs_from_cpu(gpu->wddm, 1,
                               &gpu->frame.q.hw.progress_fence.handle, &value,
                               false, (uintptr_t)ev);
   if (!NT_SUCCESS(status)) {
      npt_vgw32_check_lost(gpu, status);
      return false;
   }
   /* After a timeout the wait is still registered and may set this
    * thread's (auto-reset) event later, waking a later wait early: only the
    * value says whether it was reached, so wait out the rest of the time. */
   const ULONGLONG deadline = GetTickCount64() + timeout_ms;
   for (;;) {
      if (npt_vgw32_progress(&gpu->frame) >= value)
         return true;
      const ULONGLONG now = GetTickCount64();
      if (now >= deadline || npt_renderer_is_lost(r))
         return false;
      /* At most 100 ms at a time: a lost renderer ends the wait. */
      const ULONGLONG left = deadline - now;
      WaitForSingleObject(ev, (DWORD)(left < 100 ? left : 100));
   }
}

static void
npt_vgw32_destroy(struct npt_renderer *r)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;

   if (gpu->opened && !npt_renderer_runtime_gone(r)) {
      npt_vgw32_queue_fini(gpu, &gpu->frame);
      npt_vgw32_queue_fini(gpu, &gpu->sync);
      if (gpu->paging.handle)
         wddm_destroy_paging_queue(gpu->wddm, &gpu->paging);
   }
   /* The runtime's device is the runtime's: closing it frees what util/wddm
    * keeps of it.  A device of our own is destroyed. */
   wddm_close_device(gpu->wddm);
   DeleteCriticalSection(&gpu->frame.cs);
   DeleteCriticalSection(&gpu->sync.cs);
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
                                           capset, sizeof(*capset));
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
   InitializeCriticalSection(&gpu->frame.cs);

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

   /* The queue a D3D11 frame's completion is submitted to.  A D3D11
    * device of the runtime has to have it: its presents are ordered behind
    * the frame by a submission to it and by nothing else, so a driver
    * without it would show frames the GPU has not finished.  A device of
    * our own (no runtime, no presents of the kernel's) goes on without,
    * and has no submit_fence_sync; a D3D12 device, whose presents its own queues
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
   if (gpu->frame.has_queue) {
      gpu->base.ops.submit_fence_sync = npt_vgw32_submit_fence_sync;
      gpu->base.ops.submit_gate = npt_vgw32_submit_gate;
      gpu->base.ops.fence_sync_completed = npt_vgw32_fence_sync_completed;
      gpu->base.ops.fence_sync_wait = npt_vgw32_fence_sync_wait;
   }

   gpu->base.shmem_ops.create = npt_vgw32_shmem_create;
   gpu->base.shmem_ops.destroy = npt_vgw32_shmem_destroy;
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

static struct npt_adapter_probe g_adapter_probe;

/* One-shot adapter and host capability probe, on a throwaway D3DKMT device:
 * the UMD is asked for its DDI versions and caps before the runtime has
 * created a device. */
static void
npt_adapter_probe_impl(void)
{
   struct npt_virtgpu *gpu = calloc(1, sizeof(*gpu));
   if (!gpu)
      return;
   InitializeCriticalSection(&gpu->sync.cs);
   InitializeCriticalSection(&gpu->frame.cs);

   struct npt_capset capset;
   if (npt_vgw32_open(gpu, NULL, &capset)) {
      g_adapter_probe.viogpu = true;
      /* The Rust kernel driver is WDDM 2 only. */
      g_adapter_probe.wddm2 = true;
      g_adapter_probe.host_ok = true;
      g_adapter_probe.caps_flags = capset.caps_flags;
      g_adapter_probe.backend_d3d11 = capset.backend_d3d11;
      g_adapter_probe.backend_d3d12 = capset.backend_d3d12;
   }

   npt_vgw32_destroy(&gpu->base);
}

const struct npt_adapter_probe *
npt_adapter_probe(void)
{
   static _Atomic int state;
   NPT_CALL_ONCE(state, npt_adapter_probe_impl());
   return &g_adapter_probe;
}

uint32_t
npt_host_backend(void)
{
   const struct npt_adapter_probe *probe = npt_adapter_probe();
   return (probe->backend_d3d11 & 0xffu) |
          ((probe->backend_d3d12 & 0xffu) << 8);
}

struct npt_renderer *
npt_renderer_create_vtest(void)
{
   return NULL;
}
