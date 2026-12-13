/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * DXGI DDI handlers and base function table installer.
 *
 * MSDN: DXGI_DDI_BASE_FUNCTIONS / DXGI1_2_DDI_BASE_FUNCTIONS /
 * DXGI1_3_DDI_BASE_FUNCTIONS — function pointer signatures and the
 * IS_DXGI*_BASE_FUNCTIONS tier-detection macros live in d3d10umddi.h
 * and dxgiddi.h.
 */

#include "tritonDevice.h"
#include "triton_log.h"
#include "tritonDxgi.h"
#include "tritonPresent.h"
#include "npt_shared_texture.h"   /* host format of a primary */

#include <dxgiddi.h>

#include "tritonSharedBridge.h"

/* Take/drop presentLock where the caller tolerates it not existing yet: the
 * critical sections are created on the CreateDevice success path, and before
 * that there is no second thread on this device to serialise against. */
void
tritonPresentLock(PTRITON_DEVICE pD)
{
   if (pD->km.presentLockInit)
      EnterCriticalSection(&pD->km.presentLock);
}

void
tritonPresentUnlock(PTRITON_DEVICE pD)
{
   if (pD->km.presentLockInit)
      LeaveCriticalSection(&pD->km.presentLock);
}

/* Flush the frame to the host and order the present context behind its
 * completion on the GPU.
 *
 * Nothing host-side flushes the producing context on present: the scanout and
 * DWM sample the texture's shared memory directly, so an unflushed frame would
 * sit in the host's command buffer and the consumer would show stale or
 * initial-zero contents.  The presentable blob and the host's render target
 * alias the same memory across a process boundary and Metal has no implicit
 * cross-device sync, so the consumer must not look before the GPU is done
 * either.
 *
 * The frame ends with a Signal of the present fence.  A command to the
 * transport's frame queue carries the gate on that value (the host answers
 * the command when the GPU has reached it; npt_d3d11_fence_gate), and the
 * present context is made to wait for the command.  What the caller then
 * queues on that context -- pfnPresentCb -- runs behind the wait, so dxgkrnl
 * flips, blts or hands the frame to DWM only when it is complete, and this
 * thread goes on with the next frame.  It is not held back: presents retire
 * only behind the GPU's completion, so the kernel's count of queued presents
 * bounds how far an app gets ahead.
 *
 * There is no other way to present: a frame which cannot be gated is not
 * shown.  The gate fails only when the host or the kernel device is gone, so
 * the device is then lost, and the caller returns that to the runtime.
 *
 * The command does not name the frame's primary as one it writes, though
 * the kernel call has a place for that: what dxgkrnl does with a command
 * to a hardware queue which names a primary still queued for a flip is not
 * known, the kernel driver reads nothing of it, and the wait above already
 * orders the present. */
HRESULT
tritonPresentSync(PTRITON_DEVICE pD)
{
   UINT sync = 0;
   UINT64 syncValue = 0;
   BOOL gated = FALSE;

   if (tritonReportLost(pD))
      return D3DDDIERR_DEVICEREMOVED;

   tritonPresentLock(pD);
   if (pD->core.pCtx && pD->km.pPresentFence && pD->km.hKMContext) {
      const UINT64 v = ++pD->km.presentFenceValue;
      if (SUCCEEDED(ID3D11DeviceContext4_Signal(pD->core.pCtx,
                                                pD->km.pPresentFence, v))) {
         /* The frame's stream, as the submission which names what it
          * wrote. */
         tritonSubmitFlush(pD, D3D11_CONTEXT_TYPE_ALL, NULL, NULL);
         /* Under the lock: the gates of a device's frames go out in the
          * order of their values, on one ring. */
         gated = npt_d3d11_fence_gate(pD->km.pPresentFence, v, NULL, 0,
                                      &sync, &syncValue);
      }
   }
   tritonPresentUnlock(pD);

   if (gated) {
      const struct wddm_exec_context_virtual ctx = {
         .d3d = (uintptr_t)pD->km.hKMContext,
      };
      const D3DKMT_HANDLE hSync = sync;
      EnterCriticalSection(&pD->km.kmCtxLock);
      const NTSTATUS status = wddm_wait_syncs_from_gpu(pD->km.Km.pWddm, &ctx,
                                                       1, &hSync, &syncValue);
      LeaveCriticalSection(&pD->km.kmCtxLock);
      if (!NT_SUCCESS(status)) {
         TR_LOG("present: the present context can not wait for the frame "
                "(0x%08lx)", (unsigned long)status);
         gated = FALSE;
      }
   }
   if (!gated) {
      TR_LOG("present: no gate for the frame; the device is lost");
      npt_device_set_lost(pD->km.pNptDevice);
      tritonReportLost(pD);
      return D3DDDIERR_DEVICEREMOVED;
   }

   return S_OK;
}

/* Submit the flip/blit to dxgkrnl under kmCtxLock: DWM's present threads
 * all share pD->hKMContext, and only one thread may drive an HCONTEXT at a
 * time (see kmCtxLock in winsys/tritonDevice.h). */
static HRESULT
tritonPresentSubmitCb(PTRITON_DEVICE pD, DXGIDDICB_PRESENT *cb)
{
   if (!pD->km.presentLockInit)
      return pD->km.pfnPresentCb(pD->core.hRTDevice.handle, cb);
   EnterCriticalSection(&pD->km.kmCtxLock);
   HRESULT hr = pD->km.pfnPresentCb(pD->core.hRTDevice.handle, cb);
   LeaveCriticalSection(&pD->km.kmCtxLock);
   return hr;
}

/* The D3D11 runtime queues the Destroy* DDI of every object the app
 * releases until the driver calls pfnPerformAmortizedProcessingCb, as a
 * driver does when it submits a command buffer; Triton submits at
 * present.  Without the call the queue drains only at an app Flush or the
 * runtime's own backlog limit, and RotateResourceIdentities recreates
 * every released view of a back buffer on each flip.  The callback
 * re-enters the Destroy* DDIs on this thread, so no Triton lock may be
 * held. */
