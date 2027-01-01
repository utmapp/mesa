/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The DDI uses host descriptor addresses. For calls that consume descriptors
 * at record time, preserve their contents until the host replays the command
 * list.
 */

#include "triton_core12.h"
#include "triton_ddi_macros.h"
#include "triton_convert12.h"
#include "triton_log.h"

#include <stdlib.h>
#include <string.h>

#include "util/u_atomic.h"

/* ---------- the view shadow (triton_core12.h) ---------- */

/* A resource a shadow names. */
struct TRITON12_LIVE
{
    struct TRITON12_LIVE        *next;
    TRITON12_RESOURCE_CORE      *res;
    UINT64                       serial;
};

static UINT
t12_live_bucket(const TRITON12_RESOURCE_CORE *r)
{
    return (UINT)(((UINT_PTR)r >> 4) * 2654435761u) % TRITON12_LIVE_BUCKETS;
}

/* The serial a shadow of r carries, giving r one the first time. */
static UINT64
t12_shadow_name(TRITON12_DEVICE_CORE *p, TRITON12_RESOURCE_CORE *r)
{
    if (!r)
        return 0;
    if (r->shadow_serial)
        return r->shadow_serial;
    struct TRITON12_LIVE *e = malloc(sizeof(*e));
    if (!e)
        return 0;
    u_rwlock_wrlock(&p->shadow_lock);
    if (r->shadow_serial) {
        /* Another thread's view of r got here first. */
        free(e);
    } else {
        e->res = r;
        e->serial = ++p->next_shadow_serial;
        e->next = p->live[t12_live_bucket(r)];
        p->live[t12_live_bucket(r)] = e;
        r->shadow_serial = e->serial;
    }
    const UINT64 serial = r->shadow_serial;
    u_rwlock_wrunlock(&p->shadow_lock);
    return serial;
}

/* Validate the address and serial without dereferencing r. The runtime may
 * already have freed the resource. */
static BOOL
t12_shadow_live(TRITON12_DEVICE_CORE *p, const TRITON12_RESOURCE_CORE *r, UINT64 serial)
{
    BOOL live = FALSE;
    if (!r || !serial)
        return FALSE;
    u_rwlock_rdlock(&p->shadow_lock);
    for (const struct TRITON12_LIVE *e = p->live[t12_live_bucket(r)]; e; e = e->next)
        if (e->res == r) {
            live = e->serial == serial;
            break;
        }
    u_rwlock_rdunlock(&p->shadow_lock);
    return live;
}

void
t12_shadow_resource_gone(TRITON12_DEVICE_CORE *p, TRITON12_RESOURCE_CORE *r)
{
    if (!p || !r || !r->shadow_serial)
        return;
    u_rwlock_wrlock(&p->shadow_lock);
    for (struct TRITON12_LIVE **pp = &p->live[t12_live_bucket(r)]; *pp; pp = &(*pp)->next)
        if ((*pp)->res == r) {
            struct TRITON12_LIVE *e = *pp;
            *pp = e->next;
            free(e);
            break;
        }
    r->shadow_serial = 0;
    u_rwlock_wrunlock(&p->shadow_lock);
}

void
t12_shadow_device_fini(TRITON12_DEVICE_CORE *p)
{
    u_rwlock_wrlock(&p->shadow_lock);
    for (UINT i = 0; i < TRITON12_LIVE_BUCKETS; i++)
        while (p->live[i]) {
            struct TRITON12_LIVE *e = p->live[i];
            p->live[i] = e->next;
            free(e);
        }
    TRITON12_SCRATCH *sc = p->scratch_free;
    p->scratch_free = NULL;
    u_rwlock_wrunlock(&p->shadow_lock);
    u_rwlock_wrlock(&p->heap_range_lock);
    free(p->heap_ranges);
    p->heap_ranges = NULL;
    p->heap_range_count = p->heap_range_capacity = 0;
    u_rwlock_wrunlock(&p->heap_range_lock);
    while (sc) {
        TRITON12_SCRATCH *next = sc->next;
        for (UINT i = 0; i < 3; i++)
            if (sc->heap[i])
                ID3D12DescriptorHeap_Release(sc->heap[i]);
        free(sc);
        sc = next;
    }
}

