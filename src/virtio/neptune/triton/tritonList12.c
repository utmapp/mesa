/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D12 DDI command allocators + command lists: mostly 1:1 forwards to
 * the inner ID3D12GraphicsCommandList wrapper with mechanical struct
 * translation.
 *
 * pfnCreateCommandList MUST hand the runtime a command-list DDI table
 * via pfnSetCommandListDDITableCb, using the D3D12DDI_HRTTABLE captured
 * in pfnFillDDITable; without it the runtime's first dispatch jumps
 * through a NULL table.
 */

#include "triton12.h"
#include "triton_log.h"

#include "npt_env.h"
#include "tritonDdiGen12.h"


static D3D12_COMMAND_LIST_TYPE
t12ListApiType(D3D12DDI_COMMAND_LIST_TYPE Type,
               D3D12DDI_COMMAND_QUEUE_FLAGS QueueFlags)
{
    if (Type == D3D12DDI_COMMAND_LIST_TYPE_BUNDLE)
        return D3D12_COMMAND_LIST_TYPE_BUNDLE;
    /* 3D FIRST: direct lists carry 3D|COMPUTE|COPY (see
     * t12QueueFlagsToApiType -- compute-first hung the GPU). */
    if (QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_3D)
        return D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_COMPUTE)
        return D3D12_COMMAND_LIST_TYPE_COMPUTE;
    if (QueueFlags & D3D12DDI_COMMAND_QUEUE_FLAG_COPY)
        return D3D12_COMMAND_LIST_TYPE_COPY;
    return D3D12_COMMAND_LIST_TYPE_DIRECT;
}

/* Hand the runtime the list's dispatch table (direct or bundle), captured
 * in pfnFillDDITable. */
static void
t12ListSetTable(PTRITON12_DEVICE p, D3D12DDI_COMMAND_LIST_TYPE type,
                D3D12DDI_HRTCOMMANDLIST hRTList)
{
    const UINT idx = (type == D3D12DDI_COMMAND_LIST_TYPE_BUNDLE) ? 1 : 0;
    p->pUMCallbacks->pfnSetCommandListDDITableCb(
        hRTList, p->pAdapter->hRTTableCmdList[idx]);
}

/* A failed host Reset/Close on a VOID DDI: without pfnSetErrorCb the API
 * call returns S_OK and the failure surfaces only later (a failed Reset at
 * Close, a failed Close as device removal at ExecuteCommandLists).  Logged
 * unconditionally, since the per-call traces compile out by default. */
static void
t12ListError(PTRITON12_LIST l, const char *what, HRESULT hr)
{
    TR_LOG("12.%s FAILED hr=0x%08lx list=%p tid=%lu", what,
           (unsigned long)hr, (void *)l, (unsigned long)GetCurrentThreadId());
    const D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 *cb = l->pDev->pUMCallbacks;
    if (l->hRTList.handle)
        cb->pfnSetCommandListErrorCb(l->hRTList, hr);
    else
        cb->pfnSetErrorCb(l->pDev->hRTDevice, hr);
}

/* ---------- command allocator ---------- */

SIZE_T APIENTRY
t12CalcPrivateCommandAllocatorSize(D3D12DDI_HDEVICE hDevice,
                                   const D3D12DDIARG_CREATECOMMANDALLOCATOR *pArgs)
{
    (void)hDevice; (void)pArgs;
    return sizeof(TRITON12_ALLOCATOR);
}

HRESULT APIENTRY
t12CreateCommandAllocator(D3D12DDI_HDEVICE hDevice,
                          const D3D12DDIARG_CREATECOMMANDALLOCATOR *pArgs)
{
    PTRITON12_DEVICE p = triton12Device(hDevice);
    PTRITON12_ALLOCATOR a =
        (PTRITON12_ALLOCATOR)pArgs->hDrvCommandAllocator.pDrvPrivate;
    memset(a, 0, sizeof(*a));
    HRESULT hr = ID3D12Device14_CreateCommandAllocator(
        p->pDev, t12ListApiType(pArgs->Type, pArgs->QueueFlags),
        &IID_ID3D12CommandAllocator, (void **)&a->pAlloc);
    TR_LOG_HR(hr, "12.CreateCommandAllocator: type=%d qflags=0x%x -> 0x%08lx",
           (int)pArgs->Type, (unsigned)pArgs->QueueFlags, (unsigned long)hr);
    return hr;
}

VOID APIENTRY
t12DestroyCommandAllocator(D3D12DDI_HDEVICE hDevice,
                           D3D12DDI_HCOMMANDALLOCATOR hAllocator)
{
    PTRITON12_ALLOCATOR a = (PTRITON12_ALLOCATOR)hAllocator.pDrvPrivate;
    (void)hDevice;
    if (a && a->pAlloc) {
        ID3D12CommandAllocator_Release(a->pAlloc);
        a->pAlloc = NULL;
    }
}

/* Unlike its Destroy sibling this slot takes no device handle. */
VOID APIENTRY
t12ResetCommandAllocator(D3D12DDI_HCOMMANDALLOCATOR hAllocator)
{
    PTRITON12_ALLOCATOR a = (PTRITON12_ALLOCATOR)hAllocator.pDrvPrivate;
    if (a && a->pAlloc)
        ID3D12CommandAllocator_Reset(a->pAlloc);
}

/* ---------- command pool / recorder (_0040) ---------- */

static UINT
t12PoolIndex(D3D12_COMMAND_LIST_TYPE t)
{
    return ((UINT)t < TRITON12_POOL_TYPES) ? (UINT)t : 0u;
}

SIZE_T APIENTRY
t12CalcPrivateCommandPoolSize(D3D12DDI_HDEVICE hDevice,
                              const D3D12DDIARG_CREATE_COMMAND_POOL_0040 *pArgs)
{
    (void)hDevice; (void)pArgs;
    return sizeof(TRITON12_POOL);
}

HRESULT APIENTRY
t12CreateCommandPool(D3D12DDI_HDEVICE hDevice,
                     const D3D12DDIARG_CREATE_COMMAND_POOL_0040 *pArgs,
                     D3D12DDI_HCOMMANDPOOL_0040 hPool)
{
    PTRITON12_POOL pool = (PTRITON12_POOL)hPool.pDrvPrivate;
    (void)hDevice; (void)pArgs;
    if (!pool)
        return E_INVALIDARG;
    memset(pool, 0, sizeof(*pool));
    return S_OK;
}

VOID APIENTRY
t12DestroyCommandPool(D3D12DDI_HDEVICE hDevice, D3D12DDI_HCOMMANDPOOL_0040 hPool)
{
    PTRITON12_POOL pool = (PTRITON12_POOL)hPool.pDrvPrivate;
    (void)hDevice;
    if (!pool)
        return;
    for (UINT i = 0; i < TRITON12_POOL_TYPES; i++) {
        if (pool->pAlloc[i]) {
            ID3D12CommandAllocator_Release(pool->pAlloc[i]);
            pool->pAlloc[i] = NULL;
        }
    }
}

VOID APIENTRY
t12ResetCommandPool(D3D12DDI_HDEVICE hDevice, D3D12DDI_HCOMMANDPOOL_0040 hPool)
{
    PTRITON12_POOL pool = (PTRITON12_POOL)hPool.pDrvPrivate;
    (void)hDevice;
    if (!pool)
        return;
    for (UINT i = 0; i < TRITON12_POOL_TYPES; i++)
        if (pool->pAlloc[i])
            ID3D12CommandAllocator_Reset(pool->pAlloc[i]);
}

static ID3D12CommandAllocator *
t12PoolAllocator(PTRITON12_DEVICE p, PTRITON12_POOL pool,
                 D3D12_COMMAND_LIST_TYPE type)
{
    const UINT i = t12PoolIndex(type);
    if (!pool->pAlloc[i]) {
        HRESULT hr = ID3D12Device14_CreateCommandAllocator(
            p->pDev, type, &IID_ID3D12CommandAllocator,
            (void **)&pool->pAlloc[i]);
        TR_LOG_HR(hr, "12.CommandPool: allocator for type %d -> 0x%08lx", (int)type,
               (unsigned long)hr);
        if (FAILED(hr))
            pool->pAlloc[i] = NULL;
    }
    return pool->pAlloc[i];
}

