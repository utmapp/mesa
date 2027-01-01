/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * OpenHeapAndResource receives the allocation's private data. Store a key
 * there so a same-device open can recover the host objects and their
 * metadata. Other devices and processes must use the shared texture
 * description to import the resource.
 */

#define _CRT_RAND_S
#include <stdlib.h>

#include "triton_device12.h"
#include "triton_log.h"

#include "util/u_atomic.h"

#define TRITON12_SHARE_MAGIC 0x53323154u /* "T12S" */

typedef struct TRITON12_SHARE_ENTRY {
    UINT64                          serial;    /* 0: free */
    UINT32                          next_free; /* index + 1 */
    UINT32                          users;
    ID3D12Heap                     *heap;
    ID3D12Resource                 *resource;
    D3D12_HEAP_DESC                 heap_desc;
    D3D12DDIARG_CREATERESOURCE_0003 res_desc;
    D3D12_HEAP_PROPERTIES           place_props;
    BOOL                            place_heap;
    BOOL                            tiled_host;
} TRITON12_SHARE_ENTRY;

static uint64_t t12_share_device_ids;

void
triton12_share_init(PTRITON12_DEVICE p)
{
    /* Generate a per-device key to distinguish devices even if the OS reuses
     * a process ID. Fall back to a counter if random generation fails. */
    unsigned int lo = 0, hi = 0;
    if (rand_s(&lo) == 0 && rand_s(&hi) == 0 && (lo | hi))
        p->km.share_id = ((UINT64)hi << 32) | lo;
    else
        p->km.share_id = p_atomic_inc_return(&t12_share_device_ids);
}

void
triton12_share_fini(PTRITON12_DEVICE p)
{
    /* Release host objects left in the table by the runtime. */
    for (UINT i = 0; p->km.share && i < p->km.share_cap; i++) {
        TRITON12_SHARE_ENTRY *e = &p->km.share[i];
        if (!e->serial)
            continue;
        if (e->resource)
            ID3D12Resource_Release(e->resource);
        if (e->heap)
            ID3D12Heap_Release(e->heap);
    }
    free(p->km.share);
    p->km.share = NULL;
    p->km.share_cap = 0;
    p->km.share_free = 0;
}

void
triton12_share_reserve(PTRITON12_DEVICE p, TRITON12_SHARE_REF *ref)
{
    ref->slot = 0;
    ref->serial = 0;

    simple_mtx_lock(&p->km.share_lock);
    if (!p->km.share_free) {
        const UINT cap = p->km.share_cap ? p->km.share_cap * 2 : 256;
        TRITON12_SHARE_ENTRY *t =
            (TRITON12_SHARE_ENTRY *)realloc(p->km.share, cap * sizeof(*t));
        if (!t) {
            simple_mtx_unlock(&p->km.share_lock);
            return;
        }
        memset(t + p->km.share_cap, 0, (cap - p->km.share_cap) * sizeof(*t));
        for (UINT i = p->km.share_cap; i < cap; i++)
            t[i].next_free = i + 1 < cap ? i + 2 : 0;
        p->km.share_free = p->km.share_cap + 1;
        p->km.share = t;
        p->km.share_cap = cap;
    }
    const UINT slot = p->km.share_free - 1;
    TRITON12_SHARE_ENTRY *e = &p->km.share[slot];
    p->km.share_free = e->next_free;
    memset(e, 0, sizeof(*e));
    e->serial = ++p->km.share_serial;
    e->users = 1;
    ref->slot = slot;
    ref->serial = e->serial;
    simple_mtx_unlock(&p->km.share_lock);
}

/* Look up ref under share_lock. Return NULL for a stale reference. */
static TRITON12_SHARE_ENTRY *
t12_share_entry(PTRITON12_DEVICE p, UINT32 slot, UINT64 serial)
{
    if (!serial || slot >= p->km.share_cap || p->km.share[slot].serial != serial)
        return NULL;
    return &p->km.share[slot];
}

