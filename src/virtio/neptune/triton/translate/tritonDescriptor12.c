/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D12 DDI descriptor heaps.  Descriptor handles are
 * host values passed through verbatim -- pfnCreateDescriptorHeap forwards
 * to the inner ID3D12Device, the heap-start handles and increment
 * come from the host (cached guest-side by npt_overrides_d3d12_device.c),
 * and every DestDescriptor.ptr the runtime hands us later is forwarded
 * unchanged.
 *
 * ABI note: the DDI heap-start getters return an 8-byte POD by value
 * (free-function ABI: RAX).  The inner COM methods return the same struct
 * through the C binding's explicit RetVal pointer (member-function ABI) --
 * call through lpVtbl with the two-arg shape, which is also how
 * npt_overrides_d3d12_device.c implements them.
 */

#include "tritonCore12.h"
#include "tritonDdiMacros.h"
#include "tritonConvert12.h"
#include "triton_log.h"

#include <stdlib.h>
#include <string.h>

/* ---------- the view shadow (tritonCore12.h) ---------- */

/* A resource a shadow names. */
struct TRITON12_LIVE
{
    struct TRITON12_LIVE        *pNext;
    TRITON12_RESOURCE_CORE      *pRes;
    UINT64                       Serial;
};

static UINT
t12LiveBucket(const TRITON12_RESOURCE_CORE *r)
{
    return (UINT)(((UINT_PTR)r >> 4) * 2654435761u) % TRITON12_LIVE_BUCKETS;
}

/* The serial a shadow of r carries, giving r one the first time. */
static UINT64
t12ShadowName(TRITON12_DEVICE_CORE *p, TRITON12_RESOURCE_CORE *r)
{
    if (!r)
        return 0;
    if (r->ShadowSerial)
        return r->ShadowSerial;
    struct TRITON12_LIVE *e = malloc(sizeof(*e));
    if (!e)
        return 0;
    AcquireSRWLockExclusive(&p->ShadowLock);
    if (r->ShadowSerial) {
        /* Another thread's view of r got here first. */
        free(e);
    } else {
        e->pRes = r;
        e->Serial = ++p->NextShadowSerial;
        e->pNext = p->apLive[t12LiveBucket(r)];
        p->apLive[t12LiveBucket(r)] = e;
        r->ShadowSerial = e->Serial;
    }
    const UINT64 serial = r->ShadowSerial;
    ReleaseSRWLockExclusive(&p->ShadowLock);
    return serial;
}

/* Whether r is still the resource which was given Serial.  Does not read
 * r: the runtime's memory for a destroyed resource is not the driver's. */
static BOOL
t12ShadowLive(TRITON12_DEVICE_CORE *p, const TRITON12_RESOURCE_CORE *r, UINT64 Serial)
{
    BOOL live = FALSE;
    if (!r || !Serial)
        return FALSE;
    AcquireSRWLockShared(&p->ShadowLock);
    for (const struct TRITON12_LIVE *e = p->apLive[t12LiveBucket(r)]; e; e = e->pNext)
        if (e->pRes == r) {
            live = e->Serial == Serial;
            break;
        }
    ReleaseSRWLockShared(&p->ShadowLock);
    return live;
}

void
t12ShadowResourceGone(TRITON12_DEVICE_CORE *p, TRITON12_RESOURCE_CORE *r)
{
    if (!p || !r || !r->ShadowSerial)
        return;
    AcquireSRWLockExclusive(&p->ShadowLock);
    for (struct TRITON12_LIVE **pp = &p->apLive[t12LiveBucket(r)]; *pp; pp = &(*pp)->pNext)
        if ((*pp)->pRes == r) {
            struct TRITON12_LIVE *e = *pp;
            *pp = e->pNext;
            free(e);
            break;
        }
    r->ShadowSerial = 0;
    ReleaseSRWLockExclusive(&p->ShadowLock);
}