SIZE_T APIENTRY
t12CalcPrivateCommandRecorderSize(D3D12DDI_HDEVICE hDevice,
                                  const D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 *pArgs)
{
    (void)hDevice; (void)pArgs;
    return sizeof(TRITON12_RECORDER);
}

HRESULT APIENTRY
t12CreateCommandRecorder(D3D12DDI_HDEVICE hDevice,
                         const D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 *pArgs,
                         D3D12DDI_HCOMMANDRECORDER_0040 hRecorder)
{
    PTRITON12_RECORDER rec = (PTRITON12_RECORDER)hRecorder.pDrvPrivate;
    (void)hDevice;
    if (!rec || !pArgs)
        return E_INVALIDARG;
    memset(rec, 0, sizeof(*rec));
    rec->QueueFlags = pArgs->QueueFlags;
    return S_OK;
}

VOID APIENTRY
t12DestroyCommandRecorder(D3D12DDI_HDEVICE hDevice,
                          D3D12DDI_HCOMMANDRECORDER_0040 hRecorder)
{
    (void)hDevice; (void)hRecorder;
}

VOID APIENTRY
t12CommandRecorderSetCommandPoolAsTarget(D3D12DDI_HDEVICE hDevice,
                                         D3D12DDI_HCOMMANDRECORDER_0040 hRecorder,
                                         D3D12DDI_HCOMMANDPOOL_0040 hPool)
{
    PTRITON12_RECORDER rec = (PTRITON12_RECORDER)hRecorder.pDrvPrivate;
    (void)hDevice;
    if (rec)
        rec->pPool = (PTRITON12_POOL)hPool.pDrvPrivate;
}

/* ---------- command list ---------- */

SIZE_T APIENTRY
t12CalcPrivateCommandListSize(D3D12DDI_HDEVICE hDevice,
                              const D3D12DDIARG_CREATE_COMMAND_LIST_0001 *pArgs)
{
    (void)hDevice; (void)pArgs;
    return sizeof(TRITON12_LIST);
}

HRESULT APIENTRY
t12CreateCommandList(D3D12DDI_HDEVICE hDevice,
                     const D3D12DDIARG_CREATE_COMMAND_LIST_0001 *pArgs)
{
    PTRITON12_DEVICE p = triton12Device(hDevice);
    PTRITON12_LIST l =
        (PTRITON12_LIST)pArgs->hDrvCommandList.pDrvPrivate;
    PTRITON12_ALLOCATOR a =
        (PTRITON12_ALLOCATOR)pArgs->hDrvCommandAllocator.pDrvPrivate;
    memset(l, 0, sizeof(*l));
    l->pDev = p;
    l->hRTList = pArgs->hRTCommandList;

    HRESULT hr = ID3D12Device14_CreateCommandList(
        p->pDev, 0, t12ListApiType(pArgs->Type, pArgs->QueueFlags), a->pAlloc,
        NULL, &IID_ID3D12GraphicsCommandList10, (void **)&l->pList);
    TR_LOG_HR(hr, "12.CreateCommandList: type=%d qflags=0x%x -> 0x%08lx",
           (int)pArgs->Type, (unsigned)pArgs->QueueFlags, (unsigned long)hr);
    if (FAILED(hr))
        return hr;

    t12ListSetTable(p, pArgs->Type, pArgs->hRTCommandList);
    return S_OK;
}

SIZE_T APIENTRY
t12CalcPrivateCommandListSize0040(D3D12DDI_HDEVICE hDevice,
                                  const D3D12DDIARG_CREATE_COMMAND_LIST_0040 *pArgs)
{
    (void)hDevice; (void)pArgs;
    return sizeof(TRITON12_LIST);
}

/* No allocator rides the _0040 create: the host list is created against
 * the device's scratch allocator for its type and closed at once, and the
 * runtime's paired ResetCommandList (same ID) rebinds it to the recorder's
 * pool before anything is recorded. */
#define TRITON12_SCRATCH_RESET_EVERY 64

/* The list no longer references the empty recording it got at create (its
 * reset rebound it to the recorder's pool, or it is destroyed). */
static void
t12ScratchRelease(PTRITON12_DEVICE p, PTRITON12_LIST l)
{
    if (!p || !l->ScratchPoolPlus1)
        return;
    const UINT si = l->ScratchPoolPlus1 - 1;
    l->ScratchPoolPlus1 = 0;
    EnterCriticalSection(&p->ScratchLock);
    if (p->ScratchUsers[si] && --p->ScratchUsers[si] == 0 &&
        p->ScratchCreated[si] >= TRITON12_SCRATCH_RESET_EVERY &&
        p->pScratchAlloc[si]) {
        /* Every list created on it was closed at once and none of them
         * still holds what it recorded, so nothing of it is recording or
         * executing. */
        HRESULT hr = ID3D12CommandAllocator_Reset(p->pScratchAlloc[si]);
        TR_LOG_HR(hr, "12.ScratchReset: pool %u after %u lists -> 0x%08lx", si,
                  p->ScratchCreated[si], (unsigned long)hr);
        p->ScratchCreated[si] = 0;
    }
    LeaveCriticalSection(&p->ScratchLock);
}

HRESULT APIENTRY
t12CreateCommandList0040(D3D12DDI_HDEVICE hDevice,
                         const D3D12DDIARG_CREATE_COMMAND_LIST_0040 *pArgs,
                         D3D12DDI_HCOMMANDLIST hList,
                         D3D12DDI_HRTCOMMANDLIST hRTList)
{
    PTRITON12_DEVICE p = triton12Device(hDevice);
    PTRITON12_LIST l = (PTRITON12_LIST)hList.pDrvPrivate;
    memset(l, 0, sizeof(*l));
    l->pDev = p;
    l->hRTList = hRTList;
    const D3D12_COMMAND_LIST_TYPE type =
        t12ListApiType(pArgs->Type, pArgs->QueueFlags);
    l->ApiType = (UINT)type;

    /* The host list must be created against SOME allocator, and an
     * allocator may back only one RECORDING list at a time -- create
     * leaves the list recording until the Close below.  Two threads
     * creating lists of the same type would therefore collide on a
     * shared scratch allocator and the second create would fail, which
     * surfaces much later as recording sent to an object the host never
     * registered.  Hold ScratchLock across create+Close so the
     * scratch allocator backs one recording list at a time. */
    const UINT si = t12PoolIndex(type);
    HRESULT hr;
    EnterCriticalSection(&p->ScratchLock);
    if (!p->pScratchAlloc[si]) {
        HRESULT ahr = ID3D12Device14_CreateCommandAllocator(
            p->pDev, type, &IID_ID3D12CommandAllocator,
            (void **)&p->pScratchAlloc[si]);
        if (FAILED(ahr))
            p->pScratchAlloc[si] = NULL;
    }
    if (!p->pScratchAlloc[si]) {
        LeaveCriticalSection(&p->ScratchLock);
        return E_OUTOFMEMORY;
    }
    hr = ID3D12Device14_CreateCommandList(
        p->pDev, 0, type, p->pScratchAlloc[si], NULL,
        &IID_ID3D12GraphicsCommandList10, (void **)&l->pList);
    if (SUCCEEDED(hr)) {
        ID3D12GraphicsCommandList10_Close(l->pList);
        p->ScratchUsers[si]++;
        p->ScratchCreated[si]++;
        l->ScratchPoolPlus1 = si + 1;
    }
    LeaveCriticalSection(&p->ScratchLock);

    TR_LOG_HR(hr, "12.CreateCommandList(0040): type=%d qflags=0x%x id=%llu -> 0x%08lx",
           (int)pArgs->Type, (unsigned)pArgs->QueueFlags,
           (unsigned long long)pArgs->ID, (unsigned long)hr);
    if (FAILED(hr))
        return hr;
    l->AwaitingReset = TRUE;

    t12ListSetTable(p, pArgs->Type, hRTList);
    return S_OK;
}

