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

#include "tritonCore12.h"
#include "triton_log.h"
#include "tritonDdiMacros.h"
#include "tritonConvert12.h"

#include "tritonDdiGen12.h"


static D3D12_COMMAND_LIST_TYPE
t12ListApiType(D3D12DDI_COMMAND_LIST_TYPE Type,
               D3D12DDI_COMMAND_QUEUE_FLAGS QueueFlags)
{
    if (Type == D3D12DDI_COMMAND_LIST_TYPE_BUNDLE)
        return D3D12_COMMAND_LIST_TYPE_BUNDLE;
    /* As a queue's: 3D is asked first (generated, gen/triton_ddi_gen.py). */
    D3D12_COMMAND_LIST_TYPE type;
    CONVERT_DISPATCH(COMMAND_LIST_TYPE, D3D12DDI, D3D12, &QueueFlags, &type);
    return type;
}

/* Hand the runtime the list's dispatch table (direct or bundle), captured
 * in pfnFillDDITable. */
static void
t12ListSetTable(TRITON12_DEVICE_CORE *p, D3D12DDI_COMMAND_LIST_TYPE type,
                D3D12DDI_HRTCOMMANDLIST hRTList)
{
    const UINT idx = (type == D3D12DDI_COMMAND_LIST_TYPE_BUNDLE) ? 1 : 0;
    p->pUMCallbacks->pfnSetCommandListDDITableCb(
        hRTList, p->phRTTableCmdList[idx]);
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

HRESULT APIENTRY
t12CreateCommandAllocator(D3D12DDI_HDEVICE hDevice,
                          const D3D12DDIARG_CREATECOMMANDALLOCATOR *pArgs)
{
    TRITON12_DEVICE_CORE *p = triton12Core(hDevice);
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
    t12Settle(hDevice);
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
    if (!pool)
        return;
    t12Settle(hDevice);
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
t12PoolAllocator(TRITON12_DEVICE_CORE *p, PTRITON12_POOL pool,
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

HRESULT APIENTRY
t12CreateCommandList(D3D12DDI_HDEVICE hDevice,
                     const D3D12DDIARG_CREATE_COMMAND_LIST_0001 *pArgs)
{
    TRITON12_DEVICE_CORE *p = triton12Core(hDevice);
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

/* No allocator rides the _0040 create: the host list is created against
 * the device's scratch allocator for its type and closed at once, and the
 * runtime's paired ResetCommandList (same ID) rebinds it to the recorder's
 * pool before anything is recorded. */
#define TRITON12_SCRATCH_RESET_EVERY 64

/* The list no longer references the empty recording it got at create (its
 * reset rebound it to the recorder's pool, or it is destroyed). */
static void
t12ScratchRelease(TRITON12_DEVICE_CORE *p, PTRITON12_LIST l)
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
    TRITON12_DEVICE_CORE *p = triton12Core(hDevice);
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
    if (!rec || !rec->pPool) {
        t12ListError(l, "ResetCommandList(0040): recorder has no target pool",
                     E_INVALIDARG);
        return;
    }
    ID3D12CommandAllocator *alloc = t12PoolAllocator(
        l->pDev, rec->pPool, (D3D12_COMMAND_LIST_TYPE)l->ApiType);
    if (!alloc) {
        t12ListError(l, "ResetCommandList(0040): no allocator", E_OUTOFMEMORY);
        return;
    }
    l->AwaitingReset = FALSE;
    t12ListScratchRewind(l);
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
    if (l->pDev && l->pDev->pfnSettle)
        l->pDev->pfnSettle(l->pDev);
    if (l->pList) {
        ID3D12GraphicsCommandList10_Release(l->pList);
        l->pList = NULL;
    }
    t12ScratchRelease(l->pDev, l);
    t12ListScratchRelease(l);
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
    t12ListScratchRewind(l);
    HRESULT hr = ID3D12GraphicsCommandList10_Reset(l->pList, a->pAlloc, NULL);
    TR_LOG_HOT("12.ResetCommandList -> 0x%08lx", (unsigned long)hr);
    if (FAILED(hr))
        t12ListError(l, "ResetCommandList", hr);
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
    TRITON12_RESOURCE_CORE *dst =
        (TRITON12_RESOURCE_CORE *)Dst.BaseAddress.UMD.hResource.pDrvPrivate;
    TRITON12_RESOURCE_CORE *src =
        (TRITON12_RESOURCE_CORE *)Src.BaseAddress.UMD.hResource.pDrvPrivate;
    t12ListWrote(l, dst, FALSE);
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
            TRITON12_RESOURCE_CORE *r =
                (TRITON12_RESOURCE_CORE *)b->Transition.hResource.pDrvPrivate;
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
            /* A resource which enters or leaves a state it is written in is
             * written by this list or was by one before it; naming it once
             * more than needed costs nothing. */
            if ((bar[n].Transition.StateBefore | bar[n].Transition.StateAfter) &
                (D3D12_RESOURCE_STATE_RENDER_TARGET |
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
                 D3D12_RESOURCE_STATE_COPY_DEST |
                 D3D12_RESOURCE_STATE_RESOLVE_DEST))
                t12ListWrote(l, r, FALSE);
            n++;
            break;
        }
        case D3D12DDI_RESOURCE_BARRIER_TYPE_UAV: {
            TRITON12_RESOURCE_CORE *r =
                (TRITON12_RESOURCE_CORE *)b->UAV.hResource.pDrvPrivate;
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
                TRITON12_RESOURCE_CORE *r = (TRITON12_RESOURCE_CORE *)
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
    TRITON12_DEVICE_CORE *p = triton12Core(hDevice);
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
    t12Settle(hDevice);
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
    TRITON12_RESOURCE_CORE *arg = (TRITON12_RESOURCE_CORE *)
        ArgumentBuffer.BaseAddress.UMD.hResource.pDrvPrivate;
    TRITON12_RESOURCE_CORE *cnt = (TRITON12_RESOURCE_CORE *)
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
    /* The views are read now (tritonCore12.h, "the views a command list
     * reads"): each goes into the list's own slot and is bound from there,
     * so the handles are given one by one whatever SingleHandle says.  The
     * descriptors of a range follow each other by the heap's increment. */
    const UINT inc = (SingleHandle && n > 1)
        ? ID3D12Device14_GetDescriptorHandleIncrementSize(l->pDev->pDev,
                                                          D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
        : 0;
    for (UINT i = 0; i < n && pRTs; i++) {
        rts[i].ptr = SingleHandle ? (SIZE_T)pRTs[0].ptr + (SIZE_T)i * inc
                                  : (SIZE_T)pRTs[i].ptr;
        t12ListView(l, TRITON12_SHADOW_RTV, i, &rts[i]);
    }
    if (pDSV) {
        dsv.ptr = (SIZE_T)pDSV->ptr;
        t12ListView(l, TRITON12_SHADOW_DSV, 0, &dsv);
    }
    ID3D12GraphicsCommandList10_OMSetRenderTargets(
        l->pList, n, (n && pRTs) ? rts : NULL, FALSE,
        pDSV ? &dsv : NULL);
}

static void
t12CopyLocation(const D3D12DDIARG_BUFFER_PLACEMENT *pBP,
                D3D12DDIARG_PLACED_RESOURCE Placed,
                D3D12_TEXTURE_COPY_LOCATION *out)
{
    TRITON12_RESOURCE_CORE *r =
        (TRITON12_RESOURCE_CORE *)pBP->BaseAddress.UMD.hResource.pDrvPrivate;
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

/* Bytes of one block of a format and the block's edge in texels (1 unless
 * block-compressed); 0 for a format whose rows are not runs of whole blocks
 * of one size (planar and subsampled video, one bit per texel). */
static UINT
t12FormatBlockBytes(DXGI_FORMAT f, UINT *pEdge)
{
    const UINT v = (UINT)f;
    *pEdge = 1;
    if (v >= DXGI_FORMAT_R32G32B32A32_TYPELESS && v <= DXGI_FORMAT_R32G32B32A32_SINT)
        return 16;
    if (v >= DXGI_FORMAT_R32G32B32_TYPELESS && v <= DXGI_FORMAT_R32G32B32_SINT)
        return 12;
    if (v >= DXGI_FORMAT_R16G16B16A16_TYPELESS && v <= DXGI_FORMAT_X32_TYPELESS_G8X24_UINT)
        return 8;       /* R16G16B16A16, R32G32, the R32G8X24 family */
    if (v >= DXGI_FORMAT_R10G10B10A2_TYPELESS && v <= DXGI_FORMAT_X24_TYPELESS_G8_UINT)
        return 4;       /* R10G10B10A2 .. R8G8B8A8, R16G16, R32, the R24G8 family */
    if (v >= DXGI_FORMAT_R8G8_TYPELESS && v <= DXGI_FORMAT_R16_SINT)
        return 2;
    if (v >= DXGI_FORMAT_R8_TYPELESS && v <= DXGI_FORMAT_A8_UNORM)
        return 1;
    if (f == DXGI_FORMAT_R9G9B9E5_SHAREDEXP)
        return 4;
    if ((v >= DXGI_FORMAT_BC1_TYPELESS && v <= DXGI_FORMAT_BC1_UNORM_SRGB) ||
        (v >= DXGI_FORMAT_BC4_TYPELESS && v <= DXGI_FORMAT_BC4_SNORM)) {
        *pEdge = 4;
        return 8;
    }
    if ((v >= DXGI_FORMAT_BC2_TYPELESS && v <= DXGI_FORMAT_BC3_UNORM_SRGB) ||
        (v >= DXGI_FORMAT_BC5_TYPELESS && v <= DXGI_FORMAT_BC5_SNORM) ||
        (v >= DXGI_FORMAT_BC6H_TYPELESS && v <= DXGI_FORMAT_BC7_UNORM_SRGB)) {
        *pEdge = 4;
        return 16;
    }
    if (f == DXGI_FORMAT_B5G6R5_UNORM || f == DXGI_FORMAT_B5G5R5A1_UNORM ||
        f == DXGI_FORMAT_B4G4R4A4_UNORM)
        return 2;
    if (v >= DXGI_FORMAT_B8G8R8A8_UNORM && v <= DXGI_FORMAT_B8G8R8X8_UNORM_SRGB)
        return 4;       /* with R10G10B10_XR_BIAS_A2 */
    /* Video formats with a whole texel per block, and the palettized ones. */
    if (f == DXGI_FORMAT_AYUV || f == DXGI_FORMAT_Y410)
        return 4;
    if (f == DXGI_FORMAT_Y416)
        return 8;
    if (f == DXGI_FORMAT_P8)
        return 1;
    if (f == DXGI_FORMAT_A8P8 || f == DXGI_FORMAT_A4B4G4R4_UNORM)
        return 2;
    return 0;
}

/* What a placed layout says of a buffer's rows. */
struct t12_rows {
    DXGI_FORMAT Format;
    UINT        Width, Height, Depth;   /* texels, whole blocks */
    UINT        Pitch, SlicePitch;
};

static BOOL
t12PlacedRows(D3D12DDIARG_PLACED_RESOURCE Placed, struct t12_rows *out)
{
    if (!Placed.pLayout)
        return FALSE;
    if (Placed.Layout == D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED) {
        const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *l =
            (const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *)Placed.pLayout;
        out->Format = l->Format;
        out->Width = l->PhysicalWidth; out->Height = l->PhysicalHeight;
        out->Depth = l->PhysicalDepth;
        out->Pitch = l->Pitch; out->SlicePitch = l->SlicePitch;
        return TRUE;
    }
    if (Placed.Layout == D3D12DDI_RL_PLACED_VIRTUAL_SUBRESOURCE_PITCHED) {
        const D3D12DDIARG_VIRTUAL_SUBRESOURCE_PITCHED_LAYOUT *l =
            (const D3D12DDIARG_VIRTUAL_SUBRESOURCE_PITCHED_LAYOUT *)Placed.pLayout;
        out->Format = l->Format;
        out->Width = l->PhysicalWidth; out->Height = l->PhysicalHeight;
        out->Depth = l->PhysicalDepth;
        out->Pitch = l->Pitch; out->SlicePitch = l->SlicePitch;
        return TRUE;
    }
    return FALSE;
}

/* A copy between two subresources which both lie in buffers.  The DDI has
 * it (the runtime keeps the staging textures of a D3D11On12 device in
 * buffers, and copies one to another with this entry point); the API's
 * CopyTextureRegion does not, and a host given two buffers refuses the call
 * or, worse, treats one as a texture.  It is the rows of the source box,
 * copied as bytes.  The two formats may differ where a copy reinterprets
 * (a block-compressed format and an uncompressed one with the same bytes
 * per block), so each side's position is in blocks of its own format. */
static void
t12CopyRowsBetweenBuffers(PTRITON12_LIST l,
                          ID3D12Resource *pDst, UINT64 DstSize, UINT64 DstOffset,
                          D3D12DDIARG_PLACED_RESOURCE DstPlaced,
                          UINT DstX, UINT DstY, UINT DstZ,
                          ID3D12Resource *pSrc, UINT64 SrcSize, UINT64 SrcOffset,
                          D3D12DDIARG_PLACED_RESOURCE SrcPlaced,
                          const D3D12DDI_BOX *pSrcBox)
{
    struct t12_rows d = {0}, s = {0};
    UINT edge = 1, dEdge = 1;
    UINT bytes = 0;
    if (t12PlacedRows(DstPlaced, &d) && t12PlacedRows(SrcPlaced, &s)) {
        bytes = t12FormatBlockBytes(s.Format, &edge);
        if (t12FormatBlockBytes(d.Format, &dEdge) != bytes)
            bytes = 0;
    }
    if (!bytes) {
        static LONG once;
        if (!InterlockedExchange(&once, 1))
            TR_LOG("12.CopyTextureRegion: a copy between two buffers of formats "
                   "%d and %d (layouts %d and %d) has no rows to copy as bytes; "
                   "dropped", (int)s.Format, (int)d.Format, (int)SrcPlaced.Layout,
                   (int)DstPlaced.Layout);
        return;
    }

    /* The box in blocks; without one, the whole source subresource. */
    const UINT sDepth = s.Depth ? s.Depth : 1, dDepth = d.Depth ? d.Depth : 1;
    UINT left = 0, top = 0, front = 0;
    UINT right = s.Width, bottom = s.Height ? s.Height : 1;
    UINT back = sDepth;
    if (pSrcBox) {
        left = (UINT)pSrcBox->Left; top = (UINT)pSrcBox->Top;
        front = (UINT)pSrcBox->Front; right = (UINT)pSrcBox->Right;
        bottom = (UINT)pSrcBox->Bottom; back = (UINT)pSrcBox->Back;
    }
    if (right <= left || bottom <= top || back <= front)
        return;
    const UINT cols = (right - left + edge - 1) / edge;
    const UINT rows = (bottom - top + edge - 1) / edge;
    const UINT slices = back - front;
    const UINT64 rowBytes = (UINT64)cols * bytes;
    const UINT sCols = (s.Width + edge - 1) / edge;
    const UINT sRows = ((s.Height ? s.Height : 1) + edge - 1) / edge;
    const UINT dCols = (d.Width + dEdge - 1) / dEdge;
    const UINT dRows = ((d.Height ? d.Height : 1) + dEdge - 1) / dEdge;
    const UINT64 srcBase = SrcOffset + (UINT64)(left / edge) * bytes;
    const UINT64 dstBase = DstOffset + (UINT64)(DstX / dEdge) * bytes;
    /* Nothing is read or written outside the two subresources, nor outside
     * the two buffers when a layout disagrees with a buffer's size: a box
     * the runtime should not have let through is dropped.  A row of the
     * subresource fits its pitch, so the box's rows do too. */
    if ((UINT64)left / edge + cols > sCols || (UINT64)top / edge + rows > sRows ||
        back > sDepth || (UINT64)DstX / dEdge + cols > dCols ||
        (UINT64)DstY / dEdge + rows > dRows || (UINT64)DstZ + slices > dDepth ||
        (UINT64)sCols * bytes > s.Pitch || (UINT64)dCols * bytes > d.Pitch ||
        srcBase + (UINT64)(front + slices - 1) * s.SlicePitch +
            (UINT64)(top / edge + rows - 1) * s.Pitch + rowBytes > SrcSize ||
        dstBase + (UINT64)(DstZ + slices - 1) * d.SlicePitch +
            (UINT64)(DstY / dEdge + rows - 1) * d.Pitch + rowBytes > DstSize) {
        static LONG once;
        if (!InterlockedExchange(&once, 1))
            TR_LOG("12.CopyTextureRegion: a copy between two buffers leaves a "
                   "subresource (box %u,%u,%u-%u,%u,%u to %u,%u,%u); dropped",
                   left, top, front, right, bottom, back, DstX, DstY, DstZ);
        return;
    }

    /* Rows at one pitch whose box spans the whole width of both
     * subresources are one run of bytes in each buffer: what lies between
     * them is the subresource's own padding.  So are the slices of such a
     * box which also spans the whole height, at one slice pitch. */
    const BOOL runRows = s.Pitch == d.Pitch &&
                         (rowBytes == s.Pitch ||
                          (left == 0 && DstX == 0 && cols == sCols && cols == dCols));
    const UINT64 run = (UINT64)(rows - 1) * s.Pitch + rowBytes;
    if (runRows && slices > 1 && s.SlicePitch == d.SlicePitch &&
        top == 0 && DstY == 0 && rows == sRows && rows == dRows) {
        ID3D12GraphicsCommandList10_CopyBufferRegion(
            l->pList, pDst, dstBase + (UINT64)DstZ * d.SlicePitch, pSrc,
            srcBase + (UINT64)front * s.SlicePitch,
            (UINT64)(slices - 1) * s.SlicePitch + run);
        return;
    }
    for (UINT z = 0; z < slices; ++z) {
        const UINT64 so = srcBase + (UINT64)(front + z) * s.SlicePitch +
                          (UINT64)(top / edge) * s.Pitch;
        const UINT64 dof = dstBase + (UINT64)(DstZ + z) * d.SlicePitch +
                           (UINT64)(DstY / dEdge) * d.Pitch;
        if (runRows) {
            ID3D12GraphicsCommandList10_CopyBufferRegion(
                l->pList, pDst, dof, pSrc, so, run);
            continue;
        }
        for (UINT y = 0; y < rows; ++y)
            ID3D12GraphicsCommandList10_CopyBufferRegion(
                l->pList, pDst, dof + (UINT64)y * d.Pitch, pSrc,
                so + (UINT64)y * s.Pitch, rowBytes);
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
    TRITON12_RESOURCE_CORE *rd =
        (TRITON12_RESOURCE_CORE *)pDst->BaseAddress.UMD.hResource.pDrvPrivate;
    const TRITON12_RESOURCE_CORE *rs =
        (const TRITON12_RESOURCE_CORE *)pSrc->BaseAddress.UMD.hResource.pDrvPrivate;
    t12ListWrote(l, rd, FALSE);
    if (rd->Desc.ResourceType == D3D12DDI_RT_BUFFER &&
        rs->Desc.ResourceType == D3D12DDI_RT_BUFFER) {
        t12CopyRowsBetweenBuffers(l, dst.pResource, rd->Desc.Width,
                                  pDst->BaseAddress.UMD.Offset, DstPlaced,
                                  DstX, DstY, DstZ, src.pResource,
                                  rs->Desc.Width, pSrc->BaseAddress.UMD.Offset,
                                  SrcPlaced, pSrcBox);
        return;
    }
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
    TRITON12_RESOURCE_CORE *r = (TRITON12_RESOURCE_CORE *)hRes.pDrvPrivate;
    TRITON12_RESOURCE_CORE *b = (TRITON12_RESOURCE_CORE *)hBuffer.pDrvPrivate;
    if (!r || !r->pResource || !b || !b->pResource || !pStart || !pSize)
        return;
    /* LINEAR_BUFFER_TO_SWIZZLED = buffer -> resource; otherwise (incl. no
     * flags, whose buffer-side "swizzled" order equals linear for a
     * committed resource) resource -> buffer. */
    const BOOL toResource =
        !!(Flags & D3D12DDI_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE);
    t12ListWrote(l, toResource ? r : b, FALSE);

    if (r->TiledHost) {
        /* Sparsely backed on the host: it owns the tile addressing. */
        ID3D12GraphicsCommandList10_CopyTiles(
            l->pList, r->pResource,
            (const D3D12_TILED_RESOURCE_COORDINATE *)pStart,
            (const D3D12_TILE_REGION_SIZE *)pSize, b->pResource,
            BufferStartOffsetInBytes, (D3D12_TILE_COPY_FLAGS)Flags);
        return;
    }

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
t12SetMarker(D3D12DDI_HCOMMANDLIST hList, UINT64 Marker)
{
    (void)hList; (void)Marker; /* profiling markers: no-op */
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
t12ResourceResolveSubresourceRegion(D3D12DDI_HCOMMANDLIST hList,
                                    D3D12DDI_HRESOURCE hDst, UINT DstSub,
                                    UINT DstX, UINT DstY,
                                    D3D12DDI_HRESOURCE hSrc, UINT SrcSub,
                                    D3D12DDI_RECT *pSrcRect, DXGI_FORMAT Format,
                                    D3D12DDI_RESOLVE_MODE Mode)
{
    PTRITON12_LIST l = t12List(hList);
    TRITON12_RESOURCE_CORE *d = (TRITON12_RESOURCE_CORE *)hDst.pDrvPrivate;
    TRITON12_RESOURCE_CORE *src = (TRITON12_RESOURCE_CORE *)hSrc.pDrvPrivate;
    if (!d || !d->pResource || !src || !src->pResource)
        return;
    t12ListWrote(l, d, FALSE);
    TR_LOG_HOT("12.ResolveSubresourceRegion: dst=%p sub=%u (%u,%u) src=%p sub=%u fmt=%d mode=%d",
           (void *)d, DstSub, DstX, DstY, (void *)src, SrcSub, (int)Format, (int)Mode);
    ID3D12GraphicsCommandList10_ResolveSubresourceRegion(
        l->pList, d->pResource, DstSub, DstX, DstY, src->pResource,
        SrcSub, pSrcRect, Format, (D3D12_RESOLVE_MODE)Mode);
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

