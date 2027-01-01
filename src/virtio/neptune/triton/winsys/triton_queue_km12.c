/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Map each D3D12 command queue to a WDDM hardware queue. The scheduler orders
 * batches against application fences, which are kernel monitored fences. The
 * host queue executes command lists and tile mappings.
 */

#include "triton_device12.h"
#include "triton_ddi_macros.h"
#include "triton_convert12.h"
#include "triton_log.h"

#include "npt_common.h"
#include "triton_neptune_km.h"

#include "util/macros.h"
#include "util/u_atomic.h"


VOID APIENTRY t12_destroy_command_queue(D3D12DDI_HDEVICE device,
                                        D3D12DDI_HCOMMANDQUEUE queue);

/* The first texture with simultaneous access enables serialization for the
 * rest of the device's lifetime. Until then, independent queues can run in
 * parallel. */
void
triton12_serial_batches_on(PTRITON12_DEVICE p)
{
    if (p_atomic_read(&p->km.serial_batches))
        return;
    simple_mtx_lock(&p->km.queue_lock);
    if (!p->km.serial_batches) {
        if (!p->km.serial_queue) {
            D3D12_COMMAND_QUEUE_DESC desc;
            memset(&desc, 0, sizeof(desc));
            desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            if (SUCCEEDED(ID3D12Device14_CreateCommandQueue(
                    p->core.device, &desc, &IID_ID3D12CommandQueue,
                    (void **)&p->km.serial_queue)))
                npt_d3d12_queue_roundtrip(p->km.serial_queue);
            else
                p->km.serial_queue = NULL;
        }
        /* Publish the queue pointer before enabling serialization. */
        if (p->km.serial_queue)
            p_atomic_set(&p->km.serial_batches, TRUE);
        else
            TR_LOG("12.SerialBatches: serial queue create FAILED; batches "
                   "stay parallel");
    }
    simple_mtx_unlock(&p->km.queue_lock);
}

