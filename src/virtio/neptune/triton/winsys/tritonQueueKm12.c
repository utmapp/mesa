/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D12 DDI command queues: create, execute and the tile-mapping entries
 * forward to the inner device's queue; fences are the runtime's (kernel
 * monitored fences) and have no host object.  Each queue is a hardware
 * queue of the scheduler, and each batch a submission to it, which orders
 * the batch against the application's fences (t12HwQueueSubmit).
 */

#include "tritonDevice12.h"
#include "tritonDdiMacros.h"
#include "tritonConvert12.h"
#include "triton_log.h"

#include "npt_common.h"
#include "tritonNeptuneKm.h"


VOID APIENTRY t12DestroyCommandQueue(D3D12DDI_HDEVICE hDevice,
                                     D3D12DDI_HCOMMANDQUEUE hQueue);

/* The device has made a texture two queues may use at once: from now on
 * its batches run one at a time through the serial host queue
 * (npt_d3d12_queue_gate_submit), made here, at the first such texture,
 * rather than for every device.  Without it the batches stay parallel. */
void
triton12SerialBatchesOn(PTRITON12_DEVICE p)
{
    if (!p->km.QueueLockInit || ReadAcquire((volatile LONG *)&p->km.SerialBatches))
        return;
    EnterCriticalSection(&p->km.QueueLock);
    if (!p->km.SerialBatches) {
        if (!p->km.pSerialQueue) {
            D3D12_COMMAND_QUEUE_DESC desc;
            memset(&desc, 0, sizeof(desc));
            desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            if (SUCCEEDED(ID3D12Device14_CreateCommandQueue(
                    p->core.pDev, &desc, &IID_ID3D12CommandQueue,
                    (void **)&p->km.pSerialQueue)))
                npt_d3d12_queue_roundtrip(p->km.pSerialQueue);
            else
                p->km.pSerialQueue = NULL;
        }
        /* The queue is published before the flag which sends batches to it. */
        if (p->km.pSerialQueue)
            InterlockedExchange((volatile LONG *)&p->km.SerialBatches, TRUE);
        else
            TR_LOG("12.SerialBatches: serial queue create FAILED; batches "
                   "stay parallel");
    }
    LeaveCriticalSection(&p->km.QueueLock);
}

