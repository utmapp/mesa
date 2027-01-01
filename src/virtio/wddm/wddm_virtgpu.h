/*
 * Copyright 2026 Turing Software, LLC
 * SPDX-License-Identifier: MIT
 */

#ifndef WDDM_VIRTGPU_H
#define WDDM_VIRTGPU_H

/**
 * The escapes and submissions of the VirtIO GPU kernel driver
 * (virtio-drivers-windows-rs), made through util/wddm's kernel calls on
 * either of its backends (D3DKMT or the D3D runtime's callbacks).
 *
 * Every function returns an NTSTATUS.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <windows.h>
#include <winternl.h>

#include <d3dkmthk.h>

#ifndef STATUS_DEVICE_REMOVED
#define STATUS_DEVICE_REMOVED ((NTSTATUS)0xC00002B6L)
#endif
#ifndef STATUS_NOT_SUPPORTED
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xC00000BBL)
#endif

#include "wddm.h"

#include "virtio/virtio-gpu/virtio_wddm_uapi.h"
#include "virtio/virtio-gpu/virtio_wddm_neptune_uapi.h"

/* The layouts the kernel driver reads and writes (its uapi.rs): the header
 * is generated from it, and these pin what this library sends. */
_Static_assert(sizeof(VIRTIO_WDDM_AdapterInfo) == 48 &&
               offsetof(VIRTIO_WDDM_AdapterInfo, graphics) == 28 &&
               offsetof(VIRTIO_WDDM_AdapterInfo, features) == 40,
               "uapi.rs AdapterInfo");
_Static_assert(sizeof(VIRTIO_WDDM_Capset) == 16 &&
               offsetof(VIRTIO_WDDM_Capset, capset) == 16,
               "uapi.rs Capset");
_Static_assert(sizeof(VIRTIO_WDDM_ContextInit) == 80 &&
               offsetof(VIRTIO_WDDM_ContextInit, debug_name) == 16,
               "uapi.rs ContextInit");
_Static_assert(sizeof(VIRTIO_WDDM_Pointer64) == 8, "uapi.rs Pointer64");
_Static_assert(sizeof(VIRTIO_WDDM_BlobMap) == 24 &&
               offsetof(VIRTIO_WDDM_BlobMap, flags) == 12 &&
               offsetof(VIRTIO_WDDM_BlobMap, ptr) == 16,
               "uapi.rs BlobMap");
_Static_assert(sizeof(VIRTIO_WDDM_ExecBuffer) == 16 &&
               offsetof(VIRTIO_WDDM_ExecBuffer, cmd) == 16,
               "uapi.rs ExecBuffer");
_Static_assert(sizeof(VIRTIO_WDDM_SubmitCommand) == 8 &&
               offsetof(VIRTIO_WDDM_SubmitCommand, cmd) == 8,
               "uapi.rs SubmitCommand");
_Static_assert(sizeof(VIRTIO_WDDM_CommandHeader) == 8 &&
               offsetof(VIRTIO_WDDM_CommandHeader, flags) == 2 &&
               offsetof(VIRTIO_WDDM_CommandHeader, ring) == 3 &&
               offsetof(VIRTIO_WDDM_CommandHeader, size) == 4,
               "uapi.rs CommandHeader");

#ifdef __cplusplus
extern "C" {
#endif

/* Submission IDs increase by one per hardware queue. The kernel advances the
 * progress fence to each completed ID. */
struct wddm_virtgpu_hw_queue {
   struct wddm_hw_queue hw;
   uint64_t submitted;
};

/* False when the adapter is not the VirtIO GPU kernel driver. */
bool
wddm_virtgpu_adapter_info(const struct wddm_device *wddm,
                          VIRTIO_WDDM_AdapterInfo *info);

NTSTATUS
wddm_virtgpu_get_caps(struct wddm_device *wddm,
                      uint32_t capset_id,
                      uint32_t version,
                      void *capset,
                      size_t capset_size);

/* Create the device's virtio context.  Once per device. */
NTSTATUS
wddm_virtgpu_context_init(struct wddm_device *wddm,
                          uint32_t capset_id,
                          uint32_t num_rings,
                          const char *debug_name);

/* Map / unmap a mappable blob into this process. */
NTSTATUS
wddm_virtgpu_blob_map(struct wddm_device *wddm, D3DKMT_HANDLE alloc,
                      void **ptr);

NTSTATUS
wddm_virtgpu_blob_unmap(struct wddm_device *wddm, D3DKMT_HANDLE alloc,
                        void *ptr);

/* Return total size, mapped bytes and the largest free range in the hostmem
 * window. */
NTSTATUS
wddm_virtgpu_shmem_info(struct wddm_device *wddm, uint64_t *total,
                        uint64_t *used, uint64_t *largest_free);

/* Maximum payload size for a command submission or escape. */
#define WDDM_VIRTGPU_MAX_COMMAND_SIZE (4096 - 32)

/* Send a command to the host at once, bypassing the scheduler.  The fence of
 * the virtio command is returned. */
NTSTATUS
wddm_virtgpu_exec(struct wddm_device *wddm,
                  const struct wddm_exec_context_virtual *ctx,
                  bool use_ring_idx,
                  uint8_t ring_idx,
                  const void *cmd,
                  size_t cmd_size,
                  uint64_t *virtio_fence);

/* Submit on a hardware queue and return its progress fence value in *id. The
 * KMD advances the fence after host completion. Name written primaries so the
 * kernel delays display until the submission completes. Serialize calls for
 * the same queue. */
NTSTATUS
wddm_virtgpu_submit_hw(const struct wddm_device *wddm,
                       struct wddm_virtgpu_hw_queue *queue,
                       bool use_ring_idx,
                       uint8_t ring_idx,
                       const void *cmd,
                       size_t cmd_size,
                       const D3DKMT_HANDLE *written_primaries,
                       unsigned written_primary_count,
                       uint64_t *id);

#ifdef __cplusplus
}
#endif

#endif /* WDDM_VIRTGPU_H */