VOID APIENTRY
t12ResetCommandList0040(D3D12DDI_HCOMMANDLIST hList,
                        const D3D12DDIARG_RESETCOMMANDLIST_0040 *pArgs)
{
    PTRITON12_LIST l = (PTRITON12_LIST)hList.pDrvPrivate;
    PTRITON12_RECORDER rec =
        pArgs ? (PTRITON12_RECORDER)pArgs->hDrvCommandRecorder.pDrvPrivate : NULL;
    if (!l || !l->pList || !l->pDev || !rec || !rec->pPool) {
        static LONG once;
        if (!InterlockedExchange(&once, 1))
            TR_LOG("12.ResetCommandList(0040): recorder %p has no target pool",
                   (void *)rec);
        return;
    }
    ID3D12CommandAllocator *alloc = t12PoolAllocator(
        l->pDev, rec->pPool, (D3D12_COMMAND_LIST_TYPE)l->ApiType);
    if (!alloc)
        return;
    l->RecordTid = GetCurrentThreadId();
    l->AwaitingReset = FALSE;
    HRESULT hr = ID3D12GraphicsCommandList10_Reset(l->pList, alloc, NULL);
    TR_LOG_HOT("12.ResetCommandList(0040) -> 0x%08lx", (unsigned long)hr);
    if (FAILED(hr))
        t12ListError(l, "ResetCommandList(0040)", hr);
    else
        t12ScratchRelease(l->pDev, l);
}

VOID APIENTRY
t12DestroyCommandList(D3D12DDI_HDEVICE hDevice, D3D12DDI_HCOMMANDLIST hList)
{
    PTRITON12_LIST l = (PTRITON12_LIST)hList.pDrvPrivate;
    (void)hDevice;
    if (!l)
        return;
    if (l->pList) {
        ID3D12GraphicsCommandList10_Release(l->pList);
        l->pList = NULL;
    }
    t12ScratchRelease(l->pDev, l);
}

/* ---------- list table (D3D12DDI_COMMAND_LIST_FUNCS_3D_0022) ---------- */

VOID APIENTRY
t12CloseCommandList(D3D12DDI_HCOMMANDLIST hList)
{
    PTRITON12_LIST l = (PTRITON12_LIST)hList.pDrvPrivate;
    if (l->AwaitingReset) {
        /* R4 create-then-close never saw its paired reset: the host list
         * is already closed, so this close is a no-op and anything the
         * runtime recorded in between was lost.  Loud, once. */
        static LONG once;
        if (!InterlockedExchange(&once, 1))
            TR_LOG("12.CloseCommandList: list %p closed without a reset after "
                   "its _0040 create", (void *)l);
        return;
    }
    t12ListStampTid(l);
    HRESULT hr = ID3D12GraphicsCommandList10_Close(l->pList);
    TR_LOG_HOT("12.CloseCommandList -> 0x%08lx", (unsigned long)hr);
    if (FAILED(hr))
        t12ListError(l, "CloseCommandList", hr);
}

VOID APIENTRY
t12ResetCommandList(D3D12DDI_HCOMMANDLIST hList,
                    const D3D12DDIARG_RESETCOMMANDLIST *pArgs)
{
    PTRITON12_LIST l = (PTRITON12_LIST)hList.pDrvPrivate;
    PTRITON12_ALLOCATOR a =
        (PTRITON12_ALLOCATOR)pArgs->hDrvCommandAllocator.pDrvPrivate;
    l->RecordTid = GetCurrentThreadId();
    HRESULT hr = ID3D12GraphicsCommandList10_Reset(l->pList, a->pAlloc, NULL);
    TR_LOG_HOT("12.ResetCommandList -> 0x%08lx", (unsigned long)hr);
    if (FAILED(hr))
        t12ListError(l, "ResetCommandList", hr);
}

VOID APIENTRY
t12CopyBufferRegion(D3D12DDI_HCOMMANDLIST hList,
                    D3D12DDIARG_BUFFER_PLACEMENT Dst,
                    D3D12DDIARG_BUFFER_PLACEMENT Src, UINT64 SrcBytes)
{
    PTRITON12_LIST l = (PTRITON12_LIST)hList.pDrvPrivate;
    PTRITON12_RESOURCE dst =
        (PTRITON12_RESOURCE)Dst.BaseAddress.UMD.hResource.pDrvPrivate;
    PTRITON12_RESOURCE src =
        (PTRITON12_RESOURCE)Src.BaseAddress.UMD.hResource.pDrvPrivate;
    ID3D12GraphicsCommandList10_CopyBufferRegion(
        l->pList, dst->pResource, Dst.BaseAddress.UMD.Offset,
        src->pResource, Src.BaseAddress.UMD.Offset, SrcBytes);
}

/* ID3D12GraphicsCommandList1::AtomicCopyBufferUINT{,64} arrive here, with
 * their dependent resources lowered to ATOMIC_COPY ranged barriers ahead
 * of the call.  The host list records those in order with this copy, so
 * the copy is forwarded without a dependency list. */
VOID APIENTRY
t12AtomicCopyBufferRegion(D3D12DDI_HCOMMANDLIST hList,
                          D3D12DDIARG_BUFFER_PLACEMENT Dst,
                          D3D12DDIARG_BUFFER_PLACEMENT Src, UINT64 SrcBytes)
{
    PTRITON12_LIST l = (PTRITON12_LIST)hList.pDrvPrivate;
    PTRITON12_RESOURCE dst =
        (PTRITON12_RESOURCE)Dst.BaseAddress.UMD.hResource.pDrvPrivate;
    PTRITON12_RESOURCE src =
        (PTRITON12_RESOURCE)Src.BaseAddress.UMD.hResource.pDrvPrivate;
    if (SrcBytes != 4 && SrcBytes != 8) {
        ID3D12GraphicsCommandList10_CopyBufferRegion(
            l->pList, dst->pResource, Dst.BaseAddress.UMD.Offset,
            src->pResource, Src.BaseAddress.UMD.Offset, SrcBytes);
        return;
    }
    if (SrcBytes == 8)
        ID3D12GraphicsCommandList10_AtomicCopyBufferUINT64(
            l->pList, dst->pResource, Dst.BaseAddress.UMD.Offset,
            src->pResource, Src.BaseAddress.UMD.Offset, 0, NULL, NULL);
    else
        ID3D12GraphicsCommandList10_AtomicCopyBufferUINT(
            l->pList, dst->pResource, Dst.BaseAddress.UMD.Offset,
            src->pResource, Src.BaseAddress.UMD.Offset, 0, NULL, NULL);
}