static HRESULT
t12CreateCommandQueueWithPriority(D3D12DDI_HDEVICE hDevice,
                                  const D3D12DDIARG_CREATECOMMANDQUEUE_0001 *pArgs,
                                  D3D12_COMMAND_QUEUE_PRIORITY priority)
{
    PTRITON12_DEVICE p = triton12Device(hDevice);
    PTRITON12_QUEUE q = (PTRITON12_QUEUE)pArgs->hDrvCommandQueue.pDrvPrivate;
    memset(q, 0, sizeof(*q));
    q->core.pDev = p;

    D3D12_COMMAND_QUEUE_DESC desc;
    memset(&desc, 0, sizeof(desc));
    CONVERT_DISPATCH(COMMAND_LIST_TYPE, D3D12DDI, D3D12, &pArgs->QueueFlags, &desc.Type);
    desc.Priority = priority;
    HRESULT hr = ID3D12Device14_CreateCommandQueue(
        p->core.pDev, &desc, &IID_ID3D12CommandQueue, (void **)&q->core.pQueue);
    TR_LOG_HR(hr, "12.CreateCommandQueue: flags=0x%x priority=%d -> 0x%08lx",
           (unsigned)pArgs->QueueFlags, (int)priority, (unsigned long)hr);
    if (FAILED(hr))
        return hr;

    /* Per-queue kernel context: the runtime binds the context to
     * hRTCommandQueue and runs its kernel fence ops against it. */
    q->core.hRTCommandQueue = pArgs->hRTCommandQueue;

    /* The queue's gate ring (see GateRings in winsys/tritonDevice12.h): the
     * one fewest queues use.  A gate carries its own arm, so queues may
     * share one, but a ring's fences retire in order, so a long batch holds
     * up its ring's other queues.  A device whose host had no rings to set
     * aside can have no queue: nothing would order its batches. */
    if (!p->km.GateRings || !p->km.QueueLockInit) {
        TR_LOG("12.CreateCommandQueue: the device has no gate ring");
        t12DestroyCommandQueue(hDevice, pArgs->hDrvCommandQueue);
        return E_FAIL;
    }
    EnterCriticalSection(&p->km.QueueLock);
    UINT best = 0;
    for (UINT i = 1; i < p->km.GateRings && i < TRITON12_MAX_GATE_RINGS; i++)
        if (p->km.GateRingUsers[i] < p->km.GateRingUsers[best])
            best = i;
    p->km.GateRingUsers[best]++;
    q->km.GateRingPlus1 = best + 1;
    LeaveCriticalSection(&p->km.QueueLock);

    /* A context of the hardware node and its hardware queue, both on the
     * runtime's command queue, which is what the runtime has them made on.
     * Without the GPU timeout, as every hardware queue here: the scheduler
     * would take one long submission for a hung node.  A refusal of either
     * fails the create: the runtime's out-of-memory and removal reach the
     * application. */
    struct wddm_exec_context_virtual ctx;
    NTSTATUS status = wddm_create_context_virtual_on(
        p->km.Km.pWddm, (uintptr_t)pArgs->hRTCommandQueue.handle,
        p->km.pAdapter->Info.hw_node, true, &ctx);
    TR_LOG("12.CreateCommandQueue: context -> 0x%08lx hCtx=%p",
           (unsigned long)status, (HANDLE)ctx.d3d);
    if (NT_SUCCESS(status)) {
        q->km.hKMContext = (HANDLE)ctx.d3d;
        status = wddm_create_hw_queue_on(
            p->km.Km.pWddm, (uintptr_t)pArgs->hRTCommandQueue.handle, &ctx,
            true, &q->km.HwQueue.hw);
        TR_LOG("12.CreateCommandQueue: hardware queue -> 0x%08lx hQueue=%p",
               (unsigned long)status, (HANDLE)q->km.HwQueue.hw.d3d);
        if (NT_SUCCESS(status))
            q->km.HasHwQueue = TRUE;
    }
    if (!NT_SUCCESS(status)) {
        /* Releases the queue, its context and its gate ring. */
        t12DestroyCommandQueue(hDevice, pArgs->hDrvCommandQueue);
        return status == STATUS_NO_MEMORY ? E_OUTOFMEMORY
             : status == STATUS_DEVICE_REMOVED ? DXGI_ERROR_DEVICE_REMOVED
             : E_FAIL;
    }

    hr = ID3D12Device14_CreateFence(p->core.pDev, 0, D3D12_FENCE_FLAG_NONE,
                                  &IID_ID3D12Fence,
                                  (void **)&q->km.pStartFence);
    if (FAILED(hr)) {
        TR_LOG("12.CreateCommandQueue: start-fence create FAILED 0x%08lx",
               (unsigned long)hr);
        t12DestroyCommandQueue(hDevice, pArgs->hDrvCommandQueue);
        return hr;
    }

    /* Per-queue drain fence, which the host answers a submission behind
     * (see t12HwQueueSubmit).  A queue whose batches can't be gated would
     * complete every app fence at CPU speed -- fail the create loudly
     * instead. */
    hr = ID3D12Device14_CreateFence(p->core.pDev, 0, D3D12_FENCE_FLAG_NONE,
                                  &IID_ID3D12Fence, (void **)&q->km.pDrainFence);
    if (FAILED(hr)) {
        TR_LOG("12.CreateCommandQueue: drain-fence create FAILED 0x%08lx",
               (unsigned long)hr);
        t12DestroyCommandQueue(hDevice, pArgs->hDrvCommandQueue);
        return hr;
    }
    q->km.DrainValue = 0;
    /* The payload of a submission names its fences and does not travel on
     * their ring: the host must have them before the first one. */
    npt_d3d12_fence_roundtrip(q->km.pDrainFence);
    npt_d3d12_fence_roundtrip(q->km.pStartFence);

    /* Join the device's queues, which a release settles
     * (triton12SettleUngated). */
    EnterCriticalSection(&p->km.QueueLock);
    q->km.pNextQueue = p->km.pAllQueues;
    q->km.Serial = ++p->km.LastQueueSerial;
    p->km.pAllQueues = (struct TRITON12_QUEUE *)q;
    LeaveCriticalSection(&p->km.QueueLock);
    return S_OK;
}

/*
 * Keeping the host's objects until its queue is done with them.
 *
 * A host queue runs its lists after ExecuteCommandLists has returned, and a
 * back end may record them into its own commands later still.  What keeps a
 * resource, an allocator or a list alive until then is the application: it
 * waits for a fence behind the batch before it releases them, and the
 * scheduler completes that fence when the host has answered the batch's
 * submission.
 *
 * That holds while the scheduler orders the queue.  When a device is closed
 * or lost, dxgkrnl gives the progress fence of each of its hardware queues
 * its last value (UINT64_MAX): every wait behind a submission ends at once,
 * and the runtime goes on to destroy the device's objects while the host
 * may still have the last batch ahead of it.  Released then, they are gone
 * under the host's queue.
 *
 * So before such an object is released, the queues the scheduler orders no
 * more are waited for here: first the start fence of every one of them is
 * signalled, in case the scheduler never let a last batch begin (one
 * queue's batch may wait for another's), then each drain fence is waited
 * for at the last value it was given (t12WaitHostDrain).  A value which has
 * been waited for is not waited for again; a queue the scheduler still
 * orders costs one read of its progress fence.
 */
static const struct wddm_virtgpu_hw_queue *
t12QueueSchedulerQueue(const TRITON12_QUEUE *q)
{
    return q->km.HasHwQueue ? &q->km.HwQueue : NULL;
}

/* How long the host is waited for, over all the queues one release waits
 * for: the time the host itself gives a batch which does not finish (the
 * gate's 30 s).  A host which runs out of it once is stuck, and the device
 * does not wait for it again (HostDrainGaveUp): a host which is alive and
 * stuck must not keep a process from closing. */
#define T12_HOST_DRAIN_MS 30000

/* Waits until the host's fence has the value: the host has run what the
 * queue was given.  Ends as well when the device is lost, and at the
 * deadline (a GetTickCount64 time). */
