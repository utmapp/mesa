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

#include "triton.h"
#include "triton_log.h"
#include "tritonDxgi.h"
#include "tritonPresent.h"
#include "npt_common.h"            /* npt_relax_sleep_us */
#include "npt_shared_texture.h"   /* host format of a primary */

#include <dxgiddi.h>

#include "tritonBlitShaders.h"
#include "tritonSharedBridge.h"

/* Lazily create the GPU-done fence (rationale: the present-fence block in
 * triton.h).  Caller holds presentLock.  Returns TRUE if fencing is
 * available; FALSE => unfenced (bare-Flush) present. */
static BOOL
tritonPresentEnsureFenceLocked(PTRITON_DEVICE pD)
{
   if (pD->presentFenceReady)    return TRUE;
   if (pD->presentFenceDisabled) return FALSE;
   pD->presentFenceDisabled = TRUE;   /* pessimistic; cleared only on full success */

   if (!pD->pDev1 || !pD->pCtx1) return FALSE;

   ID3D11Device5 *pDev5 = NULL;
   if (FAILED(ID3D11Device1_QueryInterface(pD->pDev1, &IID_ID3D11Device5,
                                           (void **)&pDev5)) || !pDev5) {
      TR_LOG("present-fence: no ID3D11Device5; unfenced present");
      return FALSE;
   }
   ID3D11DeviceContext4 *pCtx4 = NULL;
   if (FAILED(ID3D11DeviceContext1_QueryInterface(pD->pCtx1, &IID_ID3D11DeviceContext4,
                                                  (void **)&pCtx4)) || !pCtx4) {
      ID3D11Device5_Release(pDev5);
      TR_LOG("present-fence: no ID3D11DeviceContext4; unfenced present");
      return FALSE;
   }
   ID3D11Fence *pFence = NULL;
   HRESULT hr = ID3D11Device5_CreateFence(pDev5, 0, D3D11_FENCE_FLAG_NONE,
                                          &IID_ID3D11Fence, (void **)&pFence);
   ID3D11Device5_Release(pDev5);
   if (FAILED(hr) || !pFence) {
      ID3D11DeviceContext4_Release(pCtx4);
      TR_LOG("present-fence: CreateFence 0x%08lx; unfenced present", (unsigned long)hr);
      return FALSE;
   }
   pD->pCtx4                = pCtx4;
   pD->pPresentFence        = pFence;
   pD->presentFenceValue    = 0;
   pD->presentFenceDisabled = FALSE;
   pD->presentFenceReady    = TRUE;
   TR_LOG("present-fence: armed (async GPU-gated flips)");
   return TRUE;
}

/* Take/drop presentLock where the caller tolerates it not existing yet: the
 * critical sections are created on the CreateDevice success path, and before
 * that there is no second thread on this device to serialise against. */
static void
tritonPresentLock(PTRITON_DEVICE pD)
{
   if (pD->presentLockInit)
      EnterCriticalSection(&pD->presentLock);
}

static void
tritonPresentUnlock(PTRITON_DEVICE pD)
{
   if (pD->presentLockInit)
      LeaveCriticalSection(&pD->presentLock);
}

/* Flush the frame to the host and order the present behind its completion.
 *
 * Nothing host-side flushes the producing context on present: the scanout and
 * DWM sample the texture's shared memory directly, so an unflushed frame would
 * sit in the host's command buffer and the consumer would show stale or
 * initial-zero contents.  The presentable blob and the host's render target
 * alias the same memory across a process boundary and Metal has no implicit
 * cross-device sync, so the consumer must not look before the GPU is done
 * either.
 *
 * The frame ends with a Signal of the present fence.  With arm, the transport
 * turns that value into a value of a kernel monitored fence (a command the
 * scheduler holds until the host's GPU has reached it, then a signal), and the
 * present context is made to wait for it.  The pfnPresentCb which follows is
 * queued behind that wait, so dxgkrnl flips, blts or hands the frame to DWM
 * only when it is complete, and this thread goes on with the next frame,
 * up to the pacing depth ahead of the GPU.
 *
 * Where the kernel fence can not be had the wait is done here, by polling the
 * present fence's completed value (the host publishes it into shared memory),
 * which serialises the CPU against the GPU frame by frame.  Past the deadline
 * the frame is presented anyway: only a lost device justifies showing an
 * unfinished frame, and a slow host must not hang the app.
 *
 * Without arm (a blt which is not a present by itself) the frame is only
 * flushed. */
