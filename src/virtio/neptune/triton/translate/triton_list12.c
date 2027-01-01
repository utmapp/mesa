/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Translate command pool, recorder and list operations that require more than
 * a direct ID3D12GraphicsCommandList call.
 */

#include "triton_core12.h"
#include "triton_log.h"
#include "triton_ddi_macros.h"
#include "triton_convert12.h"

#include "triton_ddi_gen12.h"

#include "util/macros.h"


static D3D12_COMMAND_LIST_TYPE
t12_list_api_type(D3D12DDI_COMMAND_LIST_TYPE list_type,
                  D3D12DDI_COMMAND_QUEUE_FLAGS queue_flags)
{
    if (list_type == D3D12DDI_COMMAND_LIST_TYPE_BUNDLE)
        return D3D12_COMMAND_LIST_TYPE_BUNDLE;
    /* As a queue's: 3D is asked first (generated, gen/triton_ddi_gen.py). */
    D3D12_COMMAND_LIST_TYPE type;
    CONVERT_DISPATCH(COMMAND_LIST_TYPE, D3D12DDI, D3D12, &queue_flags, &type);
    return type;
}

/* Hand the runtime the list's dispatch table (direct or bundle), captured
 * in pfnFillDDITable. */
static void
t12_list_set_table(TRITON12_DEVICE_CORE *p, D3D12DDI_COMMAND_LIST_TYPE type,
                   D3D12DDI_HRTCOMMANDLIST rt_list)
{
    const UINT idx = (type == D3D12DDI_COMMAND_LIST_TYPE_BUNDLE) ? 1 : 0;
    p->um_callbacks->pfnSetCommandListDDITableCb(
        rt_list, p->rt_table_cmd_list[idx]);
}

/* Reset and Close return void at the DDI. Report host failures through
 * pfnSetErrorCb so the API call that caused the error fails. */
static void
t12_list_error(PTRITON12_LIST l, const char *what, HRESULT hr)
{
    TR_LOG("12.%s FAILED hr=0x%08lx list=%p tid=%lu", what,
           (unsigned long)hr, (void *)l, (unsigned long)GetCurrentThreadId());
    const D3D12DDI_CORELAYER_DEVICECALLBACKS_0022 *cb = l->device->um_callbacks;
    if (l->rt_list.handle)
        cb->pfnSetCommandListErrorCb(l->rt_list, hr);
    else
        cb->pfnSetErrorCb(l->device->rt_device, hr);
}

/* ---------- command pool / recorder (_0040) ---------- */

static UINT
t12_pool_index(D3D12_COMMAND_LIST_TYPE t)
{
    return ((UINT)t < TRITON12_POOL_TYPES) ? (UINT)t : 0u;
}

HRESULT APIENTRY
t12_create_command_pool(D3D12DDI_HDEVICE device,
                        const D3D12DDIARG_CREATE_COMMAND_POOL_0040 *args,
                        D3D12DDI_HCOMMANDPOOL_0040 pool_handle)
{
    PTRITON12_POOL pool = (PTRITON12_POOL)pool_handle.pDrvPrivate;
    (void)device; (void)args;
    if (!pool)
        return E_INVALIDARG;
    memset(pool, 0, sizeof(*pool));
    return S_OK;
}

VOID APIENTRY
t12_destroy_command_pool(D3D12DDI_HDEVICE device, D3D12DDI_HCOMMANDPOOL_0040 pool_handle)
{
    PTRITON12_POOL pool = (PTRITON12_POOL)pool_handle.pDrvPrivate;
    if (!pool)
        return;
    t12_settle(device);
    for (UINT i = 0; i < TRITON12_POOL_TYPES; i++) {
        if (pool->alloc[i]) {
            ID3D12CommandAllocator_Release(pool->alloc[i]);
            pool->alloc[i] = NULL;
        }
    }
}

VOID APIENTRY
t12_reset_command_pool(D3D12DDI_HDEVICE device, D3D12DDI_HCOMMANDPOOL_0040 pool_handle)
{
    PTRITON12_POOL pool = (PTRITON12_POOL)pool_handle.pDrvPrivate;
    (void)device;
    if (!pool)
        return;
    for (UINT i = 0; i < TRITON12_POOL_TYPES; i++)
        if (pool->alloc[i])
            ID3D12CommandAllocator_Reset(pool->alloc[i]);
}

static ID3D12CommandAllocator *
t12_pool_allocator(TRITON12_DEVICE_CORE *p, PTRITON12_POOL pool,
                   D3D12_COMMAND_LIST_TYPE type)
{
    const UINT i = t12_pool_index(type);
    if (!pool->alloc[i]) {
        HRESULT hr = ID3D12Device14_CreateCommandAllocator(
            p->device, type, &IID_ID3D12CommandAllocator,
            (void **)&pool->alloc[i]);
        TR_LOG_HR(hr, "12.CommandPool: allocator for type %d -> 0x%08lx", (int)type,
               (unsigned long)hr);
        if (FAILED(hr))
            pool->alloc[i] = NULL;
    }
    return pool->alloc[i];
}

HRESULT APIENTRY
t12_create_command_recorder(D3D12DDI_HDEVICE device,
                            const D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 *args,
                            D3D12DDI_HCOMMANDRECORDER_0040 recorder)
{
    PTRITON12_RECORDER rec = (PTRITON12_RECORDER)recorder.pDrvPrivate;
    (void)device;
    if (!rec || !args)
        return E_INVALIDARG;
    memset(rec, 0, sizeof(*rec));
    rec->queue_flags = args->QueueFlags;
    return S_OK;
}

VOID APIENTRY
t12_destroy_command_recorder(D3D12DDI_HDEVICE device,
                             D3D12DDI_HCOMMANDRECORDER_0040 recorder)
{
    (void)device; (void)recorder;
}

VOID APIENTRY
t12_command_recorder_set_command_pool_as_target(D3D12DDI_HDEVICE device,
                                                D3D12DDI_HCOMMANDRECORDER_0040 recorder,
                                                D3D12DDI_HCOMMANDPOOL_0040 pool)
{
    PTRITON12_RECORDER rec = (PTRITON12_RECORDER)recorder.pDrvPrivate;
    (void)device;
    if (rec)
        rec->pool = (PTRITON12_POOL)pool.pDrvPrivate;
}

/* ---------- command list ---------- */

/* DDI 0040 supplies the allocator only on Reset. Create and immediately close
 * the host list on a scratch allocator for this list type. */
#define TRITON12_SCRATCH_RESET_EVERY 64

/* Reset or destruction releases the list's initial scratch recording. */
static void
t12_scratch_release(TRITON12_DEVICE_CORE *p, PTRITON12_LIST l)
{
    if (!p || !l->scratch_pool_plus1)
        return;
    const UINT si = l->scratch_pool_plus1 - 1;
    l->scratch_pool_plus1 = 0;
    simple_mtx_lock(&p->scratch_lock);
    if (p->scratch_users[si] && --p->scratch_users[si] == 0 &&
        p->scratch_created[si] >= TRITON12_SCRATCH_RESET_EVERY &&
        p->scratch_alloc[si]) {
        /* Every initial recording is closed immediately. Once no list
         * references one, the allocator can be reset. */
        HRESULT hr = ID3D12CommandAllocator_Reset(p->scratch_alloc[si]);
        TR_LOG_HR(hr, "12.ScratchReset: pool %u after %u lists -> 0x%08lx", si,
                  p->scratch_created[si], (unsigned long)hr);
        p->scratch_created[si] = 0;
    }
    simple_mtx_unlock(&p->scratch_lock);
}

