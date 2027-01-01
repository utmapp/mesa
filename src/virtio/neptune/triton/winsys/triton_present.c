/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Submit D3D11 presents on the kernel context ordered after the device's
 * rendering work.
 */

#include "triton_present.h"
#include "triton_submit.h"
#include "triton_neptune_km.h"
#include "triton_log.h"

#include "util/u_atomic.h"

/* Select the kernel driver's blit node for contexts requiring DMA buffers. */
#define TRITON_KM_BLIT_NODE 0

void
triton_present_create_kernel_context(PTRITON_DEVICE dev)
{
   /* A context on the kernel driver's blit engine with a DMA buffer: its
    * DxgkDdiPresent writes the blt of a windowed present into one.  The
    * transport's own context is virtual, on a node without. */
   struct wddm_exec_context_virtual ctx;
   const NTSTATUS status =
      wddm_create_context(dev->km.km.wddm, TRITON_KM_BLIT_NODE, &ctx);
   if (NT_SUCCESS(status))
      dev->km.km_context = (HANDLE)ctx.d3d;
   if (NT_SUCCESS(status))
      TR_LOG("present: kernel context created");
   else
      TR_LOG("present: CreateContext failed 0x%08lx", (unsigned long)status);
}

BOOL
triton_present_create_order_context(PTRITON_DEVICE dev)
{
   /* Keep runtime waits on a separate context. The present context waits for
    * GPU completion at every flush, so using it for order points would
    * serialize successive frames. */
   struct wddm_exec_context_virtual ctx;
   NTSTATUS status =
      wddm_create_context(dev->km.km.wddm, TRITON_KM_BLIT_NODE, &ctx);
   if (NT_SUCCESS(status))
      dev->km.km_order_context = (HANDLE)ctx.d3d;
   if (!NT_SUCCESS(status)) {
      TR_LOG("order: CreateContext failed 0x%08lx", (unsigned long)status);
      return FALSE;
   }
   if (!npt_device_set_order_context(dev->km.npt_device, (HANDLE)ctx.d3d)) {
      TR_LOG("order: the transport cannot order its stream");
      wddm_destroy_context_virtual(dev->km.km.wddm, &ctx);
      dev->km.km_order_context = NULL;
      return FALSE;
   }
   return TRUE;
}

/* Submit the frame and queue a wait for GPU completion on the present
 * context. */
HRESULT
triton_present_sync(TRITON_DEVICE_CORE *core)
{
   PTRITON_DEVICE dev = (PTRITON_DEVICE)core;
   if (npt_device_lost(dev->km.npt_device))
      return D3DDDIERR_DEVICEREMOVED;

   if (!triton_submit_gate(dev)) {
      TR_LOG("present: cannot queue frame completion gate, device lost");
      npt_device_set_lost(dev->km.npt_device);
      return D3DDDIERR_DEVICEREMOVED;
   }

   return S_OK;
}

static void
npt_flush(TRITON_DEVICE_CORE *dev)
{
   triton_submit_flush((PTRITON_DEVICE)dev, D3D11_CONTEXT_TYPE_ALL, NULL, NULL);
}

static HRESULT
npt_present(TRITON_DEVICE_CORE *core, TRITON_RESOURCE_CORE *src_core,
            TRITON_RESOURCE_CORE *dst_core, void *dxgi_context)
{
   PTRITON_DEVICE dev = (PTRITON_DEVICE)core;
   PTRITON_RESOURCE src = (PTRITON_RESOURCE)src_core, dst = (PTRITON_RESOURCE)dst_core;

   /* The host worker is gone: DXGI hands the app DEVICE_REMOVED. */
   if (npt_device_lost(dev->km.npt_device))
      return D3DDDIERR_DEVICEREMOVED;
   if (!src->km.km_allocation) {
      /* A missing allocation prevents presentation. Report repeated
       * occurrences. */
      static int drops;
      const int n = p_atomic_inc_return(&drops);
      if (n == 1 || (n & 1023) == 0)
         TR_LOG("Present dropped #%d (%ux%u)", n, src_core->width, src_core->height);
      return S_OK;
   }
   if (src->km.present_companion)
      triton_resource_sync_present_companion(core, src);
   const HRESULT hr = triton_present_sync(core);
   if (FAILED(hr))
      return hr;

   DXGIDDICB_PRESENT cb;
   memset(&cb, 0, sizeof(cb));
   cb.hSrcAllocation = src->km.km_allocation;
   cb.hDstAllocation = dst ? dst->km.km_allocation : 0;
   cb.pDXGIContext   = dxgi_context;
   cb.hContext       = dev->km.km_context;
   return dev->km.present_cb(core->rt_device.handle, &cb);
}