VOID APIENTRY
t12ResourceBarrier(D3D12DDI_HCOMMANDLIST hList, UINT Count,
                   const D3D12DDIARG_RESOURCE_BARRIER_0022 *pBarriers)
{
    PTRITON12_LIST l = (PTRITON12_LIST)hList.pDrvPrivate;
    if (!Count || !pBarriers)
        return;

    /* Forwarded in stack-sized chunks: a heap allocation that could fail
     * would drop every barrier of the call. */
    D3D12_RESOURCE_BARRIER bar[32];
    UINT n = 0;
    for (UINT i = 0; i < Count; i++) {
        if (n == ARRAYSIZE(bar)) {
            ID3D12GraphicsCommandList10_ResourceBarrier(l->pList, n, bar);
            n = 0;
        }
        const D3D12DDIARG_RESOURCE_BARRIER_0022 *b = &pBarriers[i];
        memset(&bar[n], 0, sizeof(bar[n]));
        switch (b->Type) {
        case D3D12DDI_RESOURCE_BARRIER_TYPE_TRANSITION: {
            PTRITON12_RESOURCE r =
                (PTRITON12_RESOURCE)b->Transition.hResource.pDrvPrivate;
            if (!r || !r->pResource)
                continue;
            bar[n].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            bar[n].Flags = (D3D12_RESOURCE_BARRIER_FLAGS)b->Flags;
            bar[n].Transition.pResource = r->pResource;
            bar[n].Transition.Subresource = b->Transition.Subresource;
            bar[n].Transition.StateBefore =
                (D3D12_RESOURCE_STATES)b->Transition.StateBefore;
            bar[n].Transition.StateAfter =
                (D3D12_RESOURCE_STATES)b->Transition.StateAfter;
            n++;
            break;
        }
        case D3D12DDI_RESOURCE_BARRIER_TYPE_UAV: {
            PTRITON12_RESOURCE r =
                (PTRITON12_RESOURCE)b->UAV.hResource.pDrvPrivate;
            bar[n].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            bar[n].UAV.pResource = (r && r->pResource) ? r->pResource : NULL;
            n++;
            break;
        }
        case D3D12DDI_RESOURCE_BARRIER_TYPE_ALIASING:
            /* Deprecated two-resource form (pre-0022 runtimes): the 0022
             * union doesn't carry its payload; emit the conservative
             * all-memory aliasing barrier. */
            bar[n].Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
            bar[n].Aliasing.pResourceBefore = NULL;
            bar[n].Aliasing.pResourceAfter = NULL;
            n++;
            break;
        case D3D12DDI_RESOURCE_BARRIER_TYPE_0022_RANGED: {
            /* App AliasingBarrier arrives as RANGED + FLAG_0022_ALIASING
             * in the 0022 revision.  Dropping these left placed-resource
             * aliasing unordered on the host, so forward them as API
             * aliasing barriers.  NULL before/after = conservative
             * all-aliased-memory barrier; the specific resource is a
             * refinement, correctness only needs the flush. */
            if (b->Flags & D3D12DDI_RESOURCE_BARRIER_FLAG_0022_ALIASING) {
                PTRITON12_RESOURCE r = (PTRITON12_RESOURCE)
                    b->Ranged.hResource.pDrvPrivate;
                bar[n].Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
                bar[n].Aliasing.pResourceBefore = NULL;
                bar[n].Aliasing.pResourceAfter =
                    (r && r->pResource) ? r->pResource : NULL;
                n++;
            }
            /* Non-aliasing ranged barriers (atomic-copy dependencies, see
             * t12AtomicCopyBufferRegion) have no API equivalent;
             * submission order covers them. */
            break;
        }
        default:
            break;
        }
    }
    if (n)
        ID3D12GraphicsCommandList10_ResourceBarrier(l->pList, n, bar);
}

/* ---------- command signatures (ExecuteIndirect) ----------
 *
 * A stubbed ExecuteIndirect drops draws silently rather than failing, so
 * a title that issues its bulk geometry this way renders a near-empty
 * scene at inflated frame rates.  The DDI argument-desc layout matches
 * the API struct field-for-field and the two enums agree by value, so
 * the desc array passes through with a cast. */

typedef struct TRITON12_CMDSIG
{
    ID3D12CommandSignature *pSig;
} TRITON12_CMDSIG;

/* Defined later in this file / in tritonPipeline12.c. */
static PTRITON12_LIST t12List(D3D12DDI_HCOMMANDLIST h);

SIZE_T APIENTRY
t12CalcPrivateCommandSignatureSize(
    D3D12DDI_HDEVICE hDevice,
    const D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 *pArgs)
{
    (void)hDevice; (void)pArgs;
    return sizeof(TRITON12_CMDSIG);
}

HRESULT APIENTRY
t12CreateCommandSignature(D3D12DDI_HDEVICE hDevice,
                          const D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 *pArgs,
                          D3D12DDI_HCOMMANDSIGNATURE hSig)
{
    PTRITON12_DEVICE p = triton12Device(hDevice);
    TRITON12_CMDSIG *s = (TRITON12_CMDSIG *)hSig.pDrvPrivate;
    memset(s, 0, sizeof(*s));

    D3D12_COMMAND_SIGNATURE_DESC d;
    memset(&d, 0, sizeof(d));
    d.ByteStride = pArgs->ByteStride;
    d.NumArgumentDescs = pArgs->NumArgumentDescs;
    d.pArgumentDescs =
        (const D3D12_INDIRECT_ARGUMENT_DESC *)pArgs->pArgumentDescs;
    d.NodeMask = 0;

    ID3D12RootSignature *rs = triton12RootSig(pArgs->hRootSignature);
    HRESULT hr = ID3D12Device14_CreateCommandSignature(
        p->pDev, &d, rs, &IID_ID3D12CommandSignature, (void **)&s->pSig);
    TR_LOG_HR(hr, "12.CreateCommandSignature: stride=%u nargs=%u rs=%p -> 0x%08lx",
           pArgs->ByteStride, pArgs->NumArgumentDescs, (void *)rs,
           (unsigned long)hr);
    return hr;
}

VOID APIENTRY
t12DestroyCommandSignature(D3D12DDI_HDEVICE hDevice,
                           D3D12DDI_HCOMMANDSIGNATURE hSig)
{
    TRITON12_CMDSIG *s = (TRITON12_CMDSIG *)hSig.pDrvPrivate;
    (void)hDevice;
    if (s && s->pSig) {
        ID3D12CommandSignature_Release(s->pSig);
        s->pSig = NULL;
    }
}

VOID APIENTRY
t12ClearRootArguments(D3D12DDI_HCOMMANDLIST hList)
{
    /* Runtime housekeeping notification on list reset; the host list is
     * freshly Reset at the same point, so there is nothing to clear. */
    (void)hList;
}

VOID APIENTRY
t12ExecuteIndirect(D3D12DDI_HCOMMANDLIST hList,
                   D3D12DDI_HCOMMANDSIGNATURE hSig, UINT MaxCommandCount,
                   D3D12DDIARG_BUFFER_PLACEMENT ArgumentBuffer,
                   D3D12DDIARG_BUFFER_PLACEMENT CountBuffer)
{
    PTRITON12_LIST l = t12List(hList);
    TRITON12_CMDSIG *s = (TRITON12_CMDSIG *)hSig.pDrvPrivate;
    PTRITON12_RESOURCE arg = (PTRITON12_RESOURCE)
        ArgumentBuffer.BaseAddress.UMD.hResource.pDrvPrivate;
    PTRITON12_RESOURCE cnt = (PTRITON12_RESOURCE)
        CountBuffer.BaseAddress.UMD.hResource.pDrvPrivate;
    if (!s || !s->pSig || !arg || !arg->pResource)
        return;
    ID3D12GraphicsCommandList10_ExecuteIndirect(
        l->pList, s->pSig, MaxCommandCount, arg->pResource,
        ArgumentBuffer.BaseAddress.UMD.Offset,
        (cnt && cnt->pResource) ? cnt->pResource : NULL,
        CountBuffer.BaseAddress.UMD.Offset);
}

/* ---------- draw path ---------- */


/* Report recording-thread migrations (see TRITON12_LIST.RecordTid).
 * Called from the hot list entries, so the whole check sits behind
 * NPT_DEBUG=d3d12_list_migration. */
void
t12ListStampTid(PTRITON12_LIST l)
{
    if (!NPT_DEBUG(D3D12_LIST_MIGRATION))
        return;
    DWORD tid = GetCurrentThreadId();
    if (l->RecordTid == 0) {
        l->RecordTid = tid;
        return;
    }
    if (l->RecordTid != tid) {
        static LONG s_migrations;
        LONG n = InterlockedIncrement(&s_migrations);
        if (n <= 16 || (n & 1023) == 0)
            TR_LOG("12.list MIGRATION #%ld: list=%p tid %lu -> %lu",
                   (long)n, (void *)l, (unsigned long)l->RecordTid,
                   (unsigned long)tid);
        l->RecordTid = tid;
    }
}

static PTRITON12_LIST
t12List(D3D12DDI_HCOMMANDLIST h)
{
    return (PTRITON12_LIST)h.pDrvPrivate;
}