static HRESULT
t12_create_command_queue_with_priority(D3D12DDI_HDEVICE device,
                                       const D3D12DDIARG_CREATECOMMANDQUEUE_0001 *args,
                                       D3D12_COMMAND_QUEUE_PRIORITY priority)
{
    PTRITON12_DEVICE p = triton12_device(device);
    PTRITON12_QUEUE q = (PTRITON12_QUEUE)args->hDrvCommandQueue.pDrvPrivate;
    memset(q, 0, sizeof(*q));
    q->core.device = p;

    D3D12_COMMAND_QUEUE_DESC desc;
    memset(&desc, 0, sizeof(desc));
    CONVERT_DISPATCH(COMMAND_LIST_TYPE, D3D12DDI, D3D12, &args->QueueFlags, &desc.Type);
    desc.Priority = priority;
    HRESULT hr = ID3D12Device14_CreateCommandQueue(
        p->core.device, &desc, &IID_ID3D12CommandQueue, (void **)&q->core.queue);
    TR_LOG_HR(hr, "12.CreateCommandQueue: flags=0x%x priority=%d -> 0x%08lx",
           (unsigned)args->QueueFlags, (int)priority, (unsigned long)hr);
    if (FAILED(hr))
        return hr;

    /* Per-queue kernel context: the runtime binds the context to
     * rt_command_queue and runs its kernel fence ops against it. */
    q->core.rt_command_queue = args->hRTCommandQueue;

    /* Pick the least used gate ring. Although gates have separate arm
     * commands, fences retire in order on a ring. A slow batch can therefore
     * stall other queues on that ring. Fail queue creation if no ring is
     * available. */
    if (!p->km.gate_rings) {
        TR_LOG("12.CreateCommandQueue: the device has no gate ring");
        t12_destroy_command_queue(device, args->hDrvCommandQueue);
        return E_FAIL;
    }
    simple_mtx_lock(&p->km.queue_lock);
    UINT best = 0;
    for (UINT i = 1; i < p->km.gate_rings && i < TRITON12_MAX_GATE_RINGS; i++)
        if (p->km.gate_ring_users[i] < p->km.gate_ring_users[best])
            best = i;
    p->km.gate_ring_users[best]++;
    q->km.gate_ring_plus1 = best + 1;
    simple_mtx_unlock(&p->km.queue_lock);

    /* A context of the hardware node and its hardware queue, both on the
     * runtime's command queue, which is what the runtime has them made on.
     * Without the GPU timeout, as every hardware queue here: the scheduler
     * would take one long submission for a hung node.  A refusal of either
     * fails the create: the runtime's out-of-memory and removal reach the
     * application. */
    struct wddm_exec_context_virtual ctx;
    NTSTATUS status = wddm_create_context_virtual_on(
        p->km.km.wddm, (uintptr_t)args->hRTCommandQueue.handle,
        p->km.adapter->info.hw_node, true, &ctx);
    TR_LOG("12.CreateCommandQueue: context -> 0x%08lx hCtx=%p",
           (unsigned long)status, (HANDLE)ctx.d3d);
    if (NT_SUCCESS(status)) {
        q->km.km_context = (HANDLE)ctx.d3d;
        status = wddm_create_hw_queue_on(
            p->km.km.wddm, (uintptr_t)args->hRTCommandQueue.handle, &ctx,
            true, &q->km.hw_queue.hw);
        TR_LOG("12.CreateCommandQueue: hardware queue -> 0x%08lx hQueue=%p",
               (unsigned long)status, (HANDLE)q->km.hw_queue.hw.d3d);
        if (NT_SUCCESS(status))
            q->km.has_hw_queue = TRUE;
    }
    if (!NT_SUCCESS(status)) {
        /* Release the queue, context and gate ring. */
        t12_destroy_command_queue(device, args->hDrvCommandQueue);
        return status == STATUS_NO_MEMORY ? E_OUTOFMEMORY
             : status == STATUS_DEVICE_REMOVED ? DXGI_ERROR_DEVICE_REMOVED
             : E_FAIL;
    }

    hr = ID3D12Device14_CreateFence(p->core.device, 0, D3D12_FENCE_FLAG_NONE,
                                  &IID_ID3D12Fence,
                                  (void **)&q->km.start_fence);
    if (FAILED(hr)) {
        TR_LOG("12.CreateCommandQueue: start-fence create FAILED 0x%08lx",
               (unsigned long)hr);
        t12_destroy_command_queue(device, args->hDrvCommandQueue);
        return hr;
    }

    /* Without a drain fence, application fences could complete as soon as the
     * CPU submits work. Fail queue creation if the host cannot signal GPU
     * completion. */
    hr = ID3D12Device14_CreateFence(p->core.device, 0, D3D12_FENCE_FLAG_NONE,
                                  &IID_ID3D12Fence, (void **)&q->km.drain_fence);
    if (FAILED(hr)) {
        TR_LOG("12.CreateCommandQueue: drain-fence create FAILED 0x%08lx",
               (unsigned long)hr);
        t12_destroy_command_queue(device, args->hDrvCommandQueue);
        return hr;
    }
    q->km.drain_value = 0;
    /* Submission payloads can arrive before commands on the ring. Publish the
     * fences before the first payload references them. */
    npt_d3d12_fence_roundtrip(q->km.drain_fence);
    npt_d3d12_fence_roundtrip(q->km.start_fence);

    /* Register for device-wide drain checks before object release. */
    simple_mtx_lock(&p->km.queue_lock);
    q->km.next_queue = p->km.all_queues;
    q->km.serial = ++p->km.last_queue_serial;
    p->km.all_queues = (struct TRITON12_QUEUE *)q;
    simple_mtx_unlock(&p->km.queue_lock);
    return S_OK;
}

/*
 * ExecuteCommandLists can return before the host records or executes the
 * commands. Application fences normally keep resources, lists and allocators
 * alive until the GPU finishes. On device loss or teardown, dxgkrnl advances
 * hardware queue progress fences to UINT64_MAX. The runtime can then release
 * objects still in use on the host.
 *
 * Before releasing an object, signal the start fences of all queues that have
 * stopped scheduling. Start all of them before waiting because the last
 * batches may depend on one another. Wait for each queue's last published
 * drain value and remember completed waits. Active queues need only a
 * progress fence check.
 */
static const struct wddm_virtgpu_hw_queue *
t12_queue_scheduler_queue(const TRITON12_QUEUE *q)
{
    return q->km.has_hw_queue ? &q->km.hw_queue : NULL;
}

/* Share the gate timeout across all queues drained for one release. After the
 * first timeout, skip further waits on this device so a stalled host cannot
 * prevent process exit. */
#define T12_HOST_DRAIN_MS 30000

