/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D12 DDI command queues: create, execute and the tile-mapping entries
 * forward to the inner device's queue; fences are the runtime's (kernel
 * monitored fences) and have no host object.  Ordering against the app's
 * fences comes from the monitored-fence gate below.
 */

#include "tritonDevice12.h"
#include "tritonDdiMacros.h"
#include "tritonConvert12.h"
#include "triton_log.h"

#include "npt_common.h"
#include "npt_wddm_node.h"
#include "tritonNeptuneKm.h"


VOID APIENTRY t12DestroyCommandQueue(D3D12DDI_HDEVICE hDevice,
                                            D3D12DDI_HCOMMANDQUEUE hQueue);

SIZE_T APIENTRY
t12CalcPrivateCommandQueueSize(D3D12DDI_HDEVICE hDevice,
                               const D3D12DDIARG_CREATECOMMANDQUEUE_0001 *pArgs)
{
    (void)hDevice; (void)pArgs;
    return sizeof(TRITON12_QUEUE);
}

HRESULT APIENTRY
t12CreateCommandQueue(D3D12DDI_HDEVICE hDevice,
                      const D3D12DDIARG_CREATECOMMANDQUEUE_0001 *pArgs);

/* Whether command queues are hardware queues: the runtime must be at
 * DDI 0050, which has pfnCreateHwQueueCb, and the device have event rings
 * to set aside for submissions which carry their gate (once, before its
 * first queue). */