static void
tritonPresentAmortize(TRITON_DEVICE_CORE *pD)
{
   pD->pUMCallbacks->pfnPerformAmortizedProcessingCb(pD->hRTCoreLayer);
}

static HRESULT APIENTRY
tritonDxgiPresent(DXGI_DDI_ARG_PRESENT *pArgs)
{
   if (!pArgs) return E_INVALIDARG;

   /* The DXGI DDI uses UINT_PTR handles whose runtime value is the same
    * pDrvPrivate pointer the D3D11 DDI installs, cast to integer. */
   PTRITON_DEVICE   pD  = (PTRITON_DEVICE)(uintptr_t)pArgs->hDevice;
   PTRITON_RESOURCE src = (PTRITON_RESOURCE)(uintptr_t)pArgs->hSurfaceToPresent;
   PTRITON_RESOURCE dst = (PTRITON_RESOURCE)(uintptr_t)pArgs->hDstResource;

   if (!pD || !src) return E_INVALIDARG;
   /* The host worker is gone: DXGI hands the app DEVICE_REMOVED. */
   if (npt_device_lost(pD->km.pNptDevice))
      return D3DDDIERR_DEVICEREMOVED;
   /* Pin the device for the whole present (see presentInFlight in winsys/tritonDevice.h). */
   InterlockedIncrement(&pD->km.presentInFlight);
   if (!src->km.hKMAllocation) {
      /* Presents must not be dropped silently in steady state; a burst
       * here means an allocation-less surface is being presented. */
      static LONG dropCount;
      LONG n = InterlockedIncrement(&dropCount);
      if (n == 1 || (n & 1023) == 0)
         TR_LOG("Present dropped #%ld (kmalloc=0x%x %ux%u)",
                n, src->km.hKMAllocation, src->core.Width, src->core.Height);
      InterlockedDecrement(&pD->km.presentInFlight);
      return S_OK;
   }
   /* Nothing host-side flushes the producing context on present: the
    * scanout / DWM samples the dmabuf directly, so an unflushed frame
    * would sit in the host D3D command buffer indefinitely and the
    * consumer would composite stale or initial-zero contents.  Flush, and
    * queue the present behind the frame's completion on the GPU: see
    * tritonPresentSync. */
   if (src->km.pPresentCompanion) {
      tritonPresentLock(pD);
      tritonResourceSyncPresentCompanion(&pD->core, src);
      tritonPresentUnlock(pD);
   }
   {
      const HRESULT shr = tritonPresentSync(pD);
      if (FAILED(shr)) {
         InterlockedDecrement(&pD->km.presentInFlight);
         return shr;
      }
   }

   /* DXGIDDICB_PRESENT (MSDN):
    *   hSrcAllocation  the rendered back buffer to present (a flip-primary
    *                   KM allocation in source-0).
    *   hDstAllocation  the blit destination, or 0 for a flip-style present.
    *   hContext        the device's kernel context that retires the present.
    *   pDXGIContext    runtime cookie threaded through unchanged. */
   DXGIDDICB_PRESENT cb;
   memset(&cb, 0, sizeof(cb));
   cb.hSrcAllocation = src->km.hKMAllocation;
   cb.hDstAllocation = dst ? dst->km.hKMAllocation : 0;
   cb.pDXGIContext   = pArgs->pDXGIContext;
   cb.hContext       = pD->km.hKMContext;
   HRESULT hr = tritonPresentSubmitCb(pD, &cb);
   InterlockedDecrement(&pD->km.presentInFlight);
   return hr;
}

static HRESULT APIENTRY
tritonDxgiGetGammaCaps(DXGI_DDI_ARG_GET_GAMMA_CONTROL_CAPS *pArgs)
{
   if (!pArgs || !pArgs->pGammaCapabilities) return E_INVALIDARG;
   /* Identity gamma: no scale/offset support and no control points, so the
    * runtime does not attempt gamma programming on this adapter. */
   DXGI_GAMMA_CONTROL_CAPABILITIES *c = pArgs->pGammaCapabilities;
   c->ScaleAndOffsetSupported = FALSE;
   c->MaxConvertedValue       = 1.0f;
   c->MinConvertedValue       = 0.0f;
   c->NumGammaControlPoints   = 0;
   return S_OK;
}

static HRESULT APIENTRY
tritonDxgiSetDisplayMode(DXGI_DDI_ARG_SETDISPLAYMODE *pArgs)
{
   if (!pArgs)
      return E_INVALIDARG;

   /* Hand the new primary to dxgkrnl.  Without this callback the
    * kernel never adopts the resource's allocation as the VidPn
    * source's primary, and every subsequent flip present completes
    * as a no-op without reaching the display miniport. */
   PTRITON_DEVICE   pD = (PTRITON_DEVICE)(uintptr_t)pArgs->hDevice;
   PTRITON_RESOURCE r  = (PTRITON_RESOURCE)(uintptr_t)pArgs->hResource;
   if (!pD || !r)
      return E_INVALIDARG;
   if (!r->km.hKMAllocation)
      return E_INVALIDARG;

   /* What was rendered to the primary reaches the host and the GPU first.
    * This is a callback of the device and not a command on a context, so
    * no wait on a context can hold it: the gate orders the present context
    * and the callback follows in time only.  Pinned as a present is (see
    * presentInFlight in winsys/tritonDevice.h). */
   InterlockedIncrement(&pD->km.presentInFlight);
   HRESULT hr = tritonPresentSync(pD);
   if (SUCCEEDED(hr)) {
      D3DDDICB_SETDISPLAYMODE cb;
      memset(&cb, 0, sizeof(cb));
      cb.hPrimaryAllocation = r->km.hKMAllocation;
      hr = pD->km.KTCallbacks.pfnSetDisplayModeCb(pD->core.hRTDevice.handle, &cb);
   }
   InterlockedDecrement(&pD->km.presentInFlight);
   return hr;
}