static void
tritonPresentFlushAndGate(PTRITON_DEVICE pD, BOOL arm)
{
   if (!pD->pCtx1)
      return;

   ID3D11Fence *pFence = NULL;
   UINT64 v = 0;
   uint32_t sync = 0;
   uint64_t syncValue = 0;
   BOOL queued = FALSE;

   tritonPresentLock(pD);
   if (arm && tritonPresentEnsureFenceLocked(pD)) {
      v = ++pD->presentFenceValue;
      if (SUCCEEDED(ID3D11DeviceContext4_Signal(pD->pCtx4, pD->pPresentFence, v))) {
         /* Keep the fence alive across the unlocked wait: teardown releases
          * the device's reference under presentLock. */
         pFence = pD->pPresentFence;
         ID3D11Fence_AddRef(pFence);
      }
   }
   ID3D11DeviceContext1_Flush(pD->pCtx1);
   if (pFence && pD->hKMContext && !pD->presentSyncDisabled) {
      queued = tritonSharedBridgeFenceSync(pD->pDev1, pFence, v, &sync,
                                           &syncValue);
   }
   tritonPresentUnlock(pD);

   if (!pFence)
      return;

   if (queued) {
      const struct wddm_exec_context_virtual ctx = {
         .d3d = (uintptr_t)pD->hKMContext,
      };
      const D3DKMT_HANDLE hSync = sync;
      EnterCriticalSection(&pD->kmCtxLock);
      NTSTATUS status = wddm_wait_syncs_from_gpu(pD->Km.pWddm, &ctx, 1, &hSync,
                                                 &syncValue);
      LeaveCriticalSection(&pD->kmCtxLock);
      if (NT_SUCCESS(status)) {
         ID3D11Fence_Release(pFence);
         /* Nothing else keeps this thread from running ahead of the GPU:
          * with sync interval 0 dxgkrnl takes any number of presents, and
          * each one is a frame the host has to render before it gets to a
          * synchronous call or to the frame which will be shown.  Wait for
          * the frame which is the pacing depth back (TRITON_PRESENT_MAX_AHEAD
          * in triton.h); past the deadline go on, as below. */
         UINT64 ahead = pD->lastFlipChainLength;
         if (ahead == 0 || ahead > TRITON_PRESENT_MAX_AHEAD)
            ahead = TRITON_PRESENT_MAX_AHEAD;
         if (syncValue > ahead &&
             !tritonSharedBridgeFenceSyncWait(pD->pDev1, syncValue - ahead,
                                              TRITON_PRESENT_DEADLINE_MS)) {
            static LONG paN;
            LONG n = InterlockedIncrement(&paN);
            if (n == 1 || (n & 255) == 0)
               TR_LOG("present-fence: pacing wait timed out #%ld "
                      "(presenting anyway)", n);
         }
         return;
      }
      /* The kernel fence is still signalled, nothing waits for it. */
      pD->presentSyncDisabled = TRUE;
      TR_LOG("present-fence: the present context can not wait (0x%08lx); "
             "waiting here from now on", (unsigned long)status);
   }

   const ULONGLONG deadline = GetTickCount64() + TRITON_PRESENT_DEADLINE_MS;
   unsigned spins = 0;
   for (;;) {
      const UINT64 done = ID3D11Fence_GetCompletedValue(pFence);
      /* UINT64_MAX: the device is lost. */
      if (done >= v)
         break;
      if (GetTickCount64() >= deadline) {
         static LONG toN;
         LONG n = InterlockedIncrement(&toN);
         if (n == 1 || (n & 255) == 0)
            TR_LOG("present-fence: wait timed out #%ld at %llu < %llu "
                   "(presenting anyway)", n, (unsigned long long)done,
                   (unsigned long long)v);
         break;
      }
      if (spins++ < 64)
         YieldProcessor();
      else
         npt_relax_sleep_us(200);
   }
   ID3D11Fence_Release(pFence);
}

/* Submit the flip/blit to dxgkrnl under kmCtxLock: DWM's present threads
 * all share pD->hKMContext, and only one thread may drive an HCONTEXT at a
 * time (see kmCtxLock in triton.h). */