VOID APIENTRY
t12SetDescriptorHeaps(D3D12DDI_HCOMMANDLIST hList, UINT Num,
                      D3D12DDI_HDESCRIPTORHEAP *pHeaps)
{
    PTRITON12_LIST l = t12List(hList);
    if (!Num || !pHeaps)
        return;
    ID3D12DescriptorHeap *heaps[2];
    UINT n = 0;
    for (UINT i = 0; i < Num && n < 2; i++) {
        PTRITON12_DESCRIPTOR_HEAP h =
            (PTRITON12_DESCRIPTOR_HEAP)pHeaps[i].pDrvPrivate;
        if (h && h->pHeap)
            heaps[n++] = h->pHeap;
    }
    if (n)
        ID3D12GraphicsCommandList10_SetDescriptorHeaps(l->pList, n, heaps);
}

VOID APIENTRY
t12OMSetRenderTargets(D3D12DDI_HCOMMANDLIST hList, UINT Num,
                      const D3D12DDI_CPU_DESCRIPTOR_HANDLE *pRTs,
                      BOOL SingleHandle,
                      const D3D12DDI_CPU_DESCRIPTOR_HANDLE *pDSV)
{
    PTRITON12_LIST l = t12List(hList);
    /* Handles are host descriptor values computed from our host heap
     * starts + host increment: forward verbatim. */
    D3D12_CPU_DESCRIPTOR_HANDLE rts[8];
    D3D12_CPU_DESCRIPTOR_HANDLE dsv;
    UINT n = (Num > 8) ? 8 : Num;
    TR_LOG_HOT("12.OMSetRenderTargets: num=%u single=%d dsv=%d", Num, (int)SingleHandle,
           (int)(pDSV != NULL));
    /* SingleHandle: the API reads only rts[0] as a range start. */
    for (UINT i = 0; i < n && pRTs; i++)
        rts[i].ptr = (SIZE_T)pRTs[SingleHandle ? 0 : i].ptr;
    if (pDSV)
        dsv.ptr = (SIZE_T)pDSV->ptr;
    ID3D12GraphicsCommandList10_OMSetRenderTargets(
        l->pList, n, (n && pRTs) ? rts : NULL, SingleHandle,
        pDSV ? &dsv : NULL);
}

static void
t12CopyLocation(const D3D12DDIARG_BUFFER_PLACEMENT *pBP,
                D3D12DDIARG_PLACED_RESOURCE Placed,
                D3D12_TEXTURE_COPY_LOCATION *out)
{
    PTRITON12_RESOURCE r =
        (PTRITON12_RESOURCE)pBP->BaseAddress.UMD.hResource.pDrvPrivate;
    memset(out, 0, sizeof(*out));
    out->pResource = (r && r->pResource) ? r->pResource : NULL;
    if (Placed.Layout == D3D12DDI_RL_SELECT_SUBRESOURCE) {
        out->Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        out->SubresourceIndex = (UINT)pBP->BaseAddress.UMD.Offset;
    } else if (Placed.Layout == D3D12DDI_RL_PLACED_VIRTUAL_SUBRESOURCE_PITCHED) {
        /* Virtual sizes first, then the physical (block-aligned) ones the
         * footprint takes. */
        const D3D12DDIARG_VIRTUAL_SUBRESOURCE_PITCHED_LAYOUT *vl =
            (const D3D12DDIARG_VIRTUAL_SUBRESOURCE_PITCHED_LAYOUT *)Placed.pLayout;
        out->Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        out->PlacedFootprint.Offset = pBP->BaseAddress.UMD.Offset;
        if (vl) {
            out->PlacedFootprint.Footprint.Format = vl->Format;
            out->PlacedFootprint.Footprint.Width  = vl->PhysicalWidth;
            out->PlacedFootprint.Footprint.Height = vl->PhysicalHeight;
            out->PlacedFootprint.Footprint.Depth  = vl->PhysicalDepth;
            out->PlacedFootprint.Footprint.RowPitch = vl->Pitch;
        }
    } else {
        const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *pl =
            (const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *)Placed.pLayout;
        out->Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        out->PlacedFootprint.Offset = pBP->BaseAddress.UMD.Offset;
        if (pl) {
            out->PlacedFootprint.Footprint.Format = pl->Format;
            out->PlacedFootprint.Footprint.Width  = pl->PhysicalWidth;
            out->PlacedFootprint.Footprint.Height = pl->PhysicalHeight;
            out->PlacedFootprint.Footprint.Depth  = pl->PhysicalDepth;
            out->PlacedFootprint.Footprint.RowPitch = pl->Pitch;
        }
    }
}

VOID APIENTRY
t12CopyTextureRegion(D3D12DDI_HCOMMANDLIST hList,
                     const D3D12DDIARG_BUFFER_PLACEMENT *pDst,
                     D3D12DDIARG_PLACED_RESOURCE DstPlaced,
                     UINT DstX, UINT DstY, UINT DstZ,
                     const D3D12DDIARG_BUFFER_PLACEMENT *pSrc,
                     D3D12DDIARG_PLACED_RESOURCE SrcPlaced,
                     const D3D12DDI_BOX *pSrcBox)
{
    PTRITON12_LIST l = t12List(hList);
    if (!pDst || !pSrc)
        return;
    D3D12_TEXTURE_COPY_LOCATION dst, src;
    t12CopyLocation(pDst, DstPlaced, &dst);
    t12CopyLocation(pSrc, SrcPlaced, &src);
    if (!dst.pResource || !src.pResource)
        return;
    ID3D12GraphicsCommandList10_CopyTextureRegion(
        l->pList, &dst, DstX, DstY, DstZ, &src, (const D3D12_BOX *)pSrcBox);
}

#define T12_TILE_BYTES ((UINT64)D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES)

/* The DDI's tile-copy flags carry the API's values. */
C_ASSERT((UINT)D3D12DDI_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE ==
         (UINT)D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE);

/* ---------- CopyTiles ----------
 *
 * A resource the host backs sparsely takes the inner CopyTiles verbatim.
 * On the committed-backing shim the resource is a fully backed ordinary
 * texture, so the copy is open-coded as region copies: each tile of the
 * buffer maps to one standard-tile-shaped texel block of the
 * subresource, copied by one CopyTextureRegion each (the buffer's
 * per-tile layout is linear within the tile, which matches a footprint
 * of exactly one tile). */

