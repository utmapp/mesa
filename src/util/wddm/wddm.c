/*
 * Copyright 2026 anonymix007
 * SPDX-License-Identifier: MIT
 */

#include <windows.h>

#include <winddk_compat.h>
#include <d3d10umddi.h>
#include <d3dkmthk.h>
#include <d3dukmdt.h>
#include <dxgiddi.h>
#include <winnt.h>
#include <winternl.h>
#include <ntstatus.h>

#include <stdlib.h>
#include <string.h>

#include "util/log.h"
#include "util/u_math.h"

#include "vulkan/util/vk_internal_d3dddi_ext.h"

#include "wddm.h"

static_assert(sizeof(D3DKMT_HANDLE) == sizeof(uint32_t), "kmt handle size");

#define D3DKMT_FUNCTIONS                                                                                                   \
   X(ENUMADAPTERS3,                       enum_adapters3,                           "EnumAdapters3")                       \
   X(QUERYADAPTERINFO,                    query_adapter_info,                       "QueryAdapterInfo")                    \
   X(ESCAPE,                              escape,                                   "Escape")                              \
   X(RENDER,                              render,                                   "Render")                              \
   X(SUBMITCOMMAND,                       submit_command,                           "SubmitCommand")                       \
   X(MAKERESIDENT,                        make_resident,                            "MakeResident")                        \
   X(MAPGPUVIRTUALADDRESS,                map_gpu_virtual_address,                  "MapGpuVirtualAddress")                \
   X(CREATESYNCHRONIZATIONOBJECT2,        create_synchronization_object2,           "CreateSynchronizationObject2")        \
   X(SIGNALSYNCHRONIZATIONOBJECT2,        signal_synchronization_object2,           "SignalSynchronizationObject2")        \
   X(DESTROYSYNCHRONIZATIONOBJECT,        destroy_synchronization_object2,          "DestroySynchronizationObject")        \
   X(OPENSYNCOBJECTFROMNTHANDLE2,         open_sync_object_from_nt_handle2,         "OpenSyncObjectFromNtHandle2")         \
   X(WAITFORSYNCHRONIZATIONOBJECTFROMGPU, wait_for_synchronization_object_from_gpu, "WaitForSynchronizationObjectFromGpu") \
   X(SIGNALSYNCHRONIZATIONOBJECTFROMGPU2, signal_synchronization_object_from_gpu2,  "SignalSynchronizationObjectFromGpu2") \
   X(WAITFORSYNCHRONIZATIONOBJECTFROMCPU, wait_for_synchronization_object_from_cpu, "WaitForSynchronizationObjectFromCpu") \
   X(SIGNALSYNCHRONIZATIONOBJECTFROMCPU,  signal_synchronization_object_from_cpu,   "SignalSynchronizationObjectFromCpu")  \
   X(CREATEPAGINGQUEUE,                   create_paging_queue,                      "CreatePagingQueue")                   \
   X(DESTROYPAGINGQUEUE,                  destroy_paging_queue,                     "DestroyPagingQueue")                  \
   X(CREATECONTEXTVIRTUAL,                create_context_virtual,                   "CreateContextVirtual")                \
   X(DESTROYCONTEXT,                      destroy_context,                          "DestroyContext")                      \
   X(CREATEHWQUEUE,                       create_hw_queue,                          "CreateHwQueue")                       \
   X(DESTROYHWQUEUE,                      destroy_hw_queue,                         "DestroyHwQueue")                      \
   X(SUBMITCOMMANDTOHWQUEUE,              submit_command_to_hw_queue,               "SubmitCommandToHwQueue")              \
   X(SUBMITSIGNALSYNCOBJECTSTOHWQUEUE,    submit_signal_sync_objects_to_hw_queue,   "SubmitSignalSyncObjectsToHwQueue")    \
   X(SUBMITWAITFORSYNCOBJECTSTOHWQUEUE,   submit_wait_for_sync_objects_to_hw_queue, "SubmitWaitForSyncObjectsToHwQueue")   \
   X(SUBMITPRESENTTOHWQUEUE,              submit_present_to_hw_queue,               "SubmitPresentToHwQueue")              \
   X(CREATEALLOCATION,                    create_allocation,                        "CreateAllocation")                    \
   X(DESTROYALLOCATION,                   destroy_allocation,                       "DestroyAllocation")                   \
   X(LOCK,                                lock,                                     "Lock")                                \
   X(UNLOCK,                              unlock,                                   "Unlock")                              \
   X(QUERYRESOURCEINFO,                   query_resource_info,                      "QueryResourceInfo")                   \
   X(QUERYRESOURCEINFOFROMNTHANDLE,       query_resource_info_from_nt_handle,       "QueryResourceInfoFromNtHandle")       \
   X(ACQUIREKEYEDMUTEX,                   acquire_keyed_mutex,                      "AcquireKeyedMutex")                   \
   X(RELEASEKEYEDMUTEX,                   release_keyed_mutex,                      "ReleaseKeyedMutex")                   \
   X(OPENRESOURCE,                        open_resource,                            "OpenResource")                        \
   X(OPENRESOURCEFROMNTHANDLE,            open_resource_from_nt_handle,             "OpenResourceFromNtHandle")            \
   X(SHAREOBJECTS,                        share_objects,                            "ShareObjects")                        \
   X(CREATEDEVICE,                        create_device,                            "CreateDevice")                        \
   X(GETDEVICESTATE,                      get_device_state,                         "GetDeviceState")                      \
   X(DESTROYDEVICE,                       destroy_device,                           "DestroyDevice")                       \
   X(OPENADAPTERFROMLUID,                 open_adapter_from_luid,                   "OpenAdapterFromLuid")                 \
   X(CLOSEADAPTER,                        close_adapter,                            "CloseAdapter")

struct wddm_device {
    VkD3DDDICallbacksMESA *d3dddi;
    struct wddm_d3dddi_hooks hooks;
    struct {
        D3DKMT_HANDLE adapter;
        D3DKMT_HANDLE device;

        LUID luid;
        HINSTANCE gdi32;
        struct {
#define X(type, name, fun) PFND3DKMT_##type name;
            D3DKMT_FUNCTIONS
#undef X
        } cb;
    } d3dkmt;
};

static inline NTSTATUS
hr_to_nt(HRESULT hr)
{
   switch (hr) {
   case S_OK:
      return STATUS_SUCCESS;
   case E_OUTOFMEMORY:
      return STATUS_NO_MEMORY;
   case E_INVALIDARG:
      return STATUS_INVALID_PARAMETER;
   case E_PENDING:
      return STATUS_PENDING;
   case E_NOTIMPL:
      return STATUS_NOT_SUPPORTED;
   case DXGI_ERROR_DEVICE_REMOVED:
   case DXGI_ERROR_DEVICE_HUNG:
   case DXGI_ERROR_DEVICE_RESET:
   case D3DDDIERR_DEVICEREMOVED:
      return STATUS_DEVICE_REMOVED;
   default:
      /* HRESULT_FROM_NT, of a success status too: STATUS_PENDING and
       * STATUS_TIMEOUT pass SUCCEEDED, but are not STATUS_SUCCESS. */
      if (hr & FACILITY_NT_BIT)
         return (NTSTATUS)(hr & ~FACILITY_NT_BIT);
      if (SUCCEEDED(hr))
         return STATUS_SUCCESS;
      mesa_loge("Unknown HRESULT: %lx", hr);
      return STATUS_INVALID_PARAMETER;
   }
}