static HRESULT
tritonPresentSubmitCb(PTRITON_DEVICE pD, DXGIDDICB_PRESENT *cb)
{
   if (!pD->presentLockInit)
      return pD->pfnPresentCb(pD->hRTDevice.handle, cb);
   EnterCriticalSection(&pD->kmCtxLock);
   HRESULT hr = pD->pfnPresentCb(pD->hRTDevice.handle, cb);
   LeaveCriticalSection(&pD->kmCtxLock);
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
tritonPresentAmortize(PTRITON_DEVICE pD)
{
   if (pD->pUMCallbacks && pD->pUMCallbacks->pfnPerformAmortizedProcessingCb)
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
   /* Pin the device for the whole present (see presentInFlight in triton.h). */
   InterlockedIncrement(&pD->presentInFlight);
   /* Windowed flip-model devices never created a primary, so the kernel
    * context may not exist yet; create it here or the present is lost. */
   if (!pD->hKMContext)
      tritonPresentEnsureKernelContext(pD);
   if (!pD->hKMContext || !pD->pfnPresentCb || !src->hKMAllocation) {
      /* Presents must not be dropped silently in steady state; a burst
       * here means a device lost its kernel context or an allocation-less
       * surface is being presented. */
      static LONG dropCount;
      LONG n = InterlockedIncrement(&dropCount);
      if (n == 1 || (n & 1023) == 0)
         TR_LOG("Present dropped #%ld (kmalloc=0x%x %ux%u)",
                n, src->hKMAllocation, src->Width, src->Height);
      InterlockedDecrement(&pD->presentInFlight);
      return S_OK;
   }
   /* Nothing host-side flushes the producing context on present: the
    * scanout / DWM samples the dmabuf directly, so an unflushed frame
    * would sit in the host D3D command buffer indefinitely and the
    * consumer would composite stale or initial-zero contents.  Flush, and
    * queue the present behind the frame's completion on the GPU: see
    * tritonPresentFlushAndGate. */
   if (src->pPresentCompanion) {
      tritonPresentLock(pD);
      tritonResourceSyncPresentCompanion(pD, src);
      tritonPresentUnlock(pD);
   }
   tritonPresentFlushAndGate(pD, TRUE /* arm */);

   /* DXGIDDICB_PRESENT (MSDN):
    *   hSrcAllocation  the rendered back buffer to present (a flip-primary
    *                   KM allocation in source-0).
    *   hDstAllocation  the blit destination, or 0 for a flip-style present.
    *   hContext        the device's kernel context that retires the present.
    *   pDXGIContext    runtime cookie threaded through unchanged. */
   DXGIDDICB_PRESENT cb;
   memset(&cb, 0, sizeof(cb));
   cb.hSrcAllocation = src->hKMAllocation;
   cb.hDstAllocation = dst ? dst->hKMAllocation : 0;
   cb.pDXGIContext   = pArgs->pDXGIContext;
   cb.hContext       = pD->hKMContext;
   HRESULT hr = tritonPresentSubmitCb(pD, &cb);
   InterlockedDecrement(&pD->presentInFlight);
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
   if (!r->hKMAllocation || !pD->KTCallbacks.pfnSetDisplayModeCb)
      return E_INVALIDARG;

   D3DDDICB_SETDISPLAYMODE cb;
   memset(&cb, 0, sizeof(cb));
   cb.hPrimaryAllocation = r->hKMAllocation;
   return pD->KTCallbacks.pfnSetDisplayModeCb(pD->hRTDevice.handle, &cb);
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
      if (!r || !r->hKMAllocation)
         continue;
      D3DKMT_HANDLE alloc = r->hKMAllocation;
      D3DDDI_RESIDENCYSTATUS status = D3DDDI_RESIDENCYSTATUS_RESIDENTINGPUMEMORY;
      D3DDDICB_QUERYRESIDENCY q;
      memset(&q, 0, sizeof(q));
      q.NumAllocations   = 1;
      q.HandleList       = &alloc;
      q.pResidencyStatus = &status;
      const HRESULT hr =
         pD->KTCallbacks.pfnQueryResidencyCb(pD->hRTDevice.handle, &q);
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
      if (!r || !r->pResource) {
         TR_LOG("RotateResourceIdentities: buffer %u has no backing; "
                "flip chain left unrotated", i);
         return S_OK;
      }
   }

   /* Record the rotation-set size for the present pacing depth (see
    * TRITON_PRESENT_MAX_AHEAD in triton.h) -- but only for PRESENTABLE
    * chains.  A device rotates several chains (the runtime also rotates
    * composited windowed chains, and DWM rotates one per output on its one
    * device); pacing governs only the KMD-gated scanout chain, which is
    * exactly the set whose members carry pPrimaryDesc.  Composited presents
    * take the full GPU wait and never consult this. */
   {
      PTRITON_RESOURCE r0 = (PTRITON_RESOURCE)(uintptr_t)pArgs->pResources[0];
      if (r0->IsPresentable && pD->lastFlipChainLength != n) {
         TR_LOG("RotateResourceIdentities: presentable flip chain length %u (%ux%u)",
                n, r0->Width, r0->Height);
         pD->lastFlipChainLength = n;
      }
   }

   /* Flip-model back buffers (windowed shared textures AND scanout
    * primaries) are DISTINCT host textures, each with its own blob-
    * backed KM allocation that consumers have imported.  Left-rotate
    * the backing tuples (resource[i] adopts resource[i+1]'s storage;
    * MSDN: "0 <= 1, 1 <= 2, etc."), keeping (host texture, present
    * companion, allocation) together so present tokens keep naming the storage
    * that was actually rendered.  The runtime resource stays: it is the
    * resource's own identity, and the one DestroyResource frees the
    * allocations by. */
   {
      PTRITON_RESOURCE r0 = (PTRITON_RESOURCE)(uintptr_t)pArgs->pResources[0];
      ID3D11Resource *tmpRes    = r0->pResource;
      ID3D11Resource *tmpComp   = r0->pPresentCompanion;
      D3DKMT_HANDLE   tmpAlloc  = r0->hKMAllocation;
      BOOL            tmpShared = r0->IsShared;
      for (i = 0; i + 1 < n; ++i) {
         PTRITON_RESOURCE a = (PTRITON_RESOURCE)(uintptr_t)pArgs->pResources[i];
         PTRITON_RESOURCE b = (PTRITON_RESOURCE)(uintptr_t)pArgs->pResources[i + 1];
         a->pResource     = b->pResource;
         a->pPresentCompanion = b->pPresentCompanion;
         a->hKMAllocation = b->hKMAllocation;
         a->IsShared      = b->IsShared;
      }
      {
         PTRITON_RESOURCE last =
            (PTRITON_RESOURCE)(uintptr_t)pArgs->pResources[n - 1];
         last->pResource     = tmpRes;
         last->pPresentCompanion = tmpComp;
         last->hKMAllocation = tmpAlloc;
         last->IsShared      = tmpShared;
      }
   }

   /* Host views wrapping these resources still target the pre-rotation
    * textures; rebuild them in place. */
   for (i = 0; i < n; ++i)
      tritonResourceRecreateViews(pD,
         (PTRITON_RESOURCE)(uintptr_t)pArgs->pResources[i]);

   /* Have the runtime replay current bindings through the DDI so the
    * host context picks up the recreated views ("the driver might be
    * required to reapply currently bound views" — MSDN). */
   {
      const D3D11DDI_CORELAYER_DEVICECALLBACKS *cb = pD->pUMCallbacks;
      if (cb) {
         if (cb->pfnStateVsSrvCb)
            cb->pfnStateVsSrvCb(pD->hRTCoreLayer, 0,
                                D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT);
         if (cb->pfnStateGsSrvCb)
            cb->pfnStateGsSrvCb(pD->hRTCoreLayer, 0,
                                D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT);
         if (cb->pfnStatePsSrvCb)
            cb->pfnStatePsSrvCb(pD->hRTCoreLayer, 0,
                                D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT);
         if (cb->pfnStateHsSrvCb)
            cb->pfnStateHsSrvCb(pD->hRTCoreLayer, 0,
                                D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT);
         if (cb->pfnStateDsSrvCb)
            cb->pfnStateDsSrvCb(pD->hRTCoreLayer, 0,
                                D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT);
         if (cb->pfnStateCsSrvCb)
            cb->pfnStateCsSrvCb(pD->hRTCoreLayer, 0,
                                D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT);
         if (cb->pfnStateCsUavCb)
            cb->pfnStateCsUavCb(pD->hRTCoreLayer, 0,
                                pD->uIfVersion >= D3D11_1_DDI_INTERFACE_VERSION
                                   ? D3D11_1_UAV_SLOT_COUNT
                                   : D3D11_PS_CS_UAV_REGISTER_COUNT);
         if (cb->pfnStateOmRenderTargetsCb)
            cb->pfnStateOmRenderTargetsCb(pD->hRTCoreLayer);
      }
   }
   return S_OK;
}