static HRESULT
npt_set_display_mode(TRITON_DEVICE_CORE *core, TRITON_RESOURCE_CORE *res)
{
   PTRITON_DEVICE dev = (PTRITON_DEVICE)core;
   PTRITON_RESOURCE r = (PTRITON_RESOURCE)res;
   if (!r->km.km_allocation)
      return E_INVALIDARG;

   /* Submit rendering before the primary callback. The gate orders the
    * present context, but this device callback is outside the context and
    * cannot wait on its queue. */
   const HRESULT hr = triton_present_sync(core);
   if (FAILED(hr))
      return hr;

   /* Hand the new primary to dxgkrnl.  Without this callback the
    * kernel never adopts the resource's allocation as the VidPn
    * source's primary, and every subsequent flip present completes
    * as a no-op without reaching the display miniport. */
   D3DDDICB_SETDISPLAYMODE cb;
   memset(&cb, 0, sizeof(cb));
   cb.hPrimaryAllocation = r->km.km_allocation;
   return dev->km.kt_callbacks.pfnSetDisplayModeCb(core->rt_device.handle, &cb);
}

/* A resource with an allocation of its own is as resident as the kernel
 * says it is; one without is the host's memory alone, which is never
 * evicted. */
static HRESULT
npt_query_residency(TRITON_DEVICE_CORE *core, TRITON_RESOURCE_CORE *res,
                    D3DDDI_RESIDENCYSTATUS *status)
{
   PTRITON_DEVICE dev = (PTRITON_DEVICE)core;
   const D3DKMT_HANDLE alloc = ((PTRITON_RESOURCE)res)->km.km_allocation;
   *status = D3DDDI_RESIDENCYSTATUS_RESIDENTINGPUMEMORY;
   if (!alloc)
      return S_OK;
   D3DDDICB_QUERYRESIDENCY q;
   memset(&q, 0, sizeof(q));
   q.NumAllocations   = 1;
   q.HandleList       = &alloc;
   q.pResidencyStatus = status;
   return dev->km.kt_callbacks.pfnQueryResidencyCb(core->rt_device.handle, &q);
}

/* Rotate the kernel allocation, primary flag, companion and pending-write
 * state with each flip-model texture. Keep destruction bookkeeping with the
 * runtime resource that owns the allocation. */
static void
npt_rotate_resources(TRITON_DEVICE_CORE *dev, TRITON_RESOURCE_CORE *const *res, UINT count)
{
   (void)dev;
   const TRITON_RESOURCE_KM first = ((PTRITON_RESOURCE)res[0])->km;
   for (UINT i = 0; i < count; i++) {
      TRITON_RESOURCE_KM *to = &((PTRITON_RESOURCE)res[i])->km;
      TRITON_RESOURCE_KM from = i + 1 < count ? ((PTRITON_RESOURCE)res[i + 1])->km : first;
      from.alloc_minted = to->alloc_minted;
      from.is_opened = to->is_opened;
      *to = from;
   }
}

const TRITON_WINSYS triton_npt_winsys = {
   .flush = npt_flush,
   .sync = triton_present_sync,
   .present = npt_present,
   .set_display_mode = npt_set_display_mode,
   .query_residency = npt_query_residency,
   .rotate_resources = npt_rotate_resources,
   .blt = triton_npt_blt,
};