static HRESULT APIENTRY
tritonDxgiSetResourcePriority(DXGI_DDI_ARG_SETRESOURCEPRIORITY *pArgs)
{
   (void)pArgs;
   /* Priority is advisory; the KMD WDDM scheduler is free to ignore it. */
   return S_OK;
}

static HRESULT APIENTRY
tritonDxgiQueryResourceResidency(DXGI_DDI_ARG_QUERYRESOURCERESIDENCY *pArgs)
{
   if (!pArgs || !pArgs->pStatus) return E_INVALIDARG;
   PTRITON_DEVICE pD = (PTRITON_DEVICE)(uintptr_t)pArgs->hDevice;
   if (!pD) return E_INVALIDARG;
   /* A resource with an allocation of its own is as resident as the kernel
    * says it is, as upstream's drivers ask it; one without is the host's
    * memory alone, which is never evicted. */
   for (UINT i = 0; i < pArgs->Resources; i++) {
      const PTRITON_RESOURCE r = pArgs->pResources
         ? (PTRITON_RESOURCE)(uintptr_t)pArgs->pResources[i] : NULL;
      pArgs->pStatus[i] = DXGI_DDI_RESIDENCY_FULLY_RESIDENT;
      if (!r || !r->km.hKMAllocation)
         continue;
      D3DKMT_HANDLE alloc = r->km.hKMAllocation;
      D3DDDI_RESIDENCYSTATUS status = D3DDDI_RESIDENCYSTATUS_RESIDENTINGPUMEMORY;
      D3DDDICB_QUERYRESIDENCY q;
      memset(&q, 0, sizeof(q));
      q.NumAllocations   = 1;
      q.HandleList       = &alloc;
      q.pResidencyStatus = &status;
      const HRESULT hr =
         pD->km.KTCallbacks.pfnQueryResidencyCb(pD->core.hRTDevice.handle, &q);
      if (FAILED(hr))
         return hr;
      switch (status) {
      case D3DDDI_RESIDENCYSTATUS_RESIDENTINSHAREDMEMORY:
         pArgs->pStatus[i] = DXGI_DDI_RESIDENCY_RESIDENT_IN_SHARED_MEMORY;
         break;
      case D3DDDI_RESIDENCYSTATUS_NOTRESIDENT:
         pArgs->pStatus[i] = DXGI_DDI_RESIDENCY_EVICTED_TO_DISK;
         break;
      default:
         break;
      }
   }
   return S_OK;
}

static HRESULT APIENTRY
tritonDxgiRotateResourceIdentities(DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES *pArgs)
{
   if (!pArgs)
      return E_INVALIDARG;
   PTRITON_DEVICE pD = (PTRITON_DEVICE)(uintptr_t)pArgs->hDevice;
   const UINT n = pArgs->Resources;
   UINT i;
   if (!pD || n <= 1 || !pArgs->pResources)
      return S_OK;

   for (i = 0; i < n; ++i) {
      PTRITON_RESOURCE r = (PTRITON_RESOURCE)(uintptr_t)pArgs->pResources[i];
      if (!r || !r->core.pResource) {
         TR_LOG("RotateResourceIdentities: buffer %u has no backing; "
                "flip chain left unrotated", i);
         return S_OK;
      }
   }

   /* What was written is remembered by resource, and the resources are
    * about to stand for other allocations.  Under the lock: another
    * swapchain's present takes the list on a thread of its own.  What is
    * bound for output is not flushed for: a rotation follows a present,
    * whose gate took it, so that would be a kernel submission a frame which
    * names nothing.  The rotation below stays under it too: that present
    * reads the allocation and primary flag of every resource it names. */
   tritonPresentLock(pD);
   if (pD->core.cWritten)
      tritonSubmitFlush(pD, D3D11_CONTEXT_TYPE_ALL, NULL, NULL);

   /* Flip-model back buffers (windowed shared textures AND scanout
    * primaries) are DISTINCT host textures, each with its own blob-
    * backed KM allocation that consumers have imported.  Left-rotate
    * the backing tuples (resource[i] adopts resource[i+1]'s storage;
    * MSDN: "0 <= 1, 1 <= 2, etc."), keeping (host texture, present
    * companion, allocation) together so present tokens keep naming the storage
    * that was actually rendered.  What describes the storage goes with it:
    * whether it is a primary (a flush names only primaries, and the kernel
    * refuses any other allocation as one) and whether its companion was
    * written since a flush named it.  The runtime resource stays: it is the
    * resource's own identity, and the one DestroyResource frees the
    * allocations by. */
   {
      PTRITON_RESOURCE r0 = (PTRITON_RESOURCE)(uintptr_t)pArgs->pResources[0];
      ID3D11Resource *tmpRes    = r0->core.pResource;
      ID3D11Resource *tmpComp   = r0->km.pPresentCompanion;
      D3DKMT_HANDLE   tmpAlloc  = r0->km.hKMAllocation;
      BOOL            tmpShared = r0->km.IsShared;
      BOOL            tmpPrimary = r0->km.IsPresentable;
      BOOL            tmpCompW  = r0->km.CompanionWritten;
      for (i = 0; i + 1 < n; ++i) {
         PTRITON_RESOURCE a = (PTRITON_RESOURCE)(uintptr_t)pArgs->pResources[i];
         PTRITON_RESOURCE b = (PTRITON_RESOURCE)(uintptr_t)pArgs->pResources[i + 1];
         a->core.pResource     = b->core.pResource;
         a->km.pPresentCompanion = b->km.pPresentCompanion;
         a->km.hKMAllocation = b->km.hKMAllocation;
         a->km.IsShared      = b->km.IsShared;
         a->km.IsPresentable = b->km.IsPresentable;
         a->km.CompanionWritten = b->km.CompanionWritten;
      }
      {
         PTRITON_RESOURCE last =
            (PTRITON_RESOURCE)(uintptr_t)pArgs->pResources[n - 1];
         last->core.pResource     = tmpRes;
         last->km.pPresentCompanion = tmpComp;
         last->km.hKMAllocation = tmpAlloc;
         last->km.IsShared      = tmpShared;
         last->km.IsPresentable = tmpPrimary;
         last->km.CompanionWritten = tmpCompW;
      }
   }
   tritonPresentUnlock(pD);

   /* Host views wrapping these resources still target the pre-rotation
    * textures; rebuild them in place. */
   for (i = 0; i < n; ++i)
      tritonResourceRecreateViews(&pD->core,
         &((PTRITON_RESOURCE)(uintptr_t)pArgs->pResources[i])->core);

   /* Have the runtime replay current bindings through the DDI so the
    * host context picks up the recreated views ("the driver might be
    * required to reapply currently bound views" — MSDN). */
   {
      const D3D11DDI_CORELAYER_DEVICECALLBACKS *cb = pD->core.pUMCallbacks;
      const UINT srvs = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
      cb->pfnStateVsSrvCb(pD->core.hRTCoreLayer, 0, srvs);
      cb->pfnStateGsSrvCb(pD->core.hRTCoreLayer, 0, srvs);
      cb->pfnStatePsSrvCb(pD->core.hRTCoreLayer, 0, srvs);
      cb->pfnStateHsSrvCb(pD->core.hRTCoreLayer, 0, srvs);
      cb->pfnStateDsSrvCb(pD->core.hRTCoreLayer, 0, srvs);
      cb->pfnStateCsSrvCb(pD->core.hRTCoreLayer, 0, srvs);
      cb->pfnStateCsUavCb(pD->core.hRTCoreLayer, 0, D3D11_1_UAV_SLOT_COUNT);
      cb->pfnStateOmRenderTargetsCb(pD->core.hRTCoreLayer);
   }
   return S_OK;
}


