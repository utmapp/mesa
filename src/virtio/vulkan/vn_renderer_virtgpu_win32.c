/*
 * Copyright 2026 anonymix007
 * SPDX-License-Identifier: MIT
 */

#include "vn_renderer_internal.h"
#include "vn_image.h"
#include "vn_instance.h"

#define WIN32_NO_STATUS
#include <windows.h>
#include <winddk_compat.h>
#define _D3D10_CONSTANTS
#define _D3D10_1_CONSTANTS
#include <d3d10umddi.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <winternl.h>

#include "util/u_atomic.h"
#include "util/os_file.h"
#include "util/sparse_array.h"

#include "virtio/virtio-gpu/venus_hw.h"
#include "virtio/virtio-gpu/virtio_wddm_uapi.h"

#include "wddm.h"

#include "vk_internal_d3dddi_ext.h"

#ifndef DRM_FORMAT_MOD_INVALID
#define DRM_FORMAT_MOD_INVALID 0x00FFFFFFFFFFFFFF
#endif

#define VIRTGPU_PCI_VENDOR_ID 0x1af4
#define VIRTGPU_PCI_DEVICE_ID 0x1050

#define VIRTIO_WDDM_TIMELINE_COUNT 64
#define MAX_COMMAND_SIZE           (4096 - 32)

struct virtgpu;

struct virtgpu_shmem {
   struct vn_renderer_shmem base;
   struct wddm_bo bo;
};

struct virtgpu_bo {
   struct vn_renderer_bo base;
   struct wddm_bo bo;
   uint32_t blob_flags; /* 3d resource if 0 */
   bool external;
};

struct virtgpu_sync {
   struct vn_renderer_sync base;
   struct wddm_sync sync;
};

struct virtgpu {
   struct vn_renderer base;

   struct vn_instance *instance;

   struct wddm_device *wddm;

   struct wddm_paging_queue paging;

   mtx_t hwq_submit_lock;
   struct wddm_exec_context_virtual ctx;
   struct wddm_hw_queue hw_queue;
   uint64_t hw_queue_progress_value;

   struct wddm_pci_address pci_bus_info;

   uint32_t max_timeline_count;
   uint32_t graphics_engine;

   struct {
      uint32_t id;
      uint32_t version;
      struct virgl_renderer_capset_venus data;
   } capset;

   uint32_t shmem_blob_mem;
   uint32_t bo_blob_mem;

   /* note that we use kmt_handle instead of res_id to index because
    * res_id is monotonically increasing by default (see
    * virtio_gpu_resource_id_get)
    */
   struct util_sparse_array shmem_array;
   struct util_sparse_array bo_array;

   mtx_t win32_handle_import_mutex;

   struct vn_renderer_shmem_cache shmem_cache;
};

static NTSTATUS
virtgpu_blob_map(struct virtgpu *gpu, uint32_t handle, void **ptr)
{
   VIRTIO_WDDM_BlobMap blob_map = {
      .tag = VIRTIO_WDDM_ESCAPE_BLOB_MAP_TAG,
      .handle = handle,
      .flags = 0,
   };

   NTSTATUS status = wddm_escape(gpu->wddm, NULL, &blob_map, sizeof(blob_map));
   *ptr = blob_map.ptr.ptr;
   return status;
}

static NTSTATUS
virtgpu_blob_unmap(struct virtgpu *gpu, uint32_t handle, void *ptr)
{
   VIRTIO_WDDM_BlobMap blob_map = {
      .tag = VIRTIO_WDDM_ESCAPE_BLOB_MAP_TAG,
      .handle = handle,
      .flags = VIRTIO_WDDM_BLOB_MAP_FLAGS_UNMAP,
      .ptr = {
         .ptr = ptr,
      },
   };

   return wddm_escape(gpu->wddm, NULL, &blob_map, sizeof(blob_map));
}

static NTSTATUS
virtgpu_allocate_blob(struct virtgpu *gpu,
                      VIRTIO_WDDM_CreateAllocation *alloc_priv,
                      size_t alloc_priv_size,
                      const VkD3DDDICreateResourceMESA *d3d_create,
                      bool nt_shared,
                      struct vn_renderer_submit_batch *batch,
                      struct wddm_bo *out_bo)
{
   /* Kernel does not yet support buffers bigger than
    * PAGE_SIZE - sizeof(struct virtio_gpu_cmd_submit) */
   struct res_priv {
      VIRTIO_WDDM_CreateResource resource;
      VIRTIO_WDDM_CommandHeader hdr;
      uint8_t body[MAX_COMMAND_SIZE];
   } res_priv;
   res_priv.resource.tag = VIRTIO_WDDM_CREATE_RESOURCE_TAG;

   size_t res_priv_size = sizeof(res_priv.resource);

   if (batch != NULL && batch->cs_size > 0) {
      assert(batch->sync_count == 0);
      if (batch->cs_size > sizeof(res_priv.body))
         return STATUS_INVALID_PARAMETER;

      res_priv_size = offsetof(struct res_priv, body) + batch->cs_size;

      res_priv.hdr.id = VIRTIO_WDDM_COMMAND_ID_SUBMIT;
      res_priv.hdr.flags = VIRTIO_WDDM_COMMAND_FLAG_RING_IDX;
      res_priv.hdr.ring = batch->ring_idx;
      res_priv.hdr.size = batch->cs_size;
      memcpy(res_priv.body, batch->cs_data, batch->cs_size);
   }

   bool is_shareable =
      !!(alloc_priv->base.blob.flags & VIRTIO_WDDM_BLOB_FLAG_SHAREABLE);

   NTSTATUS status = wddm_allocate_bo(gpu->wddm,
                                      &res_priv, res_priv_size,
                                      alloc_priv, alloc_priv_size,
                                      d3d_create, is_shareable, nt_shared,
                                      out_bo);
   if (!NT_SUCCESS(status))
      return status;

   uint64_t paging_fence_value = 0;
   status = wddm_make_resident(gpu->wddm, &gpu->paging, out_bo, true,
                               &paging_fence_value);
   if (status == STATUS_PENDING) {
      status = wddm_wait_syncs_from_cpu(gpu->wddm, 1,
         &gpu->paging.paging_fence.handle, &paging_fence_value, false, 0);
   }
   if (!NT_SUCCESS(status)) {
      wddm_destroy_bo(gpu->wddm, out_bo);
      return status;
   }

   assert(alloc_priv->res_id != 0);

   return STATUS_SUCCESS;
}

static VkResult
virtgpu_sync_create(struct vn_renderer *renderer,
                    uint64_t initial_val,
                    struct vn_renderer_sync **out_sync)
{
   struct virtgpu *gpu = (struct virtgpu *)renderer;

   struct virtgpu_sync *sync = calloc(1, sizeof(*sync));
   if (!sync)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   /* TODO: shared-ness should be a parameter */
   NTSTATUS status = wddm_create_sync(gpu->wddm, initial_val, true, &sync->sync);
   if (!NT_SUCCESS(status)) {
      vn_log(gpu->instance, "failed to create monitored fence: 0x%lx", status);
      free(sync);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   sync->base.sync_id = 0;

   *out_sync = &sync->base;

   return VK_SUCCESS;
}

static void
virtgpu_sync_destroy(struct vn_renderer *renderer,
                     struct vn_renderer_sync *_sync)
{
   struct virtgpu *gpu = (struct virtgpu *)renderer;
   struct virtgpu_sync *sync = (struct virtgpu_sync *)_sync;

   NTSTATUS status = wddm_destroy_sync(gpu->wddm, &sync->sync);
   if (!NT_SUCCESS(status))
      vn_log(gpu->instance, "failed to destroy monitored fence: 0x%lx", status);

