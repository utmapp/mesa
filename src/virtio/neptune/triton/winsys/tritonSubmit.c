/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * A D3D10/11 device's flush: the stream recorded since the last one goes to
 * the kernel as one submission, which names the primaries it wrote
 * (D3DKMT_SUBMITCOMMANDTOHWQUEUE.WrittenPrimaries).
 *
 * The translation of the DDI remembers which resources made to be presented
 * were written (tritonMarkWritten) and which are bound for output; here they
 * are narrowed to primaries and turned into allocation handles.  A back
 * buffer which presents through a companion has the companion's allocation,
 * and that is written by the present's copy only.
 */

#include "tritonDevice.h"
#include "tritonDxgi.h"
#include "tritonNeptuneKm.h"
#include "triton_log.h"

_Static_assert(TRITON_WRITTEN_MAX == D3DDDI_MAX_WRITTEN_PRIMARIES,
               "a submission names as many primaries as the kernel takes");

static void
tritonSubmitAddPrimary(D3DKMT_HANDLE *handles, UINT *count,
                       const TRITON_RESOURCE_CORE *core, BOOL bound)
{
    /* The core is how a TRITON_RESOURCE begins. */
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)core;
    if (!r->km.IsPresentable || !r->km.hKMAllocation)
        return;
    /* Drawing to the back buffer does not write its companion. */
    if (r->km.pPresentCompanion && (bound || !r->km.CompanionWritten))
        return;
    UINT i = 0;
    while (i < *count && handles[i] != r->km.hKMAllocation)
        ++i;
    /* As many as the kernel takes (D3DDDI_MAX_WRITTEN_PRIMARIES); a
     * companion's write left out is named by the next submission. */
    if (i == *count) {
        if (*count == TRITON_WRITTEN_MAX)
            return;
        handles[(*count)++] = r->km.hKMAllocation;
    }
    r->km.CompanionWritten = FALSE;
}

/* The allocations of the primaries written since the last time they were
 * taken, into handles[TRITON_WRITTEN_MAX]; the submission the caller makes
 * next names them.  Called under the present lock. */
UINT
tritonSubmitTakePrimaries(PTRITON_DEVICE pD, D3DKMT_HANDLE *handles)
{
    UINT count = 0;
    for (UINT i = 0; i < pD->core.cWritten; ++i)
        tritonSubmitAddPrimary(handles, &count, pD->core.apWritten[i], FALSE);
    for (UINT i = 0; i < pD->core.cBoundOutput; ++i)
        tritonSubmitAddPrimary(handles, &count, pD->core.apBoundOutput[i], TRUE);
    pD->core.cWritten = 0;
    return count;
}

BOOL
tritonSubmitFlush(PTRITON_DEVICE pD, D3D11_CONTEXT_TYPE Type, UINT *pSync,
                  UINT64 *pSyncValue)
{
    D3DKMT_HANDLE handles[TRITON_WRITTEN_MAX];

    /* Under the lock to the end: the flushes of a device name what they
     * wrote in the order they are submitted. */
    tritonPresentLock(pD);
    const UINT count = tritonSubmitTakePrimaries(pD, handles);

    const BOOL submitted = npt_d3d11_context_flush(pD->core.pCtx, Type, handles,
                                                   count, pSync, pSyncValue);
    tritonPresentUnlock(pD);
    return submitted;
}

/* TRITON_DEVICE_CORE.pfnFlushWritten: one more written resource than a
 * submission names. */
void
tritonSubmitFlushWritten(TRITON_DEVICE_CORE *pCore)
{
    /* The core is how a TRITON_DEVICE begins. */
    tritonSubmitFlush((PTRITON_DEVICE)pCore, D3D11_CONTEXT_TYPE_ALL, NULL, NULL);
}

/* The stream recorded so far goes to the host, and the device's kernel
 * context is ordered behind the GPU's completion of it.
 *
 * The stream ends with a Signal of the present fence.  A command to the
 * transport's frame queue carries the gate on that value (the host answers
 * it when the GPU has reached it; npt_d3d11_fence_gate) and names the
 * primaries written since the last submission, and the kernel context is
 * made to wait for the command: what is queued on the context next -- a
 * present, the runtime's Signal of a synchronization object -- runs only
 * when the GPU is done, and no thread waits for it.  FALSE when there is
 * no gate: the device has no present fence or kernel context, or the host
 * or the kernel device is gone. */
BOOL
tritonSubmitGate(PTRITON_DEVICE pD)
{
    UINT sync = 0;
    UINT64 syncValue = 0;
    UINT position = 0;
    BOOL gated = FALSE;

    tritonPresentLock(pD);
    if (pD->core.pCtx && pD->km.pPresentFence && pD->km.hKMContext) {
        const UINT64 v = ++pD->km.presentFenceValue;
        if (SUCCEEDED(ID3D11DeviceContext4_Signal(pD->core.pCtx,
                                                  pD->km.pPresentFence, v))) {
            D3DKMT_HANDLE written[TRITON_WRITTEN_MAX];
            const UINT cWritten = tritonSubmitTakePrimaries(pD, written);
            /* All of the context, whatever type a Flush asked for: the
             * Signal the gate waits on must reach the GPU, and a flush of
             * one context type need not carry it.  The gate raises the
             * segment the device's order holds open. */
            npt_d3d11_flush_for_gate(pD->core.pCtx);
            /* Under the lock: the gates of a device go out in the order of
             * their values, on one ring. */
            gated = npt_d3d11_fence_gate(pD->km.pPresentFence, v, written,
                                         cWritten, &sync, &syncValue);
            position = npt_d3d11_context_position(pD->core.pCtx);
        }
    }
    tritonPresentUnlock(pD);
    if (!gated)
        return FALSE;

    const struct wddm_exec_context_virtual ctx = {
        .d3d = (uintptr_t)pD->km.hKMContext,
    };
    const D3DKMT_HANDLE hSync = sync;
    EnterCriticalSection(&pD->km.kmCtxLock);
    const NTSTATUS status = wddm_wait_syncs_from_gpu(pD->km.Km.pWddm, &ctx, 1,
                                                     &hSync, &syncValue);
    LeaveCriticalSection(&pD->km.kmCtxLock);
    if (!NT_SUCCESS(status)) {
        static LONG once;
        if (!InterlockedExchange(&once, 1))
            TR_LOG("gate: the kernel context can not wait for the stream "
                   "(0x%08lx)", (unsigned long)status);
        return FALSE;
    }
    pD->km.flushedPosition = position;
    return TRUE;
}

/* A flush the application or the runtime asks for: what the runtime does
 * next on the device's kernel context -- signalling a synchronization
 * object, which another queue, device or process may wait for and then
 * read what was rendered -- is to come after the GPU has finished the
 * stream, as a present does (tritonSubmitGate).  Without a gate the device
 * is gone; the stream still goes to the host. */
void
tritonFlushOrdered(PTRITON_DEVICE pD, D3D11_CONTEXT_TYPE Type)
{
    if (!tritonSubmitGate(pD))
        tritonSubmitFlush(pD, Type, NULL, NULL);
}
