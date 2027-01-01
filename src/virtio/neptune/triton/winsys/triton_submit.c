/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Submit the D3D11 work accumulated since the last flush and identify the
 * primary allocations it writes. This lets the scheduler order a present
 * after rendering.
 */

#include "triton_device.h"
#include "triton_submit.h"
#include "triton_neptune_km.h"
#include "triton_log.h"

_Static_assert(TRITON_WRITTEN_MAX == D3DDDI_MAX_WRITTEN_PRIMARIES,
               "a submission names as many primaries as the kernel takes");

static void
triton_submit_add_primary(D3DKMT_HANDLE *handles, UINT *count,
                          const TRITON_RESOURCE_CORE *core, BOOL bound)
{
    /* The core is how a TRITON_RESOURCE begins. */
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)core;
    if (!r->km.is_presentable || !r->km.km_allocation)
        return;
    /* Drawing to the back buffer does not write its companion. */
    if (r->km.present_companion && (bound || !r->km.companion_written))
        return;
    UINT i = 0;
    while (i < *count && handles[i] != r->km.km_allocation)
        ++i;
    /* Limit each submission to D3DDDI_MAX_WRITTEN_PRIMARIES allocations. */
    if (i == *count) {
        if (*count == TRITON_WRITTEN_MAX)
            return;
        handles[(*count)++] = r->km.km_allocation;
    }
    r->km.companion_written = FALSE;
}

/* Primary allocations written since the previous submission. */
UINT
triton_submit_take_primaries(PTRITON_DEVICE dev, D3DKMT_HANDLE *handles)
{
    UINT count = 0;
    for (UINT i = 0; i < dev->core.written_count; ++i)
        triton_submit_add_primary(handles, &count, dev->core.written[i], FALSE);
    for (UINT i = 0; i < dev->core.bound_output_count; ++i)
        triton_submit_add_primary(handles, &count, dev->core.bound_output[i], TRUE);
    dev->core.written_count = 0;
    return count;
}

BOOL
triton_submit_flush(PTRITON_DEVICE dev, D3D11_CONTEXT_TYPE type, UINT *sync,
                    UINT64 *sync_value)
{
    D3DKMT_HANDLE handles[TRITON_WRITTEN_MAX];

    const UINT count = triton_submit_take_primaries(dev, handles);

    const BOOL submitted = npt_d3d11_context_flush(dev->core.context, type, handles,
                                                   count, sync, sync_value);
    return submitted;
}

/* End the stream with a present fence signal. Submit a frame gate for that
 * value and include the written primary allocations. Queue a wait on the
 * kernel context so later presents and runtime signals follow GPU completion
 * without blocking the CPU. Return FALSE if the gate is unavailable. */
BOOL
triton_submit_gate(PTRITON_DEVICE dev)
{
    UINT sync = 0;
    UINT64 sync_value = 0;
    UINT position = 0;
    BOOL gated = FALSE;

    if (dev->core.context && dev->km.present_fence && dev->km.km_context) {
        const UINT64 v = ++dev->km.present_fence_value;
        if (SUCCEEDED(ID3D11DeviceContext4_Signal(dev->core.context,
                                                  dev->km.present_fence, v))) {
            D3DKMT_HANDLE written[TRITON_WRITTEN_MAX];
            const UINT written_count = triton_submit_take_primaries(dev, written);
            /* Flush the entire context so the GPU receives the gate's Signal.
             * A flush restricted to a particular context type can miss it.
             * The gate also releases the current ordered segment. */
            npt_d3d11_flush_for_gate(dev->core.context);
            gated = npt_d3d11_fence_gate(dev->km.present_fence, v, written,
                                         written_count, &sync, &sync_value);
            position = npt_d3d11_context_position(dev->core.context);
        }
    }
    if (!gated)
        return FALSE;

    const struct wddm_exec_context_virtual ctx = {
        .d3d = (uintptr_t)dev->km.km_context,
    };
    const D3DKMT_HANDLE sync_handle = sync;
    const NTSTATUS status = wddm_wait_syncs_from_gpu(dev->km.km.wddm, &ctx, 1,
                                                     &sync_handle, &sync_value);
    if (!NT_SUCCESS(status)) {
        TR_LOG_ONCE("gate: the kernel context can not wait for the stream "
                    "(0x%08lx)", (unsigned long)status);
        return FALSE;
    }
    dev->km.flushed_position = position;
    return TRUE;
}

/* A runtime signal after Flush can release work on another device. Order that
 * signal behind the same GPU completion gate used for presents. Publish the
 * stream even on device loss. */
void
triton_flush_ordered(PTRITON_DEVICE dev, D3D11_CONTEXT_TYPE type)
{
    if (!triton_submit_gate(dev))
        triton_submit_flush(dev, type, NULL, NULL);
}
