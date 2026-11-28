/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D12 DDI command queues + fence operations: create, execute and the
 * fence entries all forward to the inner device's queue.  Ordering
 * against the app's fences is not established here but by the
 * monitored-fence gate below.
 */

#include "triton12.h"
#include "triton_log.h"

#include "npt_env.h"
#include "npt_common.h"
#include "npt_wddm_node.h"


/* A batch of a hardware queue: the start commands and the gate as one
 * submission (FALSE on failure). */
extern BOOL npt_d3d12_queue_gate_submit(UINT gate_ring, void *serial_queue,
                                        void *start_fence,
                                        UINT64 start_value, void *drain_fence,
                                        UINT64 drain_value,
                                        bool (*submit)(void *data,
                                                       uint32_t ring_idx,
                                                       const void *cmd,
                                                       size_t size),
                                        void *data);
/* Arm a GPU-true gate on the queue's drain fence reaching `value`: `submit`
 * sends the fenced submission, the GATE_WAIT as its payload, on the ring it
 * is given (FALSE on failure). */
extern BOOL npt_d3d12_ecl_gate_arm(void *fence_wrapper, UINT gate_ring,
                                   UINT64 value,
                                   bool (*submit)(void *data,
                                                  uint32_t ring_idx,
                                                  const void *cmd,
                                                  size_t size),
                                   void *data);
/* Return once the host has the object: a payload which names it does not
 * travel on its ring. */
extern void npt_d3d12_fence_roundtrip(void *fence_wrapper);
extern void npt_d3d12_queue_roundtrip(void *queue_wrapper);

/* Ring identity + decode position for the tile-mapping edge below.  Declared
 * here for the same reason as the gate above: npt_com.h / npt_ring.h carry
 * the wire protocol's own DirectX type declarations, which collide with the
 * SDK d3d12.h this file needs. */
struct npt_ring;
extern struct npt_ring *npt_com_object_ring_seqno(void *self,
                                                  UINT32 *out_seqno);
extern void npt_ring_order_after_ring(struct npt_ring *ring,
                                      const struct npt_ring *target,
                                      UINT32 seqno);

static VOID APIENTRY t12DestroyCommandQueue(D3D12DDI_HDEVICE hDevice,
                                            D3D12DDI_HCOMMANDQUEUE hQueue);
/* Defined with the tile-mapping entry points at the end of this file. */
static void t12TileMapOrder(PTRITON12_QUEUE q);

static D3D12_COMMAND_LIST_TYPE
t12QueueFlagsToApiType(D3D12DDI_COMMAND_QUEUE_FLAGS Flags)
{
    /* A DIRECT queue carries 3D|COMPUTE|COPY (0x7) -- test 3D FIRST.
     * Checking COMPUTE first made the app's direct queue a compute
     * queue on the inner device, and the recorded clear/draw work then
     * hits the host's compute ring and hangs the GPU.  Copies are legal
     * on a compute queue, so a copy-only workload hides the mistake. */
    if (Flags & D3D12DDI_COMMAND_QUEUE_FLAG_3D)
        return D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (Flags & D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE)
        return D3D12_COMMAND_LIST_TYPE_COMPUTE;
    if (Flags & D3D12DDI_COMMAND_QUEUE_FLAG_COPY)
        return D3D12_COMMAND_LIST_TYPE_COPY;
    return D3D12_COMMAND_LIST_TYPE_DIRECT;
}

static SIZE_T APIENTRY
t12CalcPrivateCommandQueueSize(D3D12DDI_HDEVICE hDevice,
                               const D3D12DDIARG_CREATECOMMANDQUEUE_0001 *pArgs)
{
    (void)hDevice; (void)pArgs;
    return sizeof(TRITON12_QUEUE);
}

static HRESULT APIENTRY
t12CreateCommandQueue(D3D12DDI_HDEVICE hDevice,
                      const D3D12DDIARG_CREATECOMMANDQUEUE_0001 *pArgs);

/* Whether command queues are hardware queues: the runtime must offer
 * pfnCreateHwQueueCb (DDI 0050), and the device have event rings to set
 * aside for submissions which carry their gate (once, before its first
 * queue). */
static BOOL
t12HwQueueEnabled(PTRITON12_DEVICE p)
{
    npt_env_init();
    if (NPT_DEBUG(NO_D3D12_HWQUEUE) || !p->pUMCallbacks50 ||
        !p->pUMCallbacks50->pfnCreateHwQueueCb)
        return FALSE;
    /* Once per device; CreateCommandQueue is free-threaded. */
    if (!p->QueueLockInit)
        return FALSE;
    EnterCriticalSection(&p->QueueLock);
    if (!p->HwQueueRings) {
        /* The rings for gates were set aside at CreateDevice. */
        p->HwQueueRings = p->GateRings ? 1 : -1;
    }
    const BOOL enabled = p->HwQueueRings > 0;
    LeaveCriticalSection(&p->QueueLock);
    return enabled;
}