/* The extent of a texture subresource's mip. */
static void
tritonDxgiSubresourceExtent(PTRITON_RESOURCE r, UINT Subresource, UINT *pW, UINT *pH)
{
   const UINT mip = Subresource % (r->core.MipLevels ? r->core.MipLevels : 1);
   *pW = r->core.Width  >> mip ? r->core.Width  >> mip : 1;
   *pH = r->core.Height >> mip ? r->core.Height >> mip : 1;
}

/* Shared body for Blt and Blt1.  Blt has no explicit source rectangle
 * (the whole source subresource is the implied src); Blt1 passes one. */
static HRESULT
tritonDxgiBltCommon(DXGI_DDI_HDEVICE hDevice,
                    DXGI_DDI_HRESOURCE hDst, UINT DstSubresource,
                    UINT DstLeft, UINT DstTop, UINT DstRight, UINT DstBottom,
                    DXGI_DDI_HRESOURCE hSrc, UINT SrcSubresource,
                    UINT SrcLeft, UINT SrcTop, UINT SrcRight, UINT SrcBottom,
                    DXGI_DDI_ARG_BLT_FLAGS Flags, DXGI_DDI_MODE_ROTATION Rotate)
{
   PTRITON_DEVICE   pD  = (PTRITON_DEVICE)(uintptr_t)hDevice;
   PTRITON_RESOURCE dst = (PTRITON_RESOURCE)(uintptr_t)hDst;
   PTRITON_RESOURCE src = (PTRITON_RESOURCE)(uintptr_t)hSrc;
   if (!pD || !pD->core.pCtx || !dst || !src || !dst->core.pResource || !src->core.pResource)
      return E_INVALIDARG;

   /* Keep both rectangles inside their subresources: an inverted or
    * oversized source would wrap the extents below and reach the host as
    * an out-of-bounds box.  An empty destination stays "no rectangle". */
   if (!Flags.Resolve) {
      UINT w, h;
      tritonDxgiSubresourceExtent(src, SrcSubresource, &w, &h);
      SrcRight  = SrcRight  < w ? SrcRight  : w;
      SrcBottom = SrcBottom < h ? SrcBottom : h;
      tritonDxgiSubresourceExtent(dst, DstSubresource, &w, &h);
      DstRight  = DstRight  < w ? DstRight  : w;
      DstBottom = DstBottom < h ? DstBottom : h;
      if (SrcLeft >= SrcRight || SrcTop >= SrcBottom)
         return E_INVALIDARG;
   }

   /* Pin the device for the whole blt (see presentInFlight in winsys/tritonDevice.h): this
    * runs on the DXGI DDI alongside the present threads, and drives the same
    * immediate context DestroyDevice releases. */
   InterlockedIncrement(&pD->km.presentInFlight);

   /* MSAA resolve blt. */
   if (Flags.Resolve) {
      tritonPresentLock(pD);
      ID3D11DeviceContext4_ResolveSubresource(pD->core.pCtx,
                                              dst->core.pResource, DstSubresource,
                                              src->core.pResource, SrcSubresource,
                                              (DXGI_FORMAT)dst->core.Format);
      tritonPresentUnlock(pD);
      tritonMarkWritten(&pD->core, &dst->core);
      {
         const HRESULT shr = Flags.Present ? tritonPresentSync(pD) : S_OK;
         InterlockedDecrement(&pD->km.presentInFlight);
         return shr;
      }
   }

   /* A blt with no destination rectangle which has to be drawn -- a rotated
    * display mode, a stretch or a conversion, which a copy cannot do (it
    * copies zeros across format families) -- draws into the whole
    * destination. */
   if ((Rotate == DXGI_DDI_MODE_ROTATION_ROTATE90 ||
        Rotate == DXGI_DDI_MODE_ROTATION_ROTATE180 ||
        Rotate == DXGI_DDI_MODE_ROTATION_ROTATE270 ||
        Flags.Stretch || Flags.Convert ||
        src->core.Format != dst->core.Format) &&
       (DstRight <= DstLeft || DstBottom <= DstTop)) {
      UINT dw, dh;
      tritonDxgiSubresourceExtent(dst, DstSubresource, &dw, &dh);
      DstLeft = DstTop = 0;
      DstRight = dw;
      DstBottom = dh;
   }

   const UINT dstW = (DstRight  > DstLeft) ? DstRight  - DstLeft : 0;
   const UINT dstH = (DstBottom > DstTop)  ? DstBottom - DstTop  : 0;

   D3D11_BOX box;
   box.left   = SrcLeft;
   box.top    = SrcTop;
   box.front  = 0;
   box.right  = SrcRight;
   box.bottom = SrcBottom;
   box.back   = 1;

   /* Stretching and cross-format blts cannot ride CopySubresourceRegion:
    * it has no stretch semantics, and the host silently copies ZEROS
    * between different format families (the blt-model exclusive-fullscreen
    * present is exactly such a blt -- see triton_blt_stretch).  Route
    * them through the back end's blit or the driver's draw; same-format
    * 1:1 blts (DWM's redirection copies) keep the plain copy below. */
   {
      const UINT bw = box.right  - box.left;
      const UINT bh = box.bottom - box.top;
      /* A rotated display mode: the picture is turned on its way to the
       * primary, which a copy cannot do. */
      const BOOL turned = Rotate == DXGI_DDI_MODE_ROTATION_ROTATE90 ||
                          Rotate == DXGI_DDI_MODE_ROTATION_ROTATE180 ||
                          Rotate == DXGI_DDI_MODE_ROTATION_ROTATE270;
      const BOOL needStretch = Flags.Stretch || Flags.Convert || turned ||
                               (dstW && bw != dstW) ||
                               (dstH && bh != dstH) ||
                               src->core.Format != dst->core.Format;
      if (needStretch && dstW && dstH && bw && bh &&
          src->core.SampleDesc.Count <= 1 && dst->core.SampleDesc.Count <= 1) {
         const RECT dstRect = { (LONG)DstLeft, (LONG)DstTop,
                                (LONG)DstRight, (LONG)DstBottom };
         const RECT srcRect = { (LONG)box.left, (LONG)box.top,
                                (LONG)box.right, (LONG)box.bottom };
         const UINT how =
            (src->km.IsPresentable ? TRITON_BLT_SRC_SHARED_FORMAT : 0) |
            (dst->km.IsPresentable ? TRITON_BLT_DST_SHARED_FORMAT : 0) |
            (dst->km.IsShared || dst->km.IsPresentable ? TRITON_BLT_DST_MUTABLE : 0);
         HRESULT shr;
         if (pD->km.pBltExt && triton_blt_back_end_takes(&dst->core, &src->core) &&
             !triton_blt_reencodes(&pD->core, &dst->core, &src->core, how)) {
            /* The back end's own blit: no shaders or state of the driver's
             * on the application's context, and so nothing for the runtime
             * to put back.  It makes its views in the textures' own
             * formats, which is what the driver's draw does unless the
             * gamma rules have it write through the destination's sRGB
             * twin; such a blit the driver still draws.  Linear, as the
             * driver's sampler is. */
            tritonPresentLock(pD);
            npt_d3d11_ext_blt(pD->km.pBltExt, dst->core.pResource, DstSubresource,
                              &dstRect, src->core.pResource, SrcSubresource,
                              &srcRect, 1u /* linear */, (UINT)Rotate);
            tritonPresentUnlock(pD);
            shr = S_OK;
         } else {
            shr = triton_blt_stretch(&pD->core, &dst->core, DstSubresource,
                                     &dstRect, &src->core, SrcSubresource,
                                     &srcRect, Rotate, how);
         }
         if (SUCCEEDED(shr)) {
            tritonMarkWritten(&pD->core, &dst->core);
            {
               const HRESULT phr = Flags.Present ? tritonPresentSync(pD) : S_OK;
               InterlockedDecrement(&pD->km.presentInFlight);
               return phr;
            }
         }
         /* Fall through to the clamped copy as a last resort. */
      }
   }

   /* Clamp the copied extent to the smaller of src box and dst rect (only
    * reachable when neither blit could run). */
   if (dstW && (box.right - box.left) != dstW) {
      TR_STUB("DxgiBlt stretch width (copy clamped)");
      if (box.right - box.left > dstW)
         box.right = box.left + dstW;
   }
   if (dstH && (box.bottom - box.top) != dstH) {
      TR_STUB("DxgiBlt stretch height (copy clamped)");
      if (box.bottom - box.top > dstH)
         box.bottom = box.top + dstH;
   }

   /* And to what fits in the destination from DstLeft/DstTop, which an
    * empty destination rectangle did not bound. */
   UINT dw, dh;
   tritonDxgiSubresourceExtent(dst, DstSubresource, &dw, &dh);
   if (DstLeft < dw && DstTop < dh) {
      if (box.right - box.left > dw - DstLeft)
         box.right = box.left + (dw - DstLeft);
      if (box.bottom - box.top > dh - DstTop)
         box.bottom = box.top + (dh - DstTop);
      tritonPresentLock(pD);
      ID3D11DeviceContext4_CopySubresourceRegion(pD->core.pCtx,
                                                 dst->core.pResource, DstSubresource,
                                                 DstLeft, DstTop, 0,
                                                 src->core.pResource, SrcSubresource,
                                                 &box);
      tritonPresentUnlock(pD);
   }
   tritonMarkWritten(&pD->core, &dst->core);
   /* A presentation blt is the present: no pfnPresentCb follows it, so the
    * wait orders whatever dxgkrnl queues next on the present context.  A blt
    * which is not one goes to the host with the stream recorded before it,
    * as upstream's drivers flush one: what the runtime blts for itself (into
    * a redirection or shared surface) another device reads next.  No gate:
    * nothing is queued behind it on the present context. */
   {
      HRESULT shr = S_OK;
      if (Flags.Present)
         shr = tritonPresentSync(pD);
      else
         tritonSubmitFlush(pD, D3D11_CONTEXT_TYPE_ALL, NULL, NULL);
      InterlockedDecrement(&pD->km.presentInFlight);
      return shr;
   }
}