HRESULT APIENTRY
t12_create_command_list(D3D12DDI_HDEVICE device,
                         const D3D12DDIARG_CREATE_COMMAND_LIST_0040 *args,
                         D3D12DDI_HCOMMANDLIST list,
                         D3D12DDI_HRTCOMMANDLIST rt_list)
{
    TRITON12_DEVICE_CORE *p = triton12_core(device);
    PTRITON12_LIST l = (PTRITON12_LIST)list.pDrvPrivate;
    memset(l, 0, sizeof(*l));
    l->device = p;
    l->rt_list = rt_list;
    const D3D12_COMMAND_LIST_TYPE type =
        t12_list_api_type(args->Type, args->QueueFlags);
    l->api_type = (UINT)type;

    /* The host list must be created against SOME allocator, and an
     * allocator may back only one RECORDING list at a time -- create
     * leaves the list recording until the Close below.  Two threads
     * creating lists of the same type would therefore collide on a
     * shared scratch allocator and the second create would fail, which
     * surfaces much later as recording sent to an object the host never
     * registered.  Hold scratch_lock across create+Close so the
     * scratch allocator backs one recording list at a time. */
    const UINT si = t12_pool_index(type);
    HRESULT hr;
    simple_mtx_lock(&p->scratch_lock);
    if (!p->scratch_alloc[si]) {
        HRESULT ahr = ID3D12Device14_CreateCommandAllocator(
            p->device, type, &IID_ID3D12CommandAllocator,
            (void **)&p->scratch_alloc[si]);
        if (FAILED(ahr))
            p->scratch_alloc[si] = NULL;
    }
    if (!p->scratch_alloc[si]) {
        simple_mtx_unlock(&p->scratch_lock);
        return E_OUTOFMEMORY;
    }
    hr = ID3D12Device14_CreateCommandList(
        p->device, 0, type, p->scratch_alloc[si], NULL,
        &IID_ID3D12GraphicsCommandList10, (void **)&l->list);
    if (SUCCEEDED(hr)) {
        ID3D12GraphicsCommandList10_Close(l->list);
        p->scratch_users[si]++;
        p->scratch_created[si]++;
        l->scratch_pool_plus1 = si + 1;
    }
    simple_mtx_unlock(&p->scratch_lock);

    TR_LOG_HR(hr, "12.CreateCommandList(0040): type=%d qflags=0x%x id=%llu -> 0x%08lx",
           (int)args->Type, (unsigned)args->QueueFlags,
           (unsigned long long)args->ID, (unsigned long)hr);
    if (FAILED(hr))
        return hr;
    l->awaiting_reset = TRUE;

    t12_list_set_table(p, args->Type, rt_list);
    return S_OK;
}

VOID APIENTRY
t12_reset_command_list(D3D12DDI_HCOMMANDLIST list,
                        const D3D12DDIARG_RESETCOMMANDLIST_0040 *args)
{
    PTRITON12_LIST l = (PTRITON12_LIST)list.pDrvPrivate;
    PTRITON12_RECORDER rec =
        args ? (PTRITON12_RECORDER)args->hDrvCommandRecorder.pDrvPrivate : NULL;
    if (!rec || !rec->pool) {
        t12_list_error(l, "ResetCommandList(0040): recorder has no target pool",
                       E_INVALIDARG);
        return;
    }
    ID3D12CommandAllocator *alloc = t12_pool_allocator(
        l->device, rec->pool, (D3D12_COMMAND_LIST_TYPE)l->api_type);
    if (!alloc) {
        t12_list_error(l, "ResetCommandList(0040): no allocator", E_OUTOFMEMORY);
        return;
    }
    l->awaiting_reset = FALSE;
    t12_list_scratch_rewind(l);
    HRESULT hr = ID3D12GraphicsCommandList10_Reset(l->list, alloc, NULL);
    TR_LOG_HOT("12.ResetCommandList(0040) -> 0x%08lx", (unsigned long)hr);
    if (FAILED(hr))
        t12_list_error(l, "ResetCommandList(0040)", hr);
    else
        t12_scratch_release(l->device, l);
}

VOID APIENTRY
t12_destroy_command_list(D3D12DDI_HDEVICE device, D3D12DDI_HCOMMANDLIST list)
{
    PTRITON12_LIST l = (PTRITON12_LIST)list.pDrvPrivate;
    (void)device;
    if (!l)
        return;
    if (l->device && l->device->settle)
        l->device->settle(l->device);
    if (l->list) {
        ID3D12GraphicsCommandList10_Release(l->list);
        l->list = NULL;
    }
    t12_scratch_release(l->device, l);
    t12_list_scratch_release(l);
}

/* ---------- list table (D3D12DDI_COMMAND_LIST_FUNCS_3D_0074) ---------- */

VOID APIENTRY
t12_close_command_list(D3D12DDI_HCOMMANDLIST list)
{
    PTRITON12_LIST l = (PTRITON12_LIST)list.pDrvPrivate;
    if (l->awaiting_reset) {
        /* R4 create-then-close never saw its paired reset: the host list
         * is already closed, so this close is a no-op and anything the
         * runtime recorded in between was lost.  Loud, once. */
        TR_LOG_ONCE("12.CloseCommandList: list %p closed without a reset after "
                    "its _0040 create", (void *)l);
        return;
    }
    HRESULT hr = ID3D12GraphicsCommandList10_Close(l->list);
    TR_LOG_HOT("12.CloseCommandList -> 0x%08lx", (unsigned long)hr);
    if (FAILED(hr))
        t12_list_error(l, "CloseCommandList", hr);
}

/* ID3D12GraphicsCommandList1::AtomicCopyBufferUINT{,64} arrive here, with
 * their dependent resources lowered to ATOMIC_COPY ranged barriers ahead
 * of the call.  The host list records those in order with this copy, so
 * the copy is forwarded without a dependency list. */
VOID APIENTRY
t12_atomic_copy_buffer_region(D3D12DDI_HCOMMANDLIST list,
                              D3D12DDIARG_BUFFER_PLACEMENT dst_placement,
                              D3D12DDIARG_BUFFER_PLACEMENT src_placement, UINT64 src_bytes)
{
    PTRITON12_LIST l = (PTRITON12_LIST)list.pDrvPrivate;
    TRITON12_RESOURCE_CORE *dst =
        (TRITON12_RESOURCE_CORE *)dst_placement.BaseAddress.UMD.hResource.pDrvPrivate;
    TRITON12_RESOURCE_CORE *src =
        (TRITON12_RESOURCE_CORE *)src_placement.BaseAddress.UMD.hResource.pDrvPrivate;
    t12_list_wrote(l, dst, FALSE);
    if (src_bytes != 4 && src_bytes != 8) {
        ID3D12GraphicsCommandList10_CopyBufferRegion(
            l->list, dst->resource, dst_placement.BaseAddress.UMD.Offset,
            src->resource, src_placement.BaseAddress.UMD.Offset, src_bytes);
        return;
    }
    if (src_bytes == 8)
        ID3D12GraphicsCommandList10_AtomicCopyBufferUINT64(
            l->list, dst->resource, dst_placement.BaseAddress.UMD.Offset,
            src->resource, src_placement.BaseAddress.UMD.Offset, 0, NULL, NULL);
    else
        ID3D12GraphicsCommandList10_AtomicCopyBufferUINT(
            l->list, dst->resource, dst_placement.BaseAddress.UMD.Offset,
            src->resource, src_placement.BaseAddress.UMD.Offset, 0, NULL, NULL);
}