/* The device has made a texture two queues may use at once: from now on
 * its batches run one at a time through the serial host queue
 * (npt_d3d12_queue_gate_submit), made here, at the first such texture,
 * rather than for every device.  Without it the batches stay parallel. */
void
triton12SerialBatchesOn(PTRITON12_DEVICE p)
{
    if (!p || !p->QueueLockInit ||
        ReadAcquire((volatile LONG *)&p->SerialBatches))
        return;
    EnterCriticalSection(&p->QueueLock);
    if (!p->SerialBatches) {
        if (!p->pSerialQueue) {
            D3D12_COMMAND_QUEUE_DESC desc;
            memset(&desc, 0, sizeof(desc));
            desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            if (SUCCEEDED(ID3D12Device_CreateCommandQueue(
                    p->pDev, &desc, &IID_ID3D12CommandQueue,
                    (void **)&p->pSerialQueue)))
                npt_d3d12_queue_roundtrip(p->pSerialQueue);
            else
                p->pSerialQueue = NULL;
        }
        /* The queue is published before the flag which sends batches to it. */
        if (p->pSerialQueue)
            InterlockedExchange((volatile LONG *)&p->SerialBatches, TRUE);
        else
            TR_LOG("12.SerialBatches: serial queue create FAILED; batches "
                   "stay parallel");
    }
    LeaveCriticalSection(&p->QueueLock);
}