/* Wait for the host to complete the requested batch or for device loss. */
static void
t12_wait_host_drain(PTRITON12_DEVICE p, ID3D12Fence *drain, UINT64 value,
                    ULONGLONG deadline)
{
    for (UINT spins = 0;; ++spins) {
        if (ID3D12Fence_GetCompletedValue(drain) >= value ||
            npt_device_lost(p->km.npt_device) ||
            p_atomic_read(&p->km.host_drain_gave_up))
            return;
        if (GetTickCount64() >= deadline) {
            if (!p_atomic_xchg(&p->km.host_drain_gave_up, 1))
                npt_log("d3d12: 30 s timeout draining host queue, "
                        "fence value %llu, releasing objects and "
                        "skipping further waits on this device",
                        (unsigned long long)value);
            return;
        }
        if (spins < 64)
            SwitchToThread();
        else
            Sleep(1);
    }
}

void
triton12_settle_ungated(TRITON12_DEVICE_CORE *core)
{
    PTRITON12_DEVICE p = (PTRITON12_DEVICE)core;
    if (!p)
        return;
    const ULONGLONG deadline = GetTickCount64() + T12_HOST_DRAIN_MS;
    struct {
        PTRITON12_QUEUE q;
        UINT64 serial, value, start_value;
        ID3D12Fence *drain, *start;
    } w[TRITON12_MAX_QUEUES];
    for (;;) {
        UINT n = 0;
        simple_mtx_lock(&p->km.queue_lock);
        for (PTRITON12_QUEUE q = (PTRITON12_QUEUE)p->km.all_queues;
             q && n < ARRAY_SIZE(w); q = (PTRITON12_QUEUE)q->km.next_queue) {
            /* Only wait for signals that have reached the ring. */
            const UINT64 visible = p_atomic_read(&q->km.drain_visible);
            const struct wddm_virtgpu_hw_queue *hq = t12_queue_scheduler_queue(q);
            if (!hq || !hq->hw.progress_fence.value_map || !q->km.drain_fence ||
                *hq->hw.progress_fence.value_map != UINT64_MAX ||
                q->km.settled_value >= visible)
                continue;
            w[n].q = q;
            w[n].serial = q->km.serial;
            w[n].value = visible;
            w[n].drain = q->km.drain_fence;
            ID3D12Fence_AddRef(w[n].drain);
            w[n].start = NULL;
            if (q->km.start_fence && q->km.start_value) {
                w[n].start = q->km.start_fence;
                w[n].start_value = q->km.start_value;
                ID3D12Fence_AddRef(w[n].start);
            }
            ++n;
        }
        simple_mtx_unlock(&p->km.queue_lock);
        if (!n)
            return;
        for (UINT i = 0; i < n; ++i) {
            if (w[i].start) {
                ID3D12Fence_Signal(w[i].start, w[i].start_value);
                ID3D12Fence_Release(w[i].start);
            }
        }
        for (UINT i = 0; i < n; ++i)
            t12_wait_host_drain(p, w[i].drain, w[i].value, deadline);
        /* Record completion after the wait so concurrent callers also wait.
         * Check the serial in case the runtime reused the queue address. */
        simple_mtx_lock(&p->km.queue_lock);
        for (PTRITON12_QUEUE q = (PTRITON12_QUEUE)p->km.all_queues; q;
             q = (PTRITON12_QUEUE)q->km.next_queue) {
            for (UINT i = 0; i < n; ++i) {
                if (w[i].q == q && w[i].serial == q->km.serial &&
                    q->km.settled_value < w[i].value)
                    q->km.settled_value = w[i].value;
            }
        }
        simple_mtx_unlock(&p->km.queue_lock);
        for (UINT i = 0; i < n; ++i)
            ID3D12Fence_Release(w[i].drain);
    }
}