/* Lazily create the stretch/convert blit objects (see the pBlit* block in
 * triton.h).  Caller holds presentLock.  A failed init latches
 * blitInitFailed so it is attempted once; partially created objects are
 * released by DestroyDevice. */
static BOOL
tritonBlitEnsureLocked(PTRITON_DEVICE pD)
{
   if (pD->pBlitVS && pD->pBlitPS && pD->pBlitSampler && pD->pBlitCB)
      return TRUE;
   if (pD->blitInitFailed)
      return FALSE;
   pD->blitInitFailed = TRUE;

   HRESULT hr = ID3D11Device1_CreateVertexShader(pD->pDev1,
                                                 g_tritonBlitVS,
                                                 sizeof(g_tritonBlitVS),
                                                 NULL, &pD->pBlitVS);
   if (FAILED(hr) || !pD->pBlitVS) {
      TR_LOG("blit: CreateVertexShader failed 0x%08lx", hr);
      return FALSE;
   }
   hr = ID3D11Device1_CreatePixelShader(pD->pDev1,
                                        g_tritonBlitPS,
                                        sizeof(g_tritonBlitPS),
                                        NULL, &pD->pBlitPS);
   if (FAILED(hr) || !pD->pBlitPS) {
      TR_LOG("blit: CreatePixelShader failed 0x%08lx", hr);
      return FALSE;
   }
   D3D11_SAMPLER_DESC sd;
   memset(&sd, 0, sizeof(sd));
   sd.Filter   = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
   sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
   sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
   sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
   sd.MaxLOD   = D3D11_FLOAT32_MAX;
   hr = ID3D11Device1_CreateSamplerState(pD->pDev1, &sd, &pD->pBlitSampler);
   if (FAILED(hr) || !pD->pBlitSampler) {
      TR_LOG("blit: CreateSamplerState failed 0x%08lx", hr);
      return FALSE;
   }
   D3D11_BUFFER_DESC bd;
   memset(&bd, 0, sizeof(bd));
   bd.ByteWidth = 16;
   bd.Usage     = D3D11_USAGE_DEFAULT;
   bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
   hr = ID3D11Device1_CreateBuffer(pD->pDev1, &bd, NULL, &pD->pBlitCB);
   if (FAILED(hr) || !pD->pBlitCB) {
      TR_LOG("blit: CreateBuffer(cb) failed 0x%08lx", hr);
      return FALSE;
   }
   pD->blitInitFailed = FALSE;
   TR_LOG("blit: stretch/convert pipeline created");
   return TRUE;
}

/* BltDXGI gamma rules (DXGI_DDI_BASE_FUNCTIONS): sRGB content copied to a
 * non-sRGB destination stays unchanged, and a float source written to an
 * integer destination gets gamma encoded.  The blit samples through an SRV
 * in the source's own format, which decodes sRGB to linear, so both cases
 * come down to writing through the destination's sRGB twin.  Returns
 * DXGI_FORMAT_UNKNOWN when the destination's own format is right. */
static DXGI_FORMAT
tritonBltEncodeFormat(DXGI_FORMAT srcHost, DXGI_FORMAT dstHost)
{
   BOOL decoded = FALSE, isFloat = FALSE;
   switch (srcHost) {
   case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
   case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
   case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
      decoded = TRUE;
      break;
   case DXGI_FORMAT_R16G16B16A16_FLOAT:
   case DXGI_FORMAT_R32G32B32A32_FLOAT:
   case DXGI_FORMAT_R11G11B10_FLOAT:
      isFloat = TRUE;
      break;
   default:
      break;
   }
   if (!decoded && !isFloat)
      return DXGI_FORMAT_UNKNOWN;
   switch (dstHost) {
   case DXGI_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
   case DXGI_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
   case DXGI_FORMAT_B8G8R8X8_UNORM: return DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
   default:                         return DXGI_FORMAT_UNKNOWN;
   }
}