static void
t12WaitHostDrain(PTRITON12_DEVICE p, ID3D12Fence *pDrain, UINT64 Value,
                 ULONGLONG Deadline)
{
    for (UINT spins = 0;; ++spins) {
        if (ID3D12Fence_GetCompletedValue(pDrain) >= Value ||
            npt_device_lost(p->km.pNptDevice) ||
            ReadAcquire(&p->km.HostDrainGaveUp))
            return;
        if (GetTickCount64() >= Deadline) {
            if (!InterlockedExchange(&p->km.HostDrainGaveUp, 1))
                npt_log("d3d12: the host did not finish a closed queue's last "
                        "batch (value %llu) in 30 s; its objects are released "
                        "anyway, and the device waits for the host no more",
                        (unsigned long long)Value);
            return;
        }
        if (spins < 64)
            SwitchToThread();
        else
            Sleep(1);
    }
}

void
triton12SettleUngated(TRITON12_DEVICE_CORE *pCore)
{
    PTRITON12_DEVICE p = (PTRITON12_DEVICE)pCore;
    if (!p || !p->km.QueueLockInit)
        return;
    const ULONGLONG deadline = GetTickCount64() + T12_HOST_DRAIN_MS;
    struct {
        PTRITON12_QUEUE q;
        UINT64 serial, value, startValue;
        ID3D12Fence *drain, *start;
    } w[TRITON12_MAX_QUEUES];
    for (;;) {
        UINT n = 0;
        EnterCriticalSection(&p->km.QueueLock);
        for (PTRITON12_QUEUE q = (PTRITON12_QUEUE)p->km.pAllQueues;
             q && n < ARRAYSIZE(w); q = (PTRITON12_QUEUE)q->km.pNextQueue) {
            /* What the host was given: a value whose Signal never reached
             * it would not come. */
            const UINT64 visible = t12Load64(&q->km.DrainVisible);
            const struct wddm_virtgpu_hw_queue *hq = t12QueueSchedulerQueue(q);
            if (!hq || !hq->hw.progress_fence.value_map || !q->km.pDrainFence ||
                *hq->hw.progress_fence.value_map != UINT64_MAX ||
                q->km.SettledValue >= visible)
                continue;
            w[n].q = q;
            w[n].serial = q->km.Serial;
            w[n].value = visible;
            w[n].drain = q->km.pDrainFence;
            ID3D12Fence_AddRef(w[n].drain);
            w[n].start = NULL;
            if (q->km.pStartFence && q->km.StartValue) {
                w[n].start = q->km.pStartFence;
                w[n].startValue = q->km.StartValue;
                ID3D12Fence_AddRef(w[n].start);
            }
            ++n;
        }
        LeaveCriticalSection(&p->km.QueueLock);
        if (!n)
            return;
        for (UINT i = 0; i < n; ++i) {
            if (w[i].start) {
                ID3D12Fence_Signal(w[i].start, w[i].startValue);
                ID3D12Fence_Release(w[i].start);
            }
        }
        for (UINT i = 0; i < n; ++i)
            t12WaitHostDrain(p, w[i].drain, w[i].value, deadline);
        /* The waits count once they have ended (a thread which comes by
         * during them waits too), for the queues which are still the ones
         * waited for. */
        EnterCriticalSection(&p->km.QueueLock);
        for (PTRITON12_QUEUE q = (PTRITON12_QUEUE)p->km.pAllQueues; q;
             q = (PTRITON12_QUEUE)q->km.pNextQueue) {
            for (UINT i = 0; i < n; ++i) {
                if (w[i].q == q && w[i].serial == q->km.Serial &&
                    q->km.SettledValue < w[i].value)
                    q->km.SettledValue = w[i].value;
            }
        }
        LeaveCriticalSection(&p->km.QueueLock);
        for (UINT i = 0; i < n; ++i)
            ID3D12Fence_Release(w[i].drain);
    }
}

