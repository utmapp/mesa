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
 *  - sync: exec, then a wait for the host to have completed it.  The wait is a
 *    scheduler command tied to the virtio fence, followed by a monitored
 *    fence signal, and blocks in the kernel.
 */

#include "npt_renderer.h"

#include "npt_env.h"
#include "npt_event.h"
#include "neptune-protocol/npt_protocol_defs.h"
#include "neptune-protocol/npt_protocol_transport.h"
#include "virtio/wddm/wddm_virtgpu.h"
#include "util/u_atomic.h"
#include "npt_wddm.h"

#define NPT_VIRTGPU_PCI_VENDOR_ID 0x1af4
#define NPT_VIRTGPU_PCI_DEVICE_ID 0x1050

/* The kernel driver's nodes: 0 3D, 1 other (physical), 2 copy/paging, and
 * from 3 on the nodes of virtual contexts, which have no DMA buffer. */
#define NPT_WDDM_VIRTUAL_NODE 3
/* Fences the host holds until the GPU is done are commands of a context on
 * a node of its own: the scheduler runs each node's queue by itself. */
#define NPT_WDDM_FRAME_NODE 4

#define NPT_DRM_FORMAT_MOD_INVALID 0x00ffffffffffffffull

struct npt_virtgpu {
   struct npt_renderer base;

   struct wddm_device *wddm;
   bool opened;
   /* The device's paging queue: residency of its allocations. */
   struct wddm_paging_queue paging;

   /* The context control commands are submitted on. */
   struct wddm_exec_context_virtual ctx;
   bool has_ctx;

   /* Signalled behind each sync command; sync_cs keeps submit + signal pairs
    * of different threads from interleaving, as the values must rise. */
   CRITICAL_SECTION sync_cs;
   struct wddm_sync sync_fence;
   uint64_t sync_value;

   /* submit_fence_sync: its context, its fence and where the fence's value
    * can be read.  frame_cs as sync_cs. */
   struct wddm_exec_context_virtual frame_ctx;
   bool has_frame_ctx;
   CRITICAL_SECTION frame_cs;
   struct wddm_sync frame_fence;
   volatile uint64_t *frame_completed;
   uint64_t frame_value;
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

   if (s->base.mmap_ptr)
      wddm_virtgpu_blob_unmap(gpu->wddm, s->bo.allocation, s->base.mmap_ptr);
   wddm_destroy_bo(gpu->wddm, &s->bo);
   free(s);
}

static bool
npt_vgw32_submit_cmd(struct npt_renderer *r, const void *data, size_t size)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;

   NTSTATUS status =
      wddm_virtgpu_exec(gpu->wddm, &gpu->ctx, true, 0, data, size, NULL);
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

   EnterCriticalSection(&gpu->sync_cs);

   uint64_t virtio_fence = 0;
   NTSTATUS status = wddm_virtgpu_exec(gpu->wddm, &gpu->ctx, true, 0, data,
                                       size, &virtio_fence);
   if (NT_SUCCESS(status)) {
      status = wddm_virtgpu_submit_fence(gpu->wddm, &gpu->ctx, virtio_fence,
                                         NULL, 0);
   }
   const uint64_t value = gpu->sync_value + 1;
   if (NT_SUCCESS(status)) {
      status = wddm_signal_syncs_from_gpu(gpu->wddm, &gpu->ctx, 1,
                                          &gpu->sync_fence.handle, &value,
                                          false, false);
   }
   if (NT_SUCCESS(status))
      gpu->sync_value = value;

   LeaveCriticalSection(&gpu->sync_cs);

   if (NT_SUCCESS(status)) {
      status = wddm_wait_syncs_from_cpu(gpu->wddm, 1, &gpu->sync_fence.handle,
                                        &value, false, 0);
   }
   if (!NT_SUCCESS(status)) {
      npt_log("virtgpu: submit_cmd_sync (%zu bytes) failed 0x%lx", size,
              status);
      npt_vgw32_check_lost(gpu, status);
      return false;
   }
   return true;
}

