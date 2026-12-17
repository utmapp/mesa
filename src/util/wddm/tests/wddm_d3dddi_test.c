/*
 * Copyright 2026 Turing Software, LLC
 * SPDX-License-Identifier: MIT
 */

/*
 * The D3DDDI backend of util/wddm against a table of runtime callbacks
 * which record what they are given: what each call hands the runtime, and
 * what it makes of the runtime's answer.
 */

#include <windows.h>

#include <winddk_compat.h>
/* wddm.c defines the D3D10 constants of d3d10umddi.h already. */
#define _D3D10_CONSTANTS
#define _D3D10_1_CONSTANTS
#include <d3d10umddi.h>
#include <d3dkmthk.h>
#include <ntstatus.h>

#include <stdio.h>
#include <string.h>

#include "vulkan/util/vk_internal_d3dddi_ext.h"

#include "wddm.h"

static int failures;

#define CHECK(cond)                                                          \
   do {                                                                      \
      if (!(cond)) {                                                         \
         fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond);         \
         failures++;                                                         \
      }                                                                      \
   } while (0)

static HRESULT next_hr;
static HANDLE last_device;

/* hr_to_nt, through the escape */
static HRESULT APIENTRY
fake_escape(HANDLE adapter, const D3DDDICB_ESCAPE *escape)
{
   (void)adapter;
   (void)escape;
   return next_hr;
}

static void
test_hresults(struct wddm_device *dev)
{
   uint32_t data = 0;
   next_hr = S_OK;
   CHECK(wddm_escape(dev, NULL, &data, sizeof(data)) == STATUS_SUCCESS);
   next_hr = S_FALSE;
   CHECK(wddm_escape(dev, NULL, &data, sizeof(data)) == STATUS_SUCCESS);
   next_hr = E_NOTIMPL;
   CHECK(wddm_escape(dev, NULL, &data, sizeof(data)) == STATUS_NOT_SUPPORTED);
   next_hr = HRESULT_FROM_NT(STATUS_INVALID_HANDLE);
   CHECK(wddm_escape(dev, NULL, &data, sizeof(data)) == STATUS_INVALID_HANDLE);
   next_hr = HRESULT_FROM_NT(STATUS_PENDING);
   CHECK(wddm_escape(dev, NULL, &data, sizeof(data)) == STATUS_PENDING);
   next_hr = HRESULT_FROM_NT(STATUS_TIMEOUT);
   CHECK(wddm_escape(dev, NULL, &data, sizeof(data)) == STATUS_TIMEOUT);
   next_hr = DXGI_ERROR_DEVICE_REMOVED;
   CHECK(wddm_escape(dev, NULL, &data, sizeof(data)) == STATUS_DEVICE_REMOVED);
   next_hr = S_OK;
}

/* hardware queues */
static D3DDDICB_CREATEHWQUEUE last_hw_queue;

static HRESULT APIENTRY
fake_create_hw_queue(HANDLE device, D3DDDICB_CREATEHWQUEUE *create)
{
   last_device = device;
   last_hw_queue = *create;
   create->hHwQueue = (HANDLE)(uintptr_t)0x40;
   create->hHwQueueProgressFence = 0x41;
   return S_OK;
}

static void
test_hw_queue(struct wddm_device *dev)
{
   const struct wddm_exec_context_virtual ctx = { .d3d = 0x30 };
   struct wddm_hw_queue queue;
   CHECK(wddm_create_hw_queue(dev, &ctx, true, &queue) == STATUS_SUCCESS);
   CHECK(last_hw_queue.hHwContext == (HANDLE)(uintptr_t)0x30);
   CHECK(last_hw_queue.Flags.DisableGpuTimeout == 1);
   CHECK(queue.d3d == 0x40 && queue.progress_fence.handle == 0x41);
   CHECK(wddm_create_hw_queue(dev, &ctx, false, &queue) == STATUS_SUCCESS);
   CHECK(last_hw_queue.Flags.DisableGpuTimeout == 0);
}

/* residency */
static D3DDDI_MAKERESIDENT last_resident;

static HRESULT APIENTRY
fake_make_resident(HANDLE device, D3DDDI_MAKERESIDENT *make_resident)
{
   (void)device;
   last_resident = *make_resident;
   make_resident->PagingFenceValue = 7;
   return E_PENDING;
}

static void
test_make_resident(struct wddm_device *dev)
{
   const struct wddm_paging_queue queue = { .handle = 0x50 };
   const struct wddm_bo bo = { .allocation = 0x51 };
   uint64_t value = 0;
   CHECK(wddm_make_resident(dev, &queue, &bo, false, &value) ==
         STATUS_PENDING);
   CHECK(value == 7);
   CHECK(last_resident.hPagingQueue == 0x50);
   CHECK(last_resident.Flags.MustSucceed == 0);
   CHECK(last_resident.Flags.CantTrimFurther == 1);
   CHECK(wddm_make_resident(dev, &queue, &bo, true, &value) == STATUS_PENDING);
   CHECK(last_resident.Flags.MustSucceed == 1);
   CHECK(last_resident.Flags.CantTrimFurther == 1);
}