VOID APIENTRY
t12DestroyCommandQueue(D3D12DDI_HDEVICE hDevice, D3D12DDI_HCOMMANDQUEUE hQueue)
{
    PTRITON12_DEVICE p = triton12Device(hDevice);
    PTRITON12_QUEUE q = (PTRITON12_QUEUE)hQueue.pDrvPrivate;

    /* The queues the scheduler orders no more, this one among them, all
     * start before any is waited for: the last batch of this queue may wait
     * for one of another queue which the device is closing too. */
    triton12SettleUngated(&p->core);

    /* Leave the device's queues before anything is released: a settle on
     * another thread walks them and touches pDrainFence. */
    if (p->km.QueueLockInit) {
        EnterCriticalSection(&p->km.QueueLock);
        for (struct TRITON12_QUEUE **pp = &p->km.pAllQueues; *pp;
             pp = &((PTRITON12_QUEUE)*pp)->km.pNextQueue) {
            if (*pp == (struct TRITON12_QUEUE *)q) {
                *pp = q->km.pNextQueue;
                break;
            }
        }
        q->km.pNextQueue = NULL;
        LeaveCriticalSection(&p->km.QueueLock);
    }

    if (q->km.hKMContext) {
        struct wddm_exec_context_virtual ctx = {
            .d3d = (uintptr_t)q->km.hKMContext,
        };
        wddm_destroy_context_virtual_on(
            p->km.Km.pWddm, (uintptr_t)q->core.hRTCommandQueue.handle, &ctx);
        q->km.hKMContext = NULL;
    }
    /* The hardware queue is the runtime's to destroy: it made it for its
     * command queue, and says so when the driver does it ("Device
     * DestroyHwQueueCB called with command queue context/HwQueue").  Lists
     * whose submission the scheduler still held (behind a wait which never
     * came true) went with the context: let them go on the host rather
     * than leave its queue waiting for a start which will not come. */
    if (q->km.HasHwQueue && q->km.pStartFence && q->km.StartValue)
        ID3D12Fence_Signal(q->km.pStartFence, q->km.StartValue);
    /* Nothing orders this queue after this, and what its last batch names
     * is released next: the host finishes the batch first (see
     * triton12SettleUngated).  Out of the device's queues, so no settle sees
     * it. */
    const UINT64 visible = t12Load64(&q->km.DrainVisible);
    if (q->km.pDrainFence && visible && q->km.SettledValue < visible) {
        t12WaitHostDrain(p, q->km.pDrainFence, visible,
                         GetTickCount64() + T12_HOST_DRAIN_MS);
        q->km.SettledValue = visible;
    }
    q->km.HasHwQueue = FALSE;
    if (q->km.GateRingPlus1 && p->km.QueueLockInit) {
        EnterCriticalSection(&p->km.QueueLock);
        p->km.GateRingUsers[q->km.GateRingPlus1 - 1]--;
        LeaveCriticalSection(&p->km.QueueLock);
    }
    q->km.GateRingPlus1 = 0;
    if (q->km.pCopyList) {
        ID3D12GraphicsCommandList10_Release(q->km.pCopyList);
        q->km.pCopyList = NULL;
    }
    for (UINT ci = 0; ci < TRITON12_COPY_ALLOCS; ci++) {
        if (q->km.pCopyAlloc[ci]) {
            ID3D12CommandAllocator_Release(q->km.pCopyAlloc[ci]);
            q->km.pCopyAlloc[ci] = NULL;
        }
    }
    if (q->km.pDrainFence) {
        ID3D12Fence_Release(q->km.pDrainFence);
        q->km.pDrainFence = NULL;
    }
    if (q->km.pStartFence) {
        ID3D12Fence_Release(q->km.pStartFence);
        q->km.pStartFence = NULL;
    }
    if (q->km.OrderFence.handle) {
        wddm_destroy_sync(p->km.Km.pWddm, &q->km.OrderFence);
        q->km.OrderFence.handle = 0;
    }
    if (q->core.pQueue) {
        ID3D12CommandQueue_Release(q->core.pQueue);
        q->core.pQueue = NULL;
    }
}

/* ---------- queue table (D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001) ---------- */

/* A batch which could not be submitted is neither ordered nor held back for
 * what the runtime queues behind it: the host or the kernel device is gone,
 * or the kernel refused the submission.  The device is lost and the runtime
 * told. */
static void
t12BatchNotSubmitted(PTRITON12_QUEUE q)
{
    PTRITON12_DEVICE p = q->core.pDev;
    npt_log("d3d12: a batch of queue %llu was not submitted, or not ordered "
            "with a present; the device is lost",
            (unsigned long long)q->km.Serial);
    npt_device_set_lost(p->km.pNptDevice);
    triton12ReportLost(p);
}

/* A submission to one of a queue's hardware queues which names the surfaces
 * its work wrote, so that the kernel shows them behind it.  One the kernel
 * refuses fails the batch, and the device is lost (t12BatchNotSubmitted), as
 * a refused submission loses a Venus device. */
static NTSTATUS
t12SubmitHwNamed(PTRITON12_QUEUE q, struct wddm_virtgpu_hw_queue *hwq,
                 uint32_t ring_idx, const void *cmd, size_t size,
                 const D3DKMT_HANDLE *primaries, UINT count, uint64_t *id)
{
    struct wddm_device *wddm = q->core.pDev->km.Km.pWddm;
    const NTSTATUS status = wddm_virtgpu_submit_hw(wddm, hwq, true,
                                                   (uint8_t)ring_idx, cmd, size,
                                                   primaries, count, id);
    if (!NT_SUCCESS(status))
        npt_log("d3d12: the kernel refused a submission of queue %llu which "
                "named %u written surface(s) (0x%08lx)",
                (unsigned long long)q->km.Serial, count, (unsigned long)status);
    return status;
}

/*
 * A command queue as a hardware queue of the scheduler, and a batch as a
 * submission to it -- what a Vulkan queue submit is for Venus.
 *
 * dxgkrnl puts the submission behind what the runtime queued before it on
 * the same hardware queue (the waits and signals of the app's fences,
 * presents) and hands it to the KMD when its turn has come.  Its payload
 * then signals startValue on the queue's start fence, which the host queue
 * was told to wait for ahead of the lists (startValue 0: no lists, the gate
 * alone).  The host answers the submission when the drain fence has the
 * value signalled behind the lists, and what the runtime queued after it
 * runs then.
 *
 * So both ends of a batch follow the scheduler.  The end: a fence the app
 * signals behind the batch completes when the GPU is done with it, not when
 * the CPU has sent it.  The start: a queue told to wait for a fence of
 * another one does not run its lists early, whichever of the two calls came
 * first.  Queues with no wait between them are not tied to each other,
 * unless the device has a texture made for simultaneous access: then its
 * batches run one at a time, in the order the scheduler lets them through
 * (npt_d3d12_queue_gate_submit).
 *
 * The lists themselves still travel on the ring, at once: only their start
 * waits, on the host.  A queue whose wait never ends keeps its lists parked
 * there, as it would keep them in the kernel on a GPU of its own.
 */