void
triton12_share_publish(PTRITON12_DEVICE p, const TRITON12_SHARE_REF *ref,
                       PTRITON12_HEAP h, PTRITON12_RESOURCE r)
{
    simple_mtx_lock(&p->km.share_lock);
    TRITON12_SHARE_ENTRY *e = t12_share_entry(p, ref->slot, ref->serial);
    if (e) {
        if (h && h->core.heap) {
            e->heap = h->core.heap;
            ID3D12Heap_AddRef(e->heap);
            e->heap_desc = h->core.desc;
        }
        if (r && r->core.resource) {
            e->resource = r->core.resource;
            ID3D12Resource_AddRef(e->resource);
            e->res_desc = r->core.desc;
            e->place_heap = r->core.place_heap != NULL;
            e->place_props = r->core.place_props;
            e->tiled_host = r->core.tiled_host;
        }
    }
    simple_mtx_unlock(&p->km.share_lock);
}

void
triton12_share_release(PTRITON12_DEVICE p, TRITON12_SHARE_REF *ref)
{
    ID3D12Heap *heap = NULL;
    ID3D12Resource *resource = NULL;

    if (!p || !ref->serial)
        return;
    simple_mtx_lock(&p->km.share_lock);
    TRITON12_SHARE_ENTRY *e = t12_share_entry(p, ref->slot, ref->serial);
    if (e && --e->users == 0) {
        heap = e->heap;
        resource = e->resource;
        memset(e, 0, sizeof(*e));
        e->next_free = p->km.share_free;
        p->km.share_free = ref->slot + 1;
    }
    simple_mtx_unlock(&p->km.share_lock);
    ref->slot = 0;
    ref->serial = 0;

    /* Drop the last reference outside the lock because Release can call the
     * host. */
    if (resource)
        ID3D12Resource_Release(resource);
    if (heap)
        ID3D12Heap_Release(heap);
}

void
triton12_share_key(PTRITON12_DEVICE p, const TRITON12_SHARE_REF *ref,
                   TRITON12_SHARE_KEY *key)
{
    memset(key, 0, sizeof(*key));
    if (!ref || !ref->serial)
        return;
    key->magic  = TRITON12_SHARE_MAGIC;
    key->pid    = GetCurrentProcessId();
    key->device = p->km.share_id;
    key->slot   = ref->slot;
    key->serial = ref->serial;
}

BOOL
triton12_share_open(PTRITON12_DEVICE p, const void *priv, UINT priv_size,
                    PTRITON12_HEAP h, PTRITON12_RESOURCE r)
{
    TRITON12_SHARE_KEY key;
    BOOL found = FALSE;

    /* Read the key from the end of the allocation's private data. */
    if (!priv || priv_size < sizeof(key))
        return FALSE;
    memcpy(&key, (const BYTE *)priv + priv_size - sizeof(key), sizeof(key));
    if (key.magic != TRITON12_SHARE_MAGIC ||
        key.pid != GetCurrentProcessId() || key.device != p->km.share_id) {
        TR_LOG("12.OpenHeapAndResource: not of this device (magic 0x%x pid "
               "%lu device %llu)", key.magic, (unsigned long)key.pid,
               (unsigned long long)key.device);
        return FALSE;
    }

    simple_mtx_lock(&p->km.share_lock);
    TRITON12_SHARE_ENTRY *e = t12_share_entry(p, key.slot, key.serial);
    if (e && (e->heap || e->resource)) {
        e->users++;
        if (e->heap) {
            h->core.heap = e->heap;
            ID3D12Heap_AddRef(h->core.heap);
            h->core.desc = e->heap_desc;
        }
        if (e->resource) {
            r->core.resource = e->resource;
            ID3D12Resource_AddRef(r->core.resource);
            r->core.desc = e->res_desc;
            r->core.place_props = e->place_props;
            r->core.tiled_host = e->tiled_host;
            if (e->place_heap)
                r->core.place_heap = h->core.heap;
            /* pfnMapHeap arrives on the heap's handle. */
            h->core.resource = r->core.resource;
        }
        h->km.share.slot = r->km.share.slot = key.slot;
        h->km.share.serial = r->km.share.serial = key.serial;
        found = TRUE;
    }
    simple_mtx_unlock(&p->km.share_lock);
    if (!found)
        TR_LOG("12.OpenHeapAndResource: what it was shared from is gone");
    return found;
}