VOID APIENTRY
t12_destroy_command_queue(D3D12DDI_HDEVICE device, D3D12DDI_HCOMMANDQUEUE queue)
{
    PTRITON12_DEVICE p = triton12_device(device);
    PTRITON12_QUEUE q = (PTRITON12_QUEUE)queue.pDrvPrivate;

    /* Release all pending starts before waiting. This queue's last batch can
     * depend on another queue being torn down. */
    triton12_settle_ungated(&p->core);

    /* Unlink before releasing the drain fence. Concurrent calls to
     * triton12_settle_ungated walk the device's queues. */
    simple_mtx_lock(&p->km.queue_lock);
    for (struct TRITON12_QUEUE **pp = &p->km.all_queues; *pp;
         pp = &((PTRITON12_QUEUE)*pp)->km.next_queue) {
        if (*pp == (struct TRITON12_QUEUE *)q) {
            *pp = q->km.next_queue;
            break;
        }
    }
    q->km.next_queue = NULL;
    simple_mtx_unlock(&p->km.queue_lock);

    if (q->km.km_context) {
        struct wddm_exec_context_virtual ctx = {
            .d3d = (uintptr_t)q->km.km_context,
        };
        wddm_destroy_context_virtual_on(
            p->km.km.wddm, (uintptr_t)q->core.rt_command_queue.handle, &ctx);
        q->km.km_context = NULL;
    }
    /* The runtime destroys the hardware queue associated with its command
     * queue. Release host batches still waiting for a start signal because
     * the scheduler can no longer submit them. */
    if (q->km.has_hw_queue && q->km.start_fence && q->km.start_value)
        ID3D12Fence_Signal(q->km.start_fence, q->km.start_value);
    /* Wait for the last batch before releasing any objects it references. */
    const UINT64 visible = p_atomic_read(&q->km.drain_visible);
    if (q->km.drain_fence && visible && q->km.settled_value < visible) {
        t12_wait_host_drain(p, q->km.drain_fence, visible,
                            GetTickCount64() + T12_HOST_DRAIN_MS);
        q->km.settled_value = visible;
    }
    q->km.has_hw_queue = FALSE;
    if (q->km.gate_ring_plus1) {
        simple_mtx_lock(&p->km.queue_lock);
        p->km.gate_ring_users[q->km.gate_ring_plus1 - 1]--;
        simple_mtx_unlock(&p->km.queue_lock);
    }
    q->km.gate_ring_plus1 = 0;
    if (q->km.copy_list) {
        ID3D12GraphicsCommandList10_Release(q->km.copy_list);
        q->km.copy_list = NULL;
    }
    for (UINT ci = 0; ci < TRITON12_COPY_ALLOCS; ci++) {
        if (q->km.copy_alloc[ci]) {
            ID3D12CommandAllocator_Release(q->km.copy_alloc[ci]);
            q->km.copy_alloc[ci] = NULL;
        }
    }
    if (q->km.drain_fence) {
        ID3D12Fence_Release(q->km.drain_fence);
        q->km.drain_fence = NULL;
    }
    if (q->km.start_fence) {
        ID3D12Fence_Release(q->km.start_fence);
        q->km.start_fence = NULL;
    }
    if (q->km.order_fence.handle) {
        wddm_destroy_sync(p->km.km.wddm, &q->km.order_fence);
        q->km.order_fence.handle = 0;
    }
    if (q->core.queue) {
        ID3D12CommandQueue_Release(q->core.queue);
        q->core.queue = NULL;
    }
}

/* ---------- queue table (D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001) ---------- */

/* A failed submission breaks ordering with later fence operations and
 * presents. Report device loss to the runtime. */
static void
t12_batch_not_submitted(PTRITON12_QUEUE q)
{
    PTRITON12_DEVICE p = q->core.device;
    npt_log("d3d12: queue %llu submission or present ordering "
            "failed, device lost",
            (unsigned long long)q->km.serial);
    npt_device_set_lost(p->km.npt_device);
    triton12_report_lost(p);
}

/* Name the written primary allocations in the submission so the kernel orders
 * display after rendering. Rejecting the submission loses the device. */
static NTSTATUS
t12_submit_hw_named(PTRITON12_QUEUE q, struct wddm_virtgpu_hw_queue *hwq,
                    uint32_t ring_idx, const void *cmd, size_t size,
                    const D3DKMT_HANDLE *primaries, UINT count, uint64_t *id)
{
    struct wddm_device *wddm = q->core.device->km.km.wddm;
    const NTSTATUS status = wddm_virtgpu_submit_hw(wddm, hwq, true,
                                                   (uint8_t)ring_idx, cmd, size,
                                                   primaries, count, id);
    if (!NT_SUCCESS(status))
        npt_log("d3d12: kernel rejected queue %llu submission with "
                "%u written surface(s) (0x%08lx)",
                (unsigned long long)q->km.serial, count, (unsigned long)status);
    return status;
}

/*
 * Deliver the lists to the host immediately but defer execution until dxgkrnl
 * schedules this batch after the application's waits. The submission payload
 * signals start_value. A zero value requests a gate without command lists.
 *
 * Complete the submission only after the GPU signals the drain fence. This
 * keeps subsequent application signals and presents behind the work.
 * Independent queues can overlap unless simultaneous-access textures require
 * serialization through npt_d3d12_queue_gate_submit.
 */
struct t12_hwq_submit {
    PTRITON12_QUEUE q;
    const D3DKMT_HANDLE *primaries;
    UINT primary_count;
    uint64_t id;
};