struct t12_hwq_submit {
    PTRITON12_QUEUE q;
    const D3DKMT_HANDLE *primaries;
    UINT primary_count;
    uint64_t id;
};

static bool
t12HwQueueSubmitCb(void *data, uint32_t ring_idx, const void *cmd, size_t size)
{
    struct t12_hwq_submit *g = (struct t12_hwq_submit *)data;
    return NT_SUCCESS(t12SubmitHwNamed(g->q, &g->q->km.HwQueue, ring_idx, cmd,
                                       size, g->primaries, g->primary_count,
                                       &g->id));
}

/* Has the hardware queue finish what it was given before it goes on.
 * Under SubmitLock.  FALSE when the kernel refused it: without the order a
 * present shows an unfinished frame, so the caller loses the device, as for
 * a batch that was not submitted. */
static BOOL
t12HwQueueOrder(PTRITON12_QUEUE q)
{
    struct wddm_device *wddm = q->core.pDev->km.Km.pWddm;
    NTSTATUS status = 0;
    if (!q->km.OrderFence.handle)
        status = wddm_create_sync(wddm, 0, false, &q->km.OrderFence);
    if (NT_SUCCESS(status)) {
        const uint64_t value = ++q->km.OrderValue;
        status = wddm_submit_signal_syncs_to_hw_queue(
            wddm, &q->km.HwQueue.hw, 1, &q->km.OrderFence.handle, &value,
            false, false);
        if (NT_SUCCESS(status))
            status = wddm_submit_wait_syncs_to_hw_queue(
                wddm, &q->km.HwQueue.hw, 1, &q->km.OrderFence.handle, &value);
    }
    if (!NT_SUCCESS(status))
        npt_log("d3d12: a blt present of queue %llu is not ordered (0x%08lx)",
                (unsigned long long)q->km.Serial, (unsigned long)status);
    return NT_SUCCESS(status);
}

/* Behind the last batch before a blt.  Under SubmitLock. */
static BOOL
t12HwQueueOrderBlt(PTRITON12_QUEUE q)
{
    const DWORD thread = GetCurrentThreadId();
    UINT i = 0;
    while (i < q->km.BltThreadCount && i < ARRAYSIZE(q->km.BltThreads) &&
           q->km.BltThreads[i] != thread)
        i++;
    if (i == q->km.BltThreadCount) {
        if (i < ARRAYSIZE(q->km.BltThreads))
            q->km.BltThreads[i] = thread;
        q->km.BltThreadCount++;
    }
    return t12HwQueueOrder(q);
}

/* Before a batch.  Under SubmitLock. */
static BOOL
t12HwQueueOrderAfterBlt(PTRITON12_QUEUE q)
{
    const UINT n = q->km.BltThreadCount;
    if (!n)
        return TRUE;
    if (n <= ARRAYSIZE(q->km.BltThreads)) {
        const DWORD thread = GetCurrentThreadId();
        for (UINT i = 0; i < n; i++) {
            if (q->km.BltThreads[i] == thread) {
                q->km.BltThreads[i] = q->km.BltThreads[n - 1];
                q->km.BltThreadCount--;
                break;
            }
        }
    }
    return t12HwQueueOrder(q);
}

BOOL
triton12QueueBltFollows(PTRITON12_QUEUE q, PTRITON12_LIST pList)
{
    if (pList) {
        pList->BltFollows = TRUE;
        return TRUE;
    }
    AcquireSRWLockExclusive(&q->km.SubmitLock);
    const BOOL ok = t12HwQueueOrderBlt(q);
    ReleaseSRWLockExclusive(&q->km.SubmitLock);
    return ok;
}

/* Under SubmitLock.  *pDrain (optional): the drain value the batch ends
 * with, set only when the batch was submitted.  pPrimaries: the allocations of the surfaces the batch wrote which
 * the kernel can show. */
static BOOL
t12HwQueueSubmit(PTRITON12_QUEUE q, UINT64 startValue, UINT64 *pDrain,
                 const D3DKMT_HANDLE *pPrimaries, UINT cPrimaries)
{
    UINT64 v = 0;
    const BOOL ordered = t12HwQueueOrderAfterBlt(q);
    HRESULT hr = t12DrainSignal(q, &v);
    if (!ordered)
        hr = E_FAIL;
    struct t12_hwq_submit sub = { .q = q, .primaries = pPrimaries,
                                  .primary_count = cPrimaries };
    if (SUCCEEDED(hr) &&
        npt_d3d12_queue_gate_submit(q->km.GateRingPlus1 - 1,
                                    ReadAcquire((volatile LONG *)&q->core.pDev->km.SerialBatches)
                                        ? q->core.pDev->km.pSerialQueue : NULL,
                                    startValue ? q->km.pStartFence : NULL,
                                    startValue, q->km.pDrainFence, v,
                                    t12HwQueueSubmitCb, &sub)) {
        TR_LOG_HOT("12.HwQueueSubmit: start=%llu drain=%llu id=%llu named=%u",
                   (unsigned long long)startValue, (unsigned long long)v,
                   (unsigned long long)sub.id, cPrimaries);
        if (pDrain)
            *pDrain = v;
        return TRUE;
    }
    static LONG fail;
    if (fail < 8) { InterlockedIncrement(&fail);
        TR_LOG("12.HwQueueSubmit: FAILED hr=0x%08lx start=%llu drain=%llu -- "
               "this batch is neither ordered nor gated", (unsigned long)hr,
               (unsigned long long)startValue, (unsigned long long)v); }
    /* The lists must not wait for a signal which will not come.  It also
     * lets the earlier batches of this queue which the scheduler still
     * holds start (the wait is for >=), but the drain Signal and the
     * submission fail only once the device is lost. */
    if (startValue)
        ID3D12Fence_Signal(q->km.pStartFence, startValue);
    return FALSE;
}

