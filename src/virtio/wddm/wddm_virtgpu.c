/*
 * Copyright 2026 Turing Software, LLC
 * SPDX-License-Identifier: MIT
 */

#include "wddm_virtgpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool
wddm_virtgpu_adapter_info(const struct wddm_device *wddm,
                          VIRTIO_WDDM_AdapterInfo *info)
{
   memset(info, 0, sizeof(*info));
   NTSTATUS status = wddm_query_adapter_info(wddm, info, sizeof(*info));
   return NT_SUCCESS(status) && info->tag == VIRTIO_WDDM_ADAPTER_INFO_TAG;
}

NTSTATUS
wddm_virtgpu_get_caps(struct wddm_device *wddm,
                      uint32_t capset_id,
                      uint32_t version,
                      void *capset,
                      size_t capset_size)
{
   const size_t caps_size = sizeof(VIRTIO_WDDM_Capset) + capset_size;
   VIRTIO_WDDM_Capset *caps = calloc(1, caps_size);
   if (!caps)
      return STATUS_NO_MEMORY;

   caps->tag = VIRTIO_WDDM_ESCAPE_CAPSET_TAG;
   caps->capset_id = capset_id;
   caps->version = version;

   NTSTATUS status = wddm_escape(wddm, NULL, caps, (uint32_t)caps_size);
   if (NT_SUCCESS(status))
      memcpy(capset, caps->capset, capset_size);

   free(caps);

   return status;
}

NTSTATUS
wddm_virtgpu_context_init(struct wddm_device *wddm,
                          uint32_t capset_id,
                          uint32_t num_rings,
                          const char *debug_name)
{
   VIRTIO_WDDM_ContextInit ctx_init = {
      .tag = VIRTIO_WDDM_ESCAPE_CONTEXT_INIT_TAG,
      .capset_id = capset_id,
      .num_rings = num_rings,
   };
   snprintf((char *)ctx_init.debug_name, sizeof(ctx_init.debug_name), "%s",
            debug_name);

   return wddm_escape(wddm, NULL, &ctx_init, sizeof(ctx_init));
}

NTSTATUS
wddm_virtgpu_blob_map(struct wddm_device *wddm, D3DKMT_HANDLE alloc,
                      void **ptr)
{
   VIRTIO_WDDM_BlobMap blob_map = {
      .tag = VIRTIO_WDDM_ESCAPE_BLOB_MAP_TAG,
      .handle = alloc,
      .flags = 0,
   };
   NTSTATUS status = wddm_escape(wddm, NULL, &blob_map, sizeof(blob_map));
   *ptr = NT_SUCCESS(status) ? blob_map.ptr.ptr : NULL;
   return status;
}

NTSTATUS
wddm_virtgpu_blob_unmap(struct wddm_device *wddm, D3DKMT_HANDLE alloc,
                        void *ptr)
{
   VIRTIO_WDDM_BlobMap blob_map = {
      .tag = VIRTIO_WDDM_ESCAPE_BLOB_MAP_TAG,
      .handle = alloc,
      .flags = VIRTIO_WDDM_BLOB_MAP_FLAGS_UNMAP,
      /* All eight bytes, also where a pointer is four (the WOW64 UMD). */
      .ptr = {
         .wow64 = (uint64_t)(uintptr_t)ptr,
      },
   };
   return wddm_escape(wddm, NULL, &blob_map, sizeof(blob_map));
}

static void
wddm_virtgpu_command_header(VIRTIO_WDDM_CommandHeader *hdr,
                            bool use_ring_idx,
                            uint8_t ring_idx,
                            size_t cmd_size)
{
   hdr->id = VIRTIO_WDDM_COMMAND_ID_SUBMIT;
   hdr->flags = use_ring_idx ? VIRTIO_WDDM_COMMAND_FLAG_RING_IDX : 0;
   hdr->ring = use_ring_idx ? ring_idx : 0;
   hdr->size = (uint32_t)cmd_size;
}

NTSTATUS
wddm_virtgpu_exec(struct wddm_device *wddm,
                  const struct wddm_exec_context_virtual *ctx,
                  bool use_ring_idx,
                  uint8_t ring_idx,
                  const void *cmd,
                  size_t cmd_size,
                  uint64_t *virtio_fence)
{
   if (cmd_size > WDDM_VIRTGPU_MAX_COMMAND_SIZE)
      return STATUS_INVALID_PARAMETER;

   struct {
      VIRTIO_WDDM_ExecBuffer exec_buf;
      VIRTIO_WDDM_CommandHeader hdr;
      uint8_t command[WDDM_VIRTGPU_MAX_COMMAND_SIZE];
   } priv;

   memset(&priv.exec_buf, 0, sizeof(priv.exec_buf));
   priv.exec_buf.tag = VIRTIO_WDDM_ESCAPE_EXEC_BUF_TAG;
   wddm_virtgpu_command_header(&priv.hdr, use_ring_idx, ring_idx, cmd_size);
   if (cmd_size)
      memcpy(priv.command, cmd, cmd_size);

   NTSTATUS status =
      wddm_escape(wddm, ctx, &priv,
                  (uint32_t)(sizeof(priv.exec_buf) + sizeof(priv.hdr) +
                             cmd_size));
   if (NT_SUCCESS(status) && virtio_fence)
      *virtio_fence = priv.exec_buf.fence_id;

   return status;
}