VOID APIENTRY
t12_resource_barrier(D3D12DDI_HCOMMANDLIST list, UINT count,
                     const D3D12DDIARG_RESOURCE_BARRIER_0022 *barriers)
{
    PTRITON12_LIST l = (PTRITON12_LIST)list.pDrvPrivate;
    if (!count || !barriers)
        return;

    /* Forwarded in stack-sized chunks: a heap allocation that could fail
     * would drop every barrier of the call. */
    D3D12_RESOURCE_BARRIER bar[32];
    UINT n = 0;
    for (UINT i = 0; i < count; i++) {
        if (n == ARRAY_SIZE(bar)) {
            ID3D12GraphicsCommandList10_ResourceBarrier(l->list, n, bar);
            n = 0;
        }
        const D3D12DDIARG_RESOURCE_BARRIER_0022 *b = &barriers[i];
        memset(&bar[n], 0, sizeof(bar[n]));
        switch (b->Type) {
        case D3D12DDI_RESOURCE_BARRIER_TYPE_TRANSITION: {
            TRITON12_RESOURCE_CORE *r =
                (TRITON12_RESOURCE_CORE *)b->Transition.hResource.pDrvPrivate;
            if (!r || !r->resource)
                continue;
            bar[n].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            bar[n].Flags = (D3D12_RESOURCE_BARRIER_FLAGS)b->Flags;
            bar[n].Transition.pResource = r->resource;
            bar[n].Transition.Subresource = b->Transition.Subresource;
            bar[n].Transition.StateBefore =
                (D3D12_RESOURCE_STATES)b->Transition.StateBefore;
            bar[n].Transition.StateAfter =
                (D3D12_RESOURCE_STATES)b->Transition.StateAfter;
            /* Track transitions both into and out of writable states. This
             * can overcount writes but preserves the dependency on earlier
             * lists. */
            if ((bar[n].Transition.StateBefore | bar[n].Transition.StateAfter) &
                (D3D12_RESOURCE_STATE_RENDER_TARGET |
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
                 D3D12_RESOURCE_STATE_COPY_DEST |
                 D3D12_RESOURCE_STATE_RESOLVE_DEST))
                t12_list_wrote(l, r, FALSE);
            n++;
            break;
        }
        case D3D12DDI_RESOURCE_BARRIER_TYPE_UAV: {
            TRITON12_RESOURCE_CORE *r =
                (TRITON12_RESOURCE_CORE *)b->UAV.hResource.pDrvPrivate;
            bar[n].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            bar[n].UAV.pResource = (r && r->resource) ? r->resource : NULL;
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
            /* DDI 0022 encodes AliasingBarrier as RANGED with
             * FLAG_0022_ALIASING. Forward it to order access to placed
             * resources that share memory. */
            if (b->Flags & D3D12DDI_RESOURCE_BARRIER_FLAG_0022_ALIASING) {
                TRITON12_RESOURCE_CORE *r = (TRITON12_RESOURCE_CORE *)
                    b->Ranged.hResource.pDrvPrivate;
                bar[n].Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
                bar[n].Aliasing.pResourceBefore = NULL;
                bar[n].Aliasing.pResourceAfter =
                    (r && r->resource) ? r->resource : NULL;
                n++;
            }
            /* Non-aliasing ranged barriers (atomic-copy dependencies, see
             * t12_atomic_copy_buffer_region) have no API equivalent;
             * submission order covers them. */
            break;
        }
        default:
            break;
        }
    }
    if (n)
        ID3D12GraphicsCommandList10_ResourceBarrier(l->list, n, bar);
}

/* Command signatures for ExecuteIndirect */

typedef struct TRITON12_CMDSIG
{
    ID3D12CommandSignature *sig;
} TRITON12_CMDSIG;

/* Defined later in this file / in triton_pipeline12.c. */
static PTRITON12_LIST t12_list(D3D12DDI_HCOMMANDLIST h);

SIZE_T APIENTRY
t12_calc_private_command_signature_size(
    D3D12DDI_HDEVICE device,
    const D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 *args)
{
    (void)device; (void)args;
    return sizeof(TRITON12_CMDSIG);
}

HRESULT APIENTRY
t12_create_command_signature(D3D12DDI_HDEVICE device,
                             const D3D12DDIARG_CREATE_COMMAND_SIGNATURE_0001 *args,
                             D3D12DDI_HCOMMANDSIGNATURE sig)
{
    TRITON12_DEVICE_CORE *p = triton12_core(device);
    TRITON12_CMDSIG *s = (TRITON12_CMDSIG *)sig.pDrvPrivate;
    memset(s, 0, sizeof(*s));

    D3D12_COMMAND_SIGNATURE_DESC d;
    memset(&d, 0, sizeof(d));
    d.ByteStride = args->ByteStride;
    d.NumArgumentDescs = args->NumArgumentDescs;
    d.pArgumentDescs =
        (const D3D12_INDIRECT_ARGUMENT_DESC *)args->pArgumentDescs;
    d.NodeMask = 0;

    ID3D12RootSignature *rs = triton12_root_sig(args->hRootSignature);
    HRESULT hr = ID3D12Device14_CreateCommandSignature(
        p->device, &d, rs, &IID_ID3D12CommandSignature, (void **)&s->sig);
    TR_LOG_HR(hr, "12.CreateCommandSignature: stride=%u nargs=%u rs=%p -> 0x%08lx",
           args->ByteStride, args->NumArgumentDescs, (void *)rs,
           (unsigned long)hr);
    return hr;
}

VOID APIENTRY
t12_destroy_command_signature(D3D12DDI_HDEVICE device,
                              D3D12DDI_HCOMMANDSIGNATURE sig)
{
    TRITON12_CMDSIG *s = (TRITON12_CMDSIG *)sig.pDrvPrivate;
    t12_settle(device);
    if (s && s->sig) {
        ID3D12CommandSignature_Release(s->sig);
        s->sig = NULL;
    }
}

VOID APIENTRY
t12_clear_root_arguments(D3D12DDI_HCOMMANDLIST list)
{
    /* Reset already clears host command list state. */
    (void)list;
}