/* ---------- the shadowed heaps by CPU handle ---------- */

/* The CPU handles of a shadowed heap: [Start, End). */
struct TRITON12_HEAP_RANGE
{
    UINT64                       start;
    UINT64                       end;
    PTRITON12_DESCRIPTOR_HEAP    heap;
};

/* Caller holds heap_range_lock.  The index of the first range which ends after
 * handle. */
static UINT
t12_heap_range_at(const TRITON12_DEVICE_CORE *p, UINT64 handle)
{
    UINT lo = 0, hi = p->heap_range_count;
    while (lo < hi) {
        const UINT mid = lo + (hi - lo) / 2;
        if (p->heap_ranges[mid].end <= handle)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static BOOL
t12_heap_range_add(TRITON12_DEVICE_CORE *p, PTRITON12_DESCRIPTOR_HEAP h)
{
    BOOL ok = FALSE;
    u_rwlock_wrlock(&p->heap_range_lock);
    if (p->heap_range_count == p->heap_range_capacity) {
        const UINT cap = p->heap_range_capacity ? p->heap_range_capacity * 2 : 32;
        struct TRITON12_HEAP_RANGE *grown =
            realloc(p->heap_ranges, cap * sizeof(*grown));
        if (grown) {
            p->heap_ranges = grown;
            p->heap_range_capacity = cap;
        }
    }
    if (p->heap_range_count < p->heap_range_capacity) {
        const UINT at = t12_heap_range_at(p, h->cpu_start);
        memmove(&p->heap_ranges[at + 1], &p->heap_ranges[at],
                (p->heap_range_count - at) * sizeof(p->heap_ranges[0]));
        p->heap_ranges[at].start = h->cpu_start;
        p->heap_ranges[at].end = h->cpu_start + (UINT64)h->count * h->increment;
        p->heap_ranges[at].heap = h;
        p->heap_range_count++;
        ok = TRUE;
    }
    u_rwlock_wrunlock(&p->heap_range_lock);
    return ok;
}

static void
t12_heap_range_remove(TRITON12_DEVICE_CORE *p, PTRITON12_DESCRIPTOR_HEAP h)
{
    u_rwlock_wrlock(&p->heap_range_lock);
    const UINT at = t12_heap_range_at(p, h->cpu_start);
    if (at < p->heap_range_count && p->heap_ranges[at].heap == h) {
        memmove(&p->heap_ranges[at], &p->heap_ranges[at + 1],
                (p->heap_range_count - at - 1) * sizeof(p->heap_ranges[0]));
        p->heap_range_count--;
    }
    u_rwlock_wrunlock(&p->heap_range_lock);
}

/* Find the shadowed heap and slot for a CPU handle. Return NULL if no heap
 * contains the handle. */
static PTRITON12_DESCRIPTOR_HEAP
t12_heap_of(TRITON12_DEVICE_CORE *p, UINT64 handle, UINT32 *slot)
{
    PTRITON12_DESCRIPTOR_HEAP h = NULL;
    u_rwlock_rdlock(&p->heap_range_lock);
    const UINT at = t12_heap_range_at(p, handle);
    if (at < p->heap_range_count && p->heap_ranges[at].start <= handle) {
        h = p->heap_ranges[at].heap;
        *slot = (UINT32)((handle - h->cpu_start) / h->increment);
    }
    u_rwlock_rdunlock(&p->heap_range_lock);
    return h;
}

void
t12_heap_shadow_init(TRITON12_DEVICE_CORE *p, PTRITON12_DESCRIPTOR_HEAP h, UINT type,
                     UINT count, BOOL shader_visible)
{
    h->type = type;
    h->count = count;
    /* Only for an implementation which reads a list's descriptors when it
     * runs the list (TRITON12_DEVICE_CORE.list_views). */
    h->shadowed = p && p->list_views &&
                  (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV ||
                   type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV ||
                   (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && !shader_visible));
    if (!h->shadowed || !h->heap || !count)
        return;
    /* The table knows a heap from the time it answers for its first
     * descriptor. */
    D3D12_CPU_DESCRIPTOR_HANDLE start;
    h->heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(h->heap, &start);
    h->cpu_start = start.ptr;
    h->increment = ID3D12Device14_GetDescriptorHandleIncrementSize(
        p->device, (D3D12_DESCRIPTOR_HEAP_TYPE)type);
    if (!h->increment || !t12_heap_range_add(p, h))
        h->shadowed = FALSE;
}

void
t12_heap_shadow_fini(TRITON12_DEVICE_CORE *p, PTRITON12_DESCRIPTOR_HEAP h)
{
    if (!h || !h->shadowed || !p)
        return;
    t12_heap_range_remove(p, h);
    TRITON12_VIEW_SHADOW *volatile *slots = h->slots;
    h->slots = NULL;
    if (!slots)
        return;
    for (UINT i = 0; i < h->count; i++)
        free(slots[i]);
    free((void *)slots);
    if (h->type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && p)
        p_atomic_dec(&p->uav_shadow_heaps);
}

/* Allocate shadow slots on the first RTV, DSV or UAV write. */
static TRITON12_VIEW_SHADOW *volatile *
t12_heap_slots(TRITON12_DEVICE_CORE *p, PTRITON12_DESCRIPTOR_HEAP h)
{
    TRITON12_VIEW_SHADOW *volatile *slots = h->slots;
    if (slots)
        return slots;
    slots = calloc(h->count, sizeof(*slots));
    if (!slots)
        return NULL;
    TRITON12_VIEW_SHADOW *volatile *prev = p_atomic_cmpxchg_ptr(&h->slots, NULL, slots);
    if (prev) {
        free((void *)slots);
        return prev;
    }
    if (h->type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)
        p_atomic_inc(&p->uav_shadow_heaps);
    return slots;
}

/* Replace the shadow at handle. NULL clears the entry. */
static void
t12_shadow_write(TRITON12_DEVICE_CORE *p, SIZE_T handle, const TRITON12_VIEW_SHADOW *view)
{
    if (!p->list_views)
        return;
    UINT32 slot = 0;
    PTRITON12_DESCRIPTOR_HEAP h = t12_heap_of(p, handle, &slot);
    if (!h || !h->shadowed || slot >= h->count)
        return;
    /* If allocating a resource serial failed, keep the application's
     * descriptor. An untracked resource may still be live. */
    if (view && view->res && !view->serial)
        view = NULL;
    TRITON12_VIEW_SHADOW *volatile *slots = view ? t12_heap_slots(p, h) : h->slots;
    if (!slots)
        return;
    if (!view) {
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
    /* Byte for byte, padding included: t12_scratch_view compares shadows with
     * memcmp. */
    memcpy(e, view, sizeof(*e));
}

static const TRITON12_VIEW_SHADOW *
t12_shadow_read(TRITON12_DEVICE_CORE *p, SIZE_T handle)
{
    if (!p->list_views)
        return NULL;
    UINT32 slot = 0;
    PTRITON12_DESCRIPTOR_HEAP h = t12_heap_of(p, handle, &slot);
    if (!h || !h->shadowed || !h->slots || slot >= h->count)
        return NULL;
    return h->slots[slot];
}

/* CopyDescriptors: destination range by range, the sources taken in order. */
void
t12_shadow_copy(TRITON12_DEVICE_CORE *p, UINT num_dest, const SIZE_T *dest_starts,
                const UINT *dest_sizes, UINT num_src, const SIZE_T *src_starts,
                const UINT *src_sizes, UINT type)
{
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER || !dest_starts || !src_starts ||
        !p->list_views)
        return;
    /* The copies of every frame are between heaps which hold no view of
     * the three kinds. */
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && !p->uav_shadow_heaps)
        return;

    UINT si = 0, so = 0;   /* source range and offset in it */
    for (UINT di = 0; di < num_dest; di++) {
        const UINT dn = dest_sizes ? dest_sizes[di] : 1;
        UINT32 dslot = 0;
        PTRITON12_DESCRIPTOR_HEAP dh = t12_heap_of(p, dest_starts[di], &dslot);
        const BOOL dshadow = dh && dh->shadowed;
        if (!dshadow) {
            /* The usual per-frame copy, into a shader-visible heap: its
             * sources are passed over a range at a time. */
            UINT left = dn;
            while (left) {
                while (si < num_src && so >= (src_sizes ? src_sizes[si] : 1)) {
                    si++;
                    so = 0;
                }
                if (si >= num_src)
                    return;
                const UINT avail = (src_sizes ? src_sizes[si] : 1) - so;
                const UINT step = avail < left ? avail : left;
                so += step;
                left -= step;
            }
            continue;
        }
        for (UINT k = 0; k < dn; k++) {
            while (si < num_src && so >= (src_sizes ? src_sizes[si] : 1)) {
                si++;
                so = 0;
            }
            if (si >= num_src)
                return;
            if (dshadow && dslot + k < dh->count) {
                UINT32 sslot = 0;
                PTRITON12_DESCRIPTOR_HEAP sh = t12_heap_of(p, src_starts[si], &sslot);
                const TRITON12_VIEW_SHADOW *s =
                    (sh && sh->shadowed && sh->slots && sslot + so < sh->count)
                        ? sh->slots[sslot + so] : NULL;
                if (s || (dh->slots && dh->slots[dslot + k])) {
                    TRITON12_VIEW_SHADOW *volatile *slots = s ? t12_heap_slots(p, dh) : dh->slots;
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
t12_list_scratch(PTRITON12_LIST l)
{
    TRITON12_DEVICE_CORE *p = l->device;
    if (l->scratch)
        return l->scratch;
    u_rwlock_wrlock(&p->shadow_lock);
    TRITON12_SCRATCH *sc = p->scratch_free;
    if (sc)
        p->scratch_free = sc->next;
    u_rwlock_wrunlock(&p->shadow_lock);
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
            if (FAILED(ID3D12Device14_CreateDescriptorHeap(p->device, &hd, &IID_ID3D12DescriptorHeap,
                                                           (void **)&sc->heap[i])) ||
                !sc->heap[i]) {
                for (UINT j = 0; j < i; j++)
                    ID3D12DescriptorHeap_Release(sc->heap[j]);
                free(sc);
                return NULL;
            }
            sc->heap[i]->lpVtbl->GetCPUDescriptorHandleForHeapStart(sc->heap[i], &start);
            sc->start[i] = start.ptr;
            sc->increment[i] = ID3D12Device14_GetDescriptorHandleIncrementSize(p->device, hd.Type);
        }
    }
    sc->next = NULL;
    memset(sc->valid, 0, sizeof(sc->valid));
    l->scratch = sc;
    return sc;
}

void
t12_list_wrote(PTRITON12_LIST l, TRITON12_RESOURCE_CORE *r, BOOL fill)
{
    if (!l || !r || !r->km_surface)
        return;
    for (UINT i = 0; i < l->written_count; ++i)
        if (l->written[i].res == r && l->written[i].fill == fill &&
            l->written[i].serial == r->shadow_serial)
            return;
    if (l->written_count == TRITON12_WRITTEN_MAX) {
        TR_LOG_ONCE("12.ListWrote: a list writes more than %u surfaces the "
                    "kernel can show; the rest are not named in its "
                    "submission", TRITON12_WRITTEN_MAX);
        return;
    }
    const UINT64 serial = t12_shadow_name(l->device, r);
    if (!serial)
        return;
    l->written[l->written_count].res = r;
    l->written[l->written_count].serial = serial;
    l->written[l->written_count].fill = fill;
    l->written_count++;
}

TRITON12_RESOURCE_CORE *
t12_list_written_at(PTRITON12_LIST l, UINT i, BOOL *fill)
{
    if (i >= l->written_count ||
        !t12_shadow_live(l->device, l->written[i].res, l->written[i].serial))
        return NULL;
    *fill = l->written[i].fill;
    return l->written[i].res;
}

/* Start each recording with an empty write set and unknown slot contents. An
 * unexecuted list never updates the host descriptors. */
void
t12_list_scratch_rewind(PTRITON12_LIST l)
{
    l->written_count = 0;
    if (l->scratch)
        memset(l->scratch->valid, 0, sizeof(l->scratch->valid));
}

void
t12_list_scratch_release(PTRITON12_LIST l)
{
    TRITON12_SCRATCH *sc = l->scratch;
    if (!sc || !l->device)
        return;
    l->scratch = NULL;
    u_rwlock_wrlock(&l->device->shadow_lock);
    sc->next = l->device->scratch_free;
    l->device->scratch_free = sc;
    u_rwlock_wrunlock(&l->device->shadow_lock);
}

/* Recreate the view in the list's slot unless it already matches. Update
 * *handle to point to the list-local descriptor. */
static void
t12_scratch_view(PTRITON12_LIST l, const TRITON12_VIEW_SHADOW *s, BOOL live,
                 UINT index, D3D12_CPU_DESCRIPTOR_HANDLE *handle)
{
    TRITON12_DEVICE_CORE *p = l->device;
    const UINT kind = s->kind;
    TRITON12_SCRATCH *sc = t12_list_scratch(l);
    if (!sc)
        return;
    const UINT heap = kind - TRITON12_SHADOW_RTV;
    const UINT held = kind == TRITON12_SHADOW_RTV ? index : TRITON12_SCRATCH_RTVS + heap - 1;
    if (kind == TRITON12_SHADOW_RTV && index >= TRITON12_SCRATCH_RTVS)
        return;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    dst.ptr = sc->start[heap] + (SIZE_T)(kind == TRITON12_SHADOW_RTV ? index : 0) * sc->increment[heap];

    const BOOL counter = s->counter && t12_shadow_live(p, s->counter, s->counter_serial);
    if (!(live && sc->valid[held] && !memcmp(&sc->held[held], s, sizeof(*s)))) {
        ID3D12Resource *res = (live && s->res) ? s->res->resource : NULL;
        /* In the list's stream: the host may run the list's calls long
         * after this, and the slot is written again by then. */
        if (kind == TRITON12_SHADOW_RTV)
            p->list_views->create_rtv(l->list, p->device, res, &s->desc.rtv, dst);
        else if (kind == TRITON12_SHADOW_DSV)
            p->list_views->create_dsv(l->list, p->device, res, &s->desc.dsv, dst);
        else
            p->list_views->create_uav(l->list, p->device, res,
                                      counter ? s->counter->resource : NULL,
                                      &s->desc.uav, dst);
        memcpy(&sc->held[held], s, sizeof(*s));
        sc->valid[held] = live;
    }
    *handle = dst;
}

void
t12_list_view(PTRITON12_LIST l, UINT kind, UINT index, D3D12_CPU_DESCRIPTOR_HANDLE *handle)
{
    TRITON12_DEVICE_CORE *p = l->device;
    const TRITON12_VIEW_SHADOW *s = t12_shadow_read(p, handle->ptr);
    if (!s || s->kind != kind)
        return;
    /* Ignore a stale descriptor after its resource has been destroyed. */
    const BOOL live = !s->res || t12_shadow_live(p, s->res, s->serial);
    /* Every call which takes one of these views writes through it (a bind
     * for output, a clear, a render pass). */
    if (live)
        t12_list_wrote(l, s->res, FALSE);
    t12_scratch_view(l, s, live, index, handle);
}

/* D3D12DDI_DESCRIPTOR_HEAP_TYPE and D3D12_DESCRIPTOR_HEAP_TYPE agree
 * (CBV_SRV_UAV=0, SAMPLER=1, RTV=2, DSV=3). */

D3D12DDI_CPU_DESCRIPTOR_HANDLE APIENTRY
t12_get_cpu_descriptor_handle_for_heap_start(D3D12DDI_HDEVICE device,
                                             D3D12DDI_HDESCRIPTORHEAP descriptor_heap)
{
    D3D12DDI_CPU_DESCRIPTOR_HANDLE out;
    PTRITON12_DESCRIPTOR_HEAP h =
        (PTRITON12_DESCRIPTOR_HEAP)descriptor_heap.pDrvPrivate;
    (void)device;
    out.ptr = 0;
    if (h && h->heap) {
        D3D12_CPU_DESCRIPTOR_HANDLE api;
        h->heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(h->heap, &api);
        out.ptr = api.ptr;
    }
    return out;
}

D3D12DDI_GPU_DESCRIPTOR_HANDLE APIENTRY
t12_get_gpu_descriptor_handle_for_heap_start(D3D12DDI_HDEVICE device,
                                             D3D12DDI_HDESCRIPTORHEAP descriptor_heap)
{
    D3D12DDI_GPU_DESCRIPTOR_HANDLE out;
    PTRITON12_DESCRIPTOR_HEAP h =
        (PTRITON12_DESCRIPTOR_HEAP)descriptor_heap.pDrvPrivate;
    (void)device;
    out.ptr = 0;
    if (h && h->heap) {
        D3D12_GPU_DESCRIPTOR_HANDLE api;
        h->heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(h->heap, &api);
        out.ptr = api.ptr;
    }
    return out;
}

/* View creation */

VOID APIENTRY
t12_create_render_target_view(D3D12DDI_HDEVICE device,
                              const D3D12DDIARG_CREATE_RENDER_TARGET_VIEW_0002 *args,
                              D3D12DDI_CPU_DESCRIPTOR_HANDLE dest_descriptor)
{
    TRITON12_DEVICE_CORE *p = triton12_core(device);
    TRITON12_RESOURCE_CORE *r =
        (TRITON12_RESOURCE_CORE *)args->hDrvResource.pDrvPrivate;

    /* dest_descriptor.ptr is the HOST cpu-descriptor value the runtime
     * computed from our heap-start + host increment: pass verbatim. */
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    dst.ptr = (SIZE_T)dest_descriptor.ptr;

    D3D12_RENDER_TARGET_VIEW_DESC vd;
    convert_RENDER_TARGET_VIEW_DESC(args, r, &vd);
    /* A NULL resource is a null view, which is how an app clears a heap
     * slot.  It must still be written: skipping it leaves the slot naming
     * whatever it named before, which may since have been destroyed. */
    ID3D12Device14_CreateRenderTargetView(p->device, r ? r->resource : NULL,
                                        &vd, dst);
    TRITON12_VIEW_SHADOW s;
    memset(&s, 0, sizeof(s));
    s.kind = TRITON12_SHADOW_RTV;
    s.res = r;
    s.serial = t12_shadow_name(p, r);
    s.desc.rtv = vd;
    t12_shadow_write(p, dst.ptr, &s);
}


/* ---------- remaining view creates (P6) ---------- */

VOID APIENTRY
t12_create_shader_resource_view(D3D12DDI_HDEVICE device,
                                const D3D12DDIARG_CREATE_SHADER_RESOURCE_VIEW_0002 *args,
                                D3D12DDI_CPU_DESCRIPTOR_HANDLE dest_descriptor)
{
    TRITON12_DEVICE_CORE *p = triton12_core(device);
    TRITON12_RESOURCE_CORE *r =
        (TRITON12_RESOURCE_CORE *)args->hDrvResource.pDrvPrivate;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    dst.ptr = (SIZE_T)dest_descriptor.ptr;

    D3D12_SHADER_RESOURCE_VIEW_DESC vd;
    convert_SHADER_RESOURCE_VIEW_DESC(args, r, &vd);
    ID3D12Device14_CreateShaderResourceView(
        p->device, r ? r->resource : NULL, &vd, dst);
    /* The slot may have held a UAV. */
    if (p->uav_shadow_heaps)
        t12_shadow_write(p, dst.ptr, NULL);
}

VOID APIENTRY
t12_create_constant_buffer_view(D3D12DDI_HDEVICE device,
                                const D3D12DDI_CONSTANT_BUFFER_VIEW_DESC *desc,
                                D3D12DDI_CPU_DESCRIPTOR_HANDLE dest_descriptor)
{
    TRITON12_DEVICE_CORE *p = triton12_core(device);
    if (!desc)
        return;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    dst.ptr = (SIZE_T)dest_descriptor.ptr;
    D3D12_CONSTANT_BUFFER_VIEW_DESC vd;
    vd.BufferLocation = desc->BufferLocation; /* host VA, verbatim */
    vd.SizeInBytes = desc->SizeInBytes;
    ID3D12Device14_CreateConstantBufferView(p->device, &vd, dst);
    /* The slot may have held a UAV. */
    if (p->uav_shadow_heaps)
        t12_shadow_write(p, dst.ptr, NULL);
}

VOID APIENTRY
t12_create_unordered_access_view(D3D12DDI_HDEVICE device,
                                 const D3D12DDIARG_CREATE_UNORDERED_ACCESS_VIEW_0002 *args,
                                 D3D12DDI_CPU_DESCRIPTOR_HANDLE dest_descriptor)
{
    TRITON12_DEVICE_CORE *p = triton12_core(device);
    TRITON12_RESOURCE_CORE *r =
        (TRITON12_RESOURCE_CORE *)args->hDrvResource.pDrvPrivate;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    dst.ptr = (SIZE_T)dest_descriptor.ptr;

    ID3D12Resource *counter = NULL;
    D3D12_UNORDERED_ACCESS_VIEW_DESC vd;
    convert_UNORDERED_ACCESS_VIEW_DESC(args, r, &vd);
    if (args->ResourceDimension == D3D12DDI_RD_BUFFER) {
        TRITON12_RESOURCE_CORE *c =
            (TRITON12_RESOURCE_CORE *)args->Buffer.hDrvCounterResource.pDrvPrivate;
        counter = (c && c->resource) ? c->resource : NULL;
    }
    ID3D12Device14_CreateUnorderedAccessView(
        p->device, r ? r->resource : NULL, counter, &vd, dst);
    TRITON12_VIEW_SHADOW s;
    memset(&s, 0, sizeof(s));
    s.kind = TRITON12_SHADOW_UAV;
    s.res = r;
    s.serial = t12_shadow_name(p, r);
    if (counter) {
        s.counter = (TRITON12_RESOURCE_CORE *)args->Buffer.hDrvCounterResource.pDrvPrivate;
        s.counter_serial = t12_shadow_name(p, s.counter);
    }
    s.desc.uav = vd;
    t12_shadow_write(p, dst.ptr, &s);
}

VOID APIENTRY
t12_create_depth_stencil_view(D3D12DDI_HDEVICE device,
                              const D3D12DDIARG_CREATE_DEPTH_STENCIL_VIEW *args,
                              D3D12DDI_CPU_DESCRIPTOR_HANDLE dest_descriptor)
{
    TRITON12_DEVICE_CORE *p = triton12_core(device);
    TRITON12_RESOURCE_CORE *r =
        (TRITON12_RESOURCE_CORE *)args->hDrvResource.pDrvPrivate;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    dst.ptr = (SIZE_T)dest_descriptor.ptr;

    D3D12_DEPTH_STENCIL_VIEW_DESC vd;
    convert_DEPTH_STENCIL_VIEW_DESC(args, r, &vd);
    /* NULL resource is a null view, as for render targets above. */
    ID3D12Device14_CreateDepthStencilView(p->device, r ? r->resource : NULL,
                                        &vd, dst);
    TRITON12_VIEW_SHADOW s;
    memset(&s, 0, sizeof(s));
    s.kind = TRITON12_SHADOW_DSV;
    s.res = r;
    s.serial = t12_shadow_name(p, r);
    s.desc.dsv = vd;
    t12_shadow_write(p, dst.ptr, &s);
}

D3D12DDI_GPU_VIRTUAL_ADDRESS APIENTRY
t12_check_resource_virtual_address(D3D12DDI_HDEVICE device,
                                   D3D12DDI_HRESOURCE resource)
{
    TRITON12_RESOURCE_CORE *r = (TRITON12_RESOURCE_CORE *)resource.pDrvPrivate;
    (void)device;
    if (!r || !r->resource)
        return 0;
    /* Host VAs pass through verbatim.  Cached because the wrapper call
     * is a wire round trip. */
    if (!r->gpu_va)
        r->gpu_va = ID3D12Resource_GetGPUVirtualAddress(r->resource);
    return r->gpu_va;
}