VOID APIENTRY
t12CopyTiles(D3D12DDI_HCOMMANDLIST hList, D3D12DDI_HRESOURCE hRes,
             const D3D12DDI_TILED_RESOURCE_COORDINATE *pStart,
             const D3D12DDI_TILE_REGION_SIZE *pSize,
             D3D12DDI_HRESOURCE hBuffer, UINT64 BufferStartOffsetInBytes,
             D3D12DDI_TILE_COPY_FLAGS Flags)
{
    PTRITON12_LIST l = t12List(hList);
    PTRITON12_RESOURCE r = (PTRITON12_RESOURCE)hRes.pDrvPrivate;
    PTRITON12_RESOURCE b = (PTRITON12_RESOURCE)hBuffer.pDrvPrivate;
    if (!r || !r->pResource || !b || !b->pResource || !pStart || !pSize)
        return;

    if (r->TiledHost) {
        /* Sparsely backed on the host: it owns the tile addressing. */
        ID3D12GraphicsCommandList10_CopyTiles(
            l->pList, r->pResource,
            (const D3D12_TILED_RESOURCE_COORDINATE *)pStart,
            (const D3D12_TILE_REGION_SIZE *)pSize, b->pResource,
            BufferStartOffsetInBytes, (D3D12_TILE_COPY_FLAGS)Flags);
        return;
    }

    /* LINEAR_BUFFER_TO_SWIZZLED = buffer -> resource; otherwise (incl. no
     * flags, whose buffer-side "swizzled" order equals linear for a
     * committed resource) resource -> buffer. */
    const BOOL toResource =
        !!(Flags & D3D12DDI_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE);

    if (r->Desc.ResourceType == D3D12DDI_RT_BUFFER) {
        /* Reserved buffer: tiles are plain spans of tile-size bytes. */
        UINT64 resOff = (UINT64)pStart->X * T12_TILE_BYTES;
        UINT64 bytes = (UINT64)pSize->NumTiles * T12_TILE_BYTES;
        if (toResource)
            ID3D12GraphicsCommandList10_CopyBufferRegion(
                l->pList, r->pResource, resOff, b->pResource,
                BufferStartOffsetInBytes, bytes);
        else
            ID3D12GraphicsCommandList10_CopyBufferRegion(
                l->pList, b->pResource, BufferStartOffsetInBytes,
                r->pResource, resOff, bytes);
        return;
    }

    TRITON12_TILE_SHAPE tile;
    t12TileShape(r->Desc.Format, &tile);
    const UINT tw = tile.TexelW, th = tile.TexelH;
    const UINT mips = r->Desc.MipLevels ? r->Desc.MipLevels : 1;
    const UINT mip = pStart->Subresource % mips;
    const UINT mipW = (UINT)(r->Desc.Width >> mip) ? (UINT)(r->Desc.Width >> mip) : 1;
    const UINT mipH = (r->Desc.Height >> mip) ? (r->Desc.Height >> mip) : 1;
    const UINT gridW = (mipW + tw - 1) / tw; /* tiles per row */
    const UINT gridH = (mipH + th - 1) / th;

    /* Walk the region tile by tile: boxes x->y->z, linear runs row-major
     * from the start coordinate within one subresource. */
    UINT n = pSize->NumTiles;
    if (n > 16384) {
        TR_LOG("12.CopyTiles: clamping %u tiles to 16384", n);
        n = 16384;
    }
    UINT bw = pSize->UseBox ? pSize->Width : 0;
    UINT tx = pStart->X, ty = pStart->Y;
    static LONG once;
    if (!InterlockedExchange(&once, 1))
        TR_LOG("12.CopyTiles: %s %u tiles (box=%d) fmt=%d tile=%ux%u "
               "grid=%ux%u", toResource ? "buf->res" : "res->buf", n,
               (int)pSize->UseBox, (int)r->Desc.Format, tw, th, gridW, gridH);
    if (pStart->Z || (pSize->UseBox && pSize->Depth > 1)) {
        TR_LOG("12.CopyTiles: 3D tiled regions unsupported (z=%u depth=%u)",
               pStart->Z, pSize->UseBox ? pSize->Depth : 0);
        return;
    }
    for (UINT i = 0; i < n; i++) {
        if (ty >= gridH) {
            TR_LOG("12.CopyTiles: region leaves subresource (tile %u)", i);
            break;
        }
        /* An edge tile stops at the mip's physical edge: its texels rounded
         * up to whole blocks, as a block-compressed footprint and copy box
         * have to be. */
        const UINT be = tile.BlockEdge;
        const UINT physW = (mipW + be - 1) / be * be;
        const UINT physH = (mipH + be - 1) / be * be;
        const UINT x0 = tx * tw, y0 = ty * th;
        const UINT cw = (x0 + tw <= physW) ? tw : physW - x0;
        const UINT ch = (y0 + th <= physH) ? th : physH - y0;

        D3D12_TEXTURE_COPY_LOCATION tex, buf;
        memset(&tex, 0, sizeof(tex));
        memset(&buf, 0, sizeof(buf));
        tex.pResource = r->pResource;
        tex.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        tex.SubresourceIndex = pStart->Subresource;
        buf.pResource = b->pResource;
        buf.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        buf.PlacedFootprint.Offset =
            BufferStartOffsetInBytes + (UINT64)i * T12_TILE_BYTES;
        buf.PlacedFootprint.Footprint.Format = r->Desc.Format;
        buf.PlacedFootprint.Footprint.Width = cw;
        buf.PlacedFootprint.Footprint.Height = ch;
        buf.PlacedFootprint.Footprint.Depth = 1;
        buf.PlacedFootprint.Footprint.RowPitch = tile.RowBytes;

        if (toResource) {
            ID3D12GraphicsCommandList10_CopyTextureRegion(
                l->pList, &tex, x0, y0, 0, &buf, NULL);
        } else {
            D3D12_BOX box = {x0, y0, 0, x0 + cw, y0 + ch, 1};
            ID3D12GraphicsCommandList10_CopyTextureRegion(
                l->pList, &buf, 0, 0, 0, &tex, &box);
        }

        /* Advance: box regions wrap at the box width, linear runs wrap
         * at the subresource's tile-grid width. */
        tx++;
        if (pSize->UseBox ? (tx >= pStart->X + bw) : (tx >= gridW)) {
            tx = pSize->UseBox ? pStart->X : 0;
            ty++;
        }
    }
}



VOID APIENTRY
t12DiscardResource(D3D12DDI_HCOMMANDLIST hList, D3D12DDI_HRESOURCE hResource,
                   const D3D12DDIARG_DISCARD_RESOURCE_0003 *pArgs)
{
    PTRITON12_LIST l = t12List(hList);
    PTRITON12_RESOURCE r = (PTRITON12_RESOURCE)hResource.pDrvPrivate;
    if (!r || !r->pResource)
        return;
    D3D12_DISCARD_REGION region;
    region.NumRects = pArgs ? pArgs->NumRects : 0;
    region.pRects = pArgs ? (const D3D12_RECT *)pArgs->pRects : NULL;
    region.FirstSubresource = pArgs ? pArgs->FirstSubresource : 0;
    region.NumSubresources = pArgs ? pArgs->NumSubresources : 1;
    ID3D12GraphicsCommandList10_DiscardResource(l->pList, r->pResource,
                                              pArgs ? &region : NULL);
}

VOID APIENTRY
t12SetMarker(D3D12DDI_HCOMMANDLIST hList, UINT64 Marker)
{
    (void)hList; (void)Marker; /* profiling markers: no-op */
}

/* ---------- query heaps (device core) ---------- */

SIZE_T APIENTRY
t12CalcPrivateQueryHeapSize(D3D12DDI_HDEVICE hDevice,
                            const D3D12DDIARG_CREATE_QUERY_HEAP_0001 *pArgs)
{
    (void)hDevice; (void)pArgs;
    return sizeof(TRITON12_QUERYHEAP);
}

HRESULT APIENTRY
t12CreateQueryHeap(D3D12DDI_HDEVICE hDevice,
                   const D3D12DDIARG_CREATE_QUERY_HEAP_0001 *pArgs,
                   D3D12DDI_HQUERYHEAP hQueryHeap)
{
    PTRITON12_DEVICE p = triton12Device(hDevice);
    PTRITON12_QUERYHEAP q = (PTRITON12_QUERYHEAP)hQueryHeap.pDrvPrivate;
    memset(q, 0, sizeof(*q));
    D3D12_QUERY_HEAP_DESC desc;
    desc.Type = (D3D12_QUERY_HEAP_TYPE)pArgs->Type;
    desc.Count = pArgs->Count;
    desc.NodeMask = 0;
    HRESULT hr = ID3D12Device14_CreateQueryHeap(
        p->pDev, &desc, &IID_ID3D12QueryHeap, (void **)&q->pHeap);
    TR_LOG_HR(hr, "12.CreateQueryHeap: type=%d n=%u -> 0x%08lx",
           (int)pArgs->Type, pArgs->Count, (unsigned long)hr);
    return hr;
}

VOID APIENTRY
t12DestroyQueryHeap(D3D12DDI_HDEVICE hDevice, D3D12DDI_HQUERYHEAP hQueryHeap)
{
    PTRITON12_QUERYHEAP q = (PTRITON12_QUERYHEAP)hQueryHeap.pDrvPrivate;
    (void)hDevice;
    if (q && q->pHeap) {
        ID3D12QueryHeap_Release(q->pHeap);
        q->pHeap = NULL;
    }
}