VOID APIENTRY
t12_execute_indirect(D3D12DDI_HCOMMANDLIST list,
                     D3D12DDI_HCOMMANDSIGNATURE sig, UINT max_command_count,
                     D3D12DDIARG_BUFFER_PLACEMENT argument_buffer,
                     D3D12DDIARG_BUFFER_PLACEMENT count_buffer)
{
    PTRITON12_LIST l = t12_list(list);
    TRITON12_CMDSIG *s = (TRITON12_CMDSIG *)sig.pDrvPrivate;
    TRITON12_RESOURCE_CORE *arg = (TRITON12_RESOURCE_CORE *)
        argument_buffer.BaseAddress.UMD.hResource.pDrvPrivate;
    TRITON12_RESOURCE_CORE *cnt = (TRITON12_RESOURCE_CORE *)
        count_buffer.BaseAddress.UMD.hResource.pDrvPrivate;
    if (!s || !s->sig || !arg || !arg->resource)
        return;
    ID3D12GraphicsCommandList10_ExecuteIndirect(
        l->list, s->sig, max_command_count, arg->resource,
        argument_buffer.BaseAddress.UMD.Offset,
        (cnt && cnt->resource) ? cnt->resource : NULL,
        count_buffer.BaseAddress.UMD.Offset);
}

/* ---------- draw path ---------- */


static PTRITON12_LIST
t12_list(D3D12DDI_HCOMMANDLIST h)
{
    return (PTRITON12_LIST)h.pDrvPrivate;
}

VOID APIENTRY
t12_set_descriptor_heaps(D3D12DDI_HCOMMANDLIST list, UINT num,
                         D3D12DDI_HDESCRIPTORHEAP *heap_handles)
{
    PTRITON12_LIST l = t12_list(list);
    if (!num || !heap_handles)
        return;
    ID3D12DescriptorHeap *heaps[2];
    UINT n = 0;
    for (UINT i = 0; i < num && n < 2; i++) {
        PTRITON12_DESCRIPTOR_HEAP h =
            (PTRITON12_DESCRIPTOR_HEAP)heap_handles[i].pDrvPrivate;
        if (h && h->heap)
            heaps[n++] = h->heap;
    }
    if (n)
        ID3D12GraphicsCommandList10_SetDescriptorHeaps(l->list, n, heaps);
}

VOID APIENTRY
t12_om_set_render_targets(D3D12DDI_HCOMMANDLIST list, UINT num,
                          const D3D12DDI_CPU_DESCRIPTOR_HANDLE *rt_descriptors,
                          BOOL single_handle,
                          const D3D12DDI_CPU_DESCRIPTOR_HANDLE *dsv_descriptor)
{
    PTRITON12_LIST l = t12_list(list);
    /* Handles are host descriptor values computed from our host heap
     * starts + host increment: forward verbatim. */
    D3D12_CPU_DESCRIPTOR_HANDLE rts[8];
    D3D12_CPU_DESCRIPTOR_HANDLE dsv;
    UINT n = (num > 8) ? 8 : num;
    TR_LOG_HOT("12.OMSetRenderTargets: num=%u single=%d dsv=%d", num, (int)single_handle,
           (int)(dsv_descriptor != NULL));
    /* Snapshot each CPU view separately. For a contiguous range, use the heap
     * increment to locate each source. The list-local copies need not be
     * contiguous. */
    const UINT inc = (single_handle && n > 1)
        ? ID3D12Device14_GetDescriptorHandleIncrementSize(l->device->device,
                                                          D3D12_DESCRIPTOR_HEAP_TYPE_RTV)
        : 0;
    for (UINT i = 0; i < n && rt_descriptors; i++) {
        rts[i].ptr = single_handle ? (SIZE_T)rt_descriptors[0].ptr + (SIZE_T)i * inc
                                   : (SIZE_T)rt_descriptors[i].ptr;
        t12_list_view(l, TRITON12_SHADOW_RTV, i, &rts[i]);
    }
    if (dsv_descriptor) {
        dsv.ptr = (SIZE_T)dsv_descriptor->ptr;
        t12_list_view(l, TRITON12_SHADOW_DSV, 0, &dsv);
    }
    ID3D12GraphicsCommandList10_OMSetRenderTargets(
        l->list, n, (n && rt_descriptors) ? rts : NULL, FALSE,
        dsv_descriptor ? &dsv : NULL);
}