/* What a hardware queue's host queue gets outside ExecuteCommandLists (a
 * present's companion copy, tile mappings) is a batch of its own: it waits
 * for its start fence like the lists do, so it starts in the scheduler's
 * order, behind the application's waits.  Begin takes SubmitLock, End
 * submits the batch, releases the lock and returns its drain value (0 when
 * the submission failed). */
UINT64
triton12HwQueueBatchBegin(PTRITON12_QUEUE q)
{
    AcquireSRWLockExclusive(&q->km.SubmitLock);
    const UINT64 start = ++q->km.StartValue;
    ID3D12CommandQueue_Wait(q->core.pQueue, q->km.pStartFence, start);
    return start;
}

UINT64
triton12HwQueueBatchEnd(PTRITON12_QUEUE q, UINT64 start,
                        const D3DKMT_HANDLE *pPrimaries, UINT cPrimaries)
{
    UINT64 drain = 0;
    const BOOL ok = t12HwQueueSubmit(q, start, &drain, pPrimaries, cPrimaries);
    ReleaseSRWLockExclusive(&q->km.SubmitLock);
    if (!ok)
        t12BatchNotSubmitted(q);
    return drain;
}

/* A submission of the queue with no lists, the gate alone: what the
 * runtime queues behind it (a flip present) runs when the host has run
 * everything the queue was given. */
BOOL
triton12QueueGate(PTRITON12_QUEUE q, const D3DKMT_HANDLE *pPrimaries,
                  UINT cPrimaries)
{
    AcquireSRWLockExclusive(&q->km.SubmitLock);
    const BOOL ok = t12HwQueueSubmit(q, 0, NULL, pPrimaries, cPrimaries);
    ReleaseSRWLockExclusive(&q->km.SubmitLock);
    return ok;
}

/* The allocation a submission names for a surface a list wrote: the one the
 * kernel shows, which is the surface's own unless it has a companion, and
 * then only the copy into that one writes it. */
static void
t12NameWritten(PTRITON12_LIST l, D3DKMT_HANDLE *handles, UINT *pCount)
{
    for (UINT i = 0; i < l->cWritten; ++i) {
        BOOL fill = FALSE;
        PTRITON12_RESOURCE r = (PTRITON12_RESOURCE)t12ListWrittenAt(l, i, &fill);
        if (!r || !r->km.hKMAllocation || r->km.ResidencyOnlyAlloc ||
            !r->km.pCompanion != !fill)
            continue;
        UINT j = 0;
        while (j < *pCount && handles[j] != r->km.hKMAllocation)
            ++j;
        if (j < *pCount)
            continue;
        if (*pCount == TRITON12_WRITTEN_MAX) {
            static LONG once;
            if (!InterlockedExchange(&once, 1))
                TR_LOG("12.ExecuteCommandLists: more than %u written "
                       "surfaces in a batch; the rest are not named",
                       TRITON12_WRITTEN_MAX);
            return;
        }
        handles[(*pCount)++] = r->km.hKMAllocation;
    }
}

VOID APIENTRY
t12ExecuteCommandLists(D3D12DDI_HCOMMANDQUEUE hQueue, UINT Count,
                       const D3D12DDI_HCOMMANDLIST *pCommandLists)
{
    PTRITON12_QUEUE q = (PTRITON12_QUEUE)hQueue.pDrvPrivate;
    if (!Count || !pCommandLists || triton12ReportLost(q->core.pDev))
        return;

    /* What goes on the wire and what goes to the scheduler, in one order. */
    UINT64 start = 0;
    AcquireSRWLockExclusive(&q->km.SubmitLock);

    /* Forwarded in stack-sized chunks: a heap allocation that could fail
     * would drop the whole batch. */
    ID3D12CommandList *lists[64];
    D3DKMT_HANDLE written[TRITON12_WRITTEN_MAX];
    UINT n = 0, total = 0, cWritten = 0;
    BOOL blt = FALSE;
    for (UINT i = 0; i < Count; i++) {
        PTRITON12_LIST l = (PTRITON12_LIST)pCommandLists[i].pDrvPrivate;
        if (l && l->BltFollows) {
            l->BltFollows = FALSE;
            blt = TRUE;
        }
        if (l && l->pList) {
            lists[n++] = (ID3D12CommandList *)l->pList;
            t12NameWritten(l, written, &cWritten);
        }
        if (n == ARRAYSIZE(lists) || (i + 1 == Count && n)) {
            if (!start) {
                start = ++q->km.StartValue;
                ID3D12CommandQueue_Wait(q->core.pQueue, q->km.pStartFence, start);
            }
            ID3D12CommandQueue_ExecuteCommandLists(q->core.pQueue, n, lists);
            total += n;
            n = 0;
        }
    }
    TR_LOG_HOT("12.ExecuteCommandLists: %u list(s)", total);
    BOOL ok = TRUE;
    if (total)
        ok = t12HwQueueSubmit(q, start, NULL, written, cWritten);
    if (blt)
        ok &= t12HwQueueOrderBlt(q);
    ReleaseSRWLockExclusive(&q->km.SubmitLock);
    if (!ok)
        t12BatchNotSubmitted(q);
}