/* The format a resource's host texture was created with: primaries take the
 * shared-texture host format (sRGB stripped), see tritonCreateResource. */
static DXGI_FORMAT
tritonBltHostFormat(const TRITON_RESOURCE *r)
{
   return r->IsPresentable
      ? (DXGI_FORMAT)npt_shared_texture_host_format(r->Format) : r->Format;
}

/* GPU stretch/convert blit: draw the source box into the dst rect through a
 * fullscreen triangle.  CopySubresourceRegion cannot stretch, and the host
 * D3D stack silently copies ZEROS across format families -- the runtime's
 * blt-model exclusive-fullscreen present (R8G8B8A8 back buffer ->
 * B8G8R8A8 primary, Convert|Stretch) therefore left the primary
 * zero-filled and the display scanned out pure black.
 *
 * Pipeline state is driven directly on the shared immediate context under
 * presentLock; afterwards every touched binding is dirtied through the
 * runtime's pfnState*Cb callbacks so the runtime replays the app's state
 * through the ordinary DDI before its next draw (the same mechanism
 * RotateResourceIdentities uses above).  Predication is deliberately left
 * alone: there is no dirty callback for it, and a present-path blt under
 * active predication does not occur in practice. */
static HRESULT
tritonDxgiBltStretch(PTRITON_DEVICE pD,
                     PTRITON_RESOURCE dst, UINT DstSubresource,
                     UINT DstLeft, UINT DstTop, UINT DstRight, UINT DstBottom,
                     PTRITON_RESOURCE src, UINT SrcSubresource,
                     const D3D11_BOX *box)
{
   ID3D11ShaderResourceView *srv = NULL;
   ID3D11RenderTargetView   *rtv = NULL;
   HRESULT hr;

   const UINT srcMips  = src->MipLevels ? src->MipLevels : 1;
   const UINT srcMip   = SrcSubresource % srcMips;
   const UINT srcSlice = SrcSubresource / srcMips;
   const UINT dstMips  = dst->MipLevels ? dst->MipLevels : 1;
   const UINT dstMip   = DstSubresource % dstMips;
   const UINT dstSlice = DstSubresource / dstMips;

   /* Subresource 0 (every present blt): NULL view descs, so the views
    * inherit the host texture's real format -- primaries are created with
    * a host-normalised format that can differ from dst->Format. */
   if (SrcSubresource == 0) {
      hr = ID3D11Device1_CreateShaderResourceView(pD->pDev1, src->pResource,
                                                  NULL, &srv);
   } else {
      D3D11_SHADER_RESOURCE_VIEW_DESC sdc;
      memset(&sdc, 0, sizeof(sdc));
      sdc.Format = tritonBltHostFormat(src);
      if (src->ArraySize > 1) {
         sdc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
         sdc.Texture2DArray.MostDetailedMip  = srcMip;
         sdc.Texture2DArray.MipLevels        = 1;
         sdc.Texture2DArray.FirstArraySlice  = srcSlice;
         sdc.Texture2DArray.ArraySize        = 1;
      } else {
         sdc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
         sdc.Texture2D.MostDetailedMip = srcMip;
         sdc.Texture2D.MipLevels       = 1;
      }
      hr = ID3D11Device1_CreateShaderResourceView(pD->pDev1, src->pResource,
                                                  &sdc, &srv);
   }
   if (FAILED(hr) || !srv) {
      static LONG svN;
      LONG n = InterlockedIncrement(&svN);
      if (n == 1 || (n & 255) == 0)
         TR_LOG("blit: CreateShaderResourceView failed 0x%08lx #%ld (fmt=%d bind=0x%x)",
                hr, n, (int)src->Format, src->BindFlags);
      return FAILED(hr) ? hr : E_FAIL;
   }

   const DXGI_FORMAT dstHost = tritonBltHostFormat(dst);
   /* An sRGB view of a UNORM texture needs the mutable-format storage the
    * shared and presentable textures are created with. */
   const DXGI_FORMAT encodeFmt = (dst->IsShared || dst->IsPresentable)
      ? tritonBltEncodeFormat(tritonBltHostFormat(src), dstHost)
      : DXGI_FORMAT_UNKNOWN;
   if (DstSubresource == 0 && encodeFmt == DXGI_FORMAT_UNKNOWN) {
      hr = ID3D11Device1_CreateRenderTargetView(pD->pDev1, dst->pResource,
                                                NULL, &rtv);
   } else {
      D3D11_RENDER_TARGET_VIEW_DESC rdc;
      memset(&rdc, 0, sizeof(rdc));
      rdc.Format = encodeFmt != DXGI_FORMAT_UNKNOWN ? encodeFmt : dstHost;
      if (dst->ArraySize > 1) {
         rdc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
         rdc.Texture2DArray.MipSlice        = dstMip;
         rdc.Texture2DArray.FirstArraySlice = dstSlice;
         rdc.Texture2DArray.ArraySize       = 1;
      } else {
         rdc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
         rdc.Texture2D.MipSlice = dstMip;
      }
      hr = ID3D11Device1_CreateRenderTargetView(pD->pDev1, dst->pResource,
                                                &rdc, &rtv);
   }
   if (FAILED(hr) || !rtv) {
      static LONG rvN;
      LONG n = InterlockedIncrement(&rvN);
      if (n == 1 || (n & 255) == 0)
         TR_LOG("blit: CreateRenderTargetView failed 0x%08lx #%ld (fmt=%d bind=0x%x)",
                hr, n, (int)dst->Format, dst->BindFlags);
      ID3D11ShaderResourceView_Release(srv);
      return FAILED(hr) ? hr : E_FAIL;
   }

   /* Quad UV [0,1]^2 -> source box in normalised source-texture coords. */
   UINT sw = src->Width  >> srcMip;  if (!sw) sw = 1;
   UINT sh = src->Height >> srcMip;  if (!sh) sh = 1;
   FLOAT consts[4];
   consts[0] = (FLOAT)(box->right - box->left) / (FLOAT)sw;
   consts[1] = (FLOAT)(box->bottom - box->top) / (FLOAT)sh;
   consts[2] = (FLOAT)box->left / (FLOAT)sw;
   consts[3] = (FLOAT)box->top  / (FLOAT)sh;

   tritonPresentLock(pD);
   if (!tritonBlitEnsureLocked(pD)) {
      tritonPresentUnlock(pD);
      ID3D11ShaderResourceView_Release(srv);
      ID3D11RenderTargetView_Release(rtv);
      return E_FAIL;
   }
   ID3D11DeviceContext1 *c = pD->pCtx1;
   ID3D11DeviceContext1_UpdateSubresource(c, (ID3D11Resource *)pD->pBlitCB,
                                          0, NULL, consts, 0, 0);
   ID3D11DeviceContext1_OMSetRenderTargets(c, 1, &rtv, NULL);
   ID3D11DeviceContext1_OMSetBlendState(c, NULL, NULL, 0xFFFFFFFFu);
   ID3D11DeviceContext1_OMSetDepthStencilState(c, NULL, 0);
   ID3D11DeviceContext1_RSSetState(c, NULL);
   {
      D3D11_VIEWPORT vp;
      vp.TopLeftX = (FLOAT)DstLeft;
      vp.TopLeftY = (FLOAT)DstTop;
      vp.Width    = (FLOAT)(DstRight - DstLeft);
      vp.Height   = (FLOAT)(DstBottom - DstTop);
      vp.MinDepth = 0.0f;
      vp.MaxDepth = 1.0f;
      ID3D11DeviceContext1_RSSetViewports(c, 1, &vp);
   }
   ID3D11DeviceContext1_IASetInputLayout(c, NULL);
   ID3D11DeviceContext1_IASetPrimitiveTopology(c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   ID3D11DeviceContext1_VSSetShader(c, pD->pBlitVS, NULL, 0);
   ID3D11DeviceContext1_PSSetShader(c, pD->pBlitPS, NULL, 0);
   ID3D11DeviceContext1_GSSetShader(c, NULL, NULL, 0);
   ID3D11DeviceContext1_HSSetShader(c, NULL, NULL, 0);
   ID3D11DeviceContext1_DSSetShader(c, NULL, NULL, 0);
   ID3D11DeviceContext1_PSSetShaderResources(c, 0, 1, &srv);
   ID3D11DeviceContext1_PSSetSamplers(c, 0, 1, &pD->pBlitSampler);
   ID3D11DeviceContext1_PSSetConstantBuffers(c, 0, 1, &pD->pBlitCB);
   ID3D11DeviceContext1_Draw(c, 3, 0);
   {
      /* Unbind our views before the runtime replays app state, so the
       * primary is never simultaneously bound as PS resource and render
       * target across the replay. */
      ID3D11ShaderResourceView *nullSrv = NULL;
      ID3D11RenderTargetView   *nullRtv = NULL;
      ID3D11DeviceContext1_PSSetShaderResources(c, 0, 1, &nullSrv);
      ID3D11DeviceContext1_OMSetRenderTargets(c, 1, &nullRtv, NULL);
   }
   tritonPresentUnlock(pD);

   ID3D11ShaderResourceView_Release(srv);
   ID3D11RenderTargetView_Release(rtv);

   /* Have the runtime replay the app's bindings for everything touched. */
   {
      const D3D11DDI_CORELAYER_DEVICECALLBACKS *cb = pD->pUMCallbacks;
      if (cb) {
         if (cb->pfnStateOmRenderTargetsCb)
            cb->pfnStateOmRenderTargetsCb(pD->hRTCoreLayer);
         if (cb->pfnStateOmBlendStateCb)
            cb->pfnStateOmBlendStateCb(pD->hRTCoreLayer);
         if (cb->pfnStateOmDepthStateCb)
            cb->pfnStateOmDepthStateCb(pD->hRTCoreLayer);
         if (cb->pfnStateRsRastStateCb)
            cb->pfnStateRsRastStateCb(pD->hRTCoreLayer);
         if (cb->pfnStateRsViewportsCb)
            cb->pfnStateRsViewportsCb(pD->hRTCoreLayer);
         if (cb->pfnStateIaInputLayoutCb)
            cb->pfnStateIaInputLayoutCb(pD->hRTCoreLayer);
         if (cb->pfnStateIaPrimitiveTopologyCb)
            cb->pfnStateIaPrimitiveTopologyCb(pD->hRTCoreLayer);
         if (cb->pfnStateVsShaderCb)
            cb->pfnStateVsShaderCb(pD->hRTCoreLayer);
         if (cb->pfnStatePsShaderCb)
            cb->pfnStatePsShaderCb(pD->hRTCoreLayer);
         if (cb->pfnStateGsShaderCb)
            cb->pfnStateGsShaderCb(pD->hRTCoreLayer);
         if (cb->pfnStateHsShaderCb)
            cb->pfnStateHsShaderCb(pD->hRTCoreLayer);
         if (cb->pfnStateDsShaderCb)
            cb->pfnStateDsShaderCb(pD->hRTCoreLayer);
         if (cb->pfnStatePsSrvCb)
            cb->pfnStatePsSrvCb(pD->hRTCoreLayer, 0, 1);
         if (cb->pfnStatePsSamplerCb)
            cb->pfnStatePsSamplerCb(pD->hRTCoreLayer, 0, 1);
         if (cb->pfnStatePsConstBufCb)
            cb->pfnStatePsConstBufCb(pD->hRTCoreLayer, 0, 1);
      }
   }
   return S_OK;
}

/* The extent of a texture subresource's mip. */
static void
tritonDxgiSubresourceExtent(PTRITON_RESOURCE r, UINT Subresource, UINT *pW, UINT *pH)
{
   const UINT mip = Subresource % (r->MipLevels ? r->MipLevels : 1);
   *pW = r->Width  >> mip ? r->Width  >> mip : 1;
   *pH = r->Height >> mip ? r->Height >> mip : 1;
}

/* Shared body for Blt and Blt1.  Blt has no explicit source rectangle
 * (the whole source subresource is the implied src); Blt1 passes one. */
static HRESULT
tritonDxgiBltCommon(DXGI_DDI_HDEVICE hDevice,
                    DXGI_DDI_HRESOURCE hDst, UINT DstSubresource,
                    UINT DstLeft, UINT DstTop, UINT DstRight, UINT DstBottom,
                    DXGI_DDI_HRESOURCE hSrc, UINT SrcSubresource,
                    UINT SrcLeft, UINT SrcTop, UINT SrcRight, UINT SrcBottom,
                    DXGI_DDI_ARG_BLT_FLAGS Flags)
{
   PTRITON_DEVICE   pD  = (PTRITON_DEVICE)(uintptr_t)hDevice;
   PTRITON_RESOURCE dst = (PTRITON_RESOURCE)(uintptr_t)hDst;
   PTRITON_RESOURCE src = (PTRITON_RESOURCE)(uintptr_t)hSrc;
   if (!pD || !pD->pCtx1 || !dst || !src || !dst->pResource || !src->pResource)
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

   /* Pin the device for the whole blt (see presentInFlight in triton.h): this
    * runs on the DXGI DDI alongside the present threads, and drives the same
    * immediate context DestroyDevice releases. */
   InterlockedIncrement(&pD->presentInFlight);

   /* MSAA resolve blt. */
   if (Flags.Resolve) {
      tritonPresentLock(pD);
      ID3D11DeviceContext1_ResolveSubresource(pD->pCtx1,
                                              dst->pResource, DstSubresource,
                                              src->pResource, SrcSubresource,
                                              (DXGI_FORMAT)dst->Format);
      tritonPresentUnlock(pD);
      if (Flags.Present)
         tritonPresentFlushAndGate(pD, FALSE /* arm */);
      InterlockedDecrement(&pD->presentInFlight);
      return S_OK;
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
    * present is exactly such a blt -- see tritonDxgiBltStretch).  Route
    * them through the draw-based blit; same-format 1:1 blts (DWM's
    * redirection copies) keep the plain copy below. */
   {
      const UINT bw = box.right  - box.left;
      const UINT bh = box.bottom - box.top;
      const BOOL needStretch = Flags.Stretch || Flags.Convert ||
                               (dstW && bw != dstW) ||
                               (dstH && bh != dstH) ||
                               src->Format != dst->Format;
      if (needStretch && dstW && dstH && bw && bh &&
          src->SampleDesc.Count <= 1 && dst->SampleDesc.Count <= 1) {
         HRESULT shr = tritonDxgiBltStretch(pD, dst, DstSubresource,
                                            DstLeft, DstTop,
                                            DstRight, DstBottom,
                                            src, SrcSubresource, &box);
         if (SUCCEEDED(shr)) {
            if (Flags.Present)
               tritonPresentFlushAndGate(pD, FALSE /* arm */);
            InterlockedDecrement(&pD->presentInFlight);
            return S_OK;
         }
         /* Fall through to the clamped copy as a last resort. */
      }
   }

   /* Clamp the copied extent to the smaller of src box and dst rect (only
    * reachable when the draw-based blit is unavailable). */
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
      ID3D11DeviceContext1_CopySubresourceRegion(pD->pCtx1,
                                                 dst->pResource, DstSubresource,
                                                 DstLeft, DstTop, 0,
                                                 src->pResource, SrcSubresource,
                                                 &box);
      tritonPresentUnlock(pD);
   }
   /* A presentation blt is the present: nothing later submits it. */
   if (Flags.Present)
      tritonPresentFlushAndGate(pD, FALSE /* arm */);
   InterlockedDecrement(&pD->presentInFlight);
   return S_OK;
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
                              pArgs->Flags);
}