static BOOL
t12HwQueueEnabled(PTRITON12_DEVICE p)
{
    if (!p->core.pUMCallbacks50)
        return FALSE;
    /* Once per device; CreateCommandQueue is free-threaded. */
    if (!p->km.QueueLockInit)
        return FALSE;
    EnterCriticalSection(&p->km.QueueLock);
    if (!p->km.HwQueueRings) {
        /* The rings for gates were set aside at CreateDevice. */
        p->km.HwQueueRings = p->km.GateRings ? 1 : -1;
    }
    const BOOL enabled = p->km.HwQueueRings > 0;
    LeaveCriticalSection(&p->km.QueueLock);
    return enabled;
}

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
     * hRTCommandQueue and runs its kernel fence ops against it.  The
     * KMD accepts a zero-private-data DX12 virtual context (kmprobe). */
    q->core.hRTCommandQueue = pArgs->hRTCommandQueue;

    /* A gate ring (see GateRings in winsys/tritonDevice12.h), before the mode of the
     * queue is chosen: the one fewest queues use.  A gate carries its own
     * arm, so queues may share one, but a ring's fences retire in order, so
     * a long batch holds up its ring's other queues. */
    if (p->km.GateRings && p->km.QueueLockInit) {
        EnterCriticalSection(&p->km.QueueLock);
        UINT best = 0;
        for (UINT i = 1; i < p->km.GateRings && i < TRITON12_MAX_GATE_RINGS; i++)
            if (p->km.GateRingUsers[i] < p->km.GateRingUsers[best])
                best = i;
        p->km.GateRingUsers[best]++;
        q->km.GateRingPlus1 = best + 1;
        LeaveCriticalSection(&p->km.QueueLock);
    }

    /* A context of the hardware node, for a hardware queue.  Else, and
     * when the runtime gives no hardware queue, a virtual one: the queue
     * submits nothing to the kernel on it, the runtime's fence signals
     * and presents are all it carries, behind the waits of the gate. */
    BOOL hwq = q->km.GateRingPlus1 && t12HwQueueEnabled(p);
    for (;;) {
        /* On the runtime's command queue, which is what the runtime has
         * the context and the hardware queue made on. */
        struct wddm_exec_context_virtual ctx;
        NTSTATUS status = wddm_create_context_virtual_on(
            p->km.Km.pWddm, (uintptr_t)pArgs->hRTCommandQueue.handle,
            hwq ? p->km.Km.HwNode : NPT_WDDM_VIRTUAL_NODE, hwq, &ctx);
        TR_LOG("12.CreateCommandQueue: context (%s) -> 0x%08lx hCtx=%p",
               hwq ? "hw" : "virtual", (unsigned long)status, (HANDLE)ctx.d3d);
        if (!NT_SUCCESS(status)) {
            if (hwq) {
                hwq = FALSE;
                continue;
            }
            /* Releases the queue and gives the gate ring back.  The
             * runtime's out-of-memory and removal reach the application. */
            t12DestroyCommandQueue(hDevice, pArgs->hDrvCommandQueue);
            return status == STATUS_NO_MEMORY ? E_OUTOFMEMORY
                 : status == STATUS_DEVICE_REMOVED ? DXGI_ERROR_DEVICE_REMOVED
                 : E_FAIL;
        }
        q->km.hKMContext = (HANDLE)ctx.d3d;
        if (!hwq)
            break;

        /* Without the GPU timeout, as every hardware queue here: the
         * scheduler would take one long submission for a hung node. */
        status = wddm_create_hw_queue_on(
            p->km.Km.pWddm, (uintptr_t)pArgs->hRTCommandQueue.handle, &ctx,
            true, &q->km.HwQueue.hw);
        TR_LOG("12.CreateCommandQueue: hardware queue -> 0x%08lx hQueue=%p",
               (unsigned long)status, (HANDLE)q->km.HwQueue.hw.d3d);
        if (!NT_SUCCESS(status)) {
            /* The queue of the gate's own instead: its context goes. */
            wddm_destroy_context_virtual_on(
                p->km.Km.pWddm, (uintptr_t)pArgs->hRTCommandQueue.handle, &ctx);
            q->km.hKMContext = NULL;
            hwq = FALSE;
            continue;
        }
        q->km.HasHwQueue = TRUE;
        break;
    }

    if (q->km.HasHwQueue) {
        hr = ID3D12Device14_CreateFence(p->core.pDev, 0, D3D12_FENCE_FLAG_NONE,
                                      &IID_ID3D12Fence,
                                      (void **)&q->km.pStartFence);
        if (FAILED(hr)) {
            TR_LOG("12.CreateCommandQueue: start-fence create FAILED 0x%08lx",
                   (unsigned long)hr);
            t12DestroyCommandQueue(hDevice, pArgs->hDrvCommandQueue);
            return hr;
        }
    } else {
        /* The gate's hardware queue.  Without it the queue's fences can not
         * be gated, which fails the create like a missing drain fence
         * below. */
        NTSTATUS status = wddm_create_context_virtual(p->km.Km.pWddm,
                                                      p->km.Km.HwNode, true,
                                                      false, &q->km.GateCtx);
        if (NT_SUCCESS(status)) {
            q->km.HasGateCtx = TRUE;
            status = wddm_create_hw_queue(p->km.Km.pWddm, &q->km.GateCtx, true,
                                          &q->km.GateQueue.hw);
        }
        if (!NT_SUCCESS(status)) {
            TR_LOG("12.CreateCommandQueue: gate queue create FAILED 0x%08lx",
                   (unsigned long)status);
            t12DestroyCommandQueue(hDevice, pArgs->hDrvCommandQueue);
            return E_FAIL;
        }
        q->km.HasGateQueue = TRUE;
    }

    /* Per-queue drain fence for the monitored-fence gates (see
     * t12ExecuteCommandLists).  A queue whose fences can't be gated would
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
    InitializeSRWLock(&q->km.GateLock);
    /* The payload of a submission names its fences and does not travel on
     * their ring: the host must have them before the first one. */
    npt_d3d12_fence_roundtrip(q->km.pDrainFence);
    if (q->km.HasHwQueue)
        npt_d3d12_fence_roundtrip(q->km.pStartFence);

    /* Join the device's queue registry so later ECLs on OTHER queues can order
     * themselves behind this one (t12OrderAgainstSiblings).  Not fatal if the
     * registry is full: the queue simply is not ordered against, which is
     * today's behaviour. */
    q->km.Slot = TRITON12_MAX_QUEUES;
    if (!p->km.QueueLockInit)
        return S_OK;   /* device create failed to init the lock; stay unordered */
    EnterCriticalSection(&p->km.QueueLock);
    q->km.pNextQueue = p->km.pAllQueues;
    q->km.Serial = ++p->km.LastQueueSerial;
    p->km.pAllQueues = (struct TRITON12_QUEUE *)q;
    if (p->km.QueueCount < TRITON12_MAX_QUEUES) {
        q->km.Slot = p->km.QueueCount;
        /* Siblings may hold a high-water mark for this slot from a queue
         * that left it; this queue's drain values restart at 1. */
        for (UINT j = 0; j < p->km.QueueCount; j++) {
            PTRITON12_QUEUE s = (PTRITON12_QUEUE)p->km.Queues[j];
            if (s)
                s->km.XQueueSeen[q->km.Slot] = 0;
        }
        p->km.Queues[p->km.QueueCount++] = (struct TRITON12_QUEUE *)q;
    }
    LeaveCriticalSection(&p->km.QueueLock);
    if (q->km.Slot >= TRITON12_MAX_QUEUES)
        TR_LOG("12.CreateCommandQueue: queue registry full (%u); this queue is "
               "NOT cross-queue ordered", TRITON12_MAX_QUEUES);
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
    return q->km.HasHwQueue ? &q->km.HwQueue
                            : q->km.HasGateQueue ? &q->km.GateQueue : NULL;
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
            if (q->km.HasHwQueue && q->km.pStartFence && q->km.StartValue) {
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

    /* Leave the registry before anything is released: a concurrent ECL on a
     * sibling walks Queues[] and touches pDrainFence.  Compact by moving the
     * tail entry down and fixing its Slot, so slots stay dense and every
     * queue's XQueueSeen[] indices remain valid. */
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
        for (UINT i = 0; i < p->km.QueueCount; i++) {
            if (p->km.Queues[i] != (struct TRITON12_QUEUE *)q)
                continue;
            PTRITON12_QUEUE moved = (PTRITON12_QUEUE)p->km.Queues[p->km.QueueCount - 1];
            p->km.Queues[i] = (struct TRITON12_QUEUE *)moved;
            p->km.Queues[--p->km.QueueCount] = NULL;
            if (moved && moved != q) {
                moved->km.Slot = i;
                /* The slot now means a different queue, so every sibling's
                 * high-water mark for it is meaningless -- clear them or a
                 * stale mark would suppress real waits. */
                for (UINT j = 0; j < p->km.QueueCount; j++) {
                    PTRITON12_QUEUE s = (PTRITON12_QUEUE)p->km.Queues[j];
                    if (s)
                        s->km.XQueueSeen[i] = 0;
                }
            }
            break;
        }
        LeaveCriticalSection(&p->km.QueueLock);
    }

    /* The context which waits on the gate's progress fence first, then the
     * gate queue and its context (a queue before its context). */
    if (q->km.hKMContext) {
        struct wddm_exec_context_virtual ctx = {
            .d3d = (uintptr_t)q->km.hKMContext,
        };
        wddm_destroy_context_virtual_on(
            p->km.Km.pWddm, (uintptr_t)q->core.hRTCommandQueue.handle, &ctx);
        q->km.hKMContext = NULL;
    }
    if (q->km.HasGateQueue)
        wddm_destroy_hw_queue(p->km.Km.pWddm, NULL, &q->km.GateQueue.hw);
    if (q->km.HasGateCtx)
        wddm_destroy_context_virtual(p->km.Km.pWddm, &q->km.GateCtx);
    q->km.HasGateQueue = q->km.HasGateCtx = FALSE;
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
     * triton12SettleUngated).  Out of the registry, so no settle sees it. */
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
    if (q->core.pQueue) {
        ID3D12CommandQueue_Release(q->core.pQueue);
        q->core.pQueue = NULL;
    }
}