static HRESULT APIENTRY
tritonDxgiBlt(DXGI_DDI_ARG_BLT *pArgs)
{
   if (!pArgs)
      return E_INVALIDARG;
   PTRITON_RESOURCE src = (PTRITON_RESOURCE)(uintptr_t)pArgs->hSrcResource;
   if (!src)
      return E_INVALIDARG;
   /* The implied source box is the whole source subresource, which for a
    * mip above 0 is that mip's extent. */
   UINT srcW, srcH;
   tritonDxgiSubresourceExtent(src, pArgs->SrcSubresource, &srcW, &srcH);
   return tritonDxgiBltCommon(pArgs->hDevice,
                              pArgs->hDstResource, pArgs->DstSubresource,
                              pArgs->DstLeft, pArgs->DstTop,
                              pArgs->DstRight, pArgs->DstBottom,
                              pArgs->hSrcResource, pArgs->SrcSubresource,
                              0, 0, srcW, srcH,
                              pArgs->Flags, pArgs->Rotate);
}

static HRESULT APIENTRY
tritonDxgiResolveSharedResource(DXGI_DDI_ARG_RESOLVESHAREDRESOURCE *pArgs)
{
   /* Nothing to copy: a shared texture is host storage from the time it
    * is opened (tritonSharedBridge).  What the call means for a consumer is
    * that the rendering to the surface is finished, so it is flushed and
    * the device's context ordered behind it.  Pinned as a present is (see
    * presentInFlight in winsys/tritonDevice.h). */
   PTRITON_DEVICE pD = pArgs ? (PTRITON_DEVICE)(uintptr_t)pArgs->hDevice : NULL;
   if (!pD)
      return E_INVALIDARG;
   InterlockedIncrement(&pD->km.presentInFlight);
   const HRESULT shr = tritonPresentSync(pD);
   InterlockedDecrement(&pD->km.presentInFlight);
   return shr;
}