static bool
t12_hw_queue_submit_cb(void *data, uint32_t ring_idx, const void *cmd, size_t size)
{
    struct t12_hwq_submit *g = (struct t12_hwq_submit *)data;
    return NT_SUCCESS(t12_submit_hw_named(g->q, &g->q->km.hw_queue, ring_idx, cmd,
                                          size, g->primaries, g->primary_count,
                                          &g->id));
}

/* Order subsequent hardware queue work after all prior submissions. Failure
 * loses the device because a present could otherwise display an incomplete
 * frame. Caller holds submit_lock. */
static BOOL
t12_hw_queue_order(PTRITON12_QUEUE q)
{
    struct wddm_device *wddm = q->core.device->km.km.wddm;
    NTSTATUS status = 0;
    if (!q->km.order_fence.handle)
        status = wddm_create_sync(wddm, 0, false, &q->km.order_fence);
    if (NT_SUCCESS(status)) {
        const uint64_t value = ++q->km.order_value;
        status = wddm_submit_signal_syncs_to_hw_queue(
            wddm, &q->km.hw_queue.hw, 1, &q->km.order_fence.handle, &value,
            false, false);
        if (NT_SUCCESS(status))
            status = wddm_submit_wait_syncs_to_hw_queue(
                wddm, &q->km.hw_queue.hw, 1, &q->km.order_fence.handle, &value);
    }
    if (!NT_SUCCESS(status))
        npt_log("d3d12: failed to order blt present on queue %llu (0x%08lx)",
                (unsigned long long)q->km.serial, (unsigned long)status);
    return NT_SUCCESS(status);
}

/* Behind the last batch before a blt.  Under submit_lock. */
static BOOL
t12_hw_queue_order_blt(PTRITON12_QUEUE q)
{
    const DWORD thread = GetCurrentThreadId();
    UINT i = 0;
    while (i < q->km.blt_thread_count && i < ARRAY_SIZE(q->km.blt_threads) &&
           q->km.blt_threads[i] != thread)
        i++;
    if (i == q->km.blt_thread_count) {
        if (i < ARRAY_SIZE(q->km.blt_threads))
            q->km.blt_threads[i] = thread;
        q->km.blt_thread_count++;
    }
    return t12_hw_queue_order(q);
}

/* Before a batch.  Under submit_lock. */
static BOOL
t12_hw_queue_order_after_blt(PTRITON12_QUEUE q)
{
    const UINT n = q->km.blt_thread_count;
    if (!n)
        return TRUE;
    if (n <= ARRAY_SIZE(q->km.blt_threads)) {
        const DWORD thread = GetCurrentThreadId();
        for (UINT i = 0; i < n; i++) {
            if (q->km.blt_threads[i] == thread) {
                q->km.blt_threads[i] = q->km.blt_threads[n - 1];
                q->km.blt_thread_count--;
                break;
            }
        }
    }
    return t12_hw_queue_order(q);
}

BOOL
triton12_queue_blt_follows(PTRITON12_QUEUE q, PTRITON12_LIST list)
{
    if (list) {
        list->blt_follows = TRUE;
        return TRUE;
    }
    simple_mtx_lock(&q->km.submit_lock);
    const BOOL ok = t12_hw_queue_order_blt(q);
    simple_mtx_unlock(&q->km.submit_lock);
    return ok;
}

/* Under submit_lock, submit the batch and its written primary allocations.
 * Set the optional drain output only on success. */
static BOOL
t12_hw_queue_submit(PTRITON12_QUEUE q, UINT64 start_value, UINT64 *drain,
                    const D3DKMT_HANDLE *primaries, UINT primary_count)
{
    UINT64 v = 0;
    const BOOL ordered = t12_hw_queue_order_after_blt(q);
    HRESULT hr = t12_drain_signal(q, &v);
    if (!ordered)
        hr = E_FAIL;
    struct t12_hwq_submit sub = { .q = q, .primaries = primaries,
                                  .primary_count = primary_count };
    if (SUCCEEDED(hr) &&
        npt_d3d12_queue_gate_submit(q->km.gate_ring_plus1 - 1,
                                    p_atomic_read(&q->core.device->km.serial_batches)
                                        ? q->core.device->km.serial_queue : NULL,
                                    start_value ? q->km.start_fence : NULL,
                                    start_value, q->km.drain_fence, v,
                                    t12_hw_queue_submit_cb, &sub)) {
        TR_LOG_HOT("12.HwQueueSubmit: start=%llu drain=%llu id=%llu named=%u",
                   (unsigned long long)start_value, (unsigned long long)v,
                   (unsigned long long)sub.id, primary_count);
        if (drain)
            *drain = v;
        return TRUE;
    }
    static int fail;
    if (fail < 8) { p_atomic_inc(&fail);
        TR_LOG("12.HwQueueSubmit: FAILED hr=0x%08lx start=%llu drain=%llu -- "
               "this batch is neither ordered nor gated", (unsigned long)hr,
               (unsigned long long)start_value, (unsigned long long)v); }
    /* Release lists that would otherwise wait forever. This signal can also
     * release earlier batches because waits test for greater than or equal.
     * At this point the device is lost. */
    if (start_value)
        ID3D12Fence_Signal(q->km.start_fence, start_value);
    return FALSE;
}