/* ---------- queue table (D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001) ---------- */

/*
 * Without a hardware queue (a runtime older than DDI 0050):
 *
 * Monitored-fence gate, once per ECL batch.  The runtime never calls
 * pfnSignalFence/pfnWaitForFence on this driver: app fences are serviced
 * by dxgkrnl monitored-fence packets on the queue's kernel context,
 * which complete once the context's prior DMA completes.  A context
 * carrying no DMA therefore retires every fence at CPU speed while the
 * GPU work is still running on the host, and the app reads results that
 * do not exist yet.
 *
 * The gate restores the WDDM contract: (1) Signal the per-queue drain
 * fence on the inner queue -- rides the wire ring FIFO-after the ECL, so
 * it completes on the host GPU timeline after the batch; (2) submit the
 * GATE_WAIT as the payload of a submission to the gate's hardware queue,
 * on a gate ring, which the host answers at that completion; (3) have the queue's kernel context wait for the
 * progress fence of that hardware queue to take the submission's id.
 * dxgkrnl's fence packets (and CPU waiters/GetCompletedValue) then only
 * observe values the GPU truly reached.
 *
 * The gate's hardware queue has no GPU timeout, so its submission may take
 * as long as the GPU does, and a context which waits is not an engine which
 * hangs.  (A command tied to the host's fence on the queue's own context
 * was: dxgkrnl took it for a hung engine after two seconds.)  The limit left
 * is the host's: it answers a gate whose value the GPU has not reached in 30
 * seconds anyway, and the fences behind it complete then.
 */