static HRESULT
t12CreateCommandQueueWithPriority(D3D12DDI_HDEVICE hDevice,
                                  const D3D12DDIARG_CREATECOMMANDQUEUE_0001 *pArgs,
                                  D3D12_COMMAND_QUEUE_PRIORITY priority)
{
    PTRITON12_DEVICE p = triton12Device(hDevice);
    PTRITON12_QUEUE q = pArgs ? (PTRITON12_QUEUE)pArgs->hDrvCommandQueue.pDrvPrivate : NULL;
    if (!p || !p->pDev || !q)
        return E_INVALIDARG;
    memset(q, 0, sizeof(*q));
    q->pDev = p;

    D3D12_COMMAND_QUEUE_DESC desc;
    memset(&desc, 0, sizeof(desc));
    desc.Type = t12QueueFlagsToApiType(pArgs->QueueFlags);
    desc.Priority = priority;
    HRESULT hr = ID3D12Device_CreateCommandQueue(
        p->pDev, &desc, &IID_ID3D12CommandQueue, (void **)&q->pQueue);
    TR_LOG_HR(hr, "12.CreateCommandQueue: flags=0x%x priority=%d -> 0x%08lx",
           (unsigned)pArgs->QueueFlags, (int)priority, (unsigned long)hr);
    if (FAILED(hr))
        return hr;

    /* Per-queue kernel context: the runtime binds the context to
     * hRTCommandQueue and runs its kernel fence ops against it.  The
     * KMD accepts a zero-private-data DX12 virtual context (kmprobe). */
    q->hRTCommandQueue = pArgs->hRTCommandQueue;

    /* A gate ring (see GateRings in triton12.h), before the mode of the
     * queue is chosen: the one fewest queues use.  A gate carries its own
     * arm, so queues may share one, but a ring's fences retire in order, so
     * a long batch holds up its ring's other queues. */
    if (p->GateRings && p->QueueLockInit) {
        EnterCriticalSection(&p->QueueLock);
        UINT best = 0;
        for (UINT i = 1; i < p->GateRings && i < TRITON12_MAX_GATE_RINGS; i++)
            if (p->GateRingUsers[i] < p->GateRingUsers[best])
                best = i;
        p->GateRingUsers[best]++;
        q->GateRingPlus1 = best + 1;
        LeaveCriticalSection(&p->QueueLock);
    }

    if (p->pUMCallbacks && p->pUMCallbacks->pfnCreateContextVirtualCb) {
        /* A context of the hardware node, for a hardware queue.  Else, and
         * when the runtime gives no hardware queue, a virtual one: the queue
         * submits nothing to the kernel on it, the runtime's fence signals
         * and presents are all it carries, behind the waits of the gate. */
        BOOL hwq = q->GateRingPlus1 && t12HwQueueEnabled(p);
        for (;;) {
            D3DDDICB_CREATECONTEXTVIRTUAL ctx;
            memset(&ctx, 0, sizeof(ctx));
            ctx.NodeOrdinal = hwq ? p->Km.HwNode : NPT_WDDM_VIRTUAL_NODE;
            if (hwq)
                ctx.Flags.HwQueueSupported = 1;
            HRESULT chr = p->pUMCallbacks->pfnCreateContextVirtualCb(
                pArgs->hRTCommandQueue, &ctx);
            TR_LOG("12.CreateCommandQueue: CreateContextVirtualCb(%s) -> "
                   "0x%08lx hCtx=%p", hwq ? "hw" : "virtual",
                   (unsigned long)chr, ctx.hContext);
            if (FAILED(chr)) {
                if (hwq) {
                    hwq = FALSE;
                    continue;
                }
                /* Releases the queue and gives the gate ring back. */
                t12DestroyCommandQueue(hDevice, pArgs->hDrvCommandQueue);
                return chr;
            }
            q->hKMContext = ctx.hContext;
            if (!hwq)
                break;

            /* Without the GPU timeout, as every hardware queue here: the
             * scheduler would take one long submission for a hung node. */
            D3DDDICB_CREATEHWQUEUE hq;
            memset(&hq, 0, sizeof(hq));
            hq.hHwContext = ctx.hContext;
            hq.Flags.DisableGpuTimeout = 1;
            chr = p->pUMCallbacks50->pfnCreateHwQueueCb(pArgs->hRTCommandQueue,
                                                        &hq);
            TR_LOG("12.CreateCommandQueue: CreateHwQueueCb -> 0x%08lx hQueue=%p",
                   (unsigned long)chr, hq.hHwQueue);
            if (FAILED(chr)) {
                /* The queue of the gate's own instead: its context goes. */
                if (p->pUMCallbacks->pfnDestroyContextCb) {
                    D3DDDICB_DESTROYCONTEXT dc;
                    memset(&dc, 0, sizeof(dc));
                    dc.hContext = ctx.hContext;
                    p->pUMCallbacks->pfnDestroyContextCb(pArgs->hRTCommandQueue,
                                                         &dc);
                }
                q->hKMContext = NULL;
                hwq = FALSE;
                continue;
            }
            q->HwQueue.hw.d3d = (uintptr_t)hq.hHwQueue;
            q->HwQueue.hw.progress_fence.handle = hq.hHwQueueProgressFence;
            q->HwQueue.hw.progress_fence.value_map =
                (volatile uint64_t *)hq.HwQueueProgressFenceCPUVirtualAddress;
            q->HasHwQueue = TRUE;
            break;
        }
    }

    if (q->HasHwQueue) {
        hr = ID3D12Device_CreateFence(p->pDev, 0, D3D12_FENCE_FLAG_NONE,
                                      &IID_ID3D12Fence,
                                      (void **)&q->pStartFence);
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
        NTSTATUS status = wddm_create_context_virtual(p->Km.pWddm,
                                                      p->Km.HwNode, true,
                                                      false, &q->GateCtx);
        if (NT_SUCCESS(status)) {
            q->HasGateCtx = TRUE;
            status = wddm_create_hw_queue(p->Km.pWddm, &q->GateCtx, true,
                                          &q->GateQueue.hw);
        }
        if (!NT_SUCCESS(status)) {
            TR_LOG("12.CreateCommandQueue: gate queue create FAILED 0x%08lx",
                   (unsigned long)status);
            t12DestroyCommandQueue(hDevice, pArgs->hDrvCommandQueue);
            return E_FAIL;
        }
        q->HasGateQueue = TRUE;
    }

    /* Per-queue drain fence for the monitored-fence gates (see
     * t12ExecuteCommandLists).  A queue whose fences can't be gated would
     * complete every app fence at CPU speed -- fail the create loudly
     * instead. */
    hr = ID3D12Device_CreateFence(p->pDev, 0, D3D12_FENCE_FLAG_NONE,
                                  &IID_ID3D12Fence, (void **)&q->pDrainFence);
    if (FAILED(hr)) {
        TR_LOG("12.CreateCommandQueue: drain-fence create FAILED 0x%08lx",
               (unsigned long)hr);
        t12DestroyCommandQueue(hDevice, pArgs->hDrvCommandQueue);
        return hr;
    }
    q->DrainValue = 0;
    InitializeSRWLock(&q->GateLock);
    /* The payload of a submission names its fences and does not travel on
     * their ring: the host must have them before the first one. */
    npt_d3d12_fence_roundtrip(q->pDrainFence);
    if (q->HasHwQueue)
        npt_d3d12_fence_roundtrip(q->pStartFence);
    /* 1 ms slice timer for the present wait's value poll (see triton12.h).
     * Not fatal: without it the wait falls back to the event wake plus the
     * process timer resolution. */
    q->hPresentPaceTimer = CreateWaitableTimerExW(NULL, NULL,
                                                  CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                  TIMER_ALL_ACCESS);
    if (!q->hPresentPaceTimer)
        TR_LOG("12.CreateCommandQueue: high-res pace timer create FAILED %lu "
               "(present wait at event/timer-resolution granularity)",
               (unsigned long)GetLastError());

    /* Join the device's queue registry so later ECLs on OTHER queues can order
     * themselves behind this one (t12OrderAgainstSiblings).  Not fatal if the
     * registry is full: the queue simply is not ordered against, which is
     * today's behaviour. */
    q->Slot = TRITON12_MAX_QUEUES;
    if (!p->QueueLockInit)
        return S_OK;   /* device create failed to init the lock; stay unordered */
    EnterCriticalSection(&p->QueueLock);
    if (p->QueueCount < TRITON12_MAX_QUEUES) {
        q->Slot = p->QueueCount;
        /* Siblings may hold a high-water mark for this slot from a queue
         * that left it; this queue's drain values restart at 1. */
        for (UINT j = 0; j < p->QueueCount; j++) {
            PTRITON12_QUEUE s = (PTRITON12_QUEUE)p->Queues[j];
            if (s)
                s->XQueueSeen[q->Slot] = 0;
        }
        p->Queues[p->QueueCount++] = (struct TRITON12_QUEUE *)q;
    }
    LeaveCriticalSection(&p->QueueLock);
    if (q->Slot >= TRITON12_MAX_QUEUES)
        TR_LOG("12.CreateCommandQueue: queue registry full (%u); this queue is "
               "NOT cross-queue ordered", TRITON12_MAX_QUEUES);
    return S_OK;
}