static bool
load_d3dkmt(struct wddm_device *device)
{
   device->d3dkmt.gdi32 = LoadLibraryA("GDI32.dll");
   if (!device->d3dkmt.gdi32)
      return false;

#define X(type, name, fun) \
   device->d3dkmt.cb.name = (PFND3DKMT_##type)GetProcAddress(device->d3dkmt.gdi32, "D3DKMT" fun);

   D3DKMT_FUNCTIONS
#undef X

   /* TODO: allow some functions to be optional */
#define X(type, name, fun)                   \
   if (device->d3dkmt.cb.name == NULL) {     \
      mesa_logd("D3DKMT" fun " is missing"); \
      FreeLibrary(device->d3dkmt.gdi32);     \
      return false;                          \
   }

   D3DKMT_FUNCTIONS
#undef X

   return true;
}

struct wddm_device *
wddm_open_device_by_luid(const struct wddm_luid *luid)
{
   struct wddm_device *device = calloc(sizeof(*device), 1);
   if (!device)
      return NULL;

   if (!load_d3dkmt(device)) {
      free(device);
      return NULL;
   }

   D3DKMT_OPENADAPTERFROMLUID open_adapter = {
      .AdapterLuid = {
         .LowPart = luid->low,
         .HighPart = luid->high,
      },
   };
   NTSTATUS status = device->d3dkmt.cb.open_adapter_from_luid(&open_adapter);
   if (!NT_SUCCESS(status)) {
      FreeLibrary(device->d3dkmt.gdi32);
      free(device);
      return NULL;
   }

   device->d3dkmt.adapter = open_adapter.hAdapter;
   device->d3dkmt.luid = open_adapter.AdapterLuid;

   D3DKMT_CREATEDEVICE create_device = {
      .hAdapter = device->d3dkmt.adapter,
   };
   status = device->d3dkmt.cb.create_device(&create_device);
   if (!NT_SUCCESS(status)) {
      D3DKMT_CLOSEADAPTER close_adapter = {
         .hAdapter = device->d3dkmt.adapter,
      };
      status = device->d3dkmt.cb.close_adapter(&close_adapter);
      FreeLibrary(device->d3dkmt.gdi32);
      free(device);
      return NULL;
   }
   device->d3dkmt.device = create_device.hDevice;

   return device;
}

struct wddm_device *
wddm_open_device_by_pci_id(uint16_t vendor_id, uint16_t device_id)
{
   struct wddm_device *device = calloc(sizeof(*device), 1);
   if (!device)
      return NULL;

   if (!load_d3dkmt(device)) {
      free(device);
      return NULL;
   }

   D3DKMT_ENUMADAPTERS3 adapters = {};
   NTSTATUS status = device->d3dkmt.cb.enum_adapters3(&adapters);
   if (!NT_SUCCESS(status)) {
      FreeLibrary(device->d3dkmt.gdi32);
      free(device);
      return NULL;
   }
   adapters.pAdapters = calloc(sizeof(*adapters.pAdapters), adapters.NumAdapters);
   if (!adapters.pAdapters) {
      FreeLibrary(device->d3dkmt.gdi32);
      free(device);
      return NULL;
   }
   status = device->d3dkmt.cb.enum_adapters3(&adapters);
   if (!NT_SUCCESS(status)) {
      FreeLibrary(device->d3dkmt.gdi32);
      free(adapters.pAdapters);
      free(device);
      return NULL;
   }

   /* Every adapter the enumeration opened is closed but the one kept. */
   int found = -1;
   for (size_t i = 0; i < adapters.NumAdapters; i++) {
      if (found < 0) {
         D3DKMT_QUERY_DEVICE_IDS ids = {};
         D3DKMT_QUERYADAPTERINFO query = {
            .hAdapter = adapters.pAdapters[i].hAdapter,
            .Type = KMTQAITYPE_PHYSICALADAPTERDEVICEIDS,
            .pPrivateDriverData = &ids,
            .PrivateDriverDataSize = sizeof(ids),
         };
         status = device->d3dkmt.cb.query_adapter_info(&query);

         if (NT_SUCCESS(status) && ids.DeviceIds.VendorID == vendor_id &&
             ids.DeviceIds.DeviceID == device_id) {
            found = (int)i;
            continue;
         }
      }

      D3DKMT_CLOSEADAPTER close = {
         .hAdapter = adapters.pAdapters[i].hAdapter,
      };
      status = device->d3dkmt.cb.close_adapter(&close);
   }

   if (found < 0) {
      FreeLibrary(device->d3dkmt.gdi32);
      free(adapters.pAdapters);
      free(device);
      return NULL;
   }

   device->d3dkmt.adapter = adapters.pAdapters[found].hAdapter;
   device->d3dkmt.luid = adapters.pAdapters[found].AdapterLuid;
   free(adapters.pAdapters);

   D3DKMT_CREATEDEVICE create_device = {
      .hAdapter = device->d3dkmt.adapter,
   };
   status = device->d3dkmt.cb.create_device(&create_device);
   if (!NT_SUCCESS(status)) {
      D3DKMT_CLOSEADAPTER close_adapter = {
         .hAdapter = device->d3dkmt.adapter,
      };
      status = device->d3dkmt.cb.close_adapter(&close_adapter);
      FreeLibrary(device->d3dkmt.gdi32);
      free(device);
      return NULL;
   }
   device->d3dkmt.device = create_device.hDevice;

   return device;
}

struct wddm_device *
wddm_open_device_d3dddi(const void *d3dddi)
{
   if (!d3dddi)
      return NULL;

   struct wddm_device *device = calloc(sizeof(*device), 1);
   if (!device)
      return NULL;

   device->d3dddi = (VkD3DDDICallbacksMESA *)d3dddi;
   device->d3dkmt.luid = device->d3dddi->AdapterLuid;

   return device;
}

void
wddm_close_device(struct wddm_device *device)
{
   if (!device)
      return;

   if (device->d3dddi == NULL) {
      NTSTATUS status;
      if (device->d3dkmt.device) {
         D3DKMT_DESTROYDEVICE destroy_device = {
            .hDevice = device->d3dkmt.device,
         };
         status = device->d3dkmt.cb.destroy_device(&destroy_device);
         if (!NT_SUCCESS(status)) {
            mesa_loge("failed to destroy device: %08lx", status);
         }
      }
      if (device->d3dkmt.adapter) {
         D3DKMT_CLOSEADAPTER close_adapter = {
            .hAdapter = device->d3dkmt.adapter,
         };
         status = device->d3dkmt.cb.close_adapter(&close_adapter);
         if (!NT_SUCCESS(status)) {
            mesa_loge("failed to destroy device: %08lx", status);
         }
      }
      if (device->d3dkmt.gdi32)
         FreeLibrary(device->d3dkmt.gdi32);
   }

   free(device);
}

void
wddm_device_set_d3dddi_hooks(struct wddm_device *device,
                             const struct wddm_d3dddi_hooks *hooks)
{
   device->hooks = *hooks;
}

bool
wddm_device_is_d3dddi(const struct wddm_device *device)
{
   return device->d3dddi != NULL;
}

uintptr_t
wddm_device_get_adapter_handle(const struct wddm_device *device)
{
   return device->d3dddi ? (uintptr_t)device->d3dddi->hRTAdapter
                         : (uintptr_t)device->d3dkmt.adapter;
}

uintptr_t
wddm_device_get_device_handle(const struct wddm_device *device)
{
   return device->d3dddi ? (uintptr_t)device->d3dddi->hRTDevice
                         : (uintptr_t)device->d3dkmt.device;
}

struct wddm_luid
wddm_device_get_luid(const struct wddm_device *device)
{
   struct wddm_luid luid;

   if (device->d3dddi != NULL) {
      luid.low = device->d3dddi->AdapterLuid.LowPart;
      luid.high = device->d3dddi->AdapterLuid.HighPart;
   } else {
      luid.low = device->d3dkmt.luid.LowPart;
      luid.high = device->d3dkmt.luid.HighPart;
   }

   return luid;
}

uint32_t
wddm_query_adapter_info(const struct wddm_device *device,
                        void *priv, uint32_t priv_size)
{
   if (device->d3dddi) {
      D3DDDICB_QUERYADAPTERINFO query = {
         .pPrivateDriverData = priv,
         .PrivateDriverDataSize = priv_size,
      };
      return hr_to_nt(device->d3dddi->pAdapterCallbacks->pfnQueryAdapterInfoCb(
                      device->d3dddi->hRTAdapter, &query));
   } else {
      D3DKMT_QUERYADAPTERINFO query = {
         .hAdapter = device->d3dkmt.adapter,
         .Type = KMTQAITYPE_UMDRIVERPRIVATE,
         .pPrivateDriverData = priv,
         .PrivateDriverDataSize = priv_size,
      };
      return device->d3dkmt.cb.query_adapter_info(&query);
   }
}

uint32_t
wddm_query_adapter_address(const struct wddm_device *device,
                           struct wddm_pci_address *addr)
{
   memset(addr, 0, sizeof(*addr));

   if (device->d3dddi)
      return STATUS_SUCCESS;

   D3DKMT_ADAPTERADDRESS address = {};
   D3DKMT_QUERYADAPTERINFO query = {
      .hAdapter = device->d3dkmt.adapter,
      .Type = KMTQAITYPE_ADAPTERADDRESS,
      .pPrivateDriverData = &address,
      .PrivateDriverDataSize = sizeof(address),
   };
   NTSTATUS status = device->d3dkmt.cb.query_adapter_info(&query);
   if (!NT_SUCCESS(status))
      return status;

   addr->bus = address.BusNumber;
   addr->dev = address.DeviceNumber;
   addr->func = address.FunctionNumber;
   return STATUS_SUCCESS;
}

uint32_t
wddm_query_adapter_id(const struct wddm_device *device,
                      struct wddm_pci_ids *ids)
{
   memset(ids, 0, sizeof(*ids));

   if (device->d3dddi)
      return STATUS_NOT_SUPPORTED;

   D3DKMT_QUERY_DEVICE_IDS raw = {};
   D3DKMT_QUERYADAPTERINFO query = {
      .hAdapter = device->d3dkmt.adapter,
      .Type = KMTQAITYPE_PHYSICALADAPTERDEVICEIDS,
      .pPrivateDriverData = &raw,
      .PrivateDriverDataSize = sizeof(raw),
   };
   NTSTATUS status = device->d3dkmt.cb.query_adapter_info(&query);
   if (!NT_SUCCESS(status))
      return status;

   ids->vendor_id = raw.DeviceIds.VendorID;
   ids->device_id = raw.DeviceIds.DeviceID;
   ids->subsys_id = raw.DeviceIds.SubSystemID;
   ids->revision_id = raw.DeviceIds.RevisionID;
   return STATUS_SUCCESS;
}

uint32_t
wddm_escape(struct wddm_device *device,
            const struct wddm_exec_context_virtual *ctx,
            void *priv, uint32_t priv_size)
{
   if (device->d3dddi) {
      D3DDDICB_ESCAPE escape = {
         .hDevice = device->d3dddi->hRTDevice,
         .hContext = ctx ? (HANDLE) ctx->d3d : NULL,
         .pPrivateDriverData = priv,
         .PrivateDriverDataSize = priv_size,
      };
      return hr_to_nt(device->d3dddi->pKTCallbacks->pfnEscapeCb(
                      device->d3dddi->hRTAdapter, &escape));
   } else {
      D3DKMT_ESCAPE escape = {
         .hAdapter = device->d3dkmt.adapter,
         .hDevice = device->d3dkmt.device,
         .hContext = ctx ? ctx->kmt : 0,
         .Type = D3DKMT_ESCAPE_DRIVERPRIVATE,
         .pPrivateDriverData = priv,
         .PrivateDriverDataSize = priv_size,
      };
      return device->d3dkmt.cb.escape(&escape);
   }
}

uint32_t
wddm_create_context_virtual(const struct wddm_device *device,
                            uint32_t node, bool hw_queue, bool sync_only,
                            struct wddm_exec_context_virtual *ctx)
{
   if (device->d3dddi) {
      D3DDDICB_CREATECONTEXTVIRTUAL create = {
         .NodeOrdinal = node,
         .Flags = {
            .HwQueueSupported = hw_queue,
            .SynchronizationOnly = sync_only,
         },
      };
      NTSTATUS status = hr_to_nt(
         device->d3dddi->pKTCallbacks->pfnCreateContextVirtualCb(
            device->d3dddi->hRTDevice, &create));
      if (NT_SUCCESS(status))
         ctx->d3d = (uintptr_t) create.hContext;
      return status;
   } else {
      D3DKMT_CREATECONTEXTVIRTUAL create = {
         .hDevice = device->d3dkmt.device,
         .NodeOrdinal = node,
         .ClientHint = D3DKMT_CLIENTHINT_VULKAN,
         .Flags = {
            .HwQueueSupported = hw_queue,
            .SynchronizationOnly = sync_only,
         },
      };
      NTSTATUS status = device->d3dkmt.cb.create_context_virtual(&create);
      if (NT_SUCCESS(status))
         ctx->kmt = create.hContext;
      return status;
   }
}

uint32_t
wddm_destroy_context_virtual(const struct wddm_device *device,
                             struct wddm_exec_context_virtual *ctx)
{
   if (device->d3dddi) {
      D3DDDICB_DESTROYCONTEXT destroy = {
         .hContext = (HANDLE) ctx->d3d,
      };
      NTSTATUS status = hr_to_nt(
         device->d3dddi->pKTCallbacks->pfnDestroyContextCb(
            device->d3dddi->hRTDevice, &destroy));
      memset(ctx, 0, sizeof(*ctx));
      return status;
   } else {
      D3DKMT_DESTROYCONTEXT destroy = {
         .hContext = ctx->kmt,
      };
      NTSTATUS status = device->d3dkmt.cb.destroy_context(&destroy);
      memset(ctx, 0, sizeof(*ctx));
      return status;
   }
}

uint32_t
wddm_create_context_virtual_on(const struct wddm_device *device,
                               uintptr_t owner, uint32_t node, bool hw_queue,
                               struct wddm_exec_context_virtual *ctx)
{
   if (!device->d3dddi || !device->hooks.create_context_virtual)
      return STATUS_NOT_SUPPORTED;

   D3DDDICB_CREATECONTEXTVIRTUAL create = {
      .NodeOrdinal = node,
      .Flags = {
         .HwQueueSupported = hw_queue,
      },
   };
   NTSTATUS status = hr_to_nt(
      device->hooks.create_context_virtual(device->hooks.data, owner, &create));
   if (NT_SUCCESS(status))
      ctx->d3d = (uintptr_t) create.hContext;
   return status;
}

uint32_t
wddm_destroy_context_virtual_on(const struct wddm_device *device,
                                uintptr_t owner,
                                struct wddm_exec_context_virtual *ctx)
{
   if (!device->d3dddi || !device->hooks.destroy_context)
      return STATUS_NOT_SUPPORTED;

   D3DDDICB_DESTROYCONTEXT destroy = {
      .hContext = (HANDLE) ctx->d3d,
   };
   NTSTATUS status = hr_to_nt(
      device->hooks.destroy_context(device->hooks.data, owner, &destroy));
   memset(ctx, 0, sizeof(*ctx));
   return status;
}

uint32_t
wddm_create_hw_queue_on(const struct wddm_device *device, uintptr_t owner,
                        const struct wddm_exec_context_virtual *ctx,
                        bool disable_gpu_timeout,
                        struct wddm_hw_queue *hw_queue)
{
   if (!device->d3dddi || !device->hooks.create_hw_queue)
      return STATUS_NOT_SUPPORTED;

   D3DDDICB_CREATEHWQUEUE create = {
      .hHwContext = (HANDLE) ctx->d3d,
      .Flags = {
         .DisableGpuTimeout = disable_gpu_timeout,
      },
   };
   NTSTATUS status = hr_to_nt(
      device->hooks.create_hw_queue(device->hooks.data, owner, &create));
   if (!NT_SUCCESS(status))
      return status;

   hw_queue->d3d = (uintptr_t) create.hHwQueue;
   hw_queue->progress_fence.handle = create.hHwQueueProgressFence;
   hw_queue->progress_fence.value_map = create.HwQueueProgressFenceCPUVirtualAddress;
   return STATUS_SUCCESS;
}

uint32_t
wddm_create_context(const struct wddm_device *device, uint32_t node,
                    struct wddm_exec_context_virtual *ctx)
{
   if (!device->d3dddi)
      return STATUS_NOT_SUPPORTED;

   D3DDDICB_CREATECONTEXT create = {
      .NodeOrdinal = node,
   };
   NTSTATUS status = hr_to_nt(
      device->d3dddi->pKTCallbacks->pfnCreateContextCb(
         device->d3dddi->hRTDevice, &create));
   if (NT_SUCCESS(status))
      ctx->d3d = (uintptr_t) create.hContext;
   return status;
}

uint32_t
wddm_create_hw_queue(const struct wddm_device *device,
                     const struct wddm_exec_context_virtual *ctx,
                     bool disable_gpu_timeout,
                     struct wddm_hw_queue *hw_queue)
{
   if (device->d3dddi) {
      D3DDDICB_CREATEHWQUEUE create = {
         .hHwContext = (HANDLE) ctx->d3d,
         .Flags = {
            .DisableGpuTimeout = disable_gpu_timeout,
         },
      };
      NTSTATUS status = hr_to_nt(
         device->d3dddi->pKTCallbacks->pfnCreateHwQueueCb(
            device->d3dddi->hRTDevice, &create));
      if (!NT_SUCCESS(status))
         return status;

      hw_queue->d3d = (uintptr_t) create.hHwQueue;
      hw_queue->progress_fence.handle = create.hHwQueueProgressFence;
      hw_queue->progress_fence.value_map = create.HwQueueProgressFenceCPUVirtualAddress;
      return STATUS_SUCCESS;
   } else {
      D3DKMT_CREATEHWQUEUE create = {
         .hHwContext = ctx->kmt,
         .Flags = {
            .DisableGpuTimeout = disable_gpu_timeout,
         },
      };
      NTSTATUS status = device->d3dkmt.cb.create_hw_queue(&create);
      if (!NT_SUCCESS(status))
         return status;

      hw_queue->kmt = create.hHwQueue;
      hw_queue->progress_fence.handle = create.hHwQueueProgressFence;
      hw_queue->progress_fence.value_map = create.HwQueueProgressFenceCPUVirtualAddress;
      return STATUS_SUCCESS;
   }
}

uint32_t
wddm_destroy_hw_queue(const struct wddm_device *device,
                      const struct wddm_exec_context_virtual *ctx,
                      struct wddm_hw_queue *hw_queue)
{
   (void)ctx;

   if (device->d3dddi) {
      D3DDDICB_DESTROYHWQUEUE destroy = {
         .hHwQueue = (HANDLE) hw_queue->d3d,
      };
      NTSTATUS status = hr_to_nt(
         device->d3dddi->pKTCallbacks->pfnDestroyHwQueueCb(
            device->d3dddi->hRTDevice, &destroy));
      memset(hw_queue, 0, sizeof(*hw_queue));
      return status;
   } else {
      D3DKMT_DESTROYHWQUEUE destroy = {
         .hHwQueue = hw_queue->kmt,
      };
      NTSTATUS status = device->d3dkmt.cb.destroy_hw_queue(&destroy);
      memset(hw_queue, 0, sizeof(*hw_queue));
      return status;
   }
}

uint32_t
wddm_create_paging_queue(const struct wddm_device *device,
                         struct wddm_paging_queue *queue)
{
   if (device->d3dddi) {
      D3DDDICB_CREATEPAGINGQUEUE create = {
         .Priority = D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL,
         .PhysicalAdapterIndex = 0,
      };
      NTSTATUS status = hr_to_nt(
         device->d3dddi->pKTCallbacks->pfnCreatePagingQueueCb(
            device->d3dddi->hRTDevice, &create));
      if (!NT_SUCCESS(status))
         return status;

      queue->handle = create.hPagingQueue;
      queue->paging_fence.handle = create.hSyncObject;
      queue->paging_fence.value_map = create.FenceValueCPUVirtualAddress;
      return STATUS_SUCCESS;
   } else {
      D3DKMT_CREATEPAGINGQUEUE create = {
         .hDevice = device->d3dkmt.device,
         .Priority = D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL,
         .PhysicalAdapterIndex = 0,
      };
      NTSTATUS status = device->d3dkmt.cb.create_paging_queue(&create);
      if (!NT_SUCCESS(status))
         return status;

      queue->handle = create.hPagingQueue;
      queue->paging_fence.handle = create.hSyncObject;
      queue->paging_fence.value_map = create.FenceValueCPUVirtualAddress;
      return STATUS_SUCCESS;
   }
}

uint32_t
wddm_destroy_paging_queue(const struct wddm_device *device,
                          struct wddm_paging_queue *queue)
{
   if (device->d3dddi) {
      D3DDDI_DESTROYPAGINGQUEUE destroy = {
         .hPagingQueue = queue->handle,
      };
      NTSTATUS status = hr_to_nt(
         device->d3dddi->pKTCallbacks->pfnDestroyPagingQueueCb(
            device->d3dddi->hRTDevice, &destroy));
      memset(queue, 0, sizeof(*queue));
      return status;
   } else {
      D3DDDI_DESTROYPAGINGQUEUE destroy = {
          .hPagingQueue = queue->handle,
      };
      NTSTATUS status = device->d3dkmt.cb.destroy_paging_queue(&destroy);
      memset(queue, 0, sizeof(*queue));
      return status;
   }
}

uint32_t
wddm_create_sync(const struct wddm_device *device,
                 uint64_t initial_value, bool shared,
                 struct wddm_sync *sync)
{
   D3DDDI_SYNCHRONIZATIONOBJECTINFO2 info = {
      .Type = D3DDDI_MONITORED_FENCE,
      .Flags = {
         .Shared = shared,
         .NtSecuritySharing = shared,
         .NoGPUAccess = true,
      },
      .MonitoredFence = {
         .InitialFenceValue = initial_value,
      },
   };

   D3DKMT_HANDLE sync_object = 0;
   NTSTATUS status;

   if (device->d3dddi) {
      D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 create = {
         .Info = info,
      };
      status = hr_to_nt(
         device->d3dddi->pKTCallbacks->pfnCreateSynchronizationObject2Cb(
            device->d3dddi->hRTDevice, &create));
      if (NT_SUCCESS(status)) {
         sync_object = create.hSyncObject;
         info = create.Info;
      }
   } else {
      D3DKMT_CREATESYNCHRONIZATIONOBJECT2 create = {
         .hDevice = device->d3dkmt.device,
         .Info = info,
      };
      status = device->d3dkmt.cb.create_synchronization_object2(&create);
      if (NT_SUCCESS(status)) {
         sync_object = create.hSyncObject;
         info = create.Info;
      }
   }

   if (!NT_SUCCESS(status))
      return status;

   sync->handle = sync_object;
   sync->value_map = info.MonitoredFence.FenceValueCPUVirtualAddress;
   return STATUS_SUCCESS;
}

uint32_t
wddm_open_sync_from_nt_handle(const struct wddm_device *device,
                              uintptr_t nt_handle,
                              struct wddm_sync *sync)
{
   if (device->d3dddi)
      return STATUS_NOT_SUPPORTED;

   D3DKMT_OPENSYNCOBJECTFROMNTHANDLE2 open = {
      .hNtHandle = (HANDLE) nt_handle,
      .hDevice = device->d3dkmt.device,
      .Flags = {
         .Shared = true,
         .NtSecuritySharing = true,
         .NoGPUAccess = true,
      },
   };
   NTSTATUS status = device->d3dkmt.cb.open_sync_object_from_nt_handle2(&open);
   if (!NT_SUCCESS(status))
      return status;

   sync->handle = open.hSyncObject;
   sync->value_map = open.MonitoredFence.FenceValueCPUVirtualAddress;
   return STATUS_SUCCESS;
}

uint32_t
wddm_destroy_sync(const struct wddm_device *device,
                  struct wddm_sync *sync)
{
   NTSTATUS status;
   if (device->d3dddi) {
      D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT destroy = {
         .hSyncObject = sync->handle,
      };
      status = hr_to_nt(
         device->d3dddi->pKTCallbacks->pfnDestroySynchronizationObjectCb(
            device->d3dddi->hRTDevice, &destroy));
   } else {
      D3DKMT_DESTROYSYNCHRONIZATIONOBJECT destroy = {
         .hSyncObject = sync->handle,
      };
      status = device->d3dkmt.cb.destroy_synchronization_object2(&destroy);
   }
   memset(sync, 0, sizeof(*sync));
   return status;
}

uint32_t
wddm_signal_syncs_from_cpu(const struct wddm_device *device,
                           uint32_t num_syncs,
                           const uint32_t *sync_handles,
                           const uint64_t *values,
                           bool allow_fence_rewind)
{
   if (device->d3dddi) {
      if (allow_fence_rewind) {
         /* D3DDI does not support rewinding, so create a sync-only context and
          * signal from GPU.
          */
         struct wddm_exec_context_virtual ctx = {};
         NTSTATUS status =
            wddm_create_context_virtual(device, 1, false, true, &ctx);
         if (!NT_SUCCESS(status))
            return status;

         status = wddm_signal_syncs_from_gpu(device, &ctx,
            num_syncs, sync_handles, values, true, false);
         if (!NT_SUCCESS(status)) {
            wddm_destroy_context_virtual(device, &ctx);
            return status;
         }

         return wddm_destroy_context_virtual(device, &ctx);
      }

      D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU signal = {
         .ObjectCount = num_syncs,
         .ObjectHandleArray = (D3DKMT_HANDLE *)sync_handles,
         .FenceValueArray = values,
      };
      return hr_to_nt(
         device->d3dddi->pKTCallbacks->pfnSignalSynchronizationObjectFromCpuCb(
            device->d3dddi->hRTDevice, &signal));
   } else {
      D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMCPU signal = {
         .hDevice = device->d3dkmt.device,
         .ObjectCount = num_syncs,
         .ObjectHandleArray = (D3DKMT_HANDLE *)sync_handles,
         .FenceValueArray = values,
         .Flags = {
            .AllowFenceRewind = allow_fence_rewind,
         },
      };
      return device->d3dkmt.cb.signal_synchronization_object_from_cpu(&signal);
   }
}

uint32_t
wddm_wait_syncs_from_cpu(const struct wddm_device *device,
                         uint32_t num_syncs,
                         const uint32_t *sync_handles,
                         const uint64_t *values,
                         bool wait_any, uintptr_t async_event)
{
   if (device->d3dddi) {
      D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU wait = {
         .ObjectCount = num_syncs,
         .ObjectHandleArray = (D3DKMT_HANDLE *) sync_handles,
         .FenceValueArray = values,
         .hAsyncEvent = (HANDLE) async_event,
         .Flags = {
            .WaitAny = wait_any
         },
      };
      return hr_to_nt(
         device->d3dddi->pKTCallbacks->pfnWaitForSynchronizationObjectFromCpuCb(
            device->d3dddi->hRTDevice, &wait));
   } else {
      D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU wait = {
         .hDevice = device->d3dkmt.device,
         .ObjectCount = num_syncs,
         .ObjectHandleArray = (D3DKMT_HANDLE *) sync_handles,
         .FenceValueArray = values,
         .hAsyncEvent = (HANDLE) async_event,
         .Flags = {
            .WaitAny = wait_any,
         },
      };
      return device->d3dkmt.cb.wait_for_synchronization_object_from_cpu(&wait);
   }
}

uint32_t
wddm_signal_syncs_from_gpu(const struct wddm_device *device,
                           const struct wddm_exec_context_virtual *ctx,
                           uint32_t num_syncs,
                           const uint32_t *sync_handles,
                           const uint64_t *values,
                           bool allow_fence_rewind,
                           bool signal_at_submission)
{
   if (device->d3dddi) {
      D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2 signal = {
         .BroadcastContextCount = 1,
         .BroadcastContextArray = (HANDLE *) &ctx->d3d,
         .ObjectCount = num_syncs,
         .ObjectHandleArray = (D3DKMT_HANDLE *) sync_handles,
         .MonitoredFenceValueArray = values,
         .Flags = {
            .AllowFenceRewind = allow_fence_rewind,
            .SignalAtSubmission = signal_at_submission,
         },
      };
      return hr_to_nt(
         device->d3dddi->pKTCallbacks->pfnSignalSynchronizationObjectFromGpu2Cb(
            device->d3dddi->hRTDevice, &signal));
   } else {
      D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2 signal = {
         .BroadcastContextCount = 1,
         .BroadcastContextArray = &ctx->kmt,
         .ObjectCount = num_syncs,
         .ObjectHandleArray = (D3DKMT_HANDLE *) sync_handles,
         .MonitoredFenceValueArray = values,
         .Flags = {
            .AllowFenceRewind = allow_fence_rewind,
            .SignalAtSubmission = signal_at_submission,
         },
      };
      return device->d3dkmt.cb.signal_synchronization_object_from_gpu2(&signal);
   }
}

uint32_t
wddm_wait_syncs_from_gpu(const struct wddm_device *device,
                         const struct wddm_exec_context_virtual *ctx,
                         uint32_t num_syncs,
                         const uint32_t *sync_handles,
                         const uint64_t *values)
{
   if (device->d3dddi) {
      D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU wait = {
         .hContext = (HANDLE) ctx->d3d,
         .ObjectCount = num_syncs,
         .ObjectHandleArray = (D3DKMT_HANDLE *)sync_handles,
         .MonitoredFenceValueArray = values,
      };
      return hr_to_nt(
         device->d3dddi->pKTCallbacks->pfnWaitForSynchronizationObjectFromGpuCb(
            device->d3dddi->hRTDevice, &wait));
   } else {
      D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMGPU wait = {
         .hContext = ctx->kmt,
         .ObjectCount = num_syncs,
         .ObjectHandleArray = (D3DKMT_HANDLE *)sync_handles,
         .MonitoredFenceValueArray = values,
      };
      return device->d3dkmt.cb.wait_for_synchronization_object_from_gpu(&wait);
   }
}


uint32_t
wddm_submit_signal_syncs_to_hw_queue(const struct wddm_device *device,
                                     const struct wddm_hw_queue *hw_queue,
                                     uint32_t num_syncs,
                                     const uint32_t *sync_handles,
                                     const uint64_t *values,
                                     bool allow_fence_rewind,
                                     bool signal_at_submission)
{
   if (device->d3dddi) {
      D3DDDICB_SUBMITSIGNALSYNCOBJECTSTOHWQUEUE signal = {
         .BroadcastHwQueueCount = 1,
         .BroadcastHwQueueArray = (HANDLE *) &hw_queue->d3d,
         .ObjectCount = num_syncs,
         .ObjectHandleArray = (D3DKMT_HANDLE *) sync_handles,
         .FenceValueArray = values,
         .Flags = {
            .AllowFenceRewind = allow_fence_rewind,
            .SignalAtSubmission = signal_at_submission,
         },
      };
      return hr_to_nt(
         device->d3dddi->pKTCallbacks->pfnSubmitSignalSyncObjectsToHwQueueCb(
            device->d3dddi->hRTDevice, &signal));
   } else {
      D3DKMT_SUBMITSIGNALSYNCOBJECTSTOHWQUEUE signal = {
         .BroadcastHwQueueCount = 1,
         .BroadcastHwQueueArray = (D3DKMT_HANDLE *) &hw_queue->kmt,
         .ObjectCount = num_syncs,
         .ObjectHandleArray = (D3DKMT_HANDLE *) sync_handles,
         .FenceValueArray = values,
         .Flags = {
            .AllowFenceRewind = allow_fence_rewind,
            .SignalAtSubmission = signal_at_submission,
         },
      };
      return device->d3dkmt.cb.submit_signal_sync_objects_to_hw_queue(&signal);
   }
}

uint32_t
wddm_submit_broadcast_signal_syncs_to_hw_queue(
   const struct wddm_device *device,
   uint32_t num_hw_queues,
   const uint32_t *hw_queue_handles,
   uint32_t num_syncs,
   const uint32_t *sync_handles,
   const uint64_t *values)
{
   /* Broadcast is only implemented for D3DKMT */
   if (device->d3dddi)
      return STATUS_NOT_IMPLEMENTED;

   D3DKMT_SUBMITSIGNALSYNCOBJECTSTOHWQUEUE signal = {
      .BroadcastHwQueueCount = num_hw_queues,
      .BroadcastHwQueueArray = (D3DKMT_HANDLE *) hw_queue_handles,
      .ObjectCount = num_syncs,
      .ObjectHandleArray = (D3DKMT_HANDLE *) sync_handles,
      .FenceValueArray = values,
   };
   return device->d3dkmt.cb.submit_signal_sync_objects_to_hw_queue(&signal);
}

uint32_t
wddm_submit_wait_syncs_to_hw_queue(const struct wddm_device *device,
                                   const struct wddm_hw_queue *hw_queue,
                                   uint32_t num_syncs,
                                   const uint32_t *sync_handles,
                                   const uint64_t *values)
{
   if (device->d3dddi) {
      D3DDDICB_SUBMITWAITFORSYNCOBJECTSTOHWQUEUE wait = {
         .hHwQueue = (HANDLE) hw_queue->d3d,
         .ObjectCount = num_syncs,
         .ObjectHandleArray = (D3DKMT_HANDLE *)sync_handles,
         .FenceValueArray = values,
      };
      return hr_to_nt(
         device->d3dddi->pKTCallbacks->pfnSubmitWaitForSyncObjectsToHwQueueCb(
            device->d3dddi->hRTDevice, &wait));
   } else {
      D3DKMT_SUBMITWAITFORSYNCOBJECTSTOHWQUEUE wait = {
         .hHwQueue = hw_queue->kmt,
         .ObjectCount = num_syncs,
         .ObjectHandleArray = (D3DKMT_HANDLE *)sync_handles,
         .FenceValueArray = values,
      };
      return device->d3dkmt.cb.submit_wait_for_sync_objects_to_hw_queue(&wait);
   }
}

uint32_t
wddm_acquire_keyed_mutex(const struct wddm_device *device,
                         struct wddm_bo *bo, uint64_t key,
                         uint32_t timeout_ms)
{
   if (device->d3dddi)
      return STATUS_NOT_SUPPORTED;

   LARGE_INTEGER timeout = {
      .QuadPart = (int64_t)timeout_ms * -10000ll,
   };

   D3DKMT_ACQUIREKEYEDMUTEX acquire = {
      .hKeyedMutex = bo->keyed_mutex,
      .Key = key,
      .pTimeout = timeout_ms != INFINITE ? &timeout : NULL,
   };
   NTSTATUS status = device->d3dkmt.cb.acquire_keyed_mutex(&acquire);
   if (NT_SUCCESS(status))
      bo->fence_value = acquire.FenceValue;
   return status;
}

uint32_t
wddm_release_keyed_mutex(const struct wddm_device *device,
                         struct wddm_bo *bo,
                         uint64_t key)
{
   if (device->d3dddi)
      return STATUS_NOT_SUPPORTED;

   D3DKMT_RELEASEKEYEDMUTEX release = {
      .hKeyedMutex = bo->keyed_mutex,
      .Key = key,
      .FenceValue = ++bo->fence_value,
   };
   return device->d3dkmt.cb.release_keyed_mutex(&release);
}

static uint32_t
wddm_sync_token(const struct wddm_device *device, uintptr_t token,
                uint32_t num_contexts,
                const struct wddm_exec_context_virtual *ctxs, bool acquire)
{
   if (!device->d3dddi)
      return STATUS_NOT_SUPPORTED;

   const PFND3DDDI_SYNCTOKENCB pfn =
      acquire ? device->d3dddi->pKTCallbacks->pfnAcquireResourceCb
              : device->d3dddi->pKTCallbacks->pfnReleaseResourceCb;
   if (!pfn)
      return STATUS_NOT_SUPPORTED;
   if (num_contexts == 0 || num_contexts > WDDM_SYNC_TOKEN_MAX_CONTEXTS)
      return STATUS_INVALID_PARAMETER;

   HANDLE contexts[WDDM_SYNC_TOKEN_MAX_CONTEXTS];
   for (uint32_t i = 0; i < num_contexts; i++)
      contexts[i] = (HANDLE) ctxs[i].d3d;

   D3DDDICB_SYNCTOKEN args = {
      .hSyncToken = (HANDLE) token,
      .BroadcastContextCount = num_contexts,
      .BroadcastContextArray = contexts,
   };
   return hr_to_nt(pfn(device->d3dddi->hRTDevice, &args));
}

uint32_t
wddm_acquire_sync_token(const struct wddm_device *device, uintptr_t token,
                        uint32_t num_contexts,
                        const struct wddm_exec_context_virtual *ctxs)
{
   return wddm_sync_token(device, token, num_contexts, ctxs, true);
}

uint32_t
wddm_release_sync_token(const struct wddm_device *device, uintptr_t token,
                        uint32_t num_contexts,
                        const struct wddm_exec_context_virtual *ctxs)
{
   return wddm_sync_token(device, token, num_contexts, ctxs, false);
}

uint32_t
wddm_submit_command_to_hw_queue(const struct wddm_device *device,
                                const struct wddm_hw_queue *hw_queue,
                                uint64_t progress_fence_value,
                                uint64_t cmd_buf, uint32_t cmd_length,
                                const void *priv, uint32_t priv_size,
                                uint32_t num_primaries,
                                uint32_t *written_primaries)
{
   if (device->d3dddi) {
      D3DDDICB_SUBMITCOMMANDTOHWQUEUE submit = {
         .hHwQueue = (HANDLE) hw_queue->d3d,
         .HwQueueProgressFenceId = progress_fence_value,
         .Commands = cmd_buf,
         .CommandLength = cmd_length,
         .pPrivateDriverData = (void *)priv,
         .PrivateDriverDataSize = priv_size,
         .NumPrimaries = num_primaries,
         .WrittenPrimaries = (D3DKMT_HANDLE *) written_primaries,
      };
      return hr_to_nt(
         device->d3dddi->pKTCallbacks->pfnSubmitCommandToHwQueueCb(
            device->d3dddi->hRTDevice, &submit));
   } else {
      D3DKMT_SUBMITCOMMANDTOHWQUEUE submit = {
         .hHwQueue = hw_queue->kmt,
         .HwQueueProgressFenceId = progress_fence_value,
         .CommandBuffer = cmd_buf,
         .CommandLength = cmd_length,
         .pPrivateDriverData = (void *)priv,
         .PrivateDriverDataSize = priv_size,
         .NumPrimaries = num_primaries,
         .WrittenPrimaries = (D3DKMT_HANDLE *) written_primaries,
      };
      return device->d3dkmt.cb.submit_command_to_hw_queue(&submit);
   }
}

uint32_t
wddm_submit_command(const struct wddm_device *device,
                    const struct wddm_exec_context_virtual *ctx,
                    uint64_t cmd_buf, uint32_t cmd_length,
                    const void *priv, uint32_t priv_size,
                    uint32_t num_primaries,
                    const uint32_t *written_primaries)
{
   if (num_primaries > D3DDDI_MAX_WRITTEN_PRIMARIES)
      return STATUS_INVALID_PARAMETER;

   if (device->d3dddi) {
      D3DDDICB_SUBMITCOMMAND submit = {
         .Commands = cmd_buf,
         .CommandLength = cmd_length,
         .BroadcastContextCount = 1,
         .BroadcastContext = {
            (HANDLE) ctx->d3d,
         },
         .pPrivateDriverData = (void *)priv,
         .PrivateDriverDataSize = priv_size,
         .NumPrimaries = num_primaries,
      };
      for (uint32_t i = 0; i < num_primaries; i++)
         submit.WrittenPrimaries[i] = written_primaries[i];
      return hr_to_nt(
         device->d3dddi->pKTCallbacks->pfnSubmitCommandCb(
            device->d3dddi->hRTDevice, &submit));
   } else {
      D3DKMT_SUBMITCOMMAND submit = {
         .Commands = cmd_buf,
         .CommandLength = cmd_length,
         .BroadcastContextCount = 1,
         .BroadcastContext = {
            ctx->kmt,
         },
         .pPrivateDriverData = (void *)priv,
         .PrivateDriverDataSize = priv_size,
         .NumPrimaries = num_primaries,
      };
      for (uint32_t i = 0; i < num_primaries; i++)
         submit.WrittenPrimaries[i] = written_primaries[i];
      return device->d3dkmt.cb.submit_command(&submit);
   }
}

uint32_t
wddm_allocate_bo(const struct wddm_device *device,
                 void *res_priv, uint32_t res_priv_size,
                 void *alloc_priv, uint32_t alloc_priv_size,
                 const void *d3d_ext, bool shared, bool nt_shared,
                 struct wddm_bo *bo)
{
   memset(bo, 0, sizeof(*bo));

   D3DDDI_ALLOCATIONINFO2 alloc_info = {
      .pPrivateDriverData = alloc_priv,
      .PrivateDriverDataSize = alloc_priv_size,
   };

   if (device->d3dddi) {
      const VkD3DDDICreateResourceMESA *d3d_create = d3d_ext;
      if (d3d_create && d3d_create->pCreateResource11->pPrimaryDesc) {
         alloc_info.VidPnSourceId = d3d_create->pCreateResource11->pPrimaryDesc->VidPnSourceId;
         alloc_info.Flags.Primary = true;
      }

      D3DDDICB_ALLOCATE alloc = {
         .pPrivateDriverData = res_priv,
         .PrivateDriverDataSize = res_priv_size,
         .hResource = d3d_create ? d3d_create->hRTResource : NULL,
         .NumAllocations = 1,
         .pAllocationInfo2 = &alloc_info,
      };
      NTSTATUS status = hr_to_nt(
         device->hooks.allocate
            ? device->hooks.allocate(device->hooks.data, &alloc)
            : device->d3dddi->pKTCallbacks->pfnAllocateCb(
                 device->d3dddi->hRTDevice, &alloc));
      if (!NT_SUCCESS(status))
         return status;

      bo->resource.d3d = (uintptr_t) alloc.hResource;
      bo->allocation = alloc_info.hAllocation;
      bo->gpu_va = alloc_info.GpuVirtualAddress;
      return STATUS_SUCCESS;
   } else {
      D3DKMT_CREATEALLOCATION alloc = {
         .hDevice = device->d3dkmt.device,
         .pPrivateDriverData = res_priv,
         .PrivateDriverDataSize = res_priv_size,
         .NumAllocations = 1,
         .pAllocationInfo2 = &alloc_info,
         .Flags = {
            .CreateResource = 1,
            .CreateShared = shared,
            .NtSecuritySharing = shared && nt_shared,
         },
      };
      NTSTATUS status = device->d3dkmt.cb.create_allocation(&alloc);
      if (!NT_SUCCESS(status))
         return status;

      bo->resource.kmt.local = alloc.hResource;
      bo->resource.kmt.global = alloc.hGlobalShare;
      bo->allocation = alloc_info.hAllocation;
      bo->gpu_va = alloc_info.GpuVirtualAddress;
      return STATUS_SUCCESS;
   }
}

uint32_t
wddm_destroy_bo(const struct wddm_device *device, struct wddm_bo *bo)
{
   if (device->d3dddi) {
      D3DDDICB_DEALLOCATE destroy = {
         .hResource = (void *)bo->resource.d3d,
         .NumAllocations = bo->resource.d3d == 0 ? 1 : 0,
         .HandleList = bo->resource.d3d == 0 ? &bo->allocation : NULL,
      };
      NTSTATUS status = hr_to_nt(
         device->hooks.deallocate
            ? device->hooks.deallocate(device->hooks.data, &destroy)
            : device->d3dddi->pKTCallbacks->pfnDeallocateCb(
                 device->d3dddi->hRTDevice, &destroy));
      memset(bo, 0, sizeof(*bo));
      return status;
   } else {
      D3DKMT_DESTROYALLOCATION destroy = {
         .hDevice = device->d3dkmt.device,
         .hResource = bo->resource.kmt.local,
         .AllocationCount = bo->resource.kmt.local == 0 ? 1 : 0,
         .phAllocationList = bo->resource.kmt.local == 0 ? &bo->allocation : NULL,
      };
      NTSTATUS status = device->d3dkmt.cb.destroy_allocation(&destroy);
      memset(bo, 0, sizeof(*bo));
      return status;
   }
}

uint32_t
wddm_map_gpu_va(const struct wddm_device *device,
                const struct wddm_paging_queue *queue,
                struct wddm_bo *bo, uint64_t size,
                uint64_t *paging_fence_value)
{
   if (size == 0)
      return STATUS_INVALID_PARAMETER;

   D3DDDI_MAPGPUVIRTUALADDRESS map = {
      .hPagingQueue = queue->handle,
      .hAllocation = bo->allocation,
      .SizeInPages = align64(size, 4096) / 4096,
      .Protection = {
         .Write = 1,
         .Execute = 1,
      },
   };

   NTSTATUS status;
   if (device->d3dddi) {
      status = hr_to_nt(
         device->d3dddi->pKTCallbacks->pfnMapGpuVirtualAddressCb(
            device->d3dddi->hRTDevice, &map));
   } else {
      status = device->d3dkmt.cb.map_gpu_virtual_address(&map);
   }
   if (NT_SUCCESS(status)) {
      bo->gpu_va = map.VirtualAddress;
      *paging_fence_value = map.PagingFenceValue;
   }
   return status;
}

uint32_t
wddm_make_resident(const struct wddm_device *device,
                   const struct wddm_paging_queue *queue,
                   const struct wddm_bo *bo, bool must_succeed,
                   uint64_t *paging_fence_value)
{
   D3DKMT_HANDLE alloc = bo->allocation;
   D3DDDI_MAKERESIDENT make_resident = {
      .hPagingQueue = queue->handle,
      .NumAllocations = 1,
      .AllocationList = &alloc,
      .PriorityList = NULL,
      .Flags = {
          .CantTrimFurther = 1,
          .MustSucceed = must_succeed,
      },
   };

   NTSTATUS status;
   if (device->d3dddi) {
      status = hr_to_nt(device->d3dddi->pKTCallbacks->pfnMakeResidentCb(
                          device->d3dddi->hRTDevice, &make_resident));
   } else {
      status = device->d3dkmt.cb.make_resident(&make_resident);
   }
   if (status == STATUS_PENDING)
      *paging_fence_value = make_resident.PagingFenceValue;
   return status;
}

static struct wddm_bo_open_info *
wddm_bo_open_info_alloc(uint32_t runtime_size, uint32_t res_size, uint32_t alloc_size, uint32_t num_allocs)
{
   const size_t header_size = sizeof(struct wddm_bo_open_info);

   const size_t runtime_off    = align64(header_size, 8);
   const size_t res_off        = align64(runtime_off + runtime_size, 8);
   const size_t alloc_off      = align64(res_off + res_size, 8);
   const size_t alloc_list_off = align64(alloc_off + alloc_size, 8);
   static_assert(sizeof(D3DDDI_OPENALLOCATIONINFO2) >= sizeof(D3DDDI_OPENALLOCATIONINFO));
   const size_t total          = alloc_list_off + sizeof(D3DDDI_OPENALLOCATIONINFO2) * num_allocs;

   struct wddm_bo_open_info *info = calloc(1, total);
   if (!info)
      return NULL;

   uint8_t *p = (uint8_t *)info;
   info->runtime_priv = runtime_size ? p + runtime_off : NULL;
   info->runtime_priv_size = runtime_size;
   info->res_priv = res_size ? p + res_off : NULL;
   info->res_priv_size = res_size;
   info->alloc_priv = alloc_size ? p + alloc_off : NULL;
   info->alloc_priv_size = alloc_size;
   info->open_alloc_info = num_allocs ? p + alloc_list_off : NULL;
   info->num_allocs = num_allocs;

   return info;
}

uint32_t
wddm_bo_open(const struct wddm_device *device, uint32_t kmt_handle,
             struct wddm_bo_open_info **open_info)
{
   if (device->d3dddi)
      return STATUS_NOT_SUPPORTED;

   D3DKMT_QUERYRESOURCEINFO query = {
      .hDevice = device->d3dkmt.device,
      .hGlobalShare = kmt_handle,
   };
   NTSTATUS status = device->d3dkmt.cb.query_resource_info(&query);
   if (!NT_SUCCESS(status))
      return status;

   if (query.NumAllocations != 1)
      return STATUS_NOT_SUPPORTED;

   struct wddm_bo_open_info *info =
      wddm_bo_open_info_alloc(query.PrivateRuntimeDataSize,
                              query.ResourcePrivateDriverDataSize,
                              query.TotalPrivateDriverDataSize,
                              query.NumAllocations);
   if (!info)
      return STATUS_NO_MEMORY;

   D3DDDI_OPENALLOCATIONINFO *alloc_list = info->open_alloc_info;
   const uint32_t priv_per_alloc = query.TotalPrivateDriverDataSize / query.NumAllocations;
   for (uint32_t i = 0; i < query.NumAllocations; i++) {
      alloc_list[i].pPrivateDriverData = (void *)((uint8_t *)info->alloc_priv + priv_per_alloc * i);
      alloc_list[i].PrivateDriverDataSize = priv_per_alloc;
   }

   D3DKMT_OPENRESOURCE open = {
      .hDevice = device->d3dkmt.device,
      .hGlobalShare = kmt_handle,
      .NumAllocations = query.NumAllocations,
      .pOpenAllocationInfo = info->open_alloc_info,
      .pResourcePrivateDriverData = info->res_priv,
      .ResourcePrivateDriverDataSize = info->res_priv_size,
      .pPrivateRuntimeData = info->runtime_priv,
      .PrivateRuntimeDataSize = info->runtime_priv_size,
      .pTotalPrivateDriverDataBuffer = info->alloc_priv,
      .TotalPrivateDriverDataBufferSize = info->alloc_priv_size,
   };

   status = device->d3dkmt.cb.open_resource(&open);
   if (!NT_SUCCESS(status)) {
      free(info);
      return status;
   }

   info->bo.resource.kmt.local = open.hResource;
   info->bo.resource.kmt.global = kmt_handle;
   info->bo.allocation = alloc_list[0].hAllocation;

   *open_info = info;
   return STATUS_SUCCESS;
}

uint32_t
wddm_bo_open_nt_handle(const struct wddm_device *device, uintptr_t nt_handle,
                       struct wddm_bo_open_info **open_info)
{
   if (device->d3dddi)
      return STATUS_NOT_SUPPORTED;

   D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE query = {
      .hDevice = device->d3dkmt.device,
      .hNtHandle = (HANDLE)nt_handle,
   };
   NTSTATUS status =
      device->d3dkmt.cb.query_resource_info_from_nt_handle(&query);
   if (!NT_SUCCESS(status))
      return status;

   if (query.NumAllocations != 1)
      return STATUS_NOT_SUPPORTED;

   struct wddm_bo_open_info *info =
      wddm_bo_open_info_alloc(query.PrivateRuntimeDataSize,
                              query.ResourcePrivateDriverDataSize,
                              query.TotalPrivateDriverDataSize,
                              query.NumAllocations);
   if (!info)
      return STATUS_NO_MEMORY;

   D3DDDI_OPENALLOCATIONINFO2 *alloc_list = info->open_alloc_info;
   const uint32_t priv_per_alloc = query.TotalPrivateDriverDataSize / query.NumAllocations;
   for (uint32_t i = 0; i < query.NumAllocations; i++) {
      alloc_list[i].pPrivateDriverData = (void *)((uint8_t *)info->alloc_priv + priv_per_alloc * i);
      alloc_list[i].PrivateDriverDataSize = priv_per_alloc;
   }

   D3DKMT_OPENRESOURCEFROMNTHANDLE open = {
      .hDevice = device->d3dkmt.device,
      .hNtHandle = (HANDLE) nt_handle,
      .NumAllocations = query.NumAllocations,
      .pOpenAllocationInfo2 = info->open_alloc_info,
      .pResourcePrivateDriverData = info->res_priv,
      .ResourcePrivateDriverDataSize = info->res_priv_size,
      .pPrivateRuntimeData = info->runtime_priv,
      .PrivateRuntimeDataSize = info->runtime_priv_size,
      .pTotalPrivateDriverDataBuffer = info->alloc_priv,
      .TotalPrivateDriverDataBufferSize = info->alloc_priv_size,
   };

   status = device->d3dkmt.cb.open_resource_from_nt_handle(&open);
   if (!NT_SUCCESS(status)) {
      free(info);
      return status;
   }

   info->bo.resource.kmt.local = open.hResource;
   info->bo.allocation = alloc_list[0].hAllocation;
   info->bo.keyed_mutex = open.hKeyedMutex;
   info->bo.legacy_fence = open.hSyncObject;

   *open_info = info;
   return STATUS_SUCCESS;
}

uint32_t
wddm_lock(struct wddm_device *device,
          const struct wddm_bo *bo, void **ptr)
{
   if (device->d3dddi) {
      D3DDDICB_LOCK lock = {
         .hAllocation = bo->allocation,
         .Flags = {
            .LockEntire = 1,
         },
      };
      NTSTATUS status = hr_to_nt(device->d3dddi->pKTCallbacks->pfnLockCb(
                                 device->d3dddi->hRTDevice, &lock));
      if (!NT_SUCCESS(status))
         return status;
      *ptr = lock.pData;
      return STATUS_SUCCESS;
   } else {
      D3DKMT_LOCK lock = {
         .hDevice = device->d3dkmt.device,
         .hAllocation = bo->allocation,
         .Flags = {
            .LockEntire = 1,
         },
      };
      NTSTATUS status = device->d3dkmt.cb.lock(&lock);
      if (!NT_SUCCESS(status))
         return status;
      *ptr = lock.pData;
      return STATUS_SUCCESS;
   }
}

uint32_t
wddm_unlock(struct wddm_device *device,
            const struct wddm_bo *bo)
{
   D3DKMT_HANDLE alloc = bo->allocation;
   if (device->d3dddi) {
      D3DDDICB_UNLOCK unlock = {
         .NumAllocations = 1,
         .phAllocations = &alloc,
      };
      return hr_to_nt(
         device->d3dddi->pKTCallbacks->pfnUnlockCb(
            device->d3dddi->hRTDevice, &unlock));
   } else {
      D3DKMT_UNLOCK unlock = {
         .hDevice = device->d3dkmt.device,
         .NumAllocations = 1,
         .phAllocations = &alloc,
      };
      return device->d3dkmt.cb.unlock(&unlock);
   }
}

uint32_t
wddm_share_objects(const struct wddm_device *device,
                   uint32_t access,
                   uint32_t num_handles,
                   const uint32_t *handles,
                   uintptr_t *nt_handle)
{
   if (device->d3dddi)
      return STATUS_NOT_SUPPORTED;

   OBJECT_ATTRIBUTES attr;
   InitializeObjectAttributes(&attr, NULL, OBJ_INHERIT, NULL, NULL);
   HANDLE out = NULL;
   NTSTATUS status = device->d3dkmt.cb.share_objects(
      num_handles, (D3DKMT_HANDLE *) handles, &attr, access, &out);
   if (NT_SUCCESS(status))
      *nt_handle = (uintptr_t)out;
   return status;
}

uint32_t
wddm_get_device_state(const struct wddm_device *device)
{
   if (device->d3dddi) {
      D3DDDI_EXECUTIONSTATEESCAPE state = {};
      D3DDDICB_ESCAPE escape = {
         .hDevice = device->d3dddi->hRTDevice,
         .Flags = {
             .DeviceStatusQuery = 1,
          },
         .pPrivateDriverData = &state,
         .PrivateDriverDataSize = sizeof(state),
      };
      NTSTATUS status = hr_to_nt(
         device->d3dddi->pKTCallbacks->pfnEscapeCb(
            device->d3dddi->hRTAdapter, &escape));
      if (!NT_SUCCESS(status))
         return status;
      if (state.State != D3DDDI_DEVICEEXECUTION_ACTIVE)
         return STATUS_DEVICE_REMOVED;
      return status;
   } else {
      D3DKMT_GETDEVICESTATE state = {
         .hDevice = device->d3dkmt.device,
         .StateType = D3DKMT_DEVICESTATE_EXECUTION,
      };
      NTSTATUS status = device->d3dkmt.cb.get_device_state(&state);
      if (!NT_SUCCESS(status))
         return status;
      if (state.ExecutionState != D3DKMT_DEVICEEXECUTION_ACTIVE)
         return STATUS_DEVICE_REMOVED;
      return status;
   }
}