/* ---------- _0025 .. _0033 list entries ----------
 *
 * OMSetDepthBounds, ResolveSubresourceRegion and WriteBufferImmediate
 * forward to the host list.  The rest stay stubs behind caps reported
 * off, which is safe only where the unsupported path is documented as
 * drop/sanitize (SetSamplePositions, the view-instance mask) or the
 * feature needs a create-time object that cannot exist (protected
 * session).  A zero cap does not make an entry unreachable: the runtime
 * still routes the call here, and for a cap it validates against
 * (WriteBufferImmediate) a zero report latches E_INVALIDARG on the
 * recording list instead of dropping the call. */

VOID APIENTRY
t12OMSetDepthBounds(D3D12DDI_HCOMMANDLIST hList, FLOAT Min, FLOAT Max)
{
    ID3D12GraphicsCommandList10_OMSetDepthBounds(t12List(hList)->pList, Min, Max);
}

VOID APIENTRY
t12SetSamplePositions(D3D12DDI_HCOMMANDLIST hList, UINT NumSamplesPerPixel,
                      UINT NumPixels, D3D12DDI_SAMPLE_POSITION *pPositions)
{
    /* D3D12DDI_SAMPLE_POSITION and D3D12_SAMPLE_POSITION are both
     * {INT8 X; INT8 Y}, so the array passes through unchanged. */
    TR_LOG_HOT("12.SetSamplePositions: samples=%u pixels=%u first=(%d,%d)",
           NumSamplesPerPixel, NumPixels,
           (NumSamplesPerPixel && NumPixels && pPositions) ? pPositions[0].X : 0,
           (NumSamplesPerPixel && NumPixels && pPositions) ? pPositions[0].Y : 0);
    ID3D12GraphicsCommandList10_SetSamplePositions(
        t12List(hList)->pList, NumSamplesPerPixel, NumPixels,
        (D3D12_SAMPLE_POSITION *)pPositions);
}

VOID APIENTRY
t12ResourceResolveSubresourceRegion(D3D12DDI_HCOMMANDLIST hList,
                                    D3D12DDI_HRESOURCE hDst, UINT DstSub,
                                    UINT DstX, UINT DstY,
                                    D3D12DDI_HRESOURCE hSrc, UINT SrcSub,
                                    D3D12DDI_RECT *pSrcRect, DXGI_FORMAT Format,
                                    D3D12DDI_RESOLVE_MODE Mode)
{
    PTRITON12_LIST l = t12List(hList);
    PTRITON12_RESOURCE d = (PTRITON12_RESOURCE)hDst.pDrvPrivate;
    PTRITON12_RESOURCE src = (PTRITON12_RESOURCE)hSrc.pDrvPrivate;
    if (!d || !d->pResource || !src || !src->pResource)
        return;
    TR_LOG_HOT("12.ResolveSubresourceRegion: dst=%p sub=%u (%u,%u) src=%p sub=%u fmt=%d mode=%d",
           (void *)d, DstSub, DstX, DstY, (void *)src, SrcSub, (int)Format, (int)Mode);
    D3D12_RECT rc;
    if (pSrcRect) {
        rc.left = pSrcRect->left; rc.top = pSrcRect->top;
        rc.right = pSrcRect->right; rc.bottom = pSrcRect->bottom;
    }
    ID3D12GraphicsCommandList10_ResolveSubresourceRegion(
        l->pList, d->pResource, DstSub, DstX, DstY, src->pResource,
        SrcSub, pSrcRect ? &rc : NULL, Format, (D3D12_RESOLVE_MODE)Mode);
}

VOID APIENTRY
t12SetProtectedResourceSession(D3D12DDI_HCOMMANDLIST hList,
                               D3D12DDI_HPROTECTEDRESOURCESESSION_0030 hSession)
{
    (void)hList; (void)hSession;
}

/* The DDI parameter and mode types are layout-identical to the API ones
 * ({Dest GPU VA, UINT32 Value}; DEFAULT/MARKER_IN/MARKER_OUT with the
 * same values), so the arrays pass through by cast.  Dest needs no
 * translation: GetGPUVirtualAddress answers come from the host. */
C_ASSERT(sizeof(D3D12DDI_WRITEBUFFERIMMEDIATE_PARAMETER_0032) ==
         sizeof(D3D12_WRITEBUFFERIMMEDIATE_PARAMETER));
C_ASSERT(sizeof(D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_0032) ==
         sizeof(D3D12_WRITEBUFFERIMMEDIATE_MODE));

VOID APIENTRY
t12WriteBufferImmediate(D3D12DDI_HCOMMANDLIST hList, UINT Count,
                        const D3D12DDI_WRITEBUFFERIMMEDIATE_PARAMETER_0032 *pParams,
                        const D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_0032 *pModes)
{
    PTRITON12_LIST l = t12List(hList);
    if (!Count || !pParams)
        return;
    ID3D12GraphicsCommandList10_WriteBufferImmediate(
        l->pList, Count,
        (const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *)pParams,
        (const D3D12_WRITEBUFFERIMMEDIATE_MODE *)pModes);
}

VOID APIENTRY
t12SetViewInstanceMask(D3D12DDI_HCOMMANDLIST hList, UINT Mask)
{
    (void)hList; (void)Mask;
}

/* ---------- _0050 .. _0062 entries: none of these features is reported
 * (HARDWARE_SCHEDULING_CAPS 0, no meta commands, RaytracingTier 0,
 * VariableShadingRateTier 0, BackgroundProcessing off), so they answer
 * "none" where the runtime reads a count and are otherwise unreachable. */

HRESULT APIENTRY
t12EnumerateMetaCommands(D3D12DDI_HDEVICE hDevice, UINT *pNum,
                         D3D12DDIARG_META_COMMAND_DESC *pDescs)
{
    (void)hDevice; (void)pDescs;
    if (pNum)
        *pNum = 0;
    return S_OK;
}

HRESULT APIENTRY
t12EnumerateMetaCommandParameters(D3D12DDI_HDEVICE hDevice, GUID CommandId,
                                  D3D12DDI_META_COMMAND_PARAMETER_STAGE Stage,
                                  UINT *pCount,
                                  D3D12DDIARG_META_COMMAND_PARAMETER_DESC *pDescs)
{
    (void)hDevice; (void)CommandId; (void)Stage; (void)pDescs;
    if (pCount)
        *pCount = 0;
    return S_OK;
}

SIZE_T APIENTRY
t12CalcPrivateMetaCommandSize(D3D12DDI_HDEVICE hDevice, GUID CommandId,
                              UINT NodeMask, const void *pParams, SIZE_T cb)
{
    (void)hDevice; (void)CommandId; (void)NodeMask; (void)pParams; (void)cb;
    return 0;
}

HRESULT APIENTRY
t12CreateMetaCommand(D3D12DDI_HDEVICE hDevice, GUID CommandId, UINT NodeMask,
                     const void *pParams, SIZE_T cb,
                     D3D12DDI_HMETACOMMAND_0052 hMeta,
                     D3D12DDI_HRTMETACOMMAND_0052 hRTMeta)
{
    (void)hDevice; (void)CommandId; (void)NodeMask; (void)pParams; (void)cb;
    (void)hMeta; (void)hRTMeta;
    return E_NOTIMPL;
}

VOID APIENTRY
t12DestroyMetaCommand(D3D12DDI_HDEVICE hDevice, D3D12DDI_HMETACOMMAND_0052 h)
{ (void)hDevice; (void)h; }

VOID APIENTRY
t12GetMetaCommandRequiredParameterInfo(D3D12DDI_HMETACOMMAND_0052 h,
                                       D3D12DDI_META_COMMAND_PARAMETER_STAGE Stage,
                                       UINT Index,
                                       D3D12DDIARG_META_COMMAND_REQUIRED_PARAMETER_INFO *pInfo)
{
    (void)h; (void)Stage; (void)Index;
    if (pInfo)
        memset(pInfo, 0, sizeof(*pInfo));
}