static bool
npt_vgw32_submit_fence_sync(struct npt_renderer *r, uint32_t ring_idx,
                            uint32_t *out_sync, uint64_t *out_value)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;
   if (!gpu->has_frame_ctx)
      return false;

   EnterCriticalSection(&gpu->frame_cs);

   uint64_t virtio_fence = 0;
   NTSTATUS status = wddm_virtgpu_exec(gpu->wddm, &gpu->frame_ctx, true,
                                       (uint8_t)ring_idx, NULL, 0,
                                       &virtio_fence);
   if (NT_SUCCESS(status)) {
      status = wddm_virtgpu_submit_fence(gpu->wddm, &gpu->frame_ctx,
                                         virtio_fence, NULL, 0);
   }
   const uint64_t value = gpu->frame_value + 1;
   if (NT_SUCCESS(status)) {
      status = wddm_signal_syncs_from_gpu(gpu->wddm, &gpu->frame_ctx, 1,
                                          &gpu->frame_fence.handle, &value,
                                          false, false);
   }
   if (NT_SUCCESS(status))
      gpu->frame_value = value;

   LeaveCriticalSection(&gpu->frame_cs);

   if (!NT_SUCCESS(status)) {
      npt_log("virtgpu: submit_fence_sync (ring %u) failed 0x%lx", ring_idx,
              status);
      npt_vgw32_check_lost(gpu, status);
      return false;
   }
   *out_sync = gpu->frame_fence.handle;
   *out_value = value;
   return true;
}

/* The fence of a gate: an empty fenced submit on ring_idx, which the host
 * holds until the GATE_WAIT armed for the ring is satisfied.  The token is
 * the virtio fence id; the caller ties a scheduler command of a context of
 * its own to it (wddm_virtgpu_submit_fence). */
static uint64_t
npt_vgw32_arm_gate_fence(struct npt_renderer *r, uint32_t ring_idx)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;

   uint64_t virtio_fence = 0;
   NTSTATUS status = wddm_virtgpu_exec(gpu->wddm, &gpu->ctx, true,
                                       (uint8_t)ring_idx, NULL, 0,
                                       &virtio_fence);
   if (!NT_SUCCESS(status)) {
      npt_log("virtgpu: arm_gate_fence (ring %u) failed 0x%lx", ring_idx,
              status);
      npt_vgw32_check_lost(gpu, status);
      return 0;
   }
   return virtio_fence;
}

static uint64_t
npt_vgw32_fence_sync_completed(struct npt_renderer *r)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;
   /* 64 bits: an x86 process needs an atomic read. */
   return gpu->frame_completed ? p_atomic_read(gpu->frame_completed) : UINT64_MAX;
}

static bool
npt_vgw32_fence_sync_wait(struct npt_renderer *r, uint64_t value,
                          uint32_t timeout_ms)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;
   if (!gpu->frame_completed || p_atomic_read(gpu->frame_completed) >= value)
      return true;

   HANDLE ev = (HANDLE)npt_event_thread_temp_event();
   if (!ev)
      return false;
   ResetEvent(ev);
   NTSTATUS status = wddm_wait_syncs_from_cpu(gpu->wddm, 1,
                                              &gpu->frame_fence.handle,
                                              &value, false, (uintptr_t)ev);
   if (!NT_SUCCESS(status)) {
      npt_vgw32_check_lost(gpu, status);
      return false;
   }
   /* After a timeout the wait is still registered and may set this
    * thread's (auto-reset) event later, waking a later wait early: only the
    * value says whether it was reached, so wait out the rest of the time. */
   const ULONGLONG deadline = GetTickCount64() + timeout_ms;
   for (;;) {
      if (p_atomic_read(gpu->frame_completed) >= value)
         return true;
      const ULONGLONG now = GetTickCount64();
      if (now >= deadline)
         return false;
      WaitForSingleObject(ev, (DWORD)(deadline - now));
   }
}