   free(sync);
}

static void *
virtgpu_sync_export_handle(struct vn_renderer *renderer,
                           struct vn_renderer_sync *_sync)
{
   struct virtgpu *gpu = (struct virtgpu *)renderer;
   struct virtgpu_sync *sync = (struct virtgpu_sync *)_sync;

   if (wddm_device_is_d3dddi(gpu->wddm)) {
      return (void *) (uintptr_t) sync->sync.handle;
   }

   uintptr_t nt_handle = 0;
   NTSTATUS status =
      wddm_share_objects(gpu->wddm, D3DDDI_SYNC_OBJECT_ALL_ACCESS, 1,
                         &sync->sync.handle, &nt_handle);
   if (!NT_SUCCESS(status)) {
      vn_log(gpu->instance, "failed to share syncobj: 0x%lx", status);
      return NULL;
   }
   return (void *)nt_handle;
}

static VkResult
virtgpu_sync_reset(struct vn_renderer *renderer,
                   struct vn_renderer_sync *_sync)
{
   struct virtgpu *gpu = (struct virtgpu *)renderer;
   struct virtgpu_sync *sync = (struct virtgpu_sync *)_sync;

   uint64_t zero = 0;
   NTSTATUS status =
      wddm_signal_syncs_from_cpu(gpu->wddm, 1, &sync->sync.handle, &zero, true);
   if (!NT_SUCCESS(status)) {
      vn_log(gpu->instance, "failed to reset monitored fence: 0x%lx", status);
      return VK_ERROR_UNKNOWN;
   }

