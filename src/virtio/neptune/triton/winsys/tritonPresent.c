/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The kernel context presents are submitted on.
 */

#include "tritonPresent.h"
#include "triton_log.h"

/* The kernel driver's blit engine, its one node with DMA buffers.  The
 * engine ranges of its adapter info describe the nodes of hardware queues
 * only; the blit engine is node 0 (Engine::BLIT of virtio_wddm_rs). */
#define TRITON_KM_BLIT_NODE 0

void
tritonPresentCreateKernelContext(PTRITON_DEVICE pD)
{
   /* A context on the kernel driver's blit engine with a DMA buffer: its
    * DxgkDdiPresent writes the blt of a windowed present into one.  The
    * transport's own context is virtual, on a node without.  kmCtxLock is
    * the HCONTEXT-domain lock (kmCtxLock, winsys/tritonDevice.h), which the transport's kernel
    * calls on this device take too. */
   struct wddm_exec_context_virtual ctx;
   EnterCriticalSection(&pD->km.kmCtxLock);
   const NTSTATUS status =
      wddm_create_context(pD->km.Km.pWddm, TRITON_KM_BLIT_NODE, &ctx);
   if (NT_SUCCESS(status))
      pD->km.hKMContext = (HANDLE)ctx.d3d;
   LeaveCriticalSection(&pD->km.kmCtxLock);
   if (NT_SUCCESS(status))
      TR_LOG("present: kernel context created");
   else
      TR_LOG("present: CreateContext failed 0x%08lx", (unsigned long)status);
}