SIZE_T APIENTRY
t12CalcPrivateSchedulingGroupSize(D3D12DDI_HDEVICE hDevice,
                                  const D3D12DDIARG_CREATESCHEDULINGGROUP_0050 *pArgs)
{ (void)hDevice; (void)pArgs; return sizeof(void *); }

HRESULT APIENTRY
t12CreateSchedulingGroup(D3D12DDI_HDEVICE hDevice,
                         const D3D12DDIARG_CREATESCHEDULINGGROUP_0050 *pArgs,
                         D3D12DDI_HSCHEDULINGGROUP_0050 h,
                         D3D12DDI_HRTSCHEDULINGGROUP_0050 hRT)
{ (void)hDevice; (void)pArgs; (void)h; (void)hRT; return E_NOTIMPL; }

VOID APIENTRY
t12DestroySchedulingGroup(D3D12DDI_HDEVICE hDevice, D3D12DDI_HSCHEDULINGGROUP_0050 h)
{ (void)hDevice; (void)h; }

SIZE_T APIENTRY
t12CalcPrivateStateObjectSize(D3D12DDI_HDEVICE hDevice,
                              const D3D12DDIARG_CREATE_STATE_OBJECT_0054 *pArgs)
{ (void)hDevice; (void)pArgs; return 0; }

HRESULT APIENTRY
t12CreateStateObject(D3D12DDI_HDEVICE hDevice,
                     const D3D12DDIARG_CREATE_STATE_OBJECT_0054 *pArgs,
                     D3D12DDI_HSTATEOBJECT_0054 h, D3D12DDI_HRTSTATEOBJECT_0054 hRT)
{ (void)hDevice; (void)pArgs; (void)h; (void)hRT; return E_NOTIMPL; }

VOID APIENTRY
t12DestroyStateObject(D3D12DDI_HDEVICE hDevice, D3D12DDI_HSTATEOBJECT_0054 h)
{ (void)hDevice; (void)h; }

void APIENTRY
t12GetRaytracingAccelerationStructurePrebuildInfo(
    D3D12DDI_HDEVICE hDevice,
    const D3D12DDI_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS_0054 *pInputs,
    D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO_0054 *pInfo)
{
    (void)hDevice; (void)pInputs;
    if (pInfo)
        memset(pInfo, 0, sizeof(*pInfo));
}

D3D12DDI_DRIVER_MATCHING_IDENTIFIER_STATUS APIENTRY
t12CheckDriverMatchingIdentifier(D3D12DDI_HDEVICE hDevice,
                                 D3D12DDI_SERIALIZED_DATA_TYPE Type,
                                 const D3D12DDI_SERIALIZED_DATA_DRIVER_MATCHING_IDENTIFIER_0054 *pId)
{
    (void)hDevice; (void)Type; (void)pId;
    return D3D12DDI_DRIVER_MATCHING_IDENTIFIER_UNSUPPORTED_TYPE;
}

static void *APIENTRY
t12GetShaderIdentifier(D3D12DDI_HSTATEOBJECT_0054 h, LPCWSTR pName)
{ (void)h; (void)pName; return NULL; }

UINT APIENTRY
t12GetShaderStackSize(D3D12DDI_HSTATEOBJECT_0054 h, LPCWSTR pName)
{ (void)h; (void)pName; return 0; }

UINT APIENTRY
t12GetPipelineStackSize(D3D12DDI_HSTATEOBJECT_0054 h)
{ (void)h; return 0; }

void APIENTRY
t12SetPipelineStackSize(D3D12DDI_HSTATEOBJECT_0054 h, UINT size)
{ (void)h; (void)size; }

VOID APIENTRY
t12InitializeMetaCommand(D3D12DDI_HCOMMANDLIST hList, D3D12DDI_HMETACOMMAND_0052 h,
                         const void *p, SIZE_T cb)
{ (void)hList; (void)h; (void)p; (void)cb; }

VOID APIENTRY
t12ExecuteMetaCommand(D3D12DDI_HCOMMANDLIST hList, D3D12DDI_HMETACOMMAND_0052 h,
                      const void *p, SIZE_T cb)
{ (void)hList; (void)h; (void)p; (void)cb; }

VOID APIENTRY
t12BuildRaytracingAccelerationStructure(D3D12DDI_HCOMMANDLIST hList,
    const D3D12DDIARG_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_0054 *pArgs)
{ (void)hList; (void)pArgs; TR_STUB("12.BuildRaytracingAccelerationStructure"); }

VOID APIENTRY
t12EmitRaytracingAccelerationStructurePostbuildInfo(D3D12DDI_HCOMMANDLIST hList,
    const D3D12DDIARG_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_0054 *pArgs)
{ (void)hList; (void)pArgs; TR_STUB("12.EmitRaytracingAccelerationStructurePostbuildInfo"); }

VOID APIENTRY
t12CopyRaytracingAccelerationStructure(D3D12DDI_HCOMMANDLIST hList,
    const D3D12DDIARG_COPY_RAYTRACING_ACCELERATION_STRUCTURE_0054 *pArgs)
{ (void)hList; (void)pArgs; TR_STUB("12.CopyRaytracingAccelerationStructure"); }

VOID APIENTRY
t12SetPipelineState1(D3D12DDI_HCOMMANDLIST hList, D3D12DDI_HSTATEOBJECT_0054 h)
{ (void)hList; (void)h; TR_STUB("12.SetPipelineState1"); }

VOID APIENTRY
t12DispatchRays(D3D12DDI_HCOMMANDLIST hList, const D3D12DDIARG_DISPATCH_RAYS_0054 *pArgs)
{ (void)hList; (void)pArgs; TR_STUB("12.DispatchRays"); }

VOID APIENTRY
t12RSSetShadingRate(D3D12DDI_HCOMMANDLIST hList, D3D12DDI_SHADING_RATE_0062 Rate,
                    const D3D12DDI_SHADING_RATE_COMBINER_0062 *pCombiners)
{ (void)hList; (void)Rate; (void)pCombiners; }

VOID APIENTRY
t12RSSetShadingRateImage(D3D12DDI_HCOMMANDLIST hList, D3D12DDI_HRESOURCE h)
{ (void)hList; (void)h; }

SIZE_T APIENTRY
t12CalcPrivateAddToStateObjectSize(D3D12DDI_HDEVICE hDevice,
                                   const D3D12DDIARG_ADD_TO_STATE_OBJECT_0072 *pArgs)
{ (void)hDevice; (void)pArgs; return 0; }

HRESULT APIENTRY
t12AddToStateObject(D3D12DDI_HDEVICE hDevice,
                    const D3D12DDIARG_ADD_TO_STATE_OBJECT_0072 *pArgs,
                    D3D12DDI_HSTATEOBJECT_0054 h, D3D12DDI_HRTSTATEOBJECT_0054 hRT)
{ (void)hDevice; (void)pArgs; (void)h; (void)hRT; return E_NOTIMPL; }

void APIENTRY
t12SetBackgroundProcessingMode0063(D3D12DDI_HDEVICE hDevice,
                                   D3D12DDI_BACKGROUND_PROCESSING_MODE_0062 Mode,
                                   D3D12DDI_MEASUREMENTS_ACTION_0062 Action,
                                   BOOL *pbFurtherMeasurementsDesired)
{
    (void)hDevice; (void)Mode; (void)Action;
    if (pbFurtherMeasurementsDesired)
        *pbFurtherMeasurementsDesired = FALSE;
}

void APIENTRY
t12ImplicitShaderCacheControl(D3D12DDI_HDEVICE hDevice,
                              D3D12DDI_IMPLICIT_SHADER_CACHE_CONTROL_FLAGS_0080 Flags)
{ (void)hDevice; (void)Flags; }

VOID APIENTRY
t12DispatchMesh(D3D12DDI_HCOMMANDLIST hList, UINT x, UINT y, UINT z)
{
    ID3D12GraphicsCommandList10_DispatchMesh(t12List(hList)->pList, x, y, z);
}