NTSTATUS
wddm_virtgpu_submit(struct wddm_device *wddm,
                    const struct wddm_exec_context_virtual *ctx,
                    bool use_ring_idx,
                    uint8_t ring_idx,
                    const void *cmd,
                    size_t cmd_size,
                    const D3DKMT_HANDLE *written_primaries,
                    uint32_t num_primaries)
{
   if (cmd_size > WDDM_VIRTGPU_MAX_COMMAND_SIZE)
      return STATUS_INVALID_PARAMETER;

   struct {
      VIRTIO_WDDM_SubmitCommand submit;
      VIRTIO_WDDM_CommandHeader hdr;
      uint8_t command[WDDM_VIRTGPU_MAX_COMMAND_SIZE];
   } priv;

   priv.submit.tag = VIRTIO_WDDM_SUBMIT_COMMAND_VIRTUAL_TAG;
   wddm_virtgpu_command_header(&priv.hdr, use_ring_idx, ring_idx, cmd_size);
   memcpy(priv.command, cmd, cmd_size);

   /* There is no DMA buffer, but the length must not be zero: dxgkrnl
    * completes a zero-length command by itself, without calling the kernel
    * driver, and the private data would never be seen. */
   const uint32_t priv_size =
      (uint32_t)(sizeof(priv.submit) + sizeof(priv.hdr) + cmd_size);
   return wddm_submit_command(wddm, ctx, 0, priv_size, &priv, priv_size,
                              num_primaries, written_primaries);
}

NTSTATUS
wddm_virtgpu_submit_fence(struct wddm_device *wddm,
                          const struct wddm_exec_context_virtual *ctx,
                          uint64_t virtio_fence,
                          const D3DKMT_HANDLE *written_primaries,
                          uint32_t num_primaries)
{
   struct {
      VIRTIO_WDDM_SubmitCommand submit;
      VIRTIO_WDDM_CommandHeader hdr;
      uint64_t fence_id;
   } priv = {
      .submit = {
         .tag = VIRTIO_WDDM_SUBMIT_COMMAND_VIRTUAL_TAG,
      },
      .hdr = {
         .id = VIRTIO_WDDM_COMMAND_ID_FENCE,
         .size = sizeof(priv.fence_id),
      },
      .fence_id = virtio_fence,
   };

   return wddm_submit_command(wddm, ctx, 0, sizeof(priv), &priv, sizeof(priv),
                              num_primaries, written_primaries);
}

NTSTATUS
wddm_virtgpu_submit_hw(const struct wddm_device *wddm,
                       struct wddm_virtgpu_hw_queue *queue,
                       bool use_ring_idx,
                       uint8_t ring_idx,
                       const void *cmd,
                       size_t cmd_size,
                       uint64_t *id)
{
   if (cmd_size > WDDM_VIRTGPU_MAX_COMMAND_SIZE)
      return STATUS_INVALID_PARAMETER;

   struct {
      VIRTIO_WDDM_SubmitCommand submit;
      VIRTIO_WDDM_CommandHeader hdr;
      uint8_t command[WDDM_VIRTGPU_MAX_COMMAND_SIZE];
   } priv;

   priv.submit.tag = VIRTIO_WDDM_SUBMIT_COMMAND_VIRTUAL_TAG;
   wddm_virtgpu_command_header(&priv.hdr, use_ring_idx, ring_idx, cmd_size);
   if (cmd_size)
      memcpy(priv.command, cmd, cmd_size);

   const uint32_t priv_size =
      (uint32_t)(sizeof(priv.submit) + sizeof(priv.hdr) + cmd_size);
   const uint64_t next = queue->submitted + 1;

   /* There is no DMA buffer, but the length must not be zero: dxgkrnl
    * completes a zero-length command by itself, without calling the kernel
    * driver, and the private data would never be seen. */
   NTSTATUS status = wddm_submit_command_to_hw_queue(
      wddm, &queue->hw, next, 0, priv_size, &priv, priv_size,
      0, NULL);
   if (NT_SUCCESS(status)) {
      queue->submitted = next;
      if (id)
         *id = next;
   }
   return status;
}
