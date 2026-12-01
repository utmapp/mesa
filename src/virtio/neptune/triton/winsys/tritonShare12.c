/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Heaps and resources of a D3D12 device which are opened on it again.
 *
 * The D3D12 DDI has no flag for "shared": the runtime shares the kernel
 * resource it keeps for a heap, and whoever opens that gets the private
 * data of its allocations and nothing else (pfnOpenHeapAndResource).  So
 * the allocation of every heap and committed resource carries a key, and
 * the device keeps what the key names: the host objects and what Triton
 * knows about them.  An open on the same device takes another reference to
 * those objects.  An open from another device or process finds no entry
 * here: a texture is then opened through the host from its allocation's
 * description (t12OpenForeignTexture), and a heap or buffer of another
 * device fails.
 *
 * An entry lives until the heap or resource it was made for and every one
 * opened from it are destroyed, so a resource can be opened after the one
 * it was shared from is gone, as long as another opened one is left.
 */

#define _CRT_RAND_S
#include <stdlib.h>

#include "tritonDevice12.h"
#include "triton_log.h"

#define TRITON12_SHARE_MAGIC 0x53323154u /* "T12S" */

typedef struct TRITON12_SHARE_ENTRY {
    UINT64                          Serial;   /* 0: free */
    UINT32                          NextFree; /* index + 1 */
    UINT32                          Users;
    ID3D12Heap                     *pHeap;
    ID3D12Resource                 *pResource;
    D3D12_HEAP_DESC                 HeapDesc;
    D3D12DDIARG_CREATERESOURCE_0003 ResDesc;
    D3D12_HEAP_PROPERTIES           PlaceProps;
    BOOL                            PlaceHeap;
    BOOL                            TiledHost;
} TRITON12_SHARE_ENTRY;

static volatile LONG64 t12ShareDeviceIds;

void
triton12ShareInit(PTRITON12_DEVICE p)
{
    InitializeSRWLock(&p->km.ShareLock);
    /* Random, so that a key never names a device it was not made on: not
     * one of a later process with the same id, nor one whose key another
     * process wrote into an allocation of its own.  A counter only if no
     * random number can be had. */
    unsigned int lo = 0, hi = 0;
    if (rand_s(&lo) == 0 && rand_s(&hi) == 0 && (lo | hi))
        p->km.ShareId = ((UINT64)hi << 32) | lo;
    else
        p->km.ShareId = (UINT64)InterlockedIncrement64(&t12ShareDeviceIds);
}

void
triton12ShareFini(PTRITON12_DEVICE p)
{
    /* What the runtime did not destroy still holds host objects. */
    for (UINT i = 0; p->km.Share && i < p->km.ShareCap; i++) {
        TRITON12_SHARE_ENTRY *e = &p->km.Share[i];
        if (!e->Serial)
            continue;
        if (e->pResource)
            ID3D12Resource_Release(e->pResource);
        if (e->pHeap)
            ID3D12Heap_Release(e->pHeap);
    }
    free(p->km.Share);
    p->km.Share = NULL;
    p->km.ShareCap = 0;
    p->km.ShareFree = 0;
}

void
triton12ShareReserve(PTRITON12_DEVICE p, TRITON12_SHARE_REF *ref)
{
    ref->Slot = 0;
    ref->Serial = 0;

    AcquireSRWLockExclusive(&p->km.ShareLock);
    if (!p->km.ShareFree) {
        const UINT cap = p->km.ShareCap ? p->km.ShareCap * 2 : 256;
        TRITON12_SHARE_ENTRY *t =
            (TRITON12_SHARE_ENTRY *)realloc(p->km.Share, cap * sizeof(*t));
        if (!t) {
            ReleaseSRWLockExclusive(&p->km.ShareLock);
            return;
        }
        memset(t + p->km.ShareCap, 0, (cap - p->km.ShareCap) * sizeof(*t));
        for (UINT i = p->km.ShareCap; i < cap; i++)
            t[i].NextFree = i + 1 < cap ? i + 2 : 0;
        p->km.ShareFree = p->km.ShareCap + 1;
        p->km.Share = t;
        p->km.ShareCap = cap;
    }
    const UINT slot = p->km.ShareFree - 1;
    TRITON12_SHARE_ENTRY *e = &p->km.Share[slot];
    p->km.ShareFree = e->NextFree;
    memset(e, 0, sizeof(*e));
    e->Serial = ++p->km.ShareSerial;
    e->Users = 1;
    ref->Slot = slot;
    ref->Serial = e->Serial;
    ReleaseSRWLockExclusive(&p->km.ShareLock);
}

/* The entry of ref, or NULL.  The caller holds ShareLock. */
static TRITON12_SHARE_ENTRY *
t12ShareEntry(PTRITON12_DEVICE p, UINT32 slot, UINT64 serial)
{
    if (!serial || slot >= p->km.ShareCap || p->km.Share[slot].Serial != serial)
        return NULL;
    return &p->km.Share[slot];
}