static HRESULT APIENTRY
tritonDxgiBlt1(DXGI_DDI_ARG_BLT1 *pArgs)
{
   if (!pArgs)
      return E_INVALIDARG;
   return tritonDxgiBltCommon(pArgs->hDevice,
                              pArgs->hDstResource, pArgs->DstSubresource,
                              pArgs->DstLeft, pArgs->DstTop,
                              pArgs->DstRight, pArgs->DstBottom,
                              pArgs->hSrcResource, pArgs->SrcSubresource,
                              pArgs->SrcLeft, pArgs->SrcTop,
                              pArgs->SrcRight, pArgs->SrcBottom,
                              pArgs->Flags, pArgs->Rotate);
}

static HRESULT APIENTRY
tritonDxgiOfferResources(DXGI_DDI_ARG_OFFERRESOURCES *pArgs)
{
   (void)pArgs;
   /* DXGI 1.2 budget-aware paging hint; advisory. */
   return S_OK;
}

static HRESULT APIENTRY
tritonDxgiReclaimResources(DXGI_DDI_ARG_RECLAIMRESOURCES *pArgs)
{
   if (!pArgs) return E_INVALIDARG;
   /* No resources are ever discarded, so every reclaim succeeds. */
   if (pArgs->pDiscarded)
      for (UINT i = 0; i < pArgs->Resources; i++)
         pArgs->pDiscarded[i] = FALSE;
   return S_OK;
}

/* DXGI 1.5 variants: the offer gains D3DDDI_OFFER_FLAGS (still advisory
 * here) and the reclaim reports a per-resource D3DDDI_RECLAIM_RESULT
 * instead of a BOOL. */
static HRESULT APIENTRY
tritonDxgiOfferResources1(DXGI_DDI_ARG_OFFERRESOURCES1 *pArgs)
{
   (void)pArgs;
   return S_OK;
}

static HRESULT APIENTRY
tritonDxgiReclaimResources1(DXGI_DDI_ARG_RECLAIMRESOURCES1 *pArgs)
{
   if (!pArgs) return E_INVALIDARG;
   /* No resources are ever discarded, so every reclaim finds the content
    * intact. */
   if (pArgs->pResults)
      for (UINT i = 0; i < pArgs->Resources; i++)
         pArgs->pResults[i] = D3DDDI_RECLAIM_RESULT_OK;
   return S_OK;
}