/* Submit companion copies and tile mappings as separate batches so they obey
 * application waits. Begin acquires submit_lock. End submits, unlocks and
 * returns the drain value, or zero on failure. */
UINT64
triton12_hw_queue_batch_begin(PTRITON12_QUEUE q)
{
    simple_mtx_lock(&q->km.submit_lock);
    const UINT64 start = ++q->km.start_value;
    ID3D12CommandQueue_Wait(q->core.queue, q->km.start_fence, start);
    return start;
}

UINT64
triton12_hw_queue_batch_end(PTRITON12_QUEUE q, UINT64 start,
                            const D3DKMT_HANDLE *primaries, UINT primary_count)
{
    UINT64 drain = 0;
    const BOOL ok = t12_hw_queue_submit(q, start, &drain, primaries, primary_count);
    simple_mtx_unlock(&q->km.submit_lock);
    if (!ok)
        t12_batch_not_submitted(q);
    return drain;
}

/* Submit a gate without lists so a subsequent flip waits for all preceding
 * host work. */
BOOL
triton12_queue_gate(PTRITON12_QUEUE q, const D3DKMT_HANDLE *primaries,
                    UINT primary_count)
{
    simple_mtx_lock(&q->km.submit_lock);
    const BOOL ok = t12_hw_queue_submit(q, 0, NULL, primaries, primary_count);
    simple_mtx_unlock(&q->km.submit_lock);
    return ok;
}

/* Track writes to the allocation used for display. With a companion, only the
 * present copy writes that allocation. */
static void
t12_name_written(PTRITON12_LIST l, D3DKMT_HANDLE *handles, UINT *count)
{
    for (UINT i = 0; i < l->written_count; ++i) {
        BOOL fill = FALSE;
        PTRITON12_RESOURCE r = (PTRITON12_RESOURCE)t12_list_written_at(l, i, &fill);
        if (!r || !r->km.km_allocation || r->km.residency_only_alloc ||
            !r->km.companion != !fill)
            continue;
        UINT j = 0;
        while (j < *count && handles[j] != r->km.km_allocation)
            ++j;
        if (j < *count)
            continue;
        if (*count == TRITON12_WRITTEN_MAX) {
            TR_LOG_ONCE("12.ExecuteCommandLists: more than %u written "
                        "surfaces in a batch; the rest are not named",
                        TRITON12_WRITTEN_MAX);
            return;
        }
        handles[(*count)++] = r->km.km_allocation;
    }
}

VOID APIENTRY
t12_execute_command_lists(D3D12DDI_HCOMMANDQUEUE queue, UINT count,
                          const D3D12DDI_HCOMMANDLIST *command_lists)
{
    PTRITON12_QUEUE q = (PTRITON12_QUEUE)queue.pDrvPrivate;
    if (!count || !command_lists || triton12_report_lost(q->core.device))
        return;

    /* Keep command stream and scheduler submissions in the same order. */
    UINT64 start = 0;
    simple_mtx_lock(&q->km.submit_lock);

    /* Use fixed-size stack chunks so a failed allocation cannot drop a batch.
     */
    ID3D12CommandList *lists[64];
    D3DKMT_HANDLE written[TRITON12_WRITTEN_MAX];
    UINT n = 0, total = 0, written_count = 0;
    BOOL blt = FALSE;
    for (UINT i = 0; i < count; i++) {
        PTRITON12_LIST l = (PTRITON12_LIST)command_lists[i].pDrvPrivate;
        if (l && l->blt_follows) {
            l->blt_follows = FALSE;
            blt = TRUE;
        }
        if (l && l->list) {
            lists[n++] = (ID3D12CommandList *)l->list;
            t12_name_written(l, written, &written_count);
        }
        if (n == ARRAY_SIZE(lists) || (i + 1 == count && n)) {
            if (!start) {
                start = ++q->km.start_value;
                ID3D12CommandQueue_Wait(q->core.queue, q->km.start_fence, start);
            }
            ID3D12CommandQueue_ExecuteCommandLists(q->core.queue, n, lists);
            total += n;
            n = 0;
        }
    }
    TR_LOG_HOT("12.ExecuteCommandLists: %u list(s)", total);
    BOOL ok = TRUE;
    if (total)
        ok = t12_hw_queue_submit(q, start, NULL, written, written_count);
    if (blt)
        ok &= t12_hw_queue_order_blt(q);
    simple_mtx_unlock(&q->km.submit_lock);
    if (!ok)
        t12_batch_not_submitted(q);
}