/* pfnSignalFence and pfnWaitForFence.  The runtime signals and waits for an
 * application's fence with monitored-fence packets on the queue's kernel
 * context, behind the queue's submissions, and does not call these.  The
 * host has no fence to forward to, so a runtime which did call one would
 * order nothing it asked for: the device is lost rather than run with
 * cross-queue order silently broken.  The adapter mask, the one
 * out-parameter, is filled all the same. */
static void
t12FenceOperation(D3D12DDI_HCOMMANDQUEUE hQueue,
                  D3D12DDIARG_FENCE_OPERATION *pOp, volatile LONG *pOnce,
                  const char *what)
{
    PTRITON12_QUEUE q = (PTRITON12_QUEUE)hQueue.pDrvPrivate;
    /* Out: the adapters to broadcast the operation to, one node here. */
    if (pOp)
        pOp->PhysicalAdapterMask = 1;
    if (!InterlockedExchange(pOnce, 1))
        npt_log("d3d12: the runtime called %s (value %llu), which this "
                "driver does not implement; the device is lost", what,
                pOp ? (unsigned long long)pOp->Value : 0ull);
    if (!q || !q->core.pDev)
        return;
    npt_device_set_lost(q->core.pDev->km.pNptDevice);
    triton12ReportLost(q->core.pDev);
}

void APIENTRY
t12SignalFence(D3D12DDI_HCOMMANDQUEUE hQueue, D3D12DDIARG_FENCE_OPERATION *pOp)
{
    static LONG once;
    t12FenceOperation(hQueue, pOp, &once, "pfnSignalFence");
}

void APIENTRY
t12WaitForFence(D3D12DDI_HCOMMANDQUEUE hQueue, D3D12DDIARG_FENCE_OPERATION *pOp)
{
    static LONG once;
    t12FenceOperation(hQueue, pOp, &once, "pfnWaitForFence");
}

/* _0023 added QueueCreationFlags: GLOBAL_REALTIME_PRIORITY is only
 * requested for the queue types GetCaps(UMD_BASED_COMMAND_QUEUE_PRIORITY)
 * admitted, and becomes the host queue's priority. */
static D3D12_COMMAND_QUEUE_PRIORITY
t12QueueCreationPriority(D3D12DDI_COMMAND_QUEUE_CREATION_FLAGS flags)
{
    return (flags & D3D12DDI_COMMAND_QUEUE_CREATION_FLAG_GLOBAL_REALTIME_PRIORITY)
               ? D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME
               : D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
}

/* _0050 has the two queue handles outside the arg struct, and a
 * scheduling group, which HARDWARE_SCHEDULING_CAPS reports as never used
 * (ComputeQueuesPer3DQueue = 0), so it is always null. */
SIZE_T APIENTRY
t12CalcPrivateCommandQueueSize0050(D3D12DDI_HDEVICE hDevice,
                                   const D3D12DDIARG_CREATECOMMANDQUEUE_0050 *pArgs)
{
    (void)hDevice; (void)pArgs;
    return sizeof(TRITON12_QUEUE);
}

HRESULT APIENTRY
t12CreateCommandQueue0050(D3D12DDI_HDEVICE hDevice,
                          const D3D12DDIARG_CREATECOMMANDQUEUE_0050 *pArgs,
                          D3D12DDI_HCOMMANDQUEUE hDrvCommandQueue,
                          D3D12DDI_HRTCOMMANDQUEUE hRTCommandQueue)
{
    if (!pArgs)
        return E_INVALIDARG;
    D3D12DDIARG_CREATECOMMANDQUEUE_0001 a;
    memset(&a, 0, sizeof(a));
    a.hDrvCommandQueue = hDrvCommandQueue;
    a.hRTCommandQueue  = hRTCommandQueue;
    a.QueueFlags       = pArgs->QueueFlags;
    a.NodeMask         = pArgs->NodeMask;
    return t12CreateCommandQueueWithPriority(
        hDevice, &a, t12QueueCreationPriority(pArgs->QueueCreationFlags));
}

/* Tile mappings.  A reserved resource the host backs sparsely
 * (r->TiledHost, see tritonResourceKm12.c) gets UpdateTileMappings and
 * CopyTileMappings forwarded: the host maps sparse-heap tiles for the
 * named regions and unmapped tiles read zero.  A resource on the
 * committed-backing shim is fully backed at create, so for it these are
 * deliberate no-ops.
 *
 * The DDI structs are layout-identical to the API ones (the SDK's public
 * {X,Y,Z,Subresource} / {NumTiles,UseBox,Width,Height,Depth} PODs and a
 * UINT flag enum), so the arrays pass through by cast. */