static HRESULT APIENTRY
tritonDxgiPresent1(DXGI_DDI_ARG_PRESENT1 *pArgs)
{
   if (!pArgs)
      return E_INVALIDARG;

   /* DXGI_DDI_ARG_PRESENT1 (MSDN):
    *   phSurfacesToPresent[0..SurfacesToPresent-1]  source surfaces (the
    *     first is always the primary plane; secondary planes are stereo).
    *   hDstResource                                  blit destination or 0. */
   PTRITON_DEVICE pD = (PTRITON_DEVICE)(uintptr_t)pArgs->hDevice;
   if (!pD || !pArgs->SurfacesToPresent || !pArgs->phSurfacesToPresent)
      return E_INVALIDARG;
   PTRITON_RESOURCE src =
      (PTRITON_RESOURCE)(uintptr_t)pArgs->phSurfacesToPresent[0].hSurface;
   PTRITON_RESOURCE dst = (PTRITON_RESOURCE)(uintptr_t)pArgs->hDstResource;
   if (!src) return E_INVALIDARG;
   /* The host worker is gone: DXGI hands the app DEVICE_REMOVED (as
    * tritonDxgiPresent; flip-model swap chains present through here). */
   if (npt_device_lost(pD->km.pNptDevice))
      return D3DDDIERR_DEVICEREMOVED;
   InterlockedIncrement(&pD->km.presentInFlight);   /* see tritonDxgiPresent */
   if (!src->km.hKMAllocation) {
      static LONG dropCount1;
      LONG n = InterlockedIncrement(&dropCount1);
      if (n == 1 || (n & 1023) == 0)
         TR_LOG("Present1 dropped #%ld (kmalloc=0x%x %ux%u)",
                n, src->km.hKMAllocation, src->core.Width, src->core.Height);
      InterlockedDecrement(&pD->km.presentInFlight);
      return S_OK;
   }
   /* See tritonDxgiPresent: the frame must reach the host and be gated
    * before the kernel present (tritonPresentSync); a companion-backed
    * surface is filled first. */
   if (src->km.pPresentCompanion) {
      tritonPresentLock(pD);
      tritonResourceSyncPresentCompanion(&pD->core, src);
      tritonPresentUnlock(pD);
   }
   {
      const HRESULT shr = tritonPresentSync(pD);
      if (FAILED(shr)) {
         InterlockedDecrement(&pD->km.presentInFlight);
         return shr;
      }
   }

   DXGIDDICB_PRESENT cb;
   memset(&cb, 0, sizeof(cb));
   cb.hSrcAllocation = src->km.hKMAllocation;
   cb.hDstAllocation = dst ? dst->km.hKMAllocation : 0;
   cb.pDXGIContext   = pArgs->pDXGIContext;
   cb.hContext       = pD->km.hKMContext;
   HRESULT hr = tritonPresentSubmitCb(pD, &cb);
   tritonPresentAmortize(&pD->core);
   InterlockedDecrement(&pD->km.presentInFlight);
   return hr;
}

static HRESULT APIENTRY
tritonDxgiPresent1_6_1(DXGI1_6_1_DDI_ARG_PRESENT *pArgs)
{
   /* DXGI1_6_1_DDI_ARG_PRESENT is DXGI_DDI_ARG_PRESENT1 with the trailing
    * UINT Reserved repurposed as DXGI_DDI_MODE_ROTATION RotationHint
    * (dxgiddi.h) -- every field this driver reads is at the same offset,
    * and the hint (advisory pre-rotation) is ignored like Reserved was. */
   return tritonDxgiPresent1((DXGI_DDI_ARG_PRESENT1 *)pArgs);
}

static HRESULT APIENTRY
tritonDxgiCheckPresentDurationSupport(DXGI_DDI_ARG_CHECKPRESENTDURATIONSUPPORT *pArgs)
{
   if (!pArgs) return E_INVALIDARG;
   /* No custom present-duration support — runtime falls back to vblank. */
   pArgs->ClosestSmallerDuration = 0;
   pArgs->ClosestLargerDuration  = 0;
   return S_OK;
}

static HRESULT APIENTRY
tritonDxgiTrimResidencySet(DXGI_DDI_ARG_TRIMRESIDENCYSET *pArgs)
{
   (void)pArgs;
   /* The WDDM2 residency contract: the OS asks the driver to shrink its
    * device residency set under memory pressure.  The only residency this
    * driver holds is the per-allocation request made at create time
    * (tritonKmRequestResidency) so the OS's redirected blt-model
    * present may reference the allocation; evicting one would make its
    * window unpresentable, so there is nothing safely trimmable. */
   return S_OK;
}

static HRESULT APIENTRY
tritonDxgiCheckMultiplaneOverlayColorSpaceSupport(
   DXGI_DDI_ARG_CHECKMULTIPLANEOVERLAYCOLORSPACESUPPORT *pArgs)
{
   if (!pArgs) return E_INVALIDARG;
   /* MPO is unsupported (caps entries are NULL), so no colorspace is. */
   pArgs->Supported = FALSE;
   return S_OK;
}

/* ---------- Installer ---------- */

/* Cover the lowest-tier base function table fields (DXGI_DDI_BASE_FUNCTIONS).
 * Each later variant strictly extends this prefix layout, so a tier-1
 * fill is the foundation for tier-2 / tier-3 / tier-4 etc. */
static void
triton_fill_base(DXGI_DDI_BASE_FUNCTIONS *p)
{
   p->pfnPresent                = tritonDxgiPresent;
   p->pfnGetGammaCaps           = tritonDxgiGetGammaCaps;
   p->pfnSetDisplayMode         = tritonDxgiSetDisplayMode;
   p->pfnSetResourcePriority    = tritonDxgiSetResourcePriority;
   p->pfnQueryResourceResidency = tritonDxgiQueryResourceResidency;
   p->pfnRotateResourceIdentities = tritonDxgiRotateResourceIdentities;
   p->pfnBlt                    = tritonDxgiBlt;
}

static void
triton_fill_1_1(DXGI1_1_DDI_BASE_FUNCTIONS *p)
{
   triton_fill_base((DXGI_DDI_BASE_FUNCTIONS *)p);
   p->pfnResolveSharedResource = tritonDxgiResolveSharedResource;
}

static void
triton_fill_1_2(DXGI1_2_DDI_BASE_FUNCTIONS *p)
{
   triton_fill_1_1((DXGI1_1_DDI_BASE_FUNCTIONS *)p);
   p->pfnBlt1                            = tritonDxgiBlt1;
   p->pfnOfferResources                  = tritonDxgiOfferResources;
   p->pfnReclaimResources                = tritonDxgiReclaimResources;
   /* Multiplane-overlay entries stay NULL: MPO is unsupported, and a
    * NULL pfnGetMultiplaneOverlayCaps is how the runtime detects that.
    * DWM then presents through the ordinary flip path (pfnPresent1 +
    * pfnRotateResourceIdentities). */
   p->pfnGetMultiplaneOverlayCaps        = NULL;
   p->pfnGetMultiplaneOverlayFilterRange = NULL;
   p->pfnCheckMultiplaneOverlaySupport   = NULL;
   p->pfnPresentMultiplaneOverlay        = NULL;
}