/* The runtime normally handles application fences with monitored-fence
 * packets on the kernel context. There is no corresponding host fence. If the
 * runtime calls these DDIs, fill the output mask and report device loss to
 * avoid losing cross-queue ordering. */
static void
t12_fence_operation(D3D12DDI_HCOMMANDQUEUE queue,
                    D3D12DDIARG_FENCE_OPERATION *op, int *once,
                    const char *what)
{
    PTRITON12_QUEUE q = (PTRITON12_QUEUE)queue.pDrvPrivate;
    /* Out: the adapters to broadcast the operation to, one node here. */
    if (op)
        op->PhysicalAdapterMask = 1;
    if (!p_atomic_xchg(once, 1))
        npt_log("d3d12: unsupported fence operation %s (value %llu), "
                "device lost", what,
                op ? (unsigned long long)op->Value : 0ull);
    if (!q || !q->core.device)
        return;
    npt_device_set_lost(q->core.device->km.npt_device);
    triton12_report_lost(q->core.device);
}

void APIENTRY
t12_signal_fence(D3D12DDI_HCOMMANDQUEUE queue, D3D12DDIARG_FENCE_OPERATION *op)
{
    static int once;
    t12_fence_operation(queue, op, &once, "pfnSignalFence");
}

void APIENTRY
t12_wait_for_fence(D3D12DDI_HCOMMANDQUEUE queue, D3D12DDIARG_FENCE_OPERATION *op)
{
    static int once;
    t12_fence_operation(queue, op, &once, "pfnWaitForFence");
}

/* _0023 added QueueCreationFlags: GLOBAL_REALTIME_PRIORITY is only
 * requested for the queue types GetCaps(UMD_BASED_COMMAND_QUEUE_PRIORITY)
 * admitted, and becomes the host queue's priority. */
static D3D12_COMMAND_QUEUE_PRIORITY
t12_queue_creation_priority(D3D12DDI_COMMAND_QUEUE_CREATION_FLAGS flags)
{
    return (flags & D3D12DDI_COMMAND_QUEUE_CREATION_FLAG_GLOBAL_REALTIME_PRIORITY)
               ? D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME
               : D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
}

/* _0050 has the two queue handles outside the arg struct, and a
 * scheduling group, which HARDWARE_SCHEDULING_CAPS reports as never used
 * (ComputeQueuesPer3DQueue = 0), so it is always null. */
SIZE_T APIENTRY
t12_calc_private_command_queue_size(D3D12DDI_HDEVICE device,
                                   const D3D12DDIARG_CREATECOMMANDQUEUE_0050 *args)
{
    (void)device; (void)args;
    return sizeof(TRITON12_QUEUE);
}

HRESULT APIENTRY
t12_create_command_queue(D3D12DDI_HDEVICE device,
                          const D3D12DDIARG_CREATECOMMANDQUEUE_0050 *args,
                          D3D12DDI_HCOMMANDQUEUE drv_command_queue,
                          D3D12DDI_HRTCOMMANDQUEUE rt_command_queue)
{
    if (!args)
        return E_INVALIDARG;
    D3D12DDIARG_CREATECOMMANDQUEUE_0001 a;
    memset(&a, 0, sizeof(a));
    a.hDrvCommandQueue = drv_command_queue;
    a.hRTCommandQueue  = rt_command_queue;
    a.QueueFlags       = args->QueueFlags;
    a.NodeMask         = args->NodeMask;
    return t12_create_command_queue_with_priority(
        device, &a, t12_queue_creation_priority(args->QueueCreationFlags));
}

/* Forward tile mappings only for sparse host resources. A committed fallback
 * has storage for every tile and ignores mapping changes. The DDI coordinate,
 * region and flag arrays have the API layouts. */
C_ASSERT(sizeof(D3D12DDI_TILED_RESOURCE_COORDINATE) == sizeof(D3D12_TILED_RESOURCE_COORDINATE));
C_ASSERT(sizeof(D3D12DDI_TILE_REGION_SIZE) == sizeof(D3D12_TILE_REGION_SIZE));
C_ASSERT(sizeof(D3D12DDI_TILE_RANGE_FLAGS) == sizeof(D3D12_TILE_RANGE_FLAGS));