void
t12ShadowDeviceFini(TRITON12_DEVICE_CORE *p)
{
    AcquireSRWLockExclusive(&p->ShadowLock);
    for (UINT i = 0; i < TRITON12_LIVE_BUCKETS; i++)
        while (p->apLive[i]) {
            struct TRITON12_LIVE *e = p->apLive[i];
            p->apLive[i] = e->pNext;
            free(e);
        }
    TRITON12_SCRATCH *sc = p->pScratchFree;
    p->pScratchFree = NULL;
    ReleaseSRWLockExclusive(&p->ShadowLock);
    AcquireSRWLockExclusive(&p->HeapRangeLock);
    free(p->pHeapRanges);
    p->pHeapRanges = NULL;
    p->cHeapRanges = p->capHeapRanges = 0;
    ReleaseSRWLockExclusive(&p->HeapRangeLock);
    while (sc) {
        TRITON12_SCRATCH *next = sc->pNext;
        for (UINT i = 0; i < 3; i++)
            if (sc->pHeap[i])
                ID3D12DescriptorHeap_Release(sc->pHeap[i]);
        free(sc);
        sc = next;
    }
}

/* ---------- the shadowed heaps by CPU handle ---------- */

/* The CPU handles of a shadowed heap: [Start, End). */
struct TRITON12_HEAP_RANGE
{
    UINT64                       Start;
    UINT64                       End;
    PTRITON12_DESCRIPTOR_HEAP    pHeap;
};

/* Caller holds HeapRangeLock.  The index of the first range which ends after
 * handle. */