void
triton12SharePublish(PTRITON12_DEVICE p, const TRITON12_SHARE_REF *ref,
                     PTRITON12_HEAP h, PTRITON12_RESOURCE r)
{
    AcquireSRWLockExclusive(&p->km.ShareLock);
    TRITON12_SHARE_ENTRY *e = t12ShareEntry(p, ref->Slot, ref->Serial);
    if (e) {
        if (h && h->core.pHeap) {
            e->pHeap = h->core.pHeap;
            ID3D12Heap_AddRef(e->pHeap);
            e->HeapDesc = h->core.Desc;
        }
        if (r && r->core.pResource) {
            e->pResource = r->core.pResource;
            ID3D12Resource_AddRef(e->pResource);
            e->ResDesc = r->core.Desc;
            e->PlaceHeap = r->core.pPlaceHeap != NULL;
            e->PlaceProps = r->core.PlaceProps;
            e->TiledHost = r->core.TiledHost;
        }
    }
    ReleaseSRWLockExclusive(&p->km.ShareLock);
}

void
triton12ShareRelease(PTRITON12_DEVICE p, TRITON12_SHARE_REF *ref)
{
    ID3D12Heap *pHeap = NULL;
    ID3D12Resource *pResource = NULL;

    if (!p || !ref->Serial)
        return;
    AcquireSRWLockExclusive(&p->km.ShareLock);
    TRITON12_SHARE_ENTRY *e = t12ShareEntry(p, ref->Slot, ref->Serial);
    if (e && --e->Users == 0) {
        pHeap = e->pHeap;
        pResource = e->pResource;
        memset(e, 0, sizeof(*e));
        e->NextFree = p->km.ShareFree;
        p->km.ShareFree = ref->Slot + 1;
    }
    ReleaseSRWLockExclusive(&p->km.ShareLock);
    ref->Slot = 0;
    ref->Serial = 0;

    /* Outside the lock: the last reference to a host object is a call to
     * the host. */
    if (pResource)
        ID3D12Resource_Release(pResource);
    if (pHeap)
        ID3D12Heap_Release(pHeap);
}

void
triton12ShareKey(PTRITON12_DEVICE p, const TRITON12_SHARE_REF *ref,
                 TRITON12_SHARE_KEY *key)
{
    memset(key, 0, sizeof(*key));
    if (!ref || !ref->Serial)
        return;
    key->Magic  = TRITON12_SHARE_MAGIC;
    key->Pid    = GetCurrentProcessId();
    key->Device = p->km.ShareId;
    key->Slot   = ref->Slot;
    key->Serial = ref->Serial;
}

BOOL
triton12ShareOpen(PTRITON12_DEVICE p, const void *priv, UINT privSize,
                  PTRITON12_HEAP h, PTRITON12_RESOURCE r)
{
    TRITON12_SHARE_KEY key;
    BOOL found = FALSE;

    /* The key is the end of the private data, whatever comes before it. */
    if (!priv || privSize < sizeof(key))
        return FALSE;
    memcpy(&key, (const BYTE *)priv + privSize - sizeof(key), sizeof(key));
    if (key.Magic != TRITON12_SHARE_MAGIC ||
        key.Pid != GetCurrentProcessId() || key.Device != p->km.ShareId) {
        TR_LOG("12.OpenHeapAndResource: not of this device (magic 0x%x pid "
               "%lu device %llu)", key.Magic, (unsigned long)key.Pid,
               (unsigned long long)key.Device);
        return FALSE;
    }

    AcquireSRWLockExclusive(&p->km.ShareLock);
    TRITON12_SHARE_ENTRY *e = t12ShareEntry(p, key.Slot, key.Serial);
    if (e && (e->pHeap || e->pResource)) {
        e->Users++;
        if (e->pHeap) {
            h->core.pHeap = e->pHeap;
            ID3D12Heap_AddRef(h->core.pHeap);
            h->core.Desc = e->HeapDesc;
        }
        if (e->pResource) {
            r->core.pResource = e->pResource;
            ID3D12Resource_AddRef(r->core.pResource);
            r->core.Desc = e->ResDesc;
            r->core.PlaceProps = e->PlaceProps;
            r->core.TiledHost = e->TiledHost;
            if (e->PlaceHeap)
                r->core.pPlaceHeap = h->core.pHeap;
            /* pfnMapHeap arrives on the heap's handle. */
            h->core.pResource = r->core.pResource;
        }
        h->km.Share.Slot = r->km.Share.Slot = key.Slot;
        h->km.Share.Serial = r->km.Share.Serial = key.Serial;
        found = TRUE;
    }
    ReleaseSRWLockExclusive(&p->km.ShareLock);
    if (!found)
        TR_LOG("12.OpenHeapAndResource: what it was shared from is gone");
    return found;
}