C_ASSERT(sizeof(D3D12DDI_TILED_RESOURCE_COORDINATE) == sizeof(D3D12_TILED_RESOURCE_COORDINATE));
C_ASSERT(sizeof(D3D12DDI_TILE_REGION_SIZE) == sizeof(D3D12_TILE_REGION_SIZE));
C_ASSERT(sizeof(D3D12DDI_TILE_RANGE_FLAGS) == sizeof(D3D12_TILE_RANGE_FLAGS));

/* The host applies a mapping when it decodes it from the device's one
 * ring, so whatever any queue sends after it is behind it there: work of
 * another queue reaches the ring with an ExecuteCommandLists, which first
 * publishes what every thread has staged
 * (npt_overrides_d3d12_queue.c). */

VOID APIENTRY
t12UpdateTileMappings(D3D12DDI_HCOMMANDQUEUE hQueue, D3D12DDI_HRESOURCE hRes,
                      UINT NumRegions,
                      const D3D12DDI_TILED_RESOURCE_COORDINATE *pCoords,
                      const D3D12DDI_TILE_REGION_SIZE *pSizes,
                      D3D12DDI_HHEAP hPool, UINT NumRanges,
                      const D3D12DDI_TILE_RANGE_FLAGS *pRangeFlags,
                      const UINT *pHeapStartOffsets,
                      const UINT *pRangeTileCounts,
                      D3D12DDI_TILE_MAPPING_FLAGS Flags)
{
    PTRITON12_RESOURCE r = (PTRITON12_RESOURCE)hRes.pDrvPrivate;
    PTRITON12_HEAP h = (PTRITON12_HEAP)hPool.pDrvPrivate;
    PTRITON12_QUEUE q = (PTRITON12_QUEUE)hQueue.pDrvPrivate;
    if (h && !h->core.pHeap && NumRanges) {
        /* The pool fell back to a committed resource: there is no host
         * heap to map into, and NULL with ranges is invalid on the host. */
        static LONG onceH;
        if (!InterlockedExchange(&onceH, 1))
            TR_LOG("12.UpdateTileMappings: the tile pool has no host heap; "
                   "mapping dropped");
        return;
    }
    if (r && r->core.TiledHost && r->core.pResource && q && q->core.pQueue) {
        static LONG onceF;
        if (!InterlockedExchange(&onceF, 1))
            TR_LOG("12.UpdateTileMappings: forwarding to the host (sparse "
                   "backing; regions=%u ranges=%u)", NumRegions, NumRanges);
        const UINT64 start = triton12HwQueueBatchBegin(q);
        ID3D12CommandQueue_UpdateTileMappings(
            q->core.pQueue, r->core.pResource, NumRegions,
            (const D3D12_TILED_RESOURCE_COORDINATE *)pCoords,
            (const D3D12_TILE_REGION_SIZE *)pSizes,
            h ? h->core.pHeap : NULL, NumRanges,
            (const D3D12_TILE_RANGE_FLAGS *)pRangeFlags,
            pHeapStartOffsets, pRangeTileCounts,
            (D3D12_TILE_MAPPING_FLAGS)Flags);
        triton12HwQueueBatchEnd(q, start, NULL, 0);
        return;
    }
    static LONG once;
    if (!InterlockedExchange(&once, 1))
        TR_LOG("12.UpdateTileMappings: no-op (committed-backing shim; "
               "regions=%u ranges=%u)", NumRegions, NumRanges);
}

VOID APIENTRY
t12CopyTileMappings(D3D12DDI_HCOMMANDQUEUE hQueue, D3D12DDI_HRESOURCE hDst,
                    const D3D12DDI_TILED_RESOURCE_COORDINATE *pDstCoord,
                    D3D12DDI_HRESOURCE hSrc,
                    const D3D12DDI_TILED_RESOURCE_COORDINATE *pSrcCoord,
                    const D3D12DDI_TILE_REGION_SIZE *pSize,
                    D3D12DDI_TILE_MAPPING_FLAGS Flags)
{
    PTRITON12_RESOURCE d = (PTRITON12_RESOURCE)hDst.pDrvPrivate;
    PTRITON12_RESOURCE s = (PTRITON12_RESOURCE)hSrc.pDrvPrivate;
    PTRITON12_QUEUE q = (PTRITON12_QUEUE)hQueue.pDrvPrivate;
    if (d && d->core.TiledHost && s && s->core.TiledHost && q && q->core.pQueue) {
        static LONG onceF;
        if (!InterlockedExchange(&onceF, 1))
            TR_LOG("12.CopyTileMappings: forwarding to the host (sparse backing)");
        const UINT64 start = triton12HwQueueBatchBegin(q);
        ID3D12CommandQueue_CopyTileMappings(
            q->core.pQueue, d->core.pResource,
            (const D3D12_TILED_RESOURCE_COORDINATE *)pDstCoord, s->core.pResource,
            (const D3D12_TILED_RESOURCE_COORDINATE *)pSrcCoord,
            (const D3D12_TILE_REGION_SIZE *)pSize,
            (D3D12_TILE_MAPPING_FLAGS)Flags);
        triton12HwQueueBatchEnd(q, start, NULL, 0);
        return;
    }
    static LONG once;
    if (!InterlockedExchange(&once, 1))
        TR_LOG("12.CopyTileMappings: no-op (committed-backing shim)");
}