static VOID APIENTRY
t12DestroyCommandQueue(D3D12DDI_HDEVICE hDevice, D3D12DDI_HCOMMANDQUEUE hQueue)
{
    PTRITON12_DEVICE p = triton12Device(hDevice);
    PTRITON12_QUEUE q = (PTRITON12_QUEUE)hQueue.pDrvPrivate;
    if (!q)
        return;

    /* Leave the registry before anything is released: a concurrent ECL on a
     * sibling walks Queues[] and touches pDrainFence.  Compact by moving the
     * tail entry down and fixing its Slot, so slots stay dense and every
     * queue's XQueueSeen[] indices remain valid. */
    if (p && p->QueueLockInit) {
        EnterCriticalSection(&p->QueueLock);
        for (UINT i = 0; i < p->QueueCount; i++) {
            if (p->Queues[i] != (struct TRITON12_QUEUE *)q)
                continue;
            PTRITON12_QUEUE moved = (PTRITON12_QUEUE)p->Queues[p->QueueCount - 1];
            p->Queues[i] = (struct TRITON12_QUEUE *)moved;
            p->Queues[--p->QueueCount] = NULL;
            if (moved && moved != q) {
                moved->Slot = i;
                /* The slot now means a different queue, so every sibling's
                 * high-water mark for it is meaningless -- clear them or a
                 * stale mark would suppress real waits. */
                for (UINT j = 0; j < p->QueueCount; j++) {
                    PTRITON12_QUEUE s = (PTRITON12_QUEUE)p->Queues[j];
                    if (s)
                        s->XQueueSeen[i] = 0;
                }
            }
            break;
        }
        LeaveCriticalSection(&p->QueueLock);
    }

    /* The edge names this queue's ring, which dies with the queue's COM
     * wrapper below; drop it before it can dangle. */
    if (p && p->QueueLockInit && q->pQueue) {
        struct npt_ring *ring = npt_com_object_ring_seqno(q->pQueue, NULL);
        EnterCriticalSection(&p->QueueLock);
        if (p->TileMapRing == ring)
            p->TileMapRing = NULL;
        LeaveCriticalSection(&p->QueueLock);
    }

    /* The context which waits on the gate's progress fence first, then the
     * gate queue and its context (a queue before its context). */
    if (q->hKMContext && p && p->pUMCallbacks &&
        p->pUMCallbacks->pfnDestroyContextCb) {
        D3DDDICB_DESTROYCONTEXT dc;
        memset(&dc, 0, sizeof(dc));
        dc.hContext = q->hKMContext;
        p->pUMCallbacks->pfnDestroyContextCb(q->hRTCommandQueue, &dc);
        q->hKMContext = NULL;
    }
    if (p && q->HasGateQueue)
        wddm_destroy_hw_queue(p->Km.pWddm, NULL, &q->GateQueue.hw);
    if (p && q->HasGateCtx)
        wddm_destroy_context_virtual(p->Km.pWddm, &q->GateCtx);
    q->HasGateQueue = q->HasGateCtx = FALSE;
    /* The hardware queue is the runtime's to destroy: it made it for its
     * command queue, and says so when the driver does it ("Device
     * DestroyHwQueueCB called with command queue context/HwQueue").  Lists
     * whose submission the scheduler still held (behind a wait which never
     * came true) went with the context: let them go on the host rather
     * than leave its queue waiting for a start which will not come. */
    if (q->HasHwQueue && q->pStartFence && q->StartValue)
        ID3D12Fence_Signal(q->pStartFence, q->StartValue);
    q->HasHwQueue = FALSE;
    if (p && q->GateRingPlus1 && p->QueueLockInit) {
        EnterCriticalSection(&p->QueueLock);
        p->GateRingUsers[q->GateRingPlus1 - 1]--;
        LeaveCriticalSection(&p->QueueLock);
    }
    q->GateRingPlus1 = 0;
    if (q->pCopyList) {
        ID3D12GraphicsCommandList_Release(q->pCopyList);
        q->pCopyList = NULL;
    }
    for (UINT ci = 0; ci < TRITON12_COPY_RING; ci++) {
        if (q->pCopyAlloc[ci]) {
            ID3D12CommandAllocator_Release(q->pCopyAlloc[ci]);
            q->pCopyAlloc[ci] = NULL;
        }
    }
    if (q->pDrainFence) {
        ID3D12Fence_Release(q->pDrainFence);
        q->pDrainFence = NULL;
    }
    if (q->pStartFence) {
        ID3D12Fence_Release(q->pStartFence);
        q->pStartFence = NULL;
    }
    if (q->pQueue) {
        ID3D12CommandQueue_Release(q->pQueue);
        q->pQueue = NULL;
    }
    if (q->hPresentPaceTimer) {
        CloseHandle(q->hPresentPaceTimer);
        q->hPresentPaceTimer = NULL;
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
    uint64_t id;
};

static bool
t12GateSubmit(void *data, uint32_t ring_idx, const void *cmd, size_t size)
{
    struct t12_gate_submit *g = (struct t12_gate_submit *)data;
    /* The queue's submissions take ids in order: one at a time. */
    AcquireSRWLockExclusive(&g->q->GateLock);
    const NTSTATUS status = wddm_virtgpu_submit_hw(g->q->pDev->Km.pWddm,
                                                   &g->q->GateQueue, true,
                                                   (uint8_t)ring_idx, cmd,
                                                   size, &g->id);
    ReleaseSRWLockExclusive(&g->q->GateLock);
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
    uint64_t id;
};

static bool
t12HwQueueSubmitCb(void *data, uint32_t ring_idx, const void *cmd, size_t size)
{
    struct t12_hwq_submit *g = (struct t12_hwq_submit *)data;
    return NT_SUCCESS(wddm_virtgpu_submit_hw(g->q->pDev->Km.pWddm,
                                             &g->q->HwQueue, true,
                                             (uint8_t)ring_idx, cmd, size,
                                             &g->id));
}

/* Under SubmitLock.  *pDrain (optional): the drain value the batch ends
 * with. */
static BOOL
t12HwQueueSubmit(PTRITON12_QUEUE q, UINT64 startValue, UINT64 *pDrain)
{
    UINT64 v = 0;
    HRESULT hr = t12DrainSignal(q, &v);
    if (SUCCEEDED(hr) && pDrain)
        *pDrain = v;
    struct t12_hwq_submit sub = { .q = q };
    if (SUCCEEDED(hr) &&
        q->GateRingPlus1 &&
        npt_d3d12_queue_gate_submit(q->GateRingPlus1 - 1,
                                    ReadAcquire((volatile LONG *)&q->pDev->SerialBatches)
                                        ? q->pDev->pSerialQueue : NULL,
                                    startValue ? q->pStartFence : NULL,
                                    startValue, q->pDrainFence, v,
                                    t12HwQueueSubmitCb, &sub)) {
        TR_LOG_HOT("12.HwQueueSubmit: start=%llu drain=%llu id=%llu",
                   (unsigned long long)startValue, (unsigned long long)v,
                   (unsigned long long)sub.id);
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
        ID3D12Fence_Signal(q->pStartFence, startValue);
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
    AcquireSRWLockExclusive(&q->SubmitLock);
    const UINT64 start = ++q->StartValue;
    ID3D12CommandQueue_Wait(q->pQueue, q->pStartFence, start);
    return start;
}

UINT64
triton12HwQueueBatchEnd(PTRITON12_QUEUE q, UINT64 start)
{
    UINT64 drain = 0;
    t12HwQueueSubmit(q, start, &drain);
    ReleaseSRWLockExclusive(&q->SubmitLock);
    return drain;
}

BOOL
triton12QueueGate(PTRITON12_QUEUE q)
{
    if (q->HasHwQueue) {
        AcquireSRWLockExclusive(&q->SubmitLock);
        const BOOL ok = t12HwQueueSubmit(q, 0, NULL);
        ReleaseSRWLockExclusive(&q->SubmitLock);
        return ok;
    }
    if (!q->pDrainFence || !q->hKMContext || !q->pDev || !q->HasGateQueue ||
        !q->GateRingPlus1) {
        static LONG miss;
        if (miss < 4) { InterlockedIncrement(&miss);
            TR_LOG("12.QueueGate: UNGATED queue %p (no fence, context, gate "
                   "queue or gate ring)", (void *)q); }
        return FALSE;
    }

    UINT64 v;
    HRESULT hr = t12DrainSignal(q, &v);
    if (FAILED(hr)) {
        TR_LOG("12.QueueGate: drain Signal FAILED 0x%08lx v=%llu",
               (unsigned long)hr, (unsigned long long)v);
        return FALSE;
    }

    struct t12_gate_submit gate = { .q = q };
    if (!npt_d3d12_ecl_gate_arm(q->pDrainFence, q->GateRingPlus1 - 1, v,
                                t12GateSubmit, &gate)) {
        static LONG armFail;
        if (armFail < 8) { InterlockedIncrement(&armFail);
            TR_LOG("12.QueueGate: gate arm FAILED v=%llu -- fences will run "
                   "EARLY for this batch", (unsigned long long)v); }
        return FALSE;
    }

    /* The gate itself: what dxgkrnl queues on the context after this wait
     * (the monitored-fence signals of the runtime, a present) runs when the
     * host has answered the submission. */
    struct wddm_exec_context_virtual ctx = { .d3d = (uintptr_t)q->hKMContext };
    NTSTATUS status = wddm_wait_syncs_from_gpu(q->pDev->Km.pWddm, &ctx, 1,
                                               &q->GateQueue.hw.progress_fence.handle,
                                               &gate.id);
    if (!NT_SUCCESS(status)) {
        static LONG subFail;
        if (subFail < 8) { InterlockedIncrement(&subFail);
            TR_LOG("12.QueueGate: wait FAILED 0x%08lx -- fences will run "
                   "EARLY for this batch", (unsigned long)status); }
        return FALSE;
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
 * never calls pfnWaitForFence, so t12WaitForFence exists only in case some
 * runtime one day does.  On real hardware that costs nothing, because the GPU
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
 * It also serialises async compute against graphics, so the overlap is lost.
 * NPT_DEBUG=no_d3d12_xqueue_order turns it off. */
static BOOL
t12XQueueOrderEnabled(void)
{
    npt_env_init();
    return !NPT_DEBUG(NO_D3D12_XQUEUE_ORDER);
}

static void
t12OrderAgainstSiblings(PTRITON12_QUEUE q)
{
    PTRITON12_DEVICE p = q->pDev;
    if (!p || !p->QueueLockInit || !t12XQueueOrderEnabled())
        return;

    /* Snapshot under the lock, then issue the waits outside it:
     * ID3D12CommandQueue_Wait goes to the host over the wire, and holding a
     * lock across that would serialise every queue in the process on it. */
    ID3D12Fence *fences[TRITON12_MAX_QUEUES];
    UINT64 values[TRITON12_MAX_QUEUES];
    UINT slots[TRITON12_MAX_QUEUES];
    UINT n = 0;

    EnterCriticalSection(&p->QueueLock);
    for (UINT i = 0; i < p->QueueCount; i++) {
        PTRITON12_QUEUE s = (PTRITON12_QUEUE)p->Queues[i];
        if (!s || s == q || !s->pDrainFence)
            continue;
        /* A stale (lower) value only means a weaker edge this time, never
         * a wrong one.  DrainVisible carries only values whose Signal is
         * already encoded into the wire ring (t12DrainSignal), so waiting
         * on it cannot deadlock. */
        const UINT64 v = t12Load64(&s->DrainVisible);
        if (v == 0 || s->Slot >= TRITON12_MAX_QUEUES ||
            v <= q->XQueueSeen[s->Slot])
            continue;
        q->XQueueSeen[s->Slot] = v;
        /* Held across the Wait below: the sibling may be destroyed once
         * the lock is dropped. */
        ID3D12Fence_AddRef(s->pDrainFence);
        fences[n] = s->pDrainFence;
        values[n] = v;
        slots[n]  = s->Slot;
        n++;
    }
    LeaveCriticalSection(&p->QueueLock);

    for (UINT i = 0; i < n; i++) {
        HRESULT hr = ID3D12CommandQueue_Wait(q->pQueue, fences[i], values[i]);
        static LONG s_n;
        LONG ln = InterlockedIncrement(&s_n);
        if (ln <= 8 || (ln & 1023) == 0)
            TR_LOG("12.XQueueOrder #%ld: queue %u waits on queue %u drain "
                   "v=%llu -> 0x%08lx", (long)ln, q->Slot, slots[i],
                   (unsigned long long)values[i], (unsigned long)hr);
        ID3D12Fence_Release(fences[i]);
    }
}

static VOID APIENTRY
t12ExecuteCommandLists(D3D12DDI_HCOMMANDQUEUE hQueue, UINT Count,
                       const D3D12DDI_HCOMMANDLIST *pCommandLists)
{
    PTRITON12_QUEUE q = (PTRITON12_QUEUE)hQueue.pDrvPrivate;
    if (!q || !q->pQueue || !Count || !pCommandLists ||
        triton12ReportLost(q->pDev))
        return;

    /* Before the batch reaches the host, not after: the wait has to be on the
     * host queue's timeline ahead of this batch's work. */
    UINT64 start = 0;
    if (q->HasHwQueue)
        AcquireSRWLockExclusive(&q->SubmitLock);
    else
        t12OrderAgainstSiblings(q);

    /* Forwarded in stack-sized chunks: a heap allocation that could fail
     * would drop the whole batch. */
    ID3D12CommandList *lists[64];
    UINT n = 0, total = 0;
    for (UINT i = 0; i < Count; i++) {
        PTRITON12_LIST l = (PTRITON12_LIST)pCommandLists[i].pDrvPrivate;
        if (l && l->pList)
            lists[n++] = (ID3D12CommandList *)l->pList;
        if (n == ARRAYSIZE(lists) || (i + 1 == Count && n)) {
            if (q->HasHwQueue && !start) {
                start = ++q->StartValue;
                ID3D12CommandQueue_Wait(q->pQueue, q->pStartFence, start);
            }
            ID3D12CommandQueue_ExecuteCommandLists(q->pQueue, n, lists);
            total += n;
            n = 0;
        }
    }
    TR_LOG_HOT("12.ExecuteCommandLists: %u list(s)", total);
    if (q->HasHwQueue) {
        if (total)
            t12HwQueueSubmit(q, start, NULL);
        ReleaseSRWLockExclusive(&q->SubmitLock);
    } else if (total) {
        triton12QueueGate(q);
    }
}

static void APIENTRY
t12SignalFence(D3D12DDI_HCOMMANDQUEUE hQueue, D3D12DDIARG_FENCE_OPERATION *pOp)
{
    /* Out: the adapters to broadcast the operation to, one node here. */
    if (pOp)
        pOp->PhysicalAdapterMask = 1;
    PTRITON12_QUEUE q = (PTRITON12_QUEUE)hQueue.pDrvPrivate;
    PTRITON12_FENCE f = pOp ? (PTRITON12_FENCE)pOp->Fence.pDrvPrivate : NULL;
    if (!q || !q->pQueue || !f || !f->pFence)
        return;

    /* A signal is what another queue waits on, so it must not reach the
     * host ahead of a tile mapping the waiter's work will consume. */
    t12TileMapOrder(q);

    /* Forward to the inner queue so the host GPU timeline carries the
     * signal.  No CPU wait here: the runtime services app fences through
     * dxgkrnl monitored-fence packets on the queue's kernel context,
     * which the per-ECL gates (triton12QueueGate) hold to real GPU
     * completion.  (In practice the runtime never calls this DDI on this
     * driver -- kernel packets carry the fence model -- but the forward
     * keeps the host timeline correct if it ever does.) */
    HRESULT hr = ID3D12CommandQueue_Signal(q->pQueue, f->pFence, pOp->Value);
    TR_LOG_HOT("12.SignalFence: v=%llu -> 0x%08lx",
           (unsigned long long)pOp->Value, (unsigned long)hr);
    (void)hr;
}

static void APIENTRY
t12WaitForFence(D3D12DDI_HCOMMANDQUEUE hQueue, D3D12DDIARG_FENCE_OPERATION *pOp)
{
    if (pOp)
        pOp->PhysicalAdapterMask = 1;
    PTRITON12_QUEUE q = (PTRITON12_QUEUE)hQueue.pDrvPrivate;
    PTRITON12_FENCE f = pOp ? (PTRITON12_FENCE)pOp->Fence.pDrvPrivate : NULL;
    if (!q || !q->pQueue || !f || !f->pFence)
        return;
    HRESULT hr = ID3D12CommandQueue_Wait(q->pQueue, f->pFence, pOp->Value);
    TR_LOG_HOT("12.WaitForFence: v=%llu -> 0x%08lx",
           (unsigned long long)pOp->Value, (unsigned long)hr);
    (void)hr; /* only consumed by TR_LOG_HOT, which compiles out by default */
}

static HRESULT APIENTRY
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

void
triton12InstallQueueDeviceFuncs0062(D3D12DDI_DEVICE_FUNCS_CORE_0062 *t)
{
    t->pfnCalcPrivateCommandQueueSize = t12CalcPrivateCommandQueueSize0050;
    t->pfnCreateCommandQueue          = t12CreateCommandQueue0050;
}

void
triton12InstallQueueDeviceFuncs0033(D3D12DDI_DEVICE_FUNCS_CORE_0033 *t)
{
    t->pfnCalcPrivateCommandQueueSize = t12CalcPrivateCommandQueueSize0023;
    t->pfnCreateCommandQueue          = t12CreateCommandQueue0023;
}

void
triton12InstallQueueDeviceFuncs(D3D12DDI_DEVICE_FUNCS_CORE_0022 *t)
{
    t->pfnCalcPrivateCommandQueueSize = t12CalcPrivateCommandQueueSize;
    t->pfnCreateCommandQueue          = t12CreateCommandQueue;
    t->pfnDestroyCommandQueue         = t12DestroyCommandQueue;
}

/* Tile mappings.  A reserved resource the host backs sparsely
 * (r->TiledHost, see tritonResource12.c) gets UpdateTileMappings and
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

/* The wire UpdateTileMappings is fire-and-forget and nothing downstream
 * orders it: an app fence placed after it retires on the KMD, which says
 * nothing about the host, and t12OrderAgainstSiblings only edges sibling
 * queues against this queue's ECL drains.  A copy queue's tile fills can
 * therefore reach the host before the map does and land on a tile that is
 * still unmapped (seen as black terrain).
 *
 * The host applies the mapping when the queue's ring decodes the command,
 * and publishes its decode position into that ring's shared memory.  So
 * record where the update sits, and have anything that could consume it
 * from a DIFFERENT ring carry an ordering edge to that position: the host
 * holds that ring at the edge until the mapping is applied, and this
 * thread never waits.  Work submitted on the mapping queue itself is
 * behind the update in its own ring and needs nothing, and an
 * ExecuteCommandLists on any queue already orders itself after every
 * ring's tail (npt_overrides_d3d12_queue.c); what is left to edge are
 * Signals and further mapping updates.
 *
 * Unmaps carry an edge too.  Reading an unmapped tile is undefined, so an
 * unmap racing dependent work needs no ordering of its own -- but a later
 * map of the same tiles from another queue does, and the edge is the only
 * thing that orders it against the unmap. */
static void
t12TileMapPublish(PTRITON12_QUEUE q)
{
    PTRITON12_DEVICE p = q->pDev;
    UINT32 seqno = 0;
    struct npt_ring *ring = npt_com_object_ring_seqno(q->pQueue, &seqno);
    if (!p || !p->QueueLockInit || !ring)
        return;
    EnterCriticalSection(&p->QueueLock);
    p->TileMapRing = ring;
    p->TileMapSeqno = seqno;
    LeaveCriticalSection(&p->QueueLock);
}

static void
t12TileMapOrder(PTRITON12_QUEUE q)
{
    PTRITON12_DEVICE p = q->pDev;
    if (!p || !p->QueueLockInit)
        return;
    struct npt_ring *ring = npt_com_object_ring_seqno(q->pQueue, NULL);
    /* Under QueueLock: the queue which published the edge clears it under
     * the same lock before its ring goes. */
    EnterCriticalSection(&p->QueueLock);
    struct npt_ring *edge = p->TileMapRing;
    if (edge && ring && edge != ring)
        npt_ring_order_after_ring(ring, edge, p->TileMapSeqno);
    LeaveCriticalSection(&p->QueueLock);
}

static VOID APIENTRY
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
    if (h && !h->pHeap && NumRanges) {
        /* The pool fell back to a committed resource: there is no host
         * heap to map into, and NULL with ranges is invalid on the host. */
        static LONG onceH;
        if (!InterlockedExchange(&onceH, 1))
            TR_LOG("12.UpdateTileMappings: the tile pool has no host heap; "
                   "mapping dropped");
        return;
    }
    if (r && r->TiledHost && r->pResource && q && q->pQueue) {
        static LONG onceF;
        if (!InterlockedExchange(&onceF, 1))
            TR_LOG("12.UpdateTileMappings: forwarding to the host (sparse "
                   "backing; regions=%u ranges=%u)", NumRegions, NumRanges);
        /* Against a pending edge from another queue, so mappings apply in
         * the order the app issued them. */
        t12TileMapOrder(q);
        const UINT64 start = q->HasHwQueue ? triton12HwQueueBatchBegin(q) : 0;
        ID3D12CommandQueue_UpdateTileMappings(
            q->pQueue, r->pResource, NumRegions,
            (const D3D12_TILED_RESOURCE_COORDINATE *)pCoords,
            (const D3D12_TILE_REGION_SIZE *)pSizes,
            h ? h->pHeap : NULL, NumRanges,
            (const D3D12_TILE_RANGE_FLAGS *)pRangeFlags,
            pHeapStartOffsets, pRangeTileCounts,
            (D3D12_TILE_MAPPING_FLAGS)Flags);
        if (q->HasHwQueue)
            triton12HwQueueBatchEnd(q, start);
        t12TileMapPublish(q);
        return;
    }
    static LONG once;
    if (!InterlockedExchange(&once, 1))
        TR_LOG("12.UpdateTileMappings: no-op (committed-backing shim; "
               "regions=%u ranges=%u)", NumRegions, NumRanges);
}

static VOID APIENTRY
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
    if (d && d->TiledHost && s && s->TiledHost && q && q->pQueue) {
        static LONG onceF;
        if (!InterlockedExchange(&onceF, 1))
            TR_LOG("12.CopyTileMappings: forwarding to the host (sparse backing)");
        t12TileMapOrder(q);
        const UINT64 start = q->HasHwQueue ? triton12HwQueueBatchBegin(q) : 0;
        ID3D12CommandQueue_CopyTileMappings(
            q->pQueue, d->pResource,
            (const D3D12_TILED_RESOURCE_COORDINATE *)pDstCoord, s->pResource,
            (const D3D12_TILED_RESOURCE_COORDINATE *)pSrcCoord,
            (const D3D12_TILE_REGION_SIZE *)pSize,
            (D3D12_TILE_MAPPING_FLAGS)Flags);
        if (q->HasHwQueue)
            triton12HwQueueBatchEnd(q, start);
        t12TileMapPublish(q);
        return;
    }
    static LONG once;
    if (!InterlockedExchange(&once, 1))
        TR_LOG("12.CopyTileMappings: no-op (committed-backing shim)");
}

void
triton12InstallQueueFuncs(D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001 *t)
{
    t->pfnExecuteCommandLists = t12ExecuteCommandLists;
    t->pfnSignalFence         = t12SignalFence;
    t->pfnWaitForFence        = t12WaitForFence;
    t->pfnUpdateTileMappings  = t12UpdateTileMappings;
    t->pfnCopyTileMappings    = t12CopyTileMappings;
}