static void
npt_vgw32_destroy(struct npt_renderer *r)
{
   struct npt_virtgpu *gpu = (struct npt_virtgpu *)r;

   if (gpu->opened) {
      if (gpu->has_frame_ctx)
         wddm_destroy_context_virtual(gpu->wddm, &gpu->frame_ctx);
      if (gpu->has_ctx)
         wddm_destroy_context_virtual(gpu->wddm, &gpu->ctx);
      /* After the contexts: no queued signal may outlive them. */
      if (gpu->frame_fence.handle)
         wddm_destroy_sync(gpu->wddm, &gpu->frame_fence);
      if (gpu->sync_fence.handle)
         wddm_destroy_sync(gpu->wddm, &gpu->sync_fence);
      if (gpu->paging.handle)
         wddm_destroy_paging_queue(gpu->wddm, &gpu->paging);
   }
   /* The runtime's device is the runtime's: closing it frees what util/wddm
    * keeps of it.  A device of our own is destroyed. */
   wddm_close_device(gpu->wddm);
   DeleteCriticalSection(&gpu->frame_cs);
   DeleteCriticalSection(&gpu->sync_cs);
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
npt_vgw32_create(const struct npt_wddm_runtime *rt)
{
   struct npt_virtgpu *gpu = calloc(1, sizeof(*gpu));
   if (!gpu)
      return NULL;
   InitializeCriticalSection(&gpu->sync_cs);
   InitializeCriticalSection(&gpu->frame_cs);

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

   status = wddm_create_context_virtual(gpu->wddm, NPT_WDDM_VIRTUAL_NODE,
                                        false, false, &gpu->ctx);
   if (!NT_SUCCESS(status)) {
      npt_log("virtgpu: creating the kernel context failed 0x%lx", status);
      goto fail;
   }
   gpu->has_ctx = true;

   status = wddm_create_paging_queue(gpu->wddm, &gpu->paging);
   if (!NT_SUCCESS(status)) {
      npt_log("virtgpu: creating the paging queue failed 0x%lx", status);
      goto fail;
   }

   /* Signalled from the context, waited for from the CPU. */
   status = wddm_create_sync(gpu->wddm, 0, false, &gpu->sync_fence);
   if (!NT_SUCCESS(status)) {
      npt_log("virtgpu: creating the sync fence failed 0x%lx", status);
      goto fail;
   }

   /* Without these two there is no submit_fence_sync, and its users wait
    * for the host themselves. */
   status = wddm_create_context_virtual(gpu->wddm, NPT_WDDM_FRAME_NODE, false,
                                        false, &gpu->frame_ctx);
   if (NT_SUCCESS(status)) {
      gpu->has_frame_ctx = true;
      /* Signalled from the frame context; its value is read through its
       * CPU mapping. */
      status = wddm_create_sync(gpu->wddm, 0, false, &gpu->frame_fence);
      gpu->frame_completed = gpu->frame_fence.value_map;
   }
   if (!NT_SUCCESS(status) || !gpu->frame_completed) {
      npt_log("virtgpu: no frame fence (0x%lx)", status);
      if (gpu->has_frame_ctx)
         wddm_destroy_context_virtual(gpu->wddm, &gpu->frame_ctx);
      gpu->has_frame_ctx = false;
   }

   gpu->base.info.wire_format_version = capset.wire_format_version;
   gpu->base.info.caps_flags = capset.caps_flags;
   gpu->base.info.max_timeline_count = NPT_MAX_TIMELINES;

   gpu->base.ops.destroy = npt_vgw32_destroy;
   gpu->base.ops.submit_cmd = npt_vgw32_submit_cmd;
   gpu->base.ops.submit_cmd_sync = npt_vgw32_submit_cmd_sync;
   gpu->base.ops.arm_gate_fence = npt_vgw32_arm_gate_fence;
   if (gpu->has_frame_ctx) {
      gpu->base.ops.submit_fence_sync = npt_vgw32_submit_fence_sync;
      gpu->base.ops.fence_sync_completed = npt_vgw32_fence_sync_completed;
      gpu->base.ops.fence_sync_wait = npt_vgw32_fence_sync_wait;
   }

   gpu->base.shmem_ops.create = npt_vgw32_shmem_create;
   gpu->base.shmem_ops.destroy = npt_vgw32_shmem_destroy;
   /* The map escape returns once the host has answered RESOURCE_MAP_BLOB,
    * which follows the blob's create and attach on the same virtqueue. */
   gpu->base.shmem_create_host_visible = true;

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
   return npt_vgw32_create(NULL);
}

struct npt_renderer *
npt_renderer_create_virtgpu_ddi(const struct npt_wddm_runtime *rt)
{
   return npt_vgw32_create(rt);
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
   InitializeCriticalSection(&gpu->sync_cs);

   struct npt_capset capset;
   if (npt_vgw32_open(gpu, NULL, &capset)) {
      g_adapter_probe.viogpu = true;
      /* The Rust kernel driver is WDDM 2 only. */
      g_adapter_probe.wddm2 = true;
      g_adapter_probe.host_ok = true;
      g_adapter_probe.caps_flags = capset.caps_flags;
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

struct npt_renderer *
npt_renderer_create_vtest(void)
{
   return NULL;
}