   return VK_SUCCESS;
}

static VkResult
virtgpu_sync_read(struct vn_renderer *renderer,
                  struct vn_renderer_sync *_sync,
                  uint64_t *val)
{
   struct virtgpu_sync *sync = (struct virtgpu_sync *)_sync;

   *val = p_atomic_read(sync->sync.value_map);

   return VK_SUCCESS;
}

static VkResult
virtgpu_sync_write(struct vn_renderer *renderer,
                   struct vn_renderer_sync *_sync,
                   uint64_t val)
{
   struct virtgpu *gpu = (struct virtgpu *)renderer;
   struct virtgpu_sync *sync = (struct virtgpu_sync *)_sync;

   /* Windows can't handle signal 1 if signal 2 is already in flight; it's
    * technically considered a rewind even when signal blocked by wait 1
    */
   NTSTATUS status =
      wddm_signal_syncs_from_cpu(gpu->wddm, 1, &sync->sync.handle, &val, true);
   if (!NT_SUCCESS(status)) {
      vn_log(gpu->instance,
             "failed to signal monitored fence from CPU: 0x%lx", status);
      return VK_ERROR_UNKNOWN;
   }

   /* CPU signal may return before the syncobj is actually signalled to that
    * value
    */
   status = wddm_wait_syncs_from_cpu(gpu->wddm, 1, &sync->sync.handle, &val,
                                     false, 0);
   if (!NT_SUCCESS(status)) {
      vn_log(gpu->instance,
             "failed to wait for monitored fence from CPU: 0x%lx", status);
      return VK_ERROR_UNKNOWN;
   }

   return VK_SUCCESS;
}

static VIRTIO_WDDM_BlobFlag
virtgpu_bo_blob_flags(struct virtgpu *gpu,
                      VkMemoryPropertyFlags flags,
                      VkExternalMemoryHandleTypeFlags external_handles)
{
   VIRTIO_WDDM_BlobFlag blob_flags = 0;
   if (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
      blob_flags |= VIRTIO_WDDM_BLOB_FLAG_MAPPABLE;
   if (external_handles)
      blob_flags |= VIRTIO_WDDM_BLOB_FLAG_SHAREABLE;

   return blob_flags;
}

static uint32_t
virtgpu_format_from_vk(VkFormat format)
{
   /* TODO: handle SNORM/USCALED/SSCALED/UINT/SINT/SRGB */
   switch (format) {
   case VK_FORMAT_B8G8R8A8_UNORM:
      return 1; /* VIRGL_FORMAT_B8G8R8A8_UNORM */
   case VK_FORMAT_R8G8B8_UNORM:
      return 66; /* VIRGL_FORMAT_R8G8B8_UNORM */
   case VK_FORMAT_R8G8B8A8_UNORM:
      return 67; /* VIRGL_FORMAT_R8G8B8A8_UNORM */
   case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
      return 121; /* VIRGL_FORMAT_A8B8G8R8_UNORM */
   case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
      return 8; /* VIRGL_FORMAT_R10G10B10A2_UNORM */
   case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
      return 131; /* VIRGL_FORMAT_B10G10R10A2_UNORM */
   case VK_FORMAT_R8_UNORM:
      return 64; /* VIRGL_FORMAT_R8_UNORM */
   case VK_FORMAT_A8_UNORM:
      return 10; /* VIRGL_FORMAT_A8_UNORM */
   default:
      return 0;
   }
}

static VkFormat
vk_format_from_virtgpu(uint32_t format)
{
   switch (format) {
   case 1:   return VK_FORMAT_B8G8R8A8_UNORM;
   case 66:  return VK_FORMAT_R8G8B8_UNORM;
   case 67:  return VK_FORMAT_R8G8B8A8_UNORM;
   case 121: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
   case 8:   return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
   case 131: return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
   case 64:  return VK_FORMAT_R8_UNORM;
   case 10:  return VK_FORMAT_A8_UNORM;
   default:  return VK_FORMAT_UNDEFINED;
   }
}

static VkResult
virtgpu_bo_create_from_device_memory(
   struct vn_renderer *renderer,
   struct vn_renderer_submit_batch *batch,
   VkDevice device,
   VkDeviceSize size,
   vn_object_id mem_id,
   VkMemoryPropertyFlags flags,
   VkExternalMemoryHandleTypeFlags external_handles,
   const VkMemoryAllocateInfo *alloc_info,
   struct vn_renderer_bo **out_bo)
{
   struct virtgpu *gpu = (struct virtgpu *)renderer;
   const uint32_t blob_flags =
      virtgpu_bo_blob_flags(gpu, flags, external_handles);

   const bool nt_shared =
      external_handles & (VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT |
                          VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT);

   struct {
      VIRTIO_WDDM_CreateAllocation create;
      uint8_t extra_data[MAX_COMMAND_SIZE];
   } alloc_priv = {
      .create = {
         .base.blob = {
            .tag = VIRTIO_WDDM_ALLOCATE_BLOB_TAG,
            .id = mem_id,
            .mem = gpu->bo_blob_mem,
            .flags = blob_flags,
            .size = align64(size, 4096),
         },
         .modifier = DRM_FORMAT_MOD_INVALID,
      },
   };
   size_t alloc_priv_size = sizeof(alloc_priv.create);

   const VkD3DDDICreateResourceMESA *d3d_create =
      vk_find_struct_const(alloc_info, D3DDDI_CREATE_RESOURCE_MESA);
   if (wddm_device_is_d3dddi(gpu->wddm) && d3d_create != NULL) {
      if (d3d_create->ExtraDataSize > sizeof(alloc_priv.extra_data)) {
         vn_log(gpu->instance, "allocation private data of %u bytes is "
                "larger than %zu", (unsigned)d3d_create->ExtraDataSize,
                sizeof(alloc_priv.extra_data));
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;
      }
      if (d3d_create->ExtraDataSize > 0) {
         memcpy(alloc_priv.extra_data, d3d_create->pExtraData,
                d3d_create->ExtraDataSize);
         alloc_priv_size += d3d_create->ExtraDataSize;
      }
   }

   const VkMemoryDedicatedAllocateInfo *dedicated =
      vk_find_struct_const(alloc_info, MEMORY_DEDICATED_ALLOCATE_INFO);
   if (dedicated != NULL) {
      struct vn_image *img = vn_image_from_handle(dedicated->image);

      const bool is_image_2d = img->base.vk.image_type == VK_IMAGE_TYPE_2D;
      const bool is_linear = img->base.vk.tiling == VK_IMAGE_TILING_LINEAR;
      const bool has_mod =
         img->base.vk.tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;

      uint32_t format = virtgpu_format_from_vk(img->base.vk.format);

      if (is_image_2d && format != 0) {
         if (is_linear || has_mod) {
            VkImageSubresource sub_res = {
               .aspectMask = is_linear ? VK_IMAGE_ASPECT_COLOR_BIT
                                       : VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT,
            };
            VkSubresourceLayout sub_res_layout = { 0 };
            vn_GetImageSubresourceLayout(device, dedicated->image, &sub_res,
                                         &sub_res_layout);

            VkImageDrmFormatModifierPropertiesEXT mod_props = {
               .sType =
                  VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT,
               .drmFormatModifier = DRM_FORMAT_MOD_INVALID,
            };

            if (img->base.vk.tiling == VK_IMAGE_TILING_LINEAR) {
               mod_props.drmFormatModifier = 0;
            } else if (img->base.vk.tiling ==
                       VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT) {
               ASSERTED VkResult result =
                  vn_GetImageDrmFormatModifierPropertiesEXT(
                     device, dedicated->image, &mod_props);
               assert(result == VK_SUCCESS);
            }

            alloc_priv.create.num_planes = 1;
            alloc_priv.create.modifier = mod_props.drmFormatModifier;

            alloc_priv.create.planes[0] = (VIRTIO_WDDM_PlaneLayout) {
               .offset = sub_res_layout.offset,
               .stride = sub_res_layout.rowPitch,
               .size = sub_res_layout.size,
            };

            vn_log(gpu->instance,
                   "BLOB INFO: type=%u, flags=%u, size=%zu, "
                   "id=%" PRIu64 ", format=%u, w=%u, h=%u, mod=0x%016llx",
                   gpu->bo_blob_mem, blob_flags, size, mem_id, format,
                   img->base.vk.extent.width, img->base.vk.extent.height,
                   mod_props.drmFormatModifier);
         }

         alloc_priv.create.base.blob.info = (VIRTIO_WDDM_BlobInfo) {
            .format = format,
            .width = img->base.vk.extent.width,
            .height = img->base.vk.extent.height,
            .bind = (1u << 20), /* VIRGL_BIND_SHARED */
         };

         if (img->base.vk.usage & VK_IMAGE_USAGE_2_DEPTH_STENCIL_ATTACHMENT_BIT_KHR)
            alloc_priv.create.base.blob.info.bind |= 1u << 0;
         if (img->base.vk.usage & VK_IMAGE_USAGE_2_COLOR_ATTACHMENT_BIT_KHR)
            alloc_priv.create.base.blob.info.bind |= 1u << 1;
         if (img->base.vk.usage & VK_IMAGE_USAGE_2_SAMPLED_BIT_KHR)
            alloc_priv.create.base.blob.info.bind |= 1u << 3;
      }
   }

   struct wddm_bo wbo = {};
   NTSTATUS status = virtgpu_allocate_blob(gpu, &alloc_priv.create,
                                           alloc_priv_size, d3d_create,
                                           nt_shared, batch, &wbo);
   if (!NT_SUCCESS(status)) {
      vn_log(gpu->instance,
             "RESOURCE_CREATE_BLOB failed: type=%u, flags=%u, size=%zu, "
             "id=%" PRIu64 ", err=0x%lx",
             gpu->bo_blob_mem, blob_flags, size, mem_id, status);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }

   size_t real_size = alloc_priv.create.base.blob.size;

   /* There's a single underlying bo mapping shared by the initial alloc here
    * and the later import of the same. The mapping size has to be initialized
    * with the real size of the created blob resource, since the app can query
    * the exported native handle size for re-import.
    */
   const uint32_t mappable_and_shareable =
      VIRTIO_WDDM_BLOB_FLAG_MAPPABLE | VIRTIO_WDDM_BLOB_FLAG_SHAREABLE;
   if ((blob_flags & mappable_and_shareable) == mappable_and_shareable) {
      if (real_size < size) {
         wddm_destroy_bo(gpu->wddm, &wbo);
         vn_log(gpu->instance,
                "blob mem create failed: real_size(%zu) < size(%" PRIu64 ")",
                real_size, size);
         return VK_ERROR_INVALID_EXTERNAL_HANDLE;
      }
      size = real_size;
   }

   struct virtgpu_bo *bo = util_sparse_array_get(&gpu->bo_array, wbo.allocation);
   *bo = (struct virtgpu_bo){
      .base = {
         .refcount = VN_REFCOUNT_INIT(1),
         .res_id = alloc_priv.create.res_id,
         .mmap_size = size,
      },
      .bo = wbo,
      .blob_flags = blob_flags,
   };

   *out_bo = &bo->base;

   return VK_SUCCESS;
}

static VkResult
virtgpu_bo_create_from_handle(struct vn_renderer *renderer,
                              VkDeviceSize size,
                              bool is_kmt,
                              void *handle,
                              VkMemoryPropertyFlags flags,
                              const VkMemoryAllocateInfo *alloc_info,
                              struct vn_renderer_bo **out_bo)
{
   struct virtgpu *gpu = (struct virtgpu *)renderer;
   struct virtgpu_bo *bo = NULL;

   struct wddm_bo_open_info *open_info = NULL;
   const VIRTIO_WDDM_CreateAllocation *alloc_priv = NULL;
   struct wddm_bo wbo = {};

   mtx_lock(&gpu->win32_handle_import_mutex);

   NTSTATUS status;

   const VkD3DDDIOpenResourceMESA *d3d_open =
      vk_find_struct_const(alloc_info, D3DDDI_OPEN_RESOURCE_MESA);

   if (wddm_device_is_d3dddi(gpu->wddm)) {
      assert(d3d_open != NULL);

      wbo.resource.d3d = (uintptr_t)d3d_open->hRTResource;
      wbo.allocation = d3d_open->pOpenResource->pOpenAllocationInfo[0].hAllocation;

      const VIRTIO_WDDM_ResourceInfo *res_info = d3d_open->pResourceInfo;
      alloc_priv = &res_info->info;
   } else if (is_kmt) {
      status = wddm_bo_open(gpu->wddm, (uint32_t)(uintptr_t)handle, &open_info);
      if (!NT_SUCCESS(status)) {
         vn_log(gpu->instance, "failed to open resource: 0x%lx", status);
         goto fail;
      }
   } else {
      status = wddm_bo_open_nt_handle(gpu->wddm, (uintptr_t)handle, &open_info);
      if (!NT_SUCCESS(status)) {
         vn_log(gpu->instance, "failed to open resource from nt handle: 0x%lx",
                status);
         goto fail;
      }
   }

   if (open_info) {
      alloc_priv = open_info->alloc_priv;
      wbo = open_info->bo;
   }

   assert(alloc_priv);

   if (!wbo.allocation)
      goto fail;

   uint64_t paging_fence_value = 0;
   status = wddm_make_resident(gpu->wddm, &gpu->paging, &wbo, true,
                               &paging_fence_value);
   if (status == STATUS_PENDING) {
      status = wddm_wait_syncs_from_cpu(gpu->wddm, 1,
         &gpu->paging.paging_fence.handle, &paging_fence_value, false, 0);
   }
   if (!NT_SUCCESS(status)) {
      /* Not fatal; the allocation may still be usable */
      vn_log(gpu->instance,
             "failed to make opened resource resident: 0x%lx", status);
   }

   bo = util_sparse_array_get(&gpu->bo_array, wbo.allocation);

   /* Upon import, blob_flags is not passed to the kernel and is only for
    * internal use. Set it to what works best for us.
    * - blob mem: SHAREABLE + conditional MAPPABLE per VkMemoryPropertyFlags
    * - classic 3d: SHAREABLE only for export and to fail the map
    */
   VIRTIO_WDDM_BlobFlag blob_flags = VIRTIO_WDDM_BLOB_FLAG_SHAREABLE;
   size_t mmap_size = 0;
   if (alloc_priv->base.tag == VIRTIO_WDDM_ALLOCATE_BLOB_TAG) {
      /* must be VIRTIO_WDDM_BLOB_MEM_HOST3D */
      if (alloc_priv->base.blob.mem != gpu->bo_blob_mem) {
         vn_log(gpu->instance,
                "NT/KMT handle import failed: info.blob_mem(%u) != "
                "gpu->bo_blob_mem(%u)",
                alloc_priv->base.blob.mem, gpu->bo_blob_mem);
         goto fail;
      }

      blob_flags |= virtgpu_bo_blob_flags(gpu, flags, 0);

      if (blob_flags & VIRTIO_WDDM_BLOB_FLAG_MAPPABLE) {
         if (alloc_priv->base.blob.size < size) {
            /* If queried blob size is smaller than requested allocation size,
             * we drop the mappable flag to defer the mapping failure till the
             * app attempts to map the imported memory. */
            blob_flags &= ~VIRTIO_WDDM_BLOB_FLAG_MAPPABLE;
         } else {
            /* The app can do multiple imports with different sizes for
             * suballocation. On the initial import the mapping size has to be
             * initialized with the real size of the backing blob resource. */
            mmap_size = alloc_priv->base.blob.size;
         }
      }
   } else {
      assert(alloc_priv->base.tag == VIRTIO_WDDM_ALLOCATE_3D_TAG);
   }

   /* we check bo->bo.allocation instead of refcount because refcount might
    * only be memset to 0 and is not considered initialized in theory */
   if (bo->bo.allocation == wbo.allocation) {
      if (bo->base.mmap_size < mmap_size) {
         vn_log(gpu->instance,
                "NT/KMT handle import failed: bo->base.mmap_size(%zu) < "
                "mmap_size(%zu)",
                bo->base.mmap_size, mmap_size);
         goto fail;
      }
      if (blob_flags & ~bo->blob_flags) {
         vn_log(gpu->instance,
                "NT/KMT handle import failed: blob_flags(%u) & "
                "~bo->blob_flags(%u)",
                blob_flags, bo->blob_flags);
         goto fail;
      }

      /* we can't use vn_renderer_bo_ref as the refcount may drop to 0
       * temporarily before virtgpu_bo_destroy grabs the lock */
      vn_refcount_fetch_add_relaxed(&bo->base.refcount, 1);
   } else {
      *bo = (struct virtgpu_bo){
         .base = {
            .refcount = VN_REFCOUNT_INIT(1),
            .res_id = alloc_priv->res_id,
            .mmap_size = mmap_size,
         },
         .bo = wbo,
         .blob_flags = blob_flags,
         .external = true,
      };
   }

   if (open_info)
      free(open_info);

   mtx_unlock(&gpu->win32_handle_import_mutex);

   *out_bo = &bo->base;

   return VK_SUCCESS;

fail:
   if (open_info) {
      struct wddm_bo tmp = open_info->bo;
      free(open_info);
      wddm_destroy_bo(gpu->wddm, &tmp);
   }
   mtx_unlock(&gpu->win32_handle_import_mutex);
   return VK_ERROR_INVALID_EXTERNAL_HANDLE;
}

static void *
virtgpu_bo_export_handle(struct vn_renderer *renderer,
                         struct vn_renderer_bo *_bo,
                         bool is_kmt)
{
   struct virtgpu *gpu = (struct virtgpu *)renderer;
   struct virtgpu_bo *bo = (struct virtgpu_bo *)_bo;
   const bool shareable = bo->blob_flags & VIRTIO_WDDM_BLOB_FLAG_SHAREABLE;

   if (wddm_device_is_d3dddi(gpu->wddm)) {
      assert(is_kmt);
      /* Special case for D3D DDI */
      return (void *)(uintptr_t) bo->bo.allocation;
   }

   if (!shareable)
      return NULL;

   if (is_kmt)
      return (void *)(uintptr_t)bo->bo.resource.kmt.global;

   uintptr_t nt_handle = 0;
   NTSTATUS status = wddm_share_objects(gpu->wddm, SHARED_ALLOCATION_ALL_ACCESS,
                                        1, &bo->bo.resource.kmt.local,
                                        &nt_handle);
   if (!NT_SUCCESS(status)) {
      vn_log(gpu->instance, "failed to share bo: 0x%lx", status);
      return NULL;
   }
   return (void *)nt_handle;
}

static inline VkResult
virtgpu_bo_acquire(struct vn_renderer *renderer, struct vn_renderer_bo *bo_,
                   uint64_t key, uint32_t timeout)
{
   struct virtgpu *gpu = (struct virtgpu *)renderer;
   struct virtgpu_bo *bo = (struct virtgpu_bo *)bo_;

   assert(bo->bo.keyed_mutex != 0 && bo->bo.legacy_fence != 0);

   NTSTATUS status = wddm_acquire_keyed_mutex(gpu->wddm, &bo->bo, key, timeout);
   if (status == STATUS_TIMEOUT)
      return VK_TIMEOUT;
   if (!NT_SUCCESS(status)) {
      vn_log(gpu->instance, "failed to acquire keyed mutex: 0x%lx", status);
      return VK_ERROR_DEVICE_LOST;
   }

   status = wddm_submit_wait_syncs_to_hw_queue(gpu->wddm, &gpu->hw_queue,
      1, &bo->bo.legacy_fence, &bo->bo.fence_value);
   if (!NT_SUCCESS(status)) {
      vn_log(gpu->instance,
             "failed to submit wait for keyed mutex: 0x%lx", status);
      return VK_ERROR_DEVICE_LOST;
   }

   return VK_SUCCESS;
}

static inline VkResult
virtgpu_bo_release(struct vn_renderer *renderer, struct vn_renderer_bo *bo_,
                   uint64_t key)
{
   struct virtgpu *gpu = (struct virtgpu *)renderer;
   struct virtgpu_bo *bo = (struct virtgpu_bo *)bo_;

   assert(bo->bo.keyed_mutex != 0 && bo->bo.legacy_fence != 0);

   /* wddm_release_keyed_mutex bumps bo->fence_value internally */
   NTSTATUS status = wddm_release_keyed_mutex(gpu->wddm, &bo->bo, key);
   if (!NT_SUCCESS(status)) {
      vn_log(gpu->instance, "failed to release keyed mutex: 0x%lx", status);
      return VK_ERROR_DEVICE_LOST;
   }

   status = wddm_submit_signal_syncs_to_hw_queue(gpu->wddm, &gpu->hw_queue,
      1, &bo->bo.legacy_fence, &bo->bo.fence_value,
      /* rewind */ false, /* signal_at_submission */ false);
   if (!NT_SUCCESS(status)) {
      vn_log(gpu->instance,
             "failed to submit signal for keyed mutex: 0x%lx", status);
      return VK_ERROR_DEVICE_LOST;
   }

   return VK_SUCCESS;
}

static VkResult
virtgpu_bo_query_info(struct vn_renderer *renderer,
                      struct vn_renderer_bo *bo_,
                      VkImageDrmFormatModifierExplicitCreateInfoEXT *out_mod,
                      VkSubresourceLayout out_layouts[VN_MAX_PLANES])
{
   struct virtgpu *gpu = (struct virtgpu *)renderer;
   struct virtgpu_bo *bo = (struct virtgpu_bo *)bo_;

   VIRTIO_WDDM_ResourceInfo escape_priv = {
      .tag = VIRTIO_WDDM_ESCAPE_RESOURCE_INFO_TAG,
      .handle = bo->bo.allocation,
      .info = {
         .modifier = DRM_FORMAT_MOD_INVALID,
      },
   };

   NTSTATUS status =
      wddm_escape(gpu->wddm, NULL, &escape_priv, sizeof(escape_priv));
   if (!NT_SUCCESS(status)) {
      vn_log(gpu->instance, "Resource info query failed: 0x%lx", status);
      return VK_ERROR_UNKNOWN;
   }

   *out_mod = (VkImageDrmFormatModifierExplicitCreateInfoEXT){
      .sType =
         VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
      .drmFormatModifier = escape_priv.info.modifier,
      .drmFormatModifierPlaneCount = escape_priv.info.num_planes,
      .pPlaneLayouts = out_layouts,
   };

   for (size_t i = 0; i < escape_priv.info.num_planes; i++) {
      out_layouts[i] = (VkSubresourceLayout) {
         .offset = escape_priv.info.planes[i].offset,
         .rowPitch = escape_priv.info.planes[i].stride,
      };
   }

   return VK_SUCCESS;
}

static void
virtgpu_bo_invalidate(struct vn_renderer *renderer,
                      struct vn_renderer_bo *bo,
                      VkDeviceSize offset,
                      VkDeviceSize size)
{
   /* nop because kernel makes every mapping coherent */
}

static void
virtgpu_bo_flush(struct vn_renderer *renderer,
                 struct vn_renderer_bo *bo,
                 VkDeviceSize offset,
                 VkDeviceSize size)
{
   /* nop because kernel makes every mapping coherent */
}

static void *
virtgpu_bo_map(struct vn_renderer *renderer,
               struct vn_renderer_bo *_bo,
               void *placed_addr)
{
   assert(placed_addr == NULL);
   struct virtgpu *gpu = (struct virtgpu *)renderer;
   struct virtgpu_bo *bo = (struct virtgpu_bo *)_bo;
   const bool mappable = bo->blob_flags & VIRTIO_WDDM_BLOB_FLAG_MAPPABLE;

   /* not thread-safe but is fine */
   if (!bo->base.mmap_ptr && mappable) {
      NTSTATUS status = virtgpu_blob_map(gpu, bo->bo.allocation,
                                         &bo->base.mmap_ptr);
      if (!NT_SUCCESS(status)) {
         vn_log(gpu->instance, "failed to map blob resource: 0x%lx", status);
      }
   }

   return bo->base.mmap_ptr;
}

static bool
virtgpu_bo_destroy(struct vn_renderer *renderer, struct vn_renderer_bo *_bo)
{
   struct virtgpu *gpu = (struct virtgpu *)renderer;
   struct virtgpu_bo *bo = (struct virtgpu_bo *)_bo;

   mtx_lock(&gpu->win32_handle_import_mutex);

   /* Check the refcount again after the import lock is grabbed.  Yes, we use
    * the double-checked locking anti-pattern. bo->bo.allocation can be zero if
    * another thread has imported and unref to destroy the bo first before the
    * bo_destroy wakes up on this thread.
    */
   if (vn_refcount_is_valid(&bo->base.refcount) || !bo->bo.allocation) {
      mtx_unlock(&gpu->win32_handle_import_mutex);
      return false;
   }

   if (bo->base.mmap_ptr) {
      virtgpu_blob_unmap(gpu, bo->bo.allocation, bo->base.mmap_ptr);
      bo->base.mmap_ptr = NULL;
   }

   struct wddm_bo wbo = bo->bo;

   /* memset the bo to 0 to indicate that the bo is invalid. Must be set
    * before closing kmt handle. Otherwise the same kmt handle can be reused
    * by another newly created bo and unexpectedly gotten zero'ed out the
    * tracked kmt handle.
    */
   memset(bo, 0, sizeof(*bo));

   if (!bo->external) {
      wddm_destroy_bo(gpu->wddm, &wbo);
   }

   mtx_unlock(&gpu->win32_handle_import_mutex);

   return true;
}

static void
virtgpu_shmem_destroy_now(struct vn_renderer *renderer,
                          struct vn_renderer_shmem *_shmem)
{
   struct virtgpu *gpu = (struct virtgpu *)renderer;
   struct virtgpu_shmem *shmem = (struct virtgpu_shmem *)_shmem;

   virtgpu_blob_unmap(gpu, shmem->bo.allocation, shmem->base.mmap_ptr);
   wddm_destroy_bo(gpu->wddm, &shmem->bo);
}

static void
virtgpu_shmem_destroy(struct vn_renderer *renderer,
                      struct vn_renderer_shmem *shmem)
{
   struct virtgpu *gpu = (struct virtgpu *)renderer;

   if (vn_renderer_shmem_cache_add(&gpu->shmem_cache, shmem))
      return;

   virtgpu_shmem_destroy_now(&gpu->base, shmem);
}

static struct vn_renderer_shmem *
virtgpu_shmem_create(struct vn_renderer *renderer, size_t size)
{
   struct virtgpu *gpu = (struct virtgpu *)renderer;

   struct vn_renderer_shmem *cached_shmem =
      vn_renderer_shmem_cache_get(&gpu->shmem_cache, size);
   if (cached_shmem) {
      cached_shmem->refcount = VN_REFCOUNT_INIT(1);
      return cached_shmem;
   }

   VIRTIO_WDDM_CreateAllocation alloc_priv = {
      .base.blob = {
         .tag = VIRTIO_WDDM_ALLOCATE_BLOB_TAG,
         .id = 0,
         .mem = gpu->shmem_blob_mem,
         .flags = VIRTIO_WDDM_BLOB_FLAG_MAPPABLE,
         .size = align64(size, 4096),
      },
      .modifier = DRM_FORMAT_MOD_INVALID,
   };

   struct wddm_bo wbo = {};
   NTSTATUS status = virtgpu_allocate_blob(gpu, &alloc_priv,
                                           sizeof(alloc_priv),
                                           NULL /* d3d_create */,
                                           false /* nt_shared */,
                                           NULL /* batch */,
                                           &wbo);
   if (!NT_SUCCESS(status))
      return NULL;

   void *ptr = NULL;
   status = virtgpu_blob_map(gpu, wbo.allocation, &ptr);
   if (!NT_SUCCESS(status)) {
      wddm_destroy_bo(gpu->wddm, &wbo);
      vn_log(gpu->instance, "failed to map blob resource: 0x%lx", status);
      return NULL;
   }

   struct virtgpu_shmem *shmem =
      util_sparse_array_get(&gpu->shmem_array, wbo.allocation);
   *shmem = (struct virtgpu_shmem){
      .base = {
         .refcount = VN_REFCOUNT_INIT(1),
         .res_id = alloc_priv.res_id,
         .mmap_size = alloc_priv.base.blob.size,
         .mmap_ptr = ptr,
      },
      .bo = wbo,
   };

   return &shmem->base;
}

static VkResult
sync_wait(HANDLE event, int timeout)
{
   int status = WaitForSingleObject(event, timeout);
   switch (status) {
   case WAIT_OBJECT_0:
      return VK_SUCCESS;
   case WAIT_TIMEOUT:
      return VK_TIMEOUT;
   default:
      vn_log(NULL, "failed to wait for async event: 0x%x", status);
      return VK_ERROR_DEVICE_LOST;
   }
}

static VkResult
virtgpu_wait(struct vn_renderer *renderer,
             const struct vn_renderer_wait *wait)
{
   struct virtgpu *gpu = (struct virtgpu *)renderer;
   const int timeout = vn_timeout_to_poll_timeout(wait->timeout);
   HANDLE async_event = NULL;

   if (timeout == -1) {
      async_event = CreateEventA(NULL, true, false, NULL);
      if (!async_event)
         return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   VkResult res = VK_SUCCESS;
   STACK_ARRAY(uint32_t, sync_objects, wait->sync_count);
   if (!sync_objects)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   for (size_t i = 0; i < wait->sync_count; i++) {
      struct virtgpu_sync *sync = (struct virtgpu_sync *)wait->syncs[i];
      sync_objects[i] = sync->sync.handle;
   }

   NTSTATUS status = wddm_wait_syncs_from_cpu(gpu->wddm, wait->sync_count,
      sync_objects, wait->sync_values, wait->wait_any, (uintptr_t)async_event);
   if (!NT_SUCCESS(status)) {
      vn_log(gpu->instance, "failed to wait for monitored fence: 0x%lx",
             status);
      res = VK_ERROR_DEVICE_LOST;
      goto end;
   }

   if (async_event)
      res = sync_wait(async_event, timeout);

end:
   STACK_ARRAY_FINISH(sync_objects);
   if (async_event)
      CloseHandle(async_event);
   return res;
}

static VkResult
virtgpu_submit_batch(struct virtgpu *gpu,
                     struct wddm_hw_queue *hw_queue,
                     const struct vn_renderer_submit_batch *batch,
                     bool syncobj_wait)
{
   VkResult ret = VK_SUCCESS;
   NTSTATUS status = STATUS_SUCCESS;

   /* The submission is copied into a fixed buffer below; an assert does not
    * stop a release build from overrunning it. */
   if (batch->cs_size > MAX_COMMAND_SIZE) {
      vn_log(gpu->instance, "command of %zu bytes is larger than %u",
             (size_t)batch->cs_size, (unsigned)MAX_COMMAND_SIZE);
      return VK_ERROR_DEVICE_LOST;
   }

   STACK_ARRAY(uint32_t, sync_objects, batch->sync_count);
   STACK_ARRAY(uint32_t, written_primaries, batch->bo_count);
   if (!written_primaries || !sync_objects) {
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   for (uint32_t i = 0; i < batch->sync_count; i++) {
      assert(batch->sync_values[i] != 0);
      struct virtgpu_sync *sync = (struct virtgpu_sync *)batch->syncs[i];
      sync_objects[i] = sync->sync.handle;
   }

   for (uint32_t i = 0; i < batch->bo_count; i++) {
      struct virtgpu_bo *bo = (struct virtgpu_bo *)batch->bos[i];
      written_primaries[i] = bo->bo.allocation;
   }

   if (syncobj_wait && batch->sync_count > 0) {
      status = wddm_submit_wait_syncs_to_hw_queue(gpu->wddm, hw_queue,
         batch->sync_count, sync_objects, batch->sync_values);
      if (!NT_SUCCESS(status)) {
         vn_log(gpu->instance, "failed to wait: 0x%lx", status);
         ret = VK_ERROR_DEVICE_LOST;
         goto end;
      }
   }

   assert(batch->cs_size <= MAX_COMMAND_SIZE);

   /* dxgkrnl will ignore zero-sized submissions and break KMD assumptions */
   if (batch->cs_size > 0) {
      struct {
         VIRTIO_WDDM_SubmitCommand submit;
         VIRTIO_WDDM_CommandHeader hdr;
         uint8_t command[MAX_COMMAND_SIZE];
      } submit_priv;

      submit_priv.submit.tag = VIRTIO_WDDM_SUBMIT_COMMAND_VIRTUAL_TAG;
      submit_priv.hdr.id = VIRTIO_WDDM_COMMAND_ID_SUBMIT;
      submit_priv.hdr.flags = VIRTIO_WDDM_COMMAND_FLAG_RING_IDX;
      submit_priv.hdr.ring = batch->ring_idx;
      submit_priv.hdr.size = batch->cs_size;

      memcpy(submit_priv.command, batch->cs_data, batch->cs_size);

      const size_t submit_priv_size =
         sizeof(submit_priv.submit) + sizeof(submit_priv.hdr) + batch->cs_size;
      status = wddm_submit_command_to_hw_queue(gpu->wddm, hw_queue,
         ++gpu->hw_queue_progress_value, 0, batch->cs_size,
         &submit_priv, submit_priv_size, batch->bo_count, written_primaries);
      if (!NT_SUCCESS(status)) {
         vn_log(gpu->instance, "failed to submit command: 0x%lx", status);
         ret = VK_ERROR_DEVICE_LOST;
         goto end;
      }
   }

   if (!syncobj_wait && batch->sync_count > 0) {
      /* TODO: handle more syncs */
      assert(batch->sync_count <= 32);
      status = wddm_submit_signal_syncs_to_hw_queue(gpu->wddm, hw_queue,
         batch->sync_count, sync_objects, batch->sync_values,
         /* rewind */ false, /* signal_at_submission */ false);
      if (!NT_SUCCESS(status)) {
         vn_log(gpu->instance, "failed to signal: 0x%lx", status);
         ret = VK_ERROR_DEVICE_LOST;
         goto end;
      }
   }

end:
   STACK_ARRAY_FINISH(sync_objects);
   STACK_ARRAY_FINISH(written_primaries);
   return ret;
}

static VkResult
virtgpu_submit(struct vn_renderer *renderer,
               const struct vn_renderer_submit_batch *batch)
{
   struct virtgpu *gpu = (struct virtgpu *)renderer;
   VkResult ret = VK_SUCCESS;

   mtx_lock(&gpu->hwq_submit_lock);
   ret = virtgpu_submit_batch(gpu, &gpu->hw_queue, batch, false);
   mtx_unlock(&gpu->hwq_submit_lock);

   return ret;
}

static VkResult
virtgpu_get_device_state(struct vn_renderer *renderer)
{
   struct virtgpu *gpu = (struct virtgpu *)renderer;

   NTSTATUS status = wddm_get_device_state(gpu->wddm);
   switch (status) {
   case STATUS_SUCCESS:
      return VK_SUCCESS;
   case STATUS_DEVICE_REMOVED:
      return VK_ERROR_DEVICE_LOST;
   default:
      vn_log(gpu->instance, "Unexpected device state: 0x%08lx", status);
      return VK_ERROR_DEVICE_LOST;
   }
}

static void
virtgpu_init_shmem_blob_mem(ASSERTED struct virtgpu *gpu)
{
   /* VIRTIO_WDDM_BLOB_MEM_GUEST allocates from the guest system memory. They
    * are logically contiguous in the guest but are sglists (iovecs) in the
    * host. That makes them slower to process in the host. With host process
    * isolation, it also becomes impossible for the host to access sglists
    * directly.
    *
    * The easiest way is to reuse VIRTIO_WDDM_BLOB_MEM_HOST3D. That is, when
    * the renderer sees a request to export a blob where
    *
    *  - blob_mem is VIRTIO_WDDM_BLOB_MEM_HOST3D
    *  - blob_flags is VIRTIO_WDDM_BLOB_FLAG_MAPPABLE
    *  - blob_id is 0
    *
    * it allocates a host shmem.
    *
    * supports_blob_id_0 has been enforced by mandated render server config. */
   assert(gpu->capset.data.supports_blob_id_0);
   gpu->shmem_blob_mem = VIRTIO_WDDM_BLOB_MEM_HOST3D;
}

static VkResult
virtgpu_init_context(struct virtgpu *gpu)
{
   assert(!gpu->capset.version);

   VIRTIO_WDDM_ContextInit ctx_init = {
      .tag = VIRTIO_WDDM_ESCAPE_CONTEXT_INIT_TAG,
      .capset_id = gpu->capset.id,
      .num_rings = 64,
      .debug_name = "venus-win32",
   };

   char full_path[MAX_PATH] = {};
   GetModuleFileNameA(NULL, full_path, sizeof(full_path) - 1);
   char *proc = strrchr(full_path, '\\');
   if (proc != NULL)
      proc++;

   snprintf((char *)ctx_init.debug_name, sizeof(ctx_init.debug_name),
            "venus-win32-%lu-%s-%p",
            GetCurrentProcessId(), proc,
            (void *)wddm_device_get_device_handle(gpu->wddm));

   NTSTATUS status = wddm_escape(gpu->wddm, NULL, &ctx_init, sizeof(ctx_init));
   if (!NT_SUCCESS(status)) {
      if (VN_DEBUG(INIT))
         vn_log(gpu->instance, "failed to create virtio context: 0x%lx", status);
      return VK_ERROR_INITIALIZATION_FAILED;
   }

   status = wddm_create_context_virtual(gpu->wddm, gpu->graphics_engine,
      /* hw queue */ true, /* synchronization only */ false, &gpu->ctx);
   if (!NT_SUCCESS(status)) {
      if (VN_DEBUG(INIT))
         vn_log(gpu->instance, "failed to create hw context: 0x%lx", status);
      return VK_ERROR_INITIALIZATION_FAILED;
   }

   /* Without the GPU timeout: the scheduler declares the node of the hardware
    * queues hung when it has pending submissions and none, of any process,
    * completes for two seconds, and a batch is done when the host's GPU is.
    * Without it the scheduler asks the kernel driver whether the engine is
    * responsive instead. */
   status = wddm_create_hw_queue(gpu->wddm, &gpu->ctx, true, &gpu->hw_queue);
   if (!NT_SUCCESS(status)) {
      if (VN_DEBUG(INIT))
         vn_log(gpu->instance, "failed to create hw queue: 0x%lx", status);
      return VK_ERROR_INITIALIZATION_FAILED;
   }
   if (VN_DEBUG(INIT))
      vn_log(gpu->instance, "created hw queue: 0x%x", gpu->hw_queue.kmt);

   status = wddm_create_paging_queue(gpu->wddm, &gpu->paging);
   if (!NT_SUCCESS(status)) {
      if (VN_DEBUG(INIT))
         vn_log(gpu->instance, "failed to create paging queue: 0x%lx", status);
      return VK_ERROR_INITIALIZATION_FAILED;
   }

   return VK_SUCCESS;
}

static NTSTATUS
get_caps(struct virtgpu *gpu)
{
   struct {
      VIRTIO_WDDM_Capset capset;
      uint8_t caps[sizeof(gpu->capset.data)];
   } caps = {};

   caps.capset = (VIRTIO_WDDM_Capset){
      .tag = VIRTIO_WDDM_ESCAPE_CAPSET_TAG,
      .capset_id = gpu->capset.id,
      .version = gpu->capset.version,
   };

   NTSTATUS status = wddm_escape(gpu->wddm, NULL, &caps, sizeof(caps));
   if (!NT_SUCCESS(status))
      return status;
   memcpy(&gpu->capset.data, caps.caps, sizeof(gpu->capset.data));

   return status;
}

static VkResult
virtgpu_init_capset(struct virtgpu *gpu)
{
   gpu->capset.id = VIRTIO_WDDM_CAPSET_ID_VENUS;
   gpu->capset.version = 0;

   NTSTATUS status = get_caps(gpu);
   if (!NT_SUCCESS(status)) {
      if (VN_DEBUG(INIT))
         vn_log(gpu->instance, "failed to get venus v%d capset: 0x%lx",
                gpu->capset.version, status);
      return VK_ERROR_INITIALIZATION_FAILED;
   }

   if (gpu->capset.data.wire_format_version == 0) {
      if (VN_DEBUG(INIT))
         vn_log(gpu->instance, "Unsupported wire format version %u",
                gpu->capset.data.wire_format_version);
      return VK_ERROR_INITIALIZATION_FAILED;
   }

   return VK_SUCCESS;
}

static VkResult
virtgpu_init_params(struct virtgpu *gpu)
{
   VIRTIO_WDDM_AdapterInfo info = { 0 };

   NTSTATUS status =
      wddm_query_adapter_info(gpu->wddm, &info, sizeof(info));
   if (!NT_SUCCESS(status)) {
      if (VN_DEBUG(INIT))
         vn_log(gpu->instance,
                "failed to get adapter info from kernel: 0x%lx", status);
      return VK_ERROR_INITIALIZATION_FAILED;
   }

   assert(info.capset_mask & VIRTIO_WDDM_CAPSET_MASK_VENUS);

   /* Don't care for guest VRAM since this driver is mainly developed for QEMU,
    * but whoever needs it may feel free to implement this
    */
   gpu->bo_blob_mem = VIRTIO_WDDM_BLOB_MEM_HOST3D;

   gpu->max_timeline_count = VIRTIO_WDDM_TIMELINE_COUNT;

   gpu->graphics_engine = info.graphics.start;

   status = wddm_query_adapter_address(gpu->wddm, &gpu->pci_bus_info);
   if (!NT_SUCCESS(status)) {
      if (VN_DEBUG(INIT))
         vn_log(gpu->instance, "failed to get device pci info from kernel");
      return VK_ERROR_INITIALIZATION_FAILED;
   }

   return VK_SUCCESS;
}

static VkResult
virtgpu_open(struct virtgpu *gpu)
{
   const VkD3DDDICallbacksMESA *callbacks = gpu->instance->base.vk.d3dddi;
   if (callbacks != NULL) {
      assert(callbacks->sType == VK_STRUCTURE_TYPE_D3DDDI_CALLBACKS_MESA);
      gpu->wddm = wddm_open_device_d3dddi(callbacks);
      return gpu->wddm ? VK_SUCCESS :VK_ERROR_INITIALIZATION_FAILED;
   }

   gpu->wddm = wddm_open_device_by_pci_id(VIRTGPU_PCI_VENDOR_ID,
                                          VIRTGPU_PCI_DEVICE_ID);
   if (gpu->wddm == NULL) {
      if (VN_DEBUG(INIT))
         vn_log(gpu->instance, "no virtio-gpu adapter found");
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }

   VIRTIO_WDDM_AdapterInfo adapter_info = { 0 };
   NTSTATUS status = wddm_query_adapter_info(gpu->wddm, &adapter_info,
                                             sizeof(adapter_info));
   if (!NT_SUCCESS(status)) {
      if (VN_DEBUG(INIT))
         vn_log(gpu->instance, "failed to query adapter info: 0x%lx", status);
      wddm_close_device(gpu->wddm);
      gpu->wddm = NULL;
      return VK_ERROR_INITIALIZATION_FAILED;
   }

   if ((adapter_info.capset_mask & VIRTIO_WDDM_CAPSET_MASK_VENUS) == 0) {
      if (VN_DEBUG(INIT))
         vn_log(gpu->instance, "virtio-gpu adapter does not support Venus");
      wddm_close_device(gpu->wddm);
      gpu->wddm = NULL;
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }

   return VK_SUCCESS;
}

static void
virtgpu_init_renderer_info(struct virtgpu *gpu)
{
   struct vn_renderer_info *info = &gpu->base.info;

   info->pci.vendor_id = VIRTGPU_PCI_VENDOR_ID;
   info->pci.device_id = VIRTGPU_PCI_DEVICE_ID;

   info->pci.has_bus_info = true;
   info->pci.props = (VkPhysicalDevicePCIBusInfoPropertiesEXT){
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT,
      .pciDomain = gpu->pci_bus_info.domain,
      .pciBus = gpu->pci_bus_info.bus,
      .pciDevice = gpu->pci_bus_info.dev,
      .pciFunction = gpu->pci_bus_info.func,
   };

   info->has_dma_buf_import = true;
   info->has_external_sync = true;
   info->has_timeline_sync = !VN_PERF(NO_TIMELINE_SYNC);
   info->has_implicit_fencing = false;

   const struct virgl_renderer_capset_venus *capset = &gpu->capset.data;
   info->wire_format_version = capset->wire_format_version;
   info->vk_xml_version = capset->vk_xml_version;
   info->vk_ext_command_serialization_spec_version =
      capset->vk_ext_command_serialization_spec_version;
   info->vk_mesa_venus_protocol_spec_version =
      capset->vk_mesa_venus_protocol_spec_version;
   assert(capset->supports_blob_id_0);

   /* ensure vk_extension_mask is large enough to hold all capset masks */
   STATIC_ASSERT(sizeof(info->vk_extension_mask) >=
                 sizeof(capset->vk_extension_mask1));
   memcpy(info->vk_extension_mask, capset->vk_extension_mask1,
          sizeof(capset->vk_extension_mask1));

   assert(capset->allow_vk_wait_syncs);

   assert(capset->supports_multiple_timelines);
   info->max_timeline_count = gpu->max_timeline_count;

   info->has_guest_vram = false;


   if (wddm_device_is_d3dddi(gpu->wddm)) {
       /* D3D runtime will insert waits for IDXGIKeyedMutex_AcquireSync or
       * ID3D11DeviceContext4_Wait, so we need to roundtrip */
      info->needs_implicit_queue_sync = true;
      info->has_keyed_mutex = false;
   } else {
      info->needs_implicit_queue_sync = false;
      info->has_keyed_mutex = true;
   }

   struct wddm_luid luid = wddm_device_get_luid(gpu->wddm);
   STATIC_ASSERT(sizeof(luid) == VK_LUID_SIZE);

   info->id.has_luid = true;
   info->id.node_mask = 1; /* TODO: D3D12 interop */
   memcpy(info->id.luid, &luid, VK_LUID_SIZE);
}

static void
virtgpu_destroy(struct vn_renderer *renderer,
                const VkAllocationCallbacks *alloc)
{
   struct virtgpu *gpu = (struct virtgpu *)renderer;

   vn_renderer_shmem_cache_fini(&gpu->shmem_cache);
   mtx_destroy(&gpu->hwq_submit_lock);
   mtx_destroy(&gpu->win32_handle_import_mutex);

   if (gpu->wddm) {
      if (gpu->hw_queue.kmt || gpu->hw_queue.d3d)
         wddm_destroy_hw_queue(gpu->wddm, &gpu->ctx, &gpu->hw_queue);
      if (gpu->ctx.kmt || gpu->ctx.d3d)
         wddm_destroy_context_virtual(gpu->wddm, &gpu->ctx);
      if (gpu->paging.handle)
         wddm_destroy_paging_queue(gpu->wddm, &gpu->paging);
      wddm_close_device(gpu->wddm);
   }

   util_sparse_array_finish(&gpu->shmem_array);
   util_sparse_array_finish(&gpu->bo_array);

   vk_free(alloc, gpu);
}

static VkResult
virtgpu_init(struct virtgpu *gpu)
{
   util_sparse_array_init(&gpu->shmem_array, sizeof(struct virtgpu_shmem),
                          1024);
   util_sparse_array_init(&gpu->bo_array, sizeof(struct virtgpu_bo), 1024);

   mtx_init(&gpu->hwq_submit_lock, mtx_plain);
   mtx_init(&gpu->win32_handle_import_mutex, mtx_plain);

   VkResult result = virtgpu_open(gpu);
   if (result == VK_SUCCESS)
      result = virtgpu_init_params(gpu);
   if (result == VK_SUCCESS)
      result = virtgpu_init_capset(gpu);
   if (result == VK_SUCCESS)
      result = virtgpu_init_context(gpu);
   if (result != VK_SUCCESS)
      return result;

   virtgpu_init_shmem_blob_mem(gpu);

   vn_renderer_shmem_cache_init(&gpu->shmem_cache, &gpu->base,
                                virtgpu_shmem_destroy_now);

   virtgpu_init_renderer_info(gpu);

   gpu->base.ops.destroy = virtgpu_destroy;
   gpu->base.ops.submit = virtgpu_submit;
   gpu->base.ops.wait = virtgpu_wait;
   gpu->base.ops.get_device_state = virtgpu_get_device_state;

   gpu->base.shmem_ops.create = virtgpu_shmem_create;
   gpu->base.shmem_ops.destroy = virtgpu_shmem_destroy;

   gpu->base.bo_ops.create_from_device_memory =
      virtgpu_bo_create_from_device_memory;
   gpu->base.bo_ops.create_from_handle = virtgpu_bo_create_from_handle;
   gpu->base.bo_ops.acquire = virtgpu_bo_acquire;
   gpu->base.bo_ops.release = virtgpu_bo_release;
   gpu->base.bo_ops.query_info = virtgpu_bo_query_info;
   gpu->base.bo_ops.export_handle = virtgpu_bo_export_handle;
   gpu->base.bo_ops.destroy = virtgpu_bo_destroy;
   gpu->base.bo_ops.export_sync_file =
      vn_renderer_bo_export_sync_file_internal;
   gpu->base.bo_ops.map = virtgpu_bo_map;
   gpu->base.bo_ops.flush = virtgpu_bo_flush;
   gpu->base.bo_ops.invalidate = virtgpu_bo_invalidate;

   gpu->base.sync_ops.create = virtgpu_sync_create;
   gpu->base.sync_ops.destroy = virtgpu_sync_destroy;
   gpu->base.sync_ops.export_handle = virtgpu_sync_export_handle;
   gpu->base.sync_ops.reset = virtgpu_sync_reset;
   gpu->base.sync_ops.read = virtgpu_sync_read;
   gpu->base.sync_ops.write = virtgpu_sync_write;
   return VK_SUCCESS;
}

VkResult
vn_renderer_create_virtgpu_win32(struct vn_instance *instance,
                                 const VkAllocationCallbacks *alloc,
                                 struct vn_renderer **renderer)
{
   struct virtgpu *gpu = vk_zalloc(alloc, sizeof(*gpu), VN_DEFAULT_ALIGN,
                                   VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
   if (!gpu)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   gpu->instance = instance;

   VkResult result = virtgpu_init(gpu);
   if (result != VK_SUCCESS) {
      virtgpu_destroy(&gpu->base, alloc);
      return result;
   }

   *renderer = &gpu->base;

   return VK_SUCCESS;
}