static void
t12_copy_location(const D3D12DDIARG_BUFFER_PLACEMENT *placement,
                  D3D12DDIARG_PLACED_RESOURCE placed,
                  D3D12_TEXTURE_COPY_LOCATION *out)
{
    TRITON12_RESOURCE_CORE *r =
        (TRITON12_RESOURCE_CORE *)placement->BaseAddress.UMD.hResource.pDrvPrivate;
    memset(out, 0, sizeof(*out));
    out->pResource = (r && r->resource) ? r->resource : NULL;
    if (placed.Layout == D3D12DDI_RL_SELECT_SUBRESOURCE) {
        out->Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        out->SubresourceIndex = (UINT)placement->BaseAddress.UMD.Offset;
    } else if (placed.Layout == D3D12DDI_RL_PLACED_VIRTUAL_SUBRESOURCE_PITCHED) {
        /* Virtual sizes first, then the physical (block-aligned) ones the
         * footprint takes. */
        const D3D12DDIARG_VIRTUAL_SUBRESOURCE_PITCHED_LAYOUT *vl =
            (const D3D12DDIARG_VIRTUAL_SUBRESOURCE_PITCHED_LAYOUT *)placed.pLayout;
        out->Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        out->PlacedFootprint.Offset = placement->BaseAddress.UMD.Offset;
        if (vl) {
            out->PlacedFootprint.Footprint.Format = vl->Format;
            out->PlacedFootprint.Footprint.Width  = vl->PhysicalWidth;
            out->PlacedFootprint.Footprint.Height = vl->PhysicalHeight;
            out->PlacedFootprint.Footprint.Depth  = vl->PhysicalDepth;
            out->PlacedFootprint.Footprint.RowPitch = vl->Pitch;
        }
    } else {
        const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *pl =
            (const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *)placed.pLayout;
        out->Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        out->PlacedFootprint.Offset = placement->BaseAddress.UMD.Offset;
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
t12_format_block_bytes(DXGI_FORMAT f, UINT *edge)
{
    const UINT v = (UINT)f;
    *edge = 1;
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
        *edge = 4;
        return 8;
    }
    if ((v >= DXGI_FORMAT_BC2_TYPELESS && v <= DXGI_FORMAT_BC3_UNORM_SRGB) ||
        (v >= DXGI_FORMAT_BC5_TYPELESS && v <= DXGI_FORMAT_BC5_SNORM) ||
        (v >= DXGI_FORMAT_BC6H_TYPELESS && v <= DXGI_FORMAT_BC7_UNORM_SRGB)) {
        *edge = 4;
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

/* Row layout for a placed buffer footprint. */
struct t12_rows {
    DXGI_FORMAT format;
    UINT        width, height, depth;   /* texels, whole blocks */
    UINT        pitch, slice_pitch;
};

static BOOL
t12_placed_rows(D3D12DDIARG_PLACED_RESOURCE placed, struct t12_rows *out)
{
    if (!placed.pLayout)
        return FALSE;
    if (placed.Layout == D3D12DDI_RL_PLACED_PHYSICAL_SUBRESOURCE_PITCHED) {
        const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *l =
            (const D3D12DDIARG_PHYSICAL_SUBRESOURCE_PITCHED_LAYOUT *)placed.pLayout;
        out->format = l->Format;
        out->width = l->PhysicalWidth; out->height = l->PhysicalHeight;
        out->depth = l->PhysicalDepth;
        out->pitch = l->Pitch; out->slice_pitch = l->SlicePitch;
        return TRUE;
    }
    if (placed.Layout == D3D12DDI_RL_PLACED_VIRTUAL_SUBRESOURCE_PITCHED) {
        const D3D12DDIARG_VIRTUAL_SUBRESOURCE_PITCHED_LAYOUT *l =
            (const D3D12DDIARG_VIRTUAL_SUBRESOURCE_PITCHED_LAYOUT *)placed.pLayout;
        out->format = l->Format;
        out->width = l->PhysicalWidth; out->height = l->PhysicalHeight;
        out->depth = l->PhysicalDepth;
        out->pitch = l->Pitch; out->slice_pitch = l->SlicePitch;
        return TRUE;
    }
    return FALSE;
}

/* D3D11On12 can copy between staging textures that both reside in buffers.
 * CopyTextureRegion requires at least one texture, so copy the rows as byte
 * ranges. Compute source and destination positions in their respective blocks
 * to handle copies between compressed and uncompressed formats. */
static void
t12_copy_rows_between_buffers(PTRITON12_LIST l,
                              ID3D12Resource *dst, UINT64 dst_size, UINT64 dst_offset,
                              D3D12DDIARG_PLACED_RESOURCE dst_placed,
                              UINT dst_x, UINT dst_y, UINT dst_z,
                              ID3D12Resource *src, UINT64 src_size, UINT64 src_offset,
                              D3D12DDIARG_PLACED_RESOURCE src_placed,
                              const D3D12DDI_BOX *src_box)
{
    struct t12_rows d = {0}, s = {0};
    UINT edge = 1, dst_edge = 1;
    UINT bytes = 0;
    if (t12_placed_rows(dst_placed, &d) && t12_placed_rows(src_placed, &s)) {
        bytes = t12_format_block_bytes(s.format, &edge);
        if (t12_format_block_bytes(d.format, &dst_edge) != bytes)
            bytes = 0;
    }
    if (!bytes) {
        TR_LOG_ONCE("12.CopyTextureRegion: cannot copy buffer rows for formats "
                    "%d and %d (layouts %d and %d), copy "
                    "dropped", (int)s.format, (int)d.format, (int)src_placed.Layout,
                    (int)dst_placed.Layout);
        return;
    }

    /* The box in blocks; without one, the whole source subresource. */
    const UINT src_depth = s.depth ? s.depth : 1, dst_depth = d.depth ? d.depth : 1;
    UINT left = 0, top = 0, front = 0;
    UINT right = s.width, bottom = s.height ? s.height : 1;
    UINT back = src_depth;
    if (src_box) {
        left = (UINT)src_box->Left; top = (UINT)src_box->Top;
        front = (UINT)src_box->Front; right = (UINT)src_box->Right;
        bottom = (UINT)src_box->Bottom; back = (UINT)src_box->Back;
    }
    if (right <= left || bottom <= top || back <= front)
        return;
    const UINT cols = (right - left + edge - 1) / edge;
    const UINT rows = (bottom - top + edge - 1) / edge;
    const UINT slices = back - front;
    const UINT64 row_bytes = (UINT64)cols * bytes;
    const UINT src_cols = (s.width + edge - 1) / edge;
    const UINT src_rows = ((s.height ? s.height : 1) + edge - 1) / edge;
    const UINT dst_cols = (d.width + dst_edge - 1) / dst_edge;
    const UINT dst_rows = ((d.height ? d.height : 1) + dst_edge - 1) / dst_edge;
    const UINT64 src_base = src_offset + (UINT64)(left / edge) * bytes;
    const UINT64 dst_base = dst_offset + (UINT64)(dst_x / dst_edge) * bytes;
    /* Check both subresource extents and buffer sizes before copying a row.
     * Reject a box outside either range. */
    if ((UINT64)left / edge + cols > src_cols || (UINT64)top / edge + rows > src_rows ||
        back > src_depth || (UINT64)dst_x / dst_edge + cols > dst_cols ||
        (UINT64)dst_y / dst_edge + rows > dst_rows || (UINT64)dst_z + slices > dst_depth ||
        (UINT64)src_cols * bytes > s.pitch || (UINT64)dst_cols * bytes > d.pitch ||
        src_base + (UINT64)(front + slices - 1) * s.slice_pitch +
            (UINT64)(top / edge + rows - 1) * s.pitch + row_bytes > src_size ||
        dst_base + (UINT64)(dst_z + slices - 1) * d.slice_pitch +
            (UINT64)(dst_y / dst_edge + rows - 1) * d.pitch + row_bytes > dst_size) {
        TR_LOG_ONCE("12.CopyTextureRegion: a copy between two buffers leaves a "
                    "subresource (box %u,%u,%u-%u,%u,%u to %u,%u,%u); dropped",
                    left, top, front, right, bottom, back, dst_x, dst_y, dst_z);
        return;
    }

    /* Full-width rows at equal pitch can be copied together, including
     * padding. The same holds for full-height slices at equal slice pitch. */
    const BOOL run_rows = s.pitch == d.pitch &&
                          (row_bytes == s.pitch ||
                           (left == 0 && dst_x == 0 && cols == src_cols && cols == dst_cols));
    const UINT64 run = (UINT64)(rows - 1) * s.pitch + row_bytes;
    if (run_rows && slices > 1 && s.slice_pitch == d.slice_pitch &&
        top == 0 && dst_y == 0 && rows == src_rows && rows == dst_rows) {
        ID3D12GraphicsCommandList10_CopyBufferRegion(
            l->list, dst, dst_base + (UINT64)dst_z * d.slice_pitch, src,
            src_base + (UINT64)front * s.slice_pitch,
            (UINT64)(slices - 1) * s.slice_pitch + run);
        return;
    }
    for (UINT z = 0; z < slices; ++z) {
        const UINT64 so = src_base + (UINT64)(front + z) * s.slice_pitch +
                          (UINT64)(top / edge) * s.pitch;
        const UINT64 dof = dst_base + (UINT64)(dst_z + z) * d.slice_pitch +
                           (UINT64)(dst_y / dst_edge) * d.pitch;
        if (run_rows) {
            ID3D12GraphicsCommandList10_CopyBufferRegion(
                l->list, dst, dof, src, so, run);
            continue;
        }
        for (UINT y = 0; y < rows; ++y)
            ID3D12GraphicsCommandList10_CopyBufferRegion(
                l->list, dst, dof + (UINT64)y * d.pitch, src,
                so + (UINT64)y * s.pitch, row_bytes);
    }
}

VOID APIENTRY
t12_copy_texture_region(D3D12DDI_HCOMMANDLIST list,
                        const D3D12DDIARG_BUFFER_PLACEMENT *dst_placement,
                        D3D12DDIARG_PLACED_RESOURCE dst_placed,
                        UINT dst_x, UINT dst_y, UINT dst_z,
                        const D3D12DDIARG_BUFFER_PLACEMENT *src_placement,
                        D3D12DDIARG_PLACED_RESOURCE src_placed,
                        const D3D12DDI_BOX *src_box)
{
    PTRITON12_LIST l = t12_list(list);
    if (!dst_placement || !src_placement)
        return;
    D3D12_TEXTURE_COPY_LOCATION dst, src;
    t12_copy_location(dst_placement, dst_placed, &dst);
    t12_copy_location(src_placement, src_placed, &src);
    if (!dst.pResource || !src.pResource)
        return;
    TRITON12_RESOURCE_CORE *rd =
        (TRITON12_RESOURCE_CORE *)dst_placement->BaseAddress.UMD.hResource.pDrvPrivate;
    const TRITON12_RESOURCE_CORE *rs =
        (const TRITON12_RESOURCE_CORE *)src_placement->BaseAddress.UMD.hResource.pDrvPrivate;
    t12_list_wrote(l, rd, FALSE);
    if (rd->desc.ResourceType == D3D12DDI_RT_BUFFER &&
        rs->desc.ResourceType == D3D12DDI_RT_BUFFER) {
        t12_copy_rows_between_buffers(l, dst.pResource, rd->desc.Width,
                                      dst_placement->BaseAddress.UMD.Offset, dst_placed,
                                      dst_x, dst_y, dst_z, src.pResource,
                                      rs->desc.Width, src_placement->BaseAddress.UMD.Offset,
                                      src_placed, src_box);
        return;
    }
    ID3D12GraphicsCommandList10_CopyTextureRegion(
        l->list, &dst, dst_x, dst_y, dst_z, &src, (const D3D12_BOX *)src_box);
}

#define T12_TILE_BYTES ((UINT64)D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES)

/* The DDI's tile-copy flags carry the API's values. */
C_ASSERT((UINT)D3D12DDI_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE ==
         (UINT)D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE);

/* Forward CopyTiles for sparse textures. For committed textures, translate
 * each linear buffer tile to a texture region with the same footprint and
 * issue one CopyTextureRegion per tile. Copy the tiles of a buffer as one
 * range. */

typedef struct TRITON12_TILE_GRID
{
    UINT mip_w, mip_h;   /* texels */
    UINT w, h;           /* tiles */
} TRITON12_TILE_GRID;

static TRITON12_TILE_GRID
t12_tile_grid(const TRITON12_RESOURCE_CORE *r, const TRITON12_TILE_SHAPE *tile, UINT mip)
{
    TRITON12_TILE_GRID g;
    g.mip_w = (UINT)(r->desc.Width >> mip) ? (UINT)(r->desc.Width >> mip) : 1;
    g.mip_h = (r->desc.Height >> mip) ? (r->desc.Height >> mip) : 1;
    g.w = (g.mip_w + tile->texel_w - 1) / tile->texel_w;
    g.h = (g.mip_h + tile->texel_h - 1) / tile->texel_h;
    return g;
}

VOID APIENTRY
t12_copy_tiles(D3D12DDI_HCOMMANDLIST list, D3D12DDI_HRESOURCE resource,
               const D3D12DDI_TILED_RESOURCE_COORDINATE *start,
               const D3D12DDI_TILE_REGION_SIZE *size,
               D3D12DDI_HRESOURCE buffer, UINT64 buffer_start_offset_in_bytes,
               D3D12DDI_TILE_COPY_FLAGS flags)
{
    PTRITON12_LIST l = t12_list(list);
    TRITON12_RESOURCE_CORE *r = (TRITON12_RESOURCE_CORE *)resource.pDrvPrivate;
    TRITON12_RESOURCE_CORE *b = (TRITON12_RESOURCE_CORE *)buffer.pDrvPrivate;
    if (!r || !r->resource || !b || !b->resource || !start || !size)
        return;
    /* LINEAR_BUFFER_TO_SWIZZLED = buffer -> resource; otherwise (incl. no
     * flags, whose buffer-side "swizzled" order equals linear for a
     * committed resource) resource -> buffer. */
    const BOOL to_resource =
        !!(flags & D3D12DDI_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE);
    t12_list_wrote(l, to_resource ? r : b, FALSE);

    if (r->desc.ResourceType == D3D12DDI_RT_BUFFER) {
        /* Each tile of a reserved buffer is a plain span of tile-size bytes.
         * A region copy also works where the host backs the buffer fully. */
        UINT64 resource_offset = (UINT64)start->X * T12_TILE_BYTES;
        UINT64 bytes = (UINT64)size->NumTiles * T12_TILE_BYTES;
        /* The last tile can be partial. */
        if (resource_offset >= r->desc.Width)
            return;
        if (bytes > r->desc.Width - resource_offset)
            bytes = r->desc.Width - resource_offset;
        if (to_resource)
            ID3D12GraphicsCommandList10_CopyBufferRegion(
                l->list, r->resource, resource_offset, b->resource,
                buffer_start_offset_in_bytes, bytes);
        else
            ID3D12GraphicsCommandList10_CopyBufferRegion(
                l->list, b->resource, buffer_start_offset_in_bytes,
                r->resource, resource_offset, bytes);
        return;
    }

    if (r->tiled_host) {
        /* Sparsely backed on the host: it owns the tile addressing. */
        ID3D12GraphicsCommandList10_CopyTiles(
            l->list, r->resource,
            (const D3D12_TILED_RESOURCE_COORDINATE *)start,
            (const D3D12_TILE_REGION_SIZE *)size, b->resource,
            buffer_start_offset_in_bytes, (D3D12_TILE_COPY_FLAGS)flags);
        return;
    }

    TRITON12_TILE_SHAPE tile;
    t12_tile_shape(r->desc.Format, &tile);
    const UINT tw = tile.texel_w, th = tile.texel_h;
    const UINT mips = r->desc.MipLevels ? r->desc.MipLevels : 1;
    const UINT subresources =
        mips * (r->desc.DepthOrArraySize ? r->desc.DepthOrArraySize : 1);
    UINT subresource = start->Subresource;
    TRITON12_TILE_GRID grid = t12_tile_grid(r, &tile, subresource % mips);

    /* Walk the region tile by tile: boxes x->y->z, linear runs row-major
     * from the start coordinate and on through the next subresources. */
    const UINT n = size->NumTiles;
    UINT bw = size->UseBox ? size->Width : 0;
    UINT tx = start->X, ty = start->Y;
    TR_LOG_ONCE("12.CopyTiles: %s %u tiles (box=%d) fmt=%d tile=%ux%u "
                "grid=%ux%u", to_resource ? "buf->res" : "res->buf", n,
                (int)size->UseBox, (int)r->desc.Format, tw, th, grid.w, grid.h);
    if (start->Z || (size->UseBox && size->Depth > 1)) {
        TR_LOG("12.CopyTiles: 3D tiled regions unsupported (z=%u depth=%u)",
               start->Z, size->UseBox ? size->Depth : 0);
        return;
    }
    for (UINT i = 0; i < n; i++) {
        if (subresource >= subresources || tx >= grid.w || ty >= grid.h) {
            TR_LOG("12.CopyTiles: region leaves the subresource (tile %u)", i);
            break;
        }
        /* An edge tile stops at the mip's physical edge: its texels rounded
         * up to whole blocks, as a block-compressed footprint and copy box
         * have to be. */
        const UINT be = tile.block_edge;
        const UINT phys_w = (grid.mip_w + be - 1) / be * be;
        const UINT phys_h = (grid.mip_h + be - 1) / be * be;
        const UINT x0 = tx * tw, y0 = ty * th;
        const UINT cw = (x0 + tw <= phys_w) ? tw : phys_w - x0;
        const UINT ch = (y0 + th <= phys_h) ? th : phys_h - y0;

        D3D12_TEXTURE_COPY_LOCATION tex, buf;
        memset(&tex, 0, sizeof(tex));
        memset(&buf, 0, sizeof(buf));
        tex.pResource = r->resource;
        tex.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        tex.SubresourceIndex = subresource;
        buf.pResource = b->resource;
        buf.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        buf.PlacedFootprint.Offset =
            buffer_start_offset_in_bytes + (UINT64)i * T12_TILE_BYTES;
        buf.PlacedFootprint.Footprint.Format = r->desc.Format;
        buf.PlacedFootprint.Footprint.Width = cw;
        buf.PlacedFootprint.Footprint.Height = ch;
        buf.PlacedFootprint.Footprint.Depth = 1;
        buf.PlacedFootprint.Footprint.RowPitch = tile.row_bytes;

        if (to_resource) {
            ID3D12GraphicsCommandList10_CopyTextureRegion(
                l->list, &tex, x0, y0, 0, &buf, NULL);
        } else {
            D3D12_BOX box = {x0, y0, 0, x0 + cw, y0 + ch, 1};
            ID3D12GraphicsCommandList10_CopyTextureRegion(
                l->list, &buf, 0, 0, 0, &tex, &box);
        }

        /* Advance: box regions wrap at the box width, linear runs at the
         * subresource's tile-grid width, and on to the next subresource. */
        tx++;
        if (size->UseBox) {
            if (tx >= start->X + bw) {
                tx = start->X;
                ty++;
            }
        } else if (tx >= grid.w) {
            tx = 0;
            if (++ty >= grid.h && subresource + 1 < subresources) {
                grid = t12_tile_grid(r, &tile, ++subresource % mips);
                ty = 0;
            }
        }
    }
}



VOID APIENTRY
t12_set_marker(D3D12DDI_HCOMMANDLIST list, UINT64 marker)
{
    (void)list; (void)marker; /* profiling markers: no-op */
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
t12_resource_resolve_subresource_region(D3D12DDI_HCOMMANDLIST list,
                                        D3D12DDI_HRESOURCE dst, UINT dst_sub,
                                        UINT dst_x, UINT dst_y,
                                        D3D12DDI_HRESOURCE src_handle, UINT src_sub,
                                        D3D12DDI_RECT *src_rect, DXGI_FORMAT format,
                                        D3D12DDI_RESOLVE_MODE mode)
{
    PTRITON12_LIST l = t12_list(list);
    TRITON12_RESOURCE_CORE *d = (TRITON12_RESOURCE_CORE *)dst.pDrvPrivate;
    TRITON12_RESOURCE_CORE *src = (TRITON12_RESOURCE_CORE *)src_handle.pDrvPrivate;
    if (!d || !d->resource || !src || !src->resource)
        return;
    t12_list_wrote(l, d, FALSE);
    TR_LOG_HOT("12.ResolveSubresourceRegion: dst=%p sub=%u (%u,%u) src=%p sub=%u fmt=%d mode=%d",
           (void *)d, dst_sub, dst_x, dst_y, (void *)src, src_sub, (int)format, (int)mode);
    ID3D12GraphicsCommandList10_ResolveSubresourceRegion(
        l->list, d->resource, dst_sub, dst_x, dst_y, src->resource,
        src_sub, src_rect, format, (D3D12_RESOLVE_MODE)mode);
}

VOID APIENTRY
t12_set_protected_resource_session(D3D12DDI_HCOMMANDLIST list,
                                   D3D12DDI_HPROTECTEDRESOURCESESSION_0030 session)
{
    (void)list; (void)session;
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
t12_write_buffer_immediate(D3D12DDI_HCOMMANDLIST list, UINT count,
                           const D3D12DDI_WRITEBUFFERIMMEDIATE_PARAMETER_0032 *params,
                           const D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_0032 *modes)
{
    PTRITON12_LIST l = t12_list(list);
    if (!count || !params)
        return;
    ID3D12GraphicsCommandList10_WriteBufferImmediate(
        l->list, count,
        (const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *)params,
        (const D3D12_WRITEBUFFERIMMEDIATE_MODE *)modes);
}

VOID APIENTRY
t12_set_view_instance_mask(D3D12DDI_HCOMMANDLIST list, UINT mask)
{
    (void)list; (void)mask;
}

/* DDI 0050 through 0062 entries for features the driver does not advertise.
 */

HRESULT APIENTRY
t12_enumerate_meta_commands(D3D12DDI_HDEVICE device, UINT *count,
                            D3D12DDIARG_META_COMMAND_DESC *descs)
{
    (void)device; (void)descs;
    if (count)
        *count = 0;
    return S_OK;
}

HRESULT APIENTRY
t12_enumerate_meta_command_parameters(D3D12DDI_HDEVICE device, GUID command_id,
                                      D3D12DDI_META_COMMAND_PARAMETER_STAGE stage,
                                      UINT *count,
                                      D3D12DDIARG_META_COMMAND_PARAMETER_DESC *descs)
{
    (void)device; (void)command_id; (void)stage; (void)descs;
    if (count)
        *count = 0;
    return S_OK;
}

SIZE_T APIENTRY
t12_calc_private_meta_command_size(D3D12DDI_HDEVICE device, GUID command_id,
                                   UINT node_mask, const void *params, SIZE_T cb)
{
    (void)device; (void)command_id; (void)node_mask; (void)params; (void)cb;
    return 0;
}

HRESULT APIENTRY
t12_create_meta_command(D3D12DDI_HDEVICE device, GUID command_id, UINT node_mask,
                        const void *params, SIZE_T cb,
                        D3D12DDI_HMETACOMMAND_0052 meta,
                        D3D12DDI_HRTMETACOMMAND_0052 rt_meta)
{
    (void)device; (void)command_id; (void)node_mask; (void)params; (void)cb;
    (void)meta; (void)rt_meta;
    return E_NOTIMPL;
}

VOID APIENTRY
t12_destroy_meta_command(D3D12DDI_HDEVICE device, D3D12DDI_HMETACOMMAND_0052 h)
{ (void)device; (void)h; }

VOID APIENTRY
t12_get_meta_command_required_parameter_info(D3D12DDI_HMETACOMMAND_0052 h,
                                             D3D12DDI_META_COMMAND_PARAMETER_STAGE stage,
                                             UINT index,
                                             D3D12DDIARG_META_COMMAND_REQUIRED_PARAMETER_INFO *info)
{
    (void)h; (void)stage; (void)index;
    if (info)
        memset(info, 0, sizeof(*info));
}

SIZE_T APIENTRY
t12_calc_private_scheduling_group_size(D3D12DDI_HDEVICE device,
                                       const D3D12DDIARG_CREATESCHEDULINGGROUP_0050 *args)
{ (void)device; (void)args; return sizeof(void *); }

HRESULT APIENTRY
t12_create_scheduling_group(D3D12DDI_HDEVICE device,
                            const D3D12DDIARG_CREATESCHEDULINGGROUP_0050 *args,
                            D3D12DDI_HSCHEDULINGGROUP_0050 h,
                            D3D12DDI_HRTSCHEDULINGGROUP_0050 rt)
{ (void)device; (void)args; (void)h; (void)rt; return E_NOTIMPL; }

VOID APIENTRY
t12_destroy_scheduling_group(D3D12DDI_HDEVICE device, D3D12DDI_HSCHEDULINGGROUP_0050 h)
{ (void)device; (void)h; }

SIZE_T APIENTRY
t12_calc_private_state_object_size(D3D12DDI_HDEVICE device,
                                   const D3D12DDIARG_CREATE_STATE_OBJECT_0054 *args)
{ (void)device; (void)args; return 0; }

HRESULT APIENTRY
t12_create_state_object(D3D12DDI_HDEVICE device,
                        const D3D12DDIARG_CREATE_STATE_OBJECT_0054 *args,
                        D3D12DDI_HSTATEOBJECT_0054 h, D3D12DDI_HRTSTATEOBJECT_0054 rt)
{ (void)device; (void)args; (void)h; (void)rt; return E_NOTIMPL; }

VOID APIENTRY
t12_destroy_state_object(D3D12DDI_HDEVICE device, D3D12DDI_HSTATEOBJECT_0054 h)
{ (void)device; (void)h; }

void APIENTRY
t12_get_raytracing_acceleration_structure_prebuild_info(
    D3D12DDI_HDEVICE device,
    const D3D12DDI_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS_0054 *inputs,
    D3D12DDI_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO_0054 *info)
{
    (void)device; (void)inputs;
    if (info)
        memset(info, 0, sizeof(*info));
}

D3D12DDI_DRIVER_MATCHING_IDENTIFIER_STATUS APIENTRY
t12_check_driver_matching_identifier(D3D12DDI_HDEVICE device,
                                     D3D12DDI_SERIALIZED_DATA_TYPE type,
                                     const D3D12DDI_SERIALIZED_DATA_DRIVER_MATCHING_IDENTIFIER_0054 *id)
{
    (void)device; (void)type; (void)id;
    return D3D12DDI_DRIVER_MATCHING_IDENTIFIER_UNSUPPORTED_TYPE;
}

static void *APIENTRY
t12_get_shader_identifier(D3D12DDI_HSTATEOBJECT_0054 h, LPCWSTR name)
{ (void)h; (void)name; return NULL; }

UINT APIENTRY
t12_get_shader_stack_size(D3D12DDI_HSTATEOBJECT_0054 h, LPCWSTR name)
{ (void)h; (void)name; return 0; }

UINT APIENTRY
t12_get_pipeline_stack_size(D3D12DDI_HSTATEOBJECT_0054 h)
{ (void)h; return 0; }

void APIENTRY
t12_set_pipeline_stack_size(D3D12DDI_HSTATEOBJECT_0054 h, UINT size)
{ (void)h; (void)size; }

VOID APIENTRY
t12_initialize_meta_command(D3D12DDI_HCOMMANDLIST list, D3D12DDI_HMETACOMMAND_0052 h,
                            const void *p, SIZE_T cb)
{ (void)list; (void)h; (void)p; (void)cb; }

VOID APIENTRY
t12_execute_meta_command(D3D12DDI_HCOMMANDLIST list, D3D12DDI_HMETACOMMAND_0052 h,
                         const void *p, SIZE_T cb)
{ (void)list; (void)h; (void)p; (void)cb; }

VOID APIENTRY
t12_build_raytracing_acceleration_structure(D3D12DDI_HCOMMANDLIST list,
    const D3D12DDIARG_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_0054 *args)
{ (void)list; (void)args; TR_STUB("12.BuildRaytracingAccelerationStructure"); }

VOID APIENTRY
t12_emit_raytracing_acceleration_structure_postbuild_info(D3D12DDI_HCOMMANDLIST list,
    const D3D12DDIARG_EMIT_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_0054 *args)
{ (void)list; (void)args; TR_STUB("12.EmitRaytracingAccelerationStructurePostbuildInfo"); }

VOID APIENTRY
t12_copy_raytracing_acceleration_structure(D3D12DDI_HCOMMANDLIST list,
    const D3D12DDIARG_COPY_RAYTRACING_ACCELERATION_STRUCTURE_0054 *args)
{ (void)list; (void)args; TR_STUB("12.CopyRaytracingAccelerationStructure"); }

VOID APIENTRY
t12_set_pipeline_state1(D3D12DDI_HCOMMANDLIST list, D3D12DDI_HSTATEOBJECT_0054 h)
{ (void)list; (void)h; TR_STUB("12.SetPipelineState1"); }

VOID APIENTRY
t12_dispatch_rays(D3D12DDI_HCOMMANDLIST list, const D3D12DDIARG_DISPATCH_RAYS_0054 *args)
{ (void)list; (void)args; TR_STUB("12.DispatchRays"); }

VOID APIENTRY
t12_rs_set_shading_rate(D3D12DDI_HCOMMANDLIST list, D3D12DDI_SHADING_RATE_0062 rate,
                        const D3D12DDI_SHADING_RATE_COMBINER_0062 *combiners)
{ (void)list; (void)rate; (void)combiners; }

VOID APIENTRY
t12_rs_set_shading_rate_image(D3D12DDI_HCOMMANDLIST list, D3D12DDI_HRESOURCE h)
{ (void)list; (void)h; }

SIZE_T APIENTRY
t12_calc_private_add_to_state_object_size(D3D12DDI_HDEVICE device,
                                          const D3D12DDIARG_ADD_TO_STATE_OBJECT_0072 *args)
{ (void)device; (void)args; return 0; }

HRESULT APIENTRY
t12_add_to_state_object(D3D12DDI_HDEVICE device,
                        const D3D12DDIARG_ADD_TO_STATE_OBJECT_0072 *args,
                        D3D12DDI_HSTATEOBJECT_0054 h, D3D12DDI_HRTSTATEOBJECT_0054 rt)
{ (void)device; (void)args; (void)h; (void)rt; return E_NOTIMPL; }

void APIENTRY
t12_set_background_processing_mode(D3D12DDI_HDEVICE device,
                                   D3D12DDI_BACKGROUND_PROCESSING_MODE_0062 mode,
                                   D3D12DDI_MEASUREMENTS_ACTION_0062 action,
                                   BOOL *further_measurements_desired)
{
    (void)device; (void)mode; (void)action;
    if (further_measurements_desired)
        *further_measurements_desired = FALSE;
}

void APIENTRY
t12_implicit_shader_cache_control(D3D12DDI_HDEVICE device,
                                  D3D12DDI_IMPLICIT_SHADER_CACHE_CONTROL_FLAGS_0080 flags)
{ (void)device; (void)flags; }