/* contexts with DMA buffers */
static D3DDDICB_CREATECONTEXT last_context;

static HRESULT APIENTRY
fake_create_context(HANDLE device, D3DDDICB_CREATECONTEXT *create)
{
   last_device = device;
   last_context = *create;
   create->hContext = (HANDLE)(uintptr_t)0x60;
   return S_OK;
}

static void
test_context(struct wddm_device *dev)
{
   struct wddm_exec_context_virtual ctx = { 0 };
   CHECK(wddm_create_context(dev, 3, &ctx) == STATUS_SUCCESS);
   CHECK(last_context.NodeOrdinal == 3);
   CHECK(ctx.d3d == 0x60);
}

/* sync tokens */
static D3DDDICB_SYNCTOKEN last_token;
static HANDLE last_token_contexts[WDDM_SYNC_TOKEN_MAX_CONTEXTS];
static int token_calls;

static HRESULT APIENTRY
fake_sync_token(HANDLE device, const D3DDDICB_SYNCTOKEN *token)
{
   (void)device;
   last_token = *token;
   for (UINT i = 0; i < token->BroadcastContextCount; i++)
      last_token_contexts[i] = token->BroadcastContextArray[i];
   token_calls++;
   return S_OK;
}

static void
test_sync_token(struct wddm_device *dev, D3DDDI_DEVICECALLBACKS *cb)
{
   const struct wddm_exec_context_virtual ctxs[2] = {
      { .d3d = 0x70 },
      { .d3d = 0x71 },
   };
   CHECK(wddm_acquire_sync_token(dev, 0x7f, 2, ctxs) == STATUS_SUCCESS);
   CHECK(last_token.hSyncToken == (HANDLE)(uintptr_t)0x7f);
   CHECK(last_token.BroadcastContextCount == 2);
   CHECK(last_token_contexts[0] == (HANDLE)(uintptr_t)0x70);
   CHECK(last_token_contexts[1] == (HANDLE)(uintptr_t)0x71);
   CHECK(wddm_release_sync_token(dev, 0x7f, 1, ctxs) == STATUS_SUCCESS);
   CHECK(token_calls == 2);
   CHECK(wddm_acquire_sync_token(dev, 0x7f, 0, ctxs) ==
         STATUS_INVALID_PARAMETER);
   CHECK(wddm_acquire_sync_token(dev, 0x7f, WDDM_SYNC_TOKEN_MAX_CONTEXTS + 1,
                                 ctxs) == STATUS_INVALID_PARAMETER);
   cb->pfnReleaseResourceCb = NULL;
   CHECK(wddm_release_sync_token(dev, 0x7f, 1, ctxs) == STATUS_NOT_SUPPORTED);
   CHECK(token_calls == 2);
}

int
main(void)
{
   D3DDDI_ADAPTERCALLBACKS adapter_cb;
   D3DDDI_DEVICECALLBACKS cb;
   memset(&adapter_cb, 0, sizeof(adapter_cb));
   memset(&cb, 0, sizeof(cb));
   cb.pfnEscapeCb = fake_escape;
   cb.pfnCreateHwQueueCb = fake_create_hw_queue;
   cb.pfnMakeResidentCb = fake_make_resident;
   cb.pfnCreateContextCb = fake_create_context;
   cb.pfnAcquireResourceCb = fake_sync_token;
   cb.pfnReleaseResourceCb = fake_sync_token;

   VkD3DDDICallbacksMESA callbacks = {
      .sType = VK_STRUCTURE_TYPE_D3DDDI_CALLBACKS_MESA,
      .hRTAdapter = (HANDLE)(uintptr_t)0x10,
      .hRTDevice = (HANDLE)(uintptr_t)0x20,
      .pAdapterCallbacks = &adapter_cb,
      .pKTCallbacks = &cb,
   };
   struct wddm_device *dev = wddm_open_device_d3dddi(&callbacks);
   CHECK(dev != NULL);
   if (!dev)
      return 1;

   test_hresults(dev);
   test_hw_queue(dev);
   CHECK(last_device == (HANDLE)(uintptr_t)0x20);
   test_make_resident(dev);
   test_context(dev);
   test_sync_token(dev, &cb);

   wddm_close_device(dev);
   if (failures)
      fprintf(stderr, "%d check(s) failed\n", failures);
   else
      printf("wddm-d3dddi: all checks passed\n");
   return failures ? 1 : 0;
}