static UINT
t12HeapRangeAt(const TRITON12_DEVICE_CORE *p, UINT64 handle)
{
    UINT lo = 0, hi = p->cHeapRanges;
    while (lo < hi) {
        const UINT mid = lo + (hi - lo) / 2;
        if (p->pHeapRanges[mid].End <= handle)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static BOOL
t12HeapRangeAdd(TRITON12_DEVICE_CORE *p, PTRITON12_DESCRIPTOR_HEAP h)
{
    BOOL ok = FALSE;
    AcquireSRWLockExclusive(&p->HeapRangeLock);
    if (p->cHeapRanges == p->capHeapRanges) {
        const UINT cap = p->capHeapRanges ? p->capHeapRanges * 2 : 32;
        struct TRITON12_HEAP_RANGE *grown =
            realloc(p->pHeapRanges, cap * sizeof(*grown));
        if (grown) {
            p->pHeapRanges = grown;
            p->capHeapRanges = cap;
        }
    }
    if (p->cHeapRanges < p->capHeapRanges) {
        const UINT at = t12HeapRangeAt(p, h->CpuStart);
        memmove(&p->pHeapRanges[at + 1], &p->pHeapRanges[at],
                (p->cHeapRanges - at) * sizeof(p->pHeapRanges[0]));
        p->pHeapRanges[at].Start = h->CpuStart;
        p->pHeapRanges[at].End = h->CpuStart + (UINT64)h->Count * h->Increment;
        p->pHeapRanges[at].pHeap = h;
        p->cHeapRanges++;
        ok = TRUE;
    }
    ReleaseSRWLockExclusive(&p->HeapRangeLock);
    return ok;
}

static void
t12HeapRangeRemove(TRITON12_DEVICE_CORE *p, PTRITON12_DESCRIPTOR_HEAP h)
{
    AcquireSRWLockExclusive(&p->HeapRangeLock);
    const UINT at = t12HeapRangeAt(p, h->CpuStart);
    if (at < p->cHeapRanges && p->pHeapRanges[at].pHeap == h) {
        memmove(&p->pHeapRanges[at], &p->pHeapRanges[at + 1],
                (p->cHeapRanges - at - 1) * sizeof(p->pHeapRanges[0]));
        p->cHeapRanges--;
    }
    ReleaseSRWLockExclusive(&p->HeapRangeLock);
}

/* The shadowed heap a CPU descriptor handle is of, and the descriptor's
 * index in it; NULL when it is of none. */
static PTRITON12_DESCRIPTOR_HEAP
t12HeapOf(TRITON12_DEVICE_CORE *p, UINT64 handle, UINT32 *pSlot)
{
    PTRITON12_DESCRIPTOR_HEAP h = NULL;
    AcquireSRWLockShared(&p->HeapRangeLock);
    const UINT at = t12HeapRangeAt(p, handle);
    if (at < p->cHeapRanges && p->pHeapRanges[at].Start <= handle) {
        h = p->pHeapRanges[at].pHeap;
        *pSlot = (UINT32)((handle - h->CpuStart) / h->Increment);
    }
    ReleaseSRWLockShared(&p->HeapRangeLock);
    return h;
}

void
t12HeapShadowInit(TRITON12_DEVICE_CORE *p, PTRITON12_DESCRIPTOR_HEAP h, UINT Type,
                  UINT Count, BOOL ShaderVisible)
{
    h->Type = Type;
    h->Count = Count;
    /* Only for an implementation which reads a list's descriptors when it
     * runs the list (TRITON12_DEVICE_CORE.pListViews). */
    h->Shadowed = p && p->pListViews &&
                  (Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV ||
                   Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV ||
                   (Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && !ShaderVisible));
    if (!h->Shadowed || !h->pHeap || !Count)
        return;
    /* The table knows a heap from the time it answers for its first
     * descriptor. */
    D3D12_CPU_DESCRIPTOR_HANDLE start;
    h->pHeap->lpVtbl->GetCPUDescriptorHandleForHeapStart(h->pHeap, &start);
    h->CpuStart = start.ptr;
    h->Increment = ID3D12Device14_GetDescriptorHandleIncrementSize(
        p->pDev, (D3D12_DESCRIPTOR_HEAP_TYPE)Type);
    if (!h->Increment || !t12HeapRangeAdd(p, h))
        h->Shadowed = FALSE;
}

void
t12HeapShadowFini(TRITON12_DEVICE_CORE *p, PTRITON12_DESCRIPTOR_HEAP h)
{
    if (!h || !h->Shadowed || !p)
        return;
    t12HeapRangeRemove(p, h);
    TRITON12_VIEW_SHADOW *volatile *slots = h->ppSlots;
    h->ppSlots = NULL;
    if (!slots)
        return;
    for (UINT i = 0; i < h->Count; i++)
        free(slots[i]);
    free((void *)slots);
    if (h->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && p)
        InterlockedDecrement(&p->UavShadowHeaps);
}

/* The heap's slot array, made the first time a view of the three kinds goes
 * into the heap. */
static TRITON12_VIEW_SHADOW *volatile *
t12HeapSlots(TRITON12_DEVICE_CORE *p, PTRITON12_DESCRIPTOR_HEAP h)
{
    TRITON12_VIEW_SHADOW *volatile *slots = h->ppSlots;
    if (slots)
        return slots;
    slots = calloc(h->Count, sizeof(*slots));
    if (!slots)
        return NULL;
    void *prev = InterlockedCompareExchangePointer((PVOID volatile *)&h->ppSlots,
                                                   (PVOID)slots, NULL);
    if (prev) {
        free((void *)slots);
        return (TRITON12_VIEW_SHADOW *volatile *)prev;
    }
    if (h->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
        InterlockedIncrement(&p->UavShadowHeaps);
    return slots;
}

/* The descriptor at Handle now holds *pView (NULL: none of the three kinds). */
static void
t12ShadowWrite(TRITON12_DEVICE_CORE *p, SIZE_T Handle, const TRITON12_VIEW_SHADOW *pView)
{
    if (!p->pListViews)
        return;
    UINT32 slot = 0;
    PTRITON12_DESCRIPTOR_HEAP h = t12HeapOf(p, Handle, &slot);
    if (!h || !h->Shadowed || slot >= h->Count)
        return;
    /* A view of a resource the shadow could not name (its serial table
     * entry failed to allocate) is not shadowed: the slot is read as the
     * application wrote it rather than as a view of a dead resource. */
    if (pView && pView->pRes && !pView->Serial)
        pView = NULL;
    TRITON12_VIEW_SHADOW *volatile *slots = pView ? t12HeapSlots(p, h) : h->ppSlots;
    if (!slots)
        return;
    if (!pView) {
        free(slots[slot]);
        slots[slot] = NULL;
        return;
    }
    TRITON12_VIEW_SHADOW *e = slots[slot];
    if (!e) {
        e = malloc(sizeof(*e));
        if (!e)
            return;
        slots[slot] = e;
    }
    /* Byte for byte, padding included: t12ScratchView compares shadows with
     * memcmp. */
    memcpy(e, pView, sizeof(*e));
}

static const TRITON12_VIEW_SHADOW *
t12ShadowRead(TRITON12_DEVICE_CORE *p, SIZE_T Handle)
{
    if (!p->pListViews)
        return NULL;
    UINT32 slot = 0;
    PTRITON12_DESCRIPTOR_HEAP h = t12HeapOf(p, Handle, &slot);
    if (!h || !h->Shadowed || !h->ppSlots || slot >= h->Count)
        return NULL;
    return h->ppSlots[slot];
}

/* CopyDescriptors: destination range by range, the sources taken in order. */
void
t12ShadowCopy(TRITON12_DEVICE_CORE *p, UINT NumDest, const SIZE_T *pDestStarts,
              const UINT *pDestSizes, UINT NumSrc, const SIZE_T *pSrcStarts,
              const UINT *pSrcSizes, UINT Type)
{
    if (Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER || !pDestStarts || !pSrcStarts ||
        !p->pListViews)
        return;
    /* The copies of every frame are between heaps which hold no view of
     * the three kinds. */
    if (Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && !p->UavShadowHeaps)
        return;

    UINT si = 0, so = 0;   /* source range and offset in it */
    for (UINT di = 0; di < NumDest; di++) {
        const UINT dn = pDestSizes ? pDestSizes[di] : 1;
        UINT32 dslot = 0;
        PTRITON12_DESCRIPTOR_HEAP dh = t12HeapOf(p, pDestStarts[di], &dslot);
        const BOOL dshadow = dh && dh->Shadowed;
        if (!dshadow) {
            /* The usual per-frame copy, into a shader-visible heap: its
             * sources are passed over a range at a time. */
            UINT left = dn;
            while (left) {
                while (si < NumSrc && so >= (pSrcSizes ? pSrcSizes[si] : 1)) {
                    si++;
                    so = 0;
                }
                if (si >= NumSrc)
                    return;
                const UINT avail = (pSrcSizes ? pSrcSizes[si] : 1) - so;
                const UINT step = avail < left ? avail : left;
                so += step;
                left -= step;
            }
            continue;
        }
        for (UINT k = 0; k < dn; k++) {
            while (si < NumSrc && so >= (pSrcSizes ? pSrcSizes[si] : 1)) {
                si++;
                so = 0;
            }
            if (si >= NumSrc)
                return;
            if (dshadow && dslot + k < dh->Count) {
                UINT32 sslot = 0;
                PTRITON12_DESCRIPTOR_HEAP sh = t12HeapOf(p, pSrcStarts[si], &sslot);
                const TRITON12_VIEW_SHADOW *s =
                    (sh && sh->Shadowed && sh->ppSlots && sslot + so < sh->Count)
                        ? sh->ppSlots[sslot + so] : NULL;
                if (s || (dh->ppSlots && dh->ppSlots[dslot + k])) {
                    TRITON12_VIEW_SHADOW *volatile *slots = s ? t12HeapSlots(p, dh) : dh->ppSlots;
                    if (slots) {
                        if (!s) {
                            free(slots[dslot + k]);
                            slots[dslot + k] = NULL;
                        } else {
                            TRITON12_VIEW_SHADOW *e = slots[dslot + k];
                            if (!e)
                                slots[dslot + k] = e = malloc(sizeof(*e));
                            if (e)
                                memcpy(e, s, sizeof(*e));
                        }
                    }
                }
            }
            so++;
        }
    }
}

/* ---------- a list's own descriptors ---------- */

static const D3D12_DESCRIPTOR_HEAP_TYPE k_scratch_type[3] = {
    D3D12_DESCRIPTOR_HEAP_TYPE_RTV, D3D12_DESCRIPTOR_HEAP_TYPE_DSV,
    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
};

static TRITON12_SCRATCH *
t12ListScratch(PTRITON12_LIST l)
{
    TRITON12_DEVICE_CORE *p = l->pDev;
    if (l->pScratch)
        return l->pScratch;
    AcquireSRWLockExclusive(&p->ShadowLock);
    TRITON12_SCRATCH *sc = p->pScratchFree;
    if (sc)
        p->pScratchFree = sc->pNext;
    ReleaseSRWLockExclusive(&p->ShadowLock);
    if (!sc) {
        sc = calloc(1, sizeof(*sc));
        if (!sc)
            return NULL;
        for (UINT i = 0; i < 3; i++) {
            D3D12_DESCRIPTOR_HEAP_DESC hd;
            D3D12_CPU_DESCRIPTOR_HANDLE start;
            memset(&hd, 0, sizeof(hd));
            hd.Type = k_scratch_type[i];
            hd.NumDescriptors = i == 0 ? TRITON12_SCRATCH_RTVS : 1;
            if (FAILED(ID3D12Device14_CreateDescriptorHeap(p->pDev, &hd, &IID_ID3D12DescriptorHeap,
                                                           (void **)&sc->pHeap[i])) ||
                !sc->pHeap[i]) {
                for (UINT j = 0; j < i; j++)
                    ID3D12DescriptorHeap_Release(sc->pHeap[j]);
                free(sc);
                return NULL;
            }
            sc->pHeap[i]->lpVtbl->GetCPUDescriptorHandleForHeapStart(sc->pHeap[i], &start);
            sc->Start[i] = start.ptr;
            sc->Inc[i] = ID3D12Device14_GetDescriptorHandleIncrementSize(p->pDev, hd.Type);
        }
    }
    sc->pNext = NULL;
    memset(sc->Valid, 0, sizeof(sc->Valid));
    l->pScratch = sc;
    return sc;
}

void
t12ListWrote(PTRITON12_LIST l, TRITON12_RESOURCE_CORE *r, BOOL Fill)
{
    if (!l || !r || !r->KmSurface)
        return;
    for (UINT i = 0; i < l->cWritten; ++i)
        if (l->Written[i].pRes == r && l->Written[i].Fill == Fill &&
            l->Written[i].Serial == r->ShadowSerial)
            return;
    if (l->cWritten == TRITON12_WRITTEN_MAX) {
        static LONG once;
        if (!InterlockedExchange(&once, 1))
            TR_LOG("12.ListWrote: a list writes more than %u surfaces the "
                   "kernel can show; the rest are not named in its "
                   "submission", TRITON12_WRITTEN_MAX);
        return;
    }
    const UINT64 serial = t12ShadowName(l->pDev, r);
    if (!serial)
        return;
    l->Written[l->cWritten].pRes = r;
    l->Written[l->cWritten].Serial = serial;
    l->Written[l->cWritten].Fill = Fill;
    l->cWritten++;
}

TRITON12_RESOURCE_CORE *
t12ListWrittenAt(PTRITON12_LIST l, UINT i, BOOL *pFill)
{
    if (i >= l->cWritten ||
        !t12ShadowLive(l->pDev, l->Written[i].pRes, l->Written[i].Serial))
        return NULL;
    *pFill = l->Written[i].Fill;
    return l->Written[i].pRes;
}

/* A new recording.  It has written nothing yet, and what the slots hold is
 * written again before it is used, since a recording which is never executed
 * never writes them. */
void
t12ListScratchRewind(PTRITON12_LIST l)
{
    l->cWritten = 0;
    if (l->pScratch)
        memset(l->pScratch->Valid, 0, sizeof(l->pScratch->Valid));
}

void
t12ListScratchRelease(PTRITON12_LIST l)
{
    TRITON12_SCRATCH *sc = l->pScratch;
    if (!sc || !l->pDev)
        return;
    l->pScratch = NULL;
    AcquireSRWLockExclusive(&l->pDev->ShadowLock);
    sc->pNext = l->pDev->pScratchFree;
    l->pDev->pScratchFree = sc;
    ReleaseSRWLockExclusive(&l->pDev->ShadowLock);
}

/* The view shadow s holds (live: its resource is still the one it was
 * written for) into the list's own slot Index of its kind, in the list's
 * stream, unless the slot holds it already; *pHandle becomes that slot. */
static void
t12ScratchView(PTRITON12_LIST l, const TRITON12_VIEW_SHADOW *s, BOOL live,
               UINT Index, D3D12_CPU_DESCRIPTOR_HANDLE *pHandle)
{
    TRITON12_DEVICE_CORE *p = l->pDev;
    const UINT Kind = s->Kind;
    TRITON12_SCRATCH *sc = t12ListScratch(l);
    if (!sc)
        return;
    const UINT heap = Kind - TRITON12_SHADOW_RTV;
    const UINT held = Kind == TRITON12_SHADOW_RTV ? Index : TRITON12_SCRATCH_RTVS + heap - 1;
    if (Kind == TRITON12_SHADOW_RTV && Index >= TRITON12_SCRATCH_RTVS)
        return;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    dst.ptr = sc->Start[heap] + (SIZE_T)(Kind == TRITON12_SHADOW_RTV ? Index : 0) * sc->Inc[heap];

    const BOOL counter = s->pCounter && t12ShadowLive(p, s->pCounter, s->CounterSerial);
    if (!(live && sc->Valid[held] && !memcmp(&sc->Held[held], s, sizeof(*s)))) {
        ID3D12Resource *res = (live && s->pRes) ? s->pRes->pResource : NULL;
        /* In the list's stream: the host may run the list's calls long
         * after this, and the slot is written again by then. */
        if (Kind == TRITON12_SHADOW_RTV)
            p->pListViews->pfnCreateRtv(l->pList, p->pDev, res, &s->Desc.Rtv, dst);
        else if (Kind == TRITON12_SHADOW_DSV)
            p->pListViews->pfnCreateDsv(l->pList, p->pDev, res, &s->Desc.Dsv, dst);
        else
            p->pListViews->pfnCreateUav(l->pList, p->pDev, res,
                                        counter ? s->pCounter->pResource : NULL,
                                        &s->Desc.Uav, dst);
        memcpy(&sc->Held[held], s, sizeof(*s));
        sc->Valid[held] = live;
    }
    *pHandle = dst;
}

void
t12ListView(PTRITON12_LIST l, UINT Kind, UINT Index, D3D12_CPU_DESCRIPTOR_HANDLE *pHandle)
{
    TRITON12_DEVICE_CORE *p = l->pDev;
    const TRITON12_VIEW_SHADOW *s = t12ShadowRead(p, pHandle->ptr);
    if (!s || s->Kind != Kind)
        return;
    /* A view of a resource which is gone is a view of none: the host's
     * object went with it. */
    const BOOL live = !s->pRes || t12ShadowLive(p, s->pRes, s->Serial);
    /* Every call which takes one of these views writes through it (a bind
     * for output, a clear, a render pass). */
    if (live)
        t12ListWrote(l, s->pRes, FALSE);
    t12ScratchView(l, s, live, Index, pHandle);
}

/* D3D12DDI_DESCRIPTOR_HEAP_TYPE and D3D12_DESCRIPTOR_HEAP_TYPE agree
 * (CBV_SRV_UAV=0, SAMPLER=1, RTV=2, DSV=3). */

D3D12DDI_CPU_DESCRIPTOR_HANDLE APIENTRY
t12GetCPUDescriptorHandleForHeapStart(D3D12DDI_HDEVICE hDevice,
                                      D3D12DDI_HDESCRIPTORHEAP hDescriptorHeap)
{
    D3D12DDI_CPU_DESCRIPTOR_HANDLE out;
    PTRITON12_DESCRIPTOR_HEAP h =
        (PTRITON12_DESCRIPTOR_HEAP)hDescriptorHeap.pDrvPrivate;
    (void)hDevice;
    out.ptr = 0;
    if (h && h->pHeap) {
        D3D12_CPU_DESCRIPTOR_HANDLE api;
        h->pHeap->lpVtbl->GetCPUDescriptorHandleForHeapStart(h->pHeap, &api);
        out.ptr = api.ptr;
    }
    return out;
}

D3D12DDI_GPU_DESCRIPTOR_HANDLE APIENTRY
t12GetGPUDescriptorHandleForHeapStart(D3D12DDI_HDEVICE hDevice,
                                      D3D12DDI_HDESCRIPTORHEAP hDescriptorHeap)
{
    D3D12DDI_GPU_DESCRIPTOR_HANDLE out;
    PTRITON12_DESCRIPTOR_HEAP h =
        (PTRITON12_DESCRIPTOR_HEAP)hDescriptorHeap.pDrvPrivate;
    (void)hDevice;
    out.ptr = 0;
    if (h && h->pHeap) {
        D3D12_GPU_DESCRIPTOR_HANDLE api;
        h->pHeap->lpVtbl->GetGPUDescriptorHandleForHeapStart(h->pHeap, &api);
        out.ptr = api.ptr;
    }
    return out;
}

/* ---------- view creates (RTV first; the rest as probes demand) ---------- */

VOID APIENTRY
t12CreateRenderTargetView(D3D12DDI_HDEVICE hDevice,
                          const D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 *pArgs,
                          D3D12DDI_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    TRITON12_DEVICE_CORE *p = triton12Core(hDevice);
    TRITON12_RESOURCE_CORE *r =
        (TRITON12_RESOURCE_CORE *)pArgs->hDrvResource.pDrvPrivate;

    /* DestDescriptor.ptr is the HOST cpu-descriptor value the runtime
     * computed from our heap-start + host increment: pass verbatim. */
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    dst.ptr = (SIZE_T)DestDescriptor.ptr;

    D3D12_RENDER_TARGET_VIEW_DESC vd;
    convert_RENDER_TARGET_VIEW_DESC(pArgs, r, &vd);
    /* A NULL resource is a null view, which is how an app clears a heap
     * slot.  It must still be written: skipping it leaves the slot naming
     * whatever it named before, which may since have been destroyed. */
    ID3D12Device14_CreateRenderTargetView(p->pDev, r ? r->pResource : NULL,
                                        &vd, dst);
    TRITON12_VIEW_SHADOW s;
    memset(&s, 0, sizeof(s));
    s.Kind = TRITON12_SHADOW_RTV;
    s.pRes = r;
    s.Serial = t12ShadowName(p, r);
    s.Desc.Rtv = vd;
    t12ShadowWrite(p, dst.ptr, &s);
}


/* ---------- remaining view creates (P6) ---------- */

VOID APIENTRY
t12CreateShaderResourceView(D3D12DDI_HDEVICE hDevice,
                            const D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 *pArgs,
                            D3D12DDI_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    TRITON12_DEVICE_CORE *p = triton12Core(hDevice);
    TRITON12_RESOURCE_CORE *r =
        (TRITON12_RESOURCE_CORE *)pArgs->hDrvResource.pDrvPrivate;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    dst.ptr = (SIZE_T)DestDescriptor.ptr;

    D3D12_SHADER_RESOURCE_VIEW_DESC vd;
    convert_SHADER_RESOURCE_VIEW_DESC(pArgs, r, &vd);
    ID3D12Device14_CreateShaderResourceView(
        p->pDev, r ? r->pResource : NULL, &vd, dst);
    /* The slot may have held a UAV. */
    if (p->UavShadowHeaps)
        t12ShadowWrite(p, dst.ptr, NULL);
}

VOID APIENTRY
t12CreateConstantBufferView(D3D12DDI_HDEVICE hDevice,
                            const D3D12DDI_CONSTANT_BUFFER_VIEW_DESC *pDesc,
                            D3D12DDI_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    TRITON12_DEVICE_CORE *p = triton12Core(hDevice);
    if (!pDesc)
        return;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    dst.ptr = (SIZE_T)DestDescriptor.ptr;
    D3D12_CONSTANT_BUFFER_VIEW_DESC vd;
    vd.BufferLocation = pDesc->BufferLocation; /* host VA, verbatim */
    vd.SizeInBytes = pDesc->SizeInBytes;
    ID3D12Device14_CreateConstantBufferView(p->pDev, &vd, dst);
    /* The slot may have held a UAV. */
    if (p->UavShadowHeaps)
        t12ShadowWrite(p, dst.ptr, NULL);
}

VOID APIENTRY
t12CreateUnorderedAccessView(D3D12DDI_HDEVICE hDevice,
                             const D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 *pArgs,
                             D3D12DDI_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    TRITON12_DEVICE_CORE *p = triton12Core(hDevice);
    TRITON12_RESOURCE_CORE *r =
        (TRITON12_RESOURCE_CORE *)pArgs->hDrvResource.pDrvPrivate;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    dst.ptr = (SIZE_T)DestDescriptor.ptr;

    ID3D12Resource *counter = NULL;
    D3D12_UNORDERED_ACCESS_VIEW_DESC vd;
    convert_UNORDERED_ACCESS_VIEW_DESC(pArgs, r, &vd);
    if (pArgs->ResourceDimension == D3D12DDI_RD_BUFFER) {
        TRITON12_RESOURCE_CORE *c =
            (TRITON12_RESOURCE_CORE *)pArgs->Buffer.hDrvCounterResource.pDrvPrivate;
        counter = (c && c->pResource) ? c->pResource : NULL;
    }
    ID3D12Device14_CreateUnorderedAccessView(
        p->pDev, r ? r->pResource : NULL, counter, &vd, dst);
    TRITON12_VIEW_SHADOW s;
    memset(&s, 0, sizeof(s));
    s.Kind = TRITON12_SHADOW_UAV;
    s.pRes = r;
    s.Serial = t12ShadowName(p, r);
    if (counter) {
        s.pCounter = (TRITON12_RESOURCE_CORE *)pArgs->Buffer.hDrvCounterResource.pDrvPrivate;
        s.CounterSerial = t12ShadowName(p, s.pCounter);
    }
    s.Desc.Uav = vd;
    t12ShadowWrite(p, dst.ptr, &s);
}

VOID APIENTRY
t12CreateDepthStencilView(D3D12DDI_HDEVICE hDevice,
                          const D3D12DDIARG_CREATE_DEPTH_STENCIL_VIEW *pArgs,
                          D3D12DDI_CPU_DESCRIPTOR_HANDLE DestDescriptor)
{
    TRITON12_DEVICE_CORE *p = triton12Core(hDevice);
    TRITON12_RESOURCE_CORE *r =
        (TRITON12_RESOURCE_CORE *)pArgs->hDrvResource.pDrvPrivate;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    dst.ptr = (SIZE_T)DestDescriptor.ptr;

    D3D12_DEPTH_STENCIL_VIEW_DESC vd;
    convert_DEPTH_STENCIL_VIEW_DESC(pArgs, r, &vd);
    /* NULL resource is a null view, as for render targets above. */
    ID3D12Device14_CreateDepthStencilView(p->pDev, r ? r->pResource : NULL,
                                        &vd, dst);
    TRITON12_VIEW_SHADOW s;
    memset(&s, 0, sizeof(s));
    s.Kind = TRITON12_SHADOW_DSV;
    s.pRes = r;
    s.Serial = t12ShadowName(p, r);
    s.Desc.Dsv = vd;
    t12ShadowWrite(p, dst.ptr, &s);
}

D3D12DDI_GPU_VIRTUAL_ADDRESS APIENTRY
t12CheckResourceVirtualAddress(D3D12DDI_HDEVICE hDevice,
                               D3D12DDI_HRESOURCE hResource)
{
    TRITON12_RESOURCE_CORE *r = (TRITON12_RESOURCE_CORE *)hResource.pDrvPrivate;
    (void)hDevice;
    if (!r || !r->pResource)
        return 0;
    /* Host VAs pass through verbatim.  Cached because the wrapper call
     * is a wire round trip. */
    if (!r->GpuVa)
        r->GpuVa = ID3D12Resource_GetGPUVirtualAddress(r->pResource);
    return r->GpuVa;
}

