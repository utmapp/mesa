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

BOOL
tritonSubmitFlush(PTRITON_DEVICE pD, D3D11_CONTEXT_TYPE Type, UINT *pSync,
                  UINT64 *pSyncValue)
{
    D3DKMT_HANDLE handles[TRITON_WRITTEN_MAX];
    UINT count = 0;

    /* Under the lock to the end: the flushes of a device name what they
     * wrote in the order they are submitted. */
    tritonPresentLock(pD);
    for (UINT i = 0; i < pD->core.cWritten; ++i)
        tritonSubmitAddPrimary(handles, &count, pD->core.apWritten[i], FALSE);
    for (UINT i = 0; i < pD->core.cBoundOutput; ++i)
        tritonSubmitAddPrimary(handles, &count, pD->core.apBoundOutput[i], TRUE);
    pD->core.cWritten = 0;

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

/* A flush the application or the runtime asks for.  What the runtime does
 * next on the device's kernel context -- signalling a synchronization
 * object, a present -- is to come after the stream: the context is given a
 * wait for the flush's submission, which the kernel holds it behind without
 * a thread waiting.  The submission is answered when the host has read the
 * stream, not when the GPU has finished it; a present waits for that too,
 * through its gate (tritonPresentSync). */
void
tritonFlushOrdered(PTRITON_DEVICE pD, D3D11_CONTEXT_TYPE Type)
{
    UINT sync = 0;
    UINT64 value = 0;
    if (!tritonSubmitFlush(pD, Type, &sync, &value) || !pD->km.hKMContext)
        return;
    const UINT position = npt_d3d11_context_position(pD->core.pCtx);
    const struct wddm_exec_context_virtual ctx = {
        .d3d = (uintptr_t)pD->km.hKMContext,
    };
    const D3DKMT_HANDLE hSync = sync;
    EnterCriticalSection(&pD->km.kmCtxLock);
    const NTSTATUS status =
        wddm_wait_syncs_from_gpu(pD->km.Km.pWddm, &ctx, 1, &hSync, &value);
    LeaveCriticalSection(&pD->km.kmCtxLock);
    if (NT_SUCCESS(status)) {
        pD->km.flushedPosition = position;
    } else {
        static LONG once;
        if (!InterlockedExchange(&once, 1))
            TR_LOG("flush: the kernel context can not wait for the stream "
                   "(0x%08lx)", (unsigned long)status);
    }
}