static HRESULT APIENTRY
tritonDxgiResolveSharedResource(DXGI_DDI_ARG_RESOLVESHAREDRESOURCE *pArgs)
{
   (void)pArgs;
   /* No work: cross-process shared textures are resolved to host storage
    * when opened (tritonSharedBridge), so there is nothing to resolve here. */
   return S_OK;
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
                              pArgs->Flags);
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
   InterlockedIncrement(&pD->presentInFlight);   /* see tritonDxgiPresent */
   if (!pD->hKMContext)
      tritonPresentEnsureKernelContext(pD);
   if (!pD->hKMContext || !pD->pfnPresentCb || !src->hKMAllocation) {
      static LONG dropCount1;
      LONG n = InterlockedIncrement(&dropCount1);
      if (n == 1 || (n & 1023) == 0)
         TR_LOG("Present1 dropped #%ld (kmalloc=0x%x %ux%u)",
                n, src->hKMAllocation, src->Width, src->Height);
      InterlockedDecrement(&pD->presentInFlight);
      return S_OK;
   }
   /* See tritonDxgiPresent: the frame must be submitted or it never reaches
    * the shared dmabuf.  Arm always -- the KMD's flip gate is keyed on the
    * token the arm submits; wait only for composited (non-primary)
    * surfaces. */
   if (src->pPresentCompanion) {
      tritonPresentLock(pD);
      tritonResourceSyncPresentCompanion(pD, src);
      tritonPresentUnlock(pD);
   }
   tritonPresentFlushAndGate(pD, TRUE /* arm */);

   DXGIDDICB_PRESENT cb;
   memset(&cb, 0, sizeof(cb));
   cb.hSrcAllocation = src->hKMAllocation;
   cb.hDstAllocation = dst ? dst->hKMAllocation : 0;
   cb.pDXGIContext   = pArgs->pDXGIContext;
   cb.hContext       = pD->hKMContext;
   HRESULT hr = tritonPresentSubmitCb(pD, &cb);
   tritonPresentAmortize(pD);
   InterlockedDecrement(&pD->presentInFlight);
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
   if (pD && pArgs->DXGIBaseDDI.pDXGIBaseCallbacks)
      pD->pfnPresentCb = pArgs->DXGIBaseDDI.pDXGIBaseCallbacks->pfnPresentCb;

   /* Pick the tier matching the runtime-requested DDI interface.  The
    * SDK overlays the version-specific pointers as a union inside
    * DXGI_DDI_BASE_ARGS, so the chosen field aliases the same storage.
    * ORDER MATTERS: the IS_* macros are >= comparisons, so the highest
    * tier must be tested first (IS_DXGI1_4 is already true at WDDM 2.1+,
    * where the runtime actually supplies a 1.5 or 1.6.1 struct). */
   if (IS_DXGI1_6_1_BASE_FUNCTIONS(pArgs->Interface, pArgs->Version)) {
      triton_fill_1_6_1(pArgs->DXGIBaseDDI.pDXGIDDIBaseFunctions6_1);
      TR_LOG("InstallDXGIFuncs: tier DXGI1_6_1");
   } else if (IS_DXGI1_5_BASE_FUNCTIONS(pArgs->Interface, pArgs->Version)) {
      /* Also covers IS_DXGI1_6 (WDDM 2.2 build < 5), which reuses the
       * 1.5 struct via pDXGIDDIBaseFunctions6. */
      triton_fill_1_5(pArgs->DXGIBaseDDI.pDXGIDDIBaseFunctions6);
      TR_LOG("InstallDXGIFuncs: tier DXGI1_5");
   } else if (IS_DXGI1_4_BASE_FUNCTIONS(pArgs->Interface, pArgs->Version)) {
      triton_fill_1_4(pArgs->DXGIBaseDDI.pDXGIDDIBaseFunctions5);
      TR_LOG("InstallDXGIFuncs: tier DXGI1_4");
   } else if (IS_DXGI1_3_BASE_FUNCTIONS(pArgs->Interface, pArgs->Version)) {
      triton_fill_1_3(pArgs->DXGIBaseDDI.pDXGIDDIBaseFunctions4);
      TR_LOG("InstallDXGIFuncs: tier DXGI1_3");
   } else if (IS_DXGI1_2_BASE_FUNCTIONS(pArgs->Interface, pArgs->Version)) {
      triton_fill_1_2(pArgs->DXGIBaseDDI.pDXGIDDIBaseFunctions3);
      TR_LOG("InstallDXGIFuncs: tier DXGI1_2");
   } else {
      /* DXGI 1.0/1.1 callers get the base table; the 1.1-only
       * pfnResolveSharedResource is a no-op, so nothing is lost. */
      triton_fill_base(pArgs->DXGIBaseDDI.pDXGIDDIBaseFunctions);
      TR_LOG("InstallDXGIFuncs: tier DXGI1_0");
   }
}
