/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The kernel context presents are submitted on.
 */

#include "tritonPresent.h"
#include "triton_log.h"

void
tritonPresentCreateKernelContext(PTRITON_DEVICE pD)
{
   /* A context on the kernel driver's 3D node with a DMA buffer: its
    * DxgkDdiPresent writes the blt of a windowed present into one.  The
    * transport's own context is virtual, on a node without.  kmCtxLock is
    * the HCONTEXT-domain lock (see triton.h), which the transport's kernel
    * calls on this device take too. */
   D3DDDICB_CREATECONTEXT ctx;
   memset(&ctx, 0, sizeof(ctx));
   EnterCriticalSection(&pD->kmCtxLock);
   HRESULT hr = pD->KTCallbacks.pfnCreateContextCb(pD->hRTDevice.handle, &ctx);
   if (SUCCEEDED(hr))
      pD->hKMContext = ctx.hContext;
   LeaveCriticalSection(&pD->kmCtxLock);
   if (SUCCEEDED(hr))
      TR_LOG("present: kernel context created");
   else
      TR_LOG("present: CreateContext failed 0x%08lx", (unsigned long)hr);
}