/* The 1.3 table keeps the 1.2 slots through pfnReclaimResources in place;
 * its MPO block is one slot longer (all NULL here), then Present1 and
 * CheckPresentDurationSupport follow. */
_Static_assert(offsetof(DXGI1_3_DDI_BASE_FUNCTIONS, pfnReclaimResources) ==
               offsetof(DXGI1_2_DDI_BASE_FUNCTIONS, pfnReclaimResources),
               "DXGI 1.2/1.3 base tables diverge before the MPO block");
static void
triton_fill_1_3(DXGI1_3_DDI_BASE_FUNCTIONS *p)
{
   triton_fill_1_2((DXGI1_2_DDI_BASE_FUNCTIONS *)p);
   p->pfnReserved2                   = NULL;
   p->pfnPresent1                    = tritonDxgiPresent1;
   p->pfnCheckPresentDurationSupport = tritonDxgiCheckPresentDurationSupport;
}

/* The 1.4 table is the 1.3 prefix plus the WDDM2.0 entries. */
static void
triton_fill_1_4(DXGI1_4_DDI_BASE_FUNCTIONS *p)
{
   triton_fill_1_3((DXGI1_3_DDI_BASE_FUNCTIONS *)p);
   p->pfnTrimResidencySet = tritonDxgiTrimResidencySet;
   p->pfnCheckMultiplaneOverlayColorSpaceSupport =
      tritonDxgiCheckMultiplaneOverlayColorSpaceSupport;
   /* NULL like the other MPO entries; see triton_fill_1_2. */
   p->pfnPresentMultiplaneOverlay1 = NULL;
}

/* The 1.5 table (WDDM 2.1+, also handed to WDDM 2.2 pre-build-5 callers as
 * "1.6") is the 1.4 layout with the offer slot RETYPED to
 * pfnOfferResources1 (DXGI_DDI_ARG_OFFERRESOURCES1) and a trailing
 * pfnReclaimResources1 (D3DDDI_RECLAIM_RESULT out-array) appended.
 * Installing the 1.4 filler here would put an OFFERRESOURCES-typed handler
 * in an OFFERRESOURCES1 slot and leave pfnReclaimResources1 unwritten. */
static void
triton_fill_1_5(DXGI1_5_DDI_BASE_FUNCTIONS *p)
{
   triton_fill_1_4((DXGI1_4_DDI_BASE_FUNCTIONS *)p);
   p->pfnOfferResources1   = tritonDxgiOfferResources1;
   p->pfnReclaimResources1 = tritonDxgiReclaimResources1;
}

/* The 1.6.1 table (WDDM 2.2 build >= 5 -- always selected once
 * D3DWDDM2_2_DDI_SUPPORTED is advertised, since its BUILD_VERSION is 5) is
 * the 1.5 layout with pfnPresent1 and pfnPresentMultiplaneOverlay1 retyped
 * to the 1.6.1 arg structs. */
static void
triton_fill_1_6_1(DXGI1_6_1_DDI_BASE_FUNCTIONS *p)
{
   triton_fill_1_5((DXGI1_5_DDI_BASE_FUNCTIONS *)p);
   p->pfnPresent1                  = tritonDxgiPresent1_6_1;
   p->pfnPresentMultiplaneOverlay1 = NULL; /* MPO unsupported */
}

void
tritonInstallDXGIFuncs(PTRITON_DEVICE pD,
                       const D3D10DDIARG_CREATEDEVICE *pArgs)
{
   if (!pArgs || !pArgs->DXGIBaseDDI.pDXGIDDIBaseFunctions) {
      TR_LOG("InstallDXGIFuncs: no DXGI base table pointer (interface 0x%08x)",
             pArgs ? pArgs->Interface : 0);
      return;
   }

   /* Record the runtime's present callback. tritonDxgiPresent invokes it
    * (with the kernel context) to submit the flip/blit to dxgkrnl, which
    * drives the KMD's scanout. The base callbacks pointer is an IN field
    * the runtime asks us to retain (dxgiddi.h DXGI_DDI_BASE_ARGS). */
   pD->km.pfnPresentCb = pArgs->DXGIBaseDDI.pDXGIBaseCallbacks->pfnPresentCb;

   /* Pick the tier matching the runtime-requested DDI interface.  The
    * SDK overlays the version-specific pointers as a union inside
    * DXGI_DDI_BASE_ARGS, so the chosen field aliases the same storage.
    * ORDER MATTERS: the IS_* macros are >= comparisons, so the highest
    * tier must be tested first (a lower tier's test is also true at every
    * later interface version). */
   if (IS_DXGI1_6_1_BASE_FUNCTIONS(pArgs->Interface, pArgs->Version)) {
      triton_fill_1_6_1(pArgs->DXGIBaseDDI.pDXGIDDIBaseFunctions6_1);
      TR_LOG("InstallDXGIFuncs: tier DXGI1_6_1");
   } else if (IS_DXGI1_5_BASE_FUNCTIONS(pArgs->Interface, pArgs->Version)) {
      /* Also covers IS_DXGI1_6 (WDDM 2.2 build < 5), which reuses the
       * 1.5 struct via pDXGIDDIBaseFunctions6. */
      triton_fill_1_5(pArgs->DXGIBaseDDI.pDXGIDDIBaseFunctions6);
      TR_LOG("InstallDXGIFuncs: tier DXGI1_5");
   } else {
      /* WDDM 2.0: CreateDevice takes no interface older than that, so
       * no runtime asks for a table older than 1.4. */
      triton_fill_1_4(pArgs->DXGIBaseDDI.pDXGIDDIBaseFunctions5);
      TR_LOG("InstallDXGIFuncs: tier DXGI1_4");
   }
}