/* The host applies a mapping when it decodes it from the device's one
 * ring, so whatever any queue sends after it is behind it there: work of
 * another queue reaches the ring with an ExecuteCommandLists, which first
 * publishes what every thread has staged
 * (npt_overrides_d3d12_queue.c). */

VOID APIENTRY
t12_update_tile_mappings(D3D12DDI_HCOMMANDQUEUE queue, D3D12DDI_HRESOURCE resource,
                         UINT num_regions,
                         const D3D12DDI_TILED_RESOURCE_COORDINATE *coords,
                         const D3D12DDI_TILE_REGION_SIZE *sizes,
                         D3D12DDI_HHEAP pool, UINT num_ranges,
                         const D3D12DDI_TILE_RANGE_FLAGS *range_flags,
                         const UINT *heap_start_offsets,
                         const UINT *range_tile_counts,
                         D3D12DDI_TILE_MAPPING_FLAGS flags)
{
    PTRITON12_RESOURCE r = (PTRITON12_RESOURCE)resource.pDrvPrivate;
    PTRITON12_HEAP h = (PTRITON12_HEAP)pool.pDrvPrivate;
    PTRITON12_QUEUE q = (PTRITON12_QUEUE)queue.pDrvPrivate;
    if (h && !h->core.heap && num_ranges) {
        /* A committed fallback has no host heap. The API rejects NULL with
         * mapped ranges. */
        TR_LOG_ONCE("12.UpdateTileMappings: the tile pool has no host heap; "
                    "mapping dropped");
        return;
    }
    if (r && r->core.tiled_host && r->core.resource && q && q->core.queue) {
        TR_LOG_ONCE("12.UpdateTileMappings: forwarding to the host (sparse "
                    "backing; regions=%u ranges=%u)", num_regions, num_ranges);
        const UINT64 start = triton12_hw_queue_batch_begin(q);
        ID3D12CommandQueue_UpdateTileMappings(
            q->core.queue, r->core.resource, num_regions,
            (const D3D12_TILED_RESOURCE_COORDINATE *)coords,
            (const D3D12_TILE_REGION_SIZE *)sizes,
            h ? h->core.heap : NULL, num_ranges,
            (const D3D12_TILE_RANGE_FLAGS *)range_flags,
            heap_start_offsets, range_tile_counts,
            (D3D12_TILE_MAPPING_FLAGS)flags);
        triton12_hw_queue_batch_end(q, start, NULL, 0);
        return;
    }
    TR_LOG_ONCE("12.UpdateTileMappings: no-op (committed-backing shim; "
                "regions=%u ranges=%u)", num_regions, num_ranges);
}

VOID APIENTRY
t12_copy_tile_mappings(D3D12DDI_HCOMMANDQUEUE queue, D3D12DDI_HRESOURCE dst,
                       const D3D12DDI_TILED_RESOURCE_COORDINATE *dst_coord,
                       D3D12DDI_HRESOURCE src,
                       const D3D12DDI_TILED_RESOURCE_COORDINATE *src_coord,
                       const D3D12DDI_TILE_REGION_SIZE *size,
                       D3D12DDI_TILE_MAPPING_FLAGS flags)
{
    PTRITON12_RESOURCE d = (PTRITON12_RESOURCE)dst.pDrvPrivate;
    PTRITON12_RESOURCE s = (PTRITON12_RESOURCE)src.pDrvPrivate;
    PTRITON12_QUEUE q = (PTRITON12_QUEUE)queue.pDrvPrivate;
    if (d && d->core.tiled_host && s && s->core.tiled_host && q && q->core.queue) {
        TR_LOG_ONCE("12.CopyTileMappings: forwarding to the host (sparse backing)");
        const UINT64 start = triton12_hw_queue_batch_begin(q);
        ID3D12CommandQueue_CopyTileMappings(
            q->core.queue, d->core.resource,
            (const D3D12_TILED_RESOURCE_COORDINATE *)dst_coord, s->core.resource,
            (const D3D12_TILED_RESOURCE_COORDINATE *)src_coord,
            (const D3D12_TILE_REGION_SIZE *)size,
            (D3D12_TILE_MAPPING_FLAGS)flags);
        triton12_hw_queue_batch_end(q, start, NULL, 0);
        return;
    }
    TR_LOG_ONCE("12.CopyTileMappings: no-op (committed-backing shim)");
}