struct t12_gate_submit {
    PTRITON12_QUEUE q;
    const D3DKMT_HANDLE *primaries;
    UINT primary_count;
    uint64_t id;
};

/* A batch which could not be submitted is neither ordered nor held back for
 * what the runtime queues behind it: the host or the kernel device is gone,
 * or the kernel refused the submission.  The device is lost and the runtime
 * told. */
static void
t12BatchNotSubmitted(PTRITON12_QUEUE q)
{
    PTRITON12_DEVICE p = q->core.pDev;
    npt_log("d3d12: a batch of queue %u was not submitted; the device is lost",
            q->km.Slot);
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
        npt_log("d3d12: the kernel refused a submission of queue %u which "
                "named %u written surface(s) (0x%08lx)", q->km.Slot, count,
                (unsigned long)status);
    return status;
}

static bool
t12GateSubmit(void *data, uint32_t ring_idx, const void *cmd, size_t size)
{
    struct t12_gate_submit *g = (struct t12_gate_submit *)data;
    /* The queue's submissions take ids in order: one at a time. */
    AcquireSRWLockExclusive(&g->q->km.GateLock);
    const NTSTATUS status = t12SubmitHwNamed(g->q, &g->q->km.GateQueue, ring_idx,
                                             cmd, size, g->primaries,
                                             g->primary_count, &g->id);
    ReleaseSRWLockExclusive(&g->q->km.GateLock);
    return NT_SUCCESS(status);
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

/* Under SubmitLock.  *pDrain (optional): the drain value the batch ends
 * with, set only when the batch was submitted.  pPrimaries: the allocations of the surfaces the batch wrote which
 * the kernel can show. */
static BOOL
t12HwQueueSubmit(PTRITON12_QUEUE q, UINT64 startValue, UINT64 *pDrain,
                 const D3DKMT_HANDLE *pPrimaries, UINT cPrimaries)
{
    UINT64 v = 0;
    HRESULT hr = t12DrainSignal(q, &v);
    struct t12_hwq_submit sub = { .q = q, .primaries = pPrimaries,
                                  .primary_count = cPrimaries };
    if (SUCCEEDED(hr) &&
        q->km.GateRingPlus1 &&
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

BOOL
triton12QueueGate(PTRITON12_QUEUE q, const D3DKMT_HANDLE *pPrimaries,
                  UINT cPrimaries)
{
    if (q->km.HasHwQueue) {
        AcquireSRWLockExclusive(&q->km.SubmitLock);
        const BOOL ok = t12HwQueueSubmit(q, 0, NULL, pPrimaries, cPrimaries);
        ReleaseSRWLockExclusive(&q->km.SubmitLock);
        return ok;
    }
    if (!q->km.pDrainFence || !q->km.hKMContext || !q->core.pDev || !q->km.HasGateQueue ||
        !q->km.GateRingPlus1) {
        /* Made with nothing to gate it: its fences run early, but nothing
         * is gone. */
        static LONG miss;
        if (miss < 4) { InterlockedIncrement(&miss);
            TR_LOG("12.QueueGate: UNGATED queue %p (no fence, context, gate "
                   "queue or gate ring)", (void *)q); }
        return TRUE;
    }

    UINT64 v;
    HRESULT hr = t12DrainSignal(q, &v);
    if (FAILED(hr)) {
        TR_LOG("12.QueueGate: drain Signal FAILED 0x%08lx v=%llu",
               (unsigned long)hr, (unsigned long long)v);
        return FALSE;
    }

    struct t12_gate_submit gate = { .q = q, .primaries = pPrimaries,
                                    .primary_count = cPrimaries };
    if (!npt_d3d12_ecl_gate_arm(q->km.pDrainFence, q->km.GateRingPlus1 - 1, v,
                                t12GateSubmit, &gate)) {
        /* The kernel refused the submission, also without the surfaces
         * named (t12SubmitHwNamed): as on a hardware queue, it is gone. */
        static LONG armFail;
        if (armFail < 8) { InterlockedIncrement(&armFail);
            TR_LOG("12.QueueGate: gate submission FAILED v=%llu",
                   (unsigned long long)v); }
        return FALSE;
    }

    /* The gate itself: what dxgkrnl queues on the context after this wait
     * (the monitored-fence signals of the runtime, a present) runs when the
     * host has answered the submission. */
    struct wddm_exec_context_virtual ctx = {
        .d3d = (uintptr_t)q->km.hKMContext,
    };
    NTSTATUS status = wddm_wait_syncs_from_gpu(q->core.pDev->km.Km.pWddm, &ctx,
                                               1,
                                               &q->km.GateQueue.hw.progress_fence.handle,
                                               &gate.id);
    if (!NT_SUCCESS(status)) {
        /* The batch and its gate went out; only the context does not wait
         * for them, which costs this batch its order, not the device. */
        static LONG subFail;
        if (subFail < 8) { InterlockedIncrement(&subFail);
            TR_LOG("12.QueueGate: wait FAILED 0x%08lx -- fences will run "
                   "EARLY for this batch", (unsigned long)status); }
        return status != STATUS_DEVICE_REMOVED;
    }
    static LONG gateOk;
    if (gateOk < 8) { InterlockedIncrement(&gateOk);
        TR_LOG("12.QueueGate: GATED v=%llu id=%llu",
               (unsigned long long)v, (unsigned long long)gate.id); }
    return TRUE;
}

/*
 * Cross-queue submission ordering, without a hardware queue.
 *
 * An app's ID3D12CommandQueue::Wait(fence, v) never reaches this driver: the
 * runtime services D3D12 fences through dxgkrnl monitored-fence packets and
 * never calls pfnWaitForFence, and t12WaitForFence has no host fence to wait
 * for.  On real hardware that costs nothing, because the GPU
 * work itself travels in kernel DMA packets that the scheduler holds until
 * the wait clears.  Here it does not: t12ExecuteCommandLists forwards the
 * batch to the host over the ring, in user mode, immediately, and dxgkrnl
 * parks only the kernel packets.  The host is left running the app's DIRECT
 * and COMPUTE queues on two independent host queues with no ordering at all,
 * so a consumer pass samples a surface its producer is still writing.
 *
 * Before forwarding a batch on queue Q, therefore, make Q's inner host queue
 * Wait on every sibling queue's drain fence at that sibling's current value.
 * The drain fences already exist and are already signalled once per batch by
 * t12QueueGate, so this adds no objects: it turns "submitted earlier on
 * another queue" into a real ordering edge on the host timeline.  A per-queue
 * high-water mark per sibling keeps it to one wait per sibling per advance.
 *
 * This enforces SUBMISSION order, not the app's waits, since the waits are
 * not observable here at all.  It is correct only when the producer's
 * ExecuteCommandLists precedes the consumer's -- the ordinary pattern.  An
 * app that submits the consumer first and relies on a later Wait still races.
 * A queue which is a hardware queue does not have this problem
 * (t12HwQueueSubmit): there the start of a batch follows the scheduler.
 *
 * It also serialises async compute against graphics, so the overlap is lost. */
static void
t12OrderAgainstSiblings(PTRITON12_QUEUE q)
{
    PTRITON12_DEVICE p = q->core.pDev;
    if (!p->km.QueueLockInit)
        return;

    /* Snapshot under the lock, then issue the waits outside it:
     * ID3D12CommandQueue_Wait goes to the host over the wire, and holding a
     * lock across that would serialise every queue in the process on it. */
    ID3D12Fence *fences[TRITON12_MAX_QUEUES];
    UINT64 values[TRITON12_MAX_QUEUES];
    UINT slots[TRITON12_MAX_QUEUES];
    UINT n = 0;

    EnterCriticalSection(&p->km.QueueLock);
    for (UINT i = 0; i < p->km.QueueCount; i++) {
        PTRITON12_QUEUE s = (PTRITON12_QUEUE)p->km.Queues[i];
        if (!s || s == q || !s->km.pDrainFence)
            continue;
        /* A stale (lower) value only means a weaker edge this time, never
         * a wrong one.  DrainVisible carries only values whose Signal is
         * already encoded into the wire ring (t12DrainSignal), so waiting
         * on it cannot deadlock. */
        const UINT64 v = t12Load64(&s->km.DrainVisible);
        if (v == 0 || s->km.Slot >= TRITON12_MAX_QUEUES ||
            v <= q->km.XQueueSeen[s->km.Slot])
            continue;
        q->km.XQueueSeen[s->km.Slot] = v;
        /* Held across the Wait below: the sibling may be destroyed once
         * the lock is dropped. */
        ID3D12Fence_AddRef(s->km.pDrainFence);
        fences[n] = s->km.pDrainFence;
        values[n] = v;
        slots[n]  = s->km.Slot;
        n++;
    }
    LeaveCriticalSection(&p->km.QueueLock);

    for (UINT i = 0; i < n; i++) {
        HRESULT hr = ID3D12CommandQueue_Wait(q->core.pQueue, fences[i], values[i]);
        static LONG s_n;
        LONG ln = InterlockedIncrement(&s_n);
        if (ln <= 8 || (ln & 1023) == 0)
            TR_LOG("12.XQueueOrder #%ld: queue %u waits on queue %u drain "
                   "v=%llu -> 0x%08lx", (long)ln, q->km.Slot, slots[i],
                   (unsigned long long)values[i], (unsigned long)hr);
        ID3D12Fence_Release(fences[i]);
    }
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

    /* Before the batch reaches the host, not after: the wait has to be on the
     * host queue's timeline ahead of this batch's work. */
    UINT64 start = 0;
    if (q->km.HasHwQueue)
        AcquireSRWLockExclusive(&q->km.SubmitLock);
    else
        t12OrderAgainstSiblings(q);

    /* Forwarded in stack-sized chunks: a heap allocation that could fail
     * would drop the whole batch. */
    ID3D12CommandList *lists[64];
    D3DKMT_HANDLE written[TRITON12_WRITTEN_MAX];
    UINT n = 0, total = 0, cWritten = 0;
    for (UINT i = 0; i < Count; i++) {
        PTRITON12_LIST l = (PTRITON12_LIST)pCommandLists[i].pDrvPrivate;
        if (l && l->pList) {
            lists[n++] = (ID3D12CommandList *)l->pList;
            t12NameWritten(l, written, &cWritten);
        }
        if (n == ARRAYSIZE(lists) || (i + 1 == Count && n)) {
            if (q->km.HasHwQueue && !start) {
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
    if (q->km.HasHwQueue) {
        if (total)
            ok = t12HwQueueSubmit(q, start, NULL, written, cWritten);
        ReleaseSRWLockExclusive(&q->km.SubmitLock);
    } else if (total) {
        ok = triton12QueueGate(q, written, cWritten);
    }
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

HRESULT APIENTRY
t12CreateCommandQueue(D3D12DDI_HDEVICE hDevice,
                      const D3D12DDIARG_CREATECOMMANDQUEUE_0001 *pArgs)
{
    return t12CreateCommandQueueWithPriority(
        hDevice, pArgs, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL);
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

/* _0023 and _0050 move the two queue handles out of the arg struct;
 * _0050 adds a scheduling group, which HARDWARE_SCHEDULING_CAPS reports as
 * never used (ComputeQueuesPer3DQueue = 0), so it is always null. */
#define T12_QUEUE_CREATE_VARIANT(ver)                                          \
static SIZE_T APIENTRY                                                         \
t12CalcPrivateCommandQueueSize##ver(D3D12DDI_HDEVICE hDevice,                  \
                                    const D3D12DDIARG_CREATECOMMANDQUEUE_##ver *pArgs) \
{                                                                              \
    (void)hDevice; (void)pArgs;                                                \
    return sizeof(TRITON12_QUEUE);                                             \
}                                                                              \
static HRESULT APIENTRY                                                        \
t12CreateCommandQueue##ver(D3D12DDI_HDEVICE hDevice,                           \
                           const D3D12DDIARG_CREATECOMMANDQUEUE_##ver *pArgs,  \
                           D3D12DDI_HCOMMANDQUEUE hDrvCommandQueue,            \
                           D3D12DDI_HRTCOMMANDQUEUE hRTCommandQueue)           \
{                                                                              \
    if (!pArgs)                                                                \
        return E_INVALIDARG;                                                   \
    D3D12DDIARG_CREATECOMMANDQUEUE_0001 a;                                     \
    memset(&a, 0, sizeof(a));                                                  \
    a.hDrvCommandQueue = hDrvCommandQueue;                                     \
    a.hRTCommandQueue  = hRTCommandQueue;                                      \
    a.QueueFlags       = pArgs->QueueFlags;                                    \
    a.NodeMask         = pArgs->NodeMask;                                      \
    return t12CreateCommandQueueWithPriority(                                  \
        hDevice, &a, t12QueueCreationPriority(pArgs->QueueCreationFlags));     \
}

T12_QUEUE_CREATE_VARIANT(0023)
T12_QUEUE_CREATE_VARIANT(0050)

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
        const UINT64 start = q->km.HasHwQueue ? triton12HwQueueBatchBegin(q) : 0;
        ID3D12CommandQueue_UpdateTileMappings(
            q->core.pQueue, r->core.pResource, NumRegions,
            (const D3D12_TILED_RESOURCE_COORDINATE *)pCoords,
            (const D3D12_TILE_REGION_SIZE *)pSizes,
            h ? h->core.pHeap : NULL, NumRanges,
            (const D3D12_TILE_RANGE_FLAGS *)pRangeFlags,
            pHeapStartOffsets, pRangeTileCounts,
            (D3D12_TILE_MAPPING_FLAGS)Flags);
        if (q->km.HasHwQueue)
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
        const UINT64 start = q->km.HasHwQueue ? triton12HwQueueBatchBegin(q) : 0;
        ID3D12CommandQueue_CopyTileMappings(
            q->core.pQueue, d->core.pResource,
            (const D3D12_TILED_RESOURCE_COORDINATE *)pDstCoord, s->core.pResource,
            (const D3D12_TILED_RESOURCE_COORDINATE *)pSrcCoord,
            (const D3D12_TILE_REGION_SIZE *)pSize,
            (D3D12_TILE_MAPPING_FLAGS)Flags);
        if (q->km.HasHwQueue)
            triton12HwQueueBatchEnd(q, start, NULL, 0);
        return;
    }
    static LONG once;
    if (!InterlockedExchange(&once, 1))
        TR_LOG("12.CopyTileMappings: no-op (committed-backing shim)");
}

