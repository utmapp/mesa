/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The kernel context presents are submitted on.
 */

#include "tritonPresent.h"
#include "triton_log.h"

void
tritonPresentEnsureKernelContext(PTRITON_DEVICE pD)
{
   if (pD->hKMContext || !pD->KTCallbacks.pfnCreateContextCb)
      return;
   /* Serialise the check-and-create under kmCtxLock (the HCONTEXT-domain
    * lock, see triton.h): concurrent present threads, and a primary-create
    * on another thread, could each see hKMContext==NULL and create a
    * duplicate kernel context. */
   if (!pD->presentLockInit)
      return;
   EnterCriticalSection(&pD->kmCtxLock);
   if (!pD->hKMContext) {
      /* A context on the kernel driver's 3D node with a DMA buffer: its
       * DxgkDdiPresent writes the blt of a windowed present into one.  The
       * transport's own context is virtual, on a node without. */
      D3DDDICB_CREATECONTEXT ctx;
      memset(&ctx, 0, sizeof(ctx));
      HRESULT hr = pD->KTCallbacks.pfnCreateContextCb(pD->hRTDevice.handle,
                                                      &ctx);
      if (SUCCEEDED(hr)) {
         pD->hKMContext = ctx.hContext;
         TR_LOG("present: kernel context created");
      } else {
         TR_LOG("present: CreateContext failed 0x%08lx", (unsigned long)hr);
      }
   }
   LeaveCriticalSection(&pD->kmCtxLock);
}
