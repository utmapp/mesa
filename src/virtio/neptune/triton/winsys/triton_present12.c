/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The runtime submits the D3D12 present. Fill D3D12DDI_PRESENT_0003 with the
 * scanout allocation and the presenting queue's kernel context.
 */

#include "triton_device12.h"
#include "triton_shared_bridge.h"
#include "triton_resource_npt.h"
#include "npt_shared_texture.h"
#include "virtio/virtio-gpu/virtio_wddm_uapi.h"   /* VIOGPU escape / allocation ABI */
#include "triton_log.h"

#include "npt_env.h"
#include "npt_common.h"   /* npt_log: stderr mirrors for rare present-path
#include "util/u_atomic.h"
                           * failures, so launcher-spawned games (no ODS
                           * listener) still leave evidence */

/* The private data of a D3D12 allocation: an export's (the texture's
 * description) or a residency placeholder's (the kernel driver's part
 * alone), each ending in the share key an open of this process finds
 * (triton_share12.c).  Nothing comes between the parts. */
#pragma pack(push, 1)
typedef struct TRITON12_EXPORT_PRIVATE {
    TRITON_ALLOC_PRIVATE         ap;
    TRITON12_SHARE_KEY           key;
} TRITON12_EXPORT_PRIVATE;
typedef struct TRITON12_PLACEHOLDER_PRIVATE {
    VIRTIO_WDDM_CreateAllocation ap;
    TRITON12_SHARE_KEY           key;
} TRITON12_PLACEHOLDER_PRIVATE;
#pragma pack(pop)
_Static_assert(offsetof(TRITON12_EXPORT_PRIVATE, key) == sizeof(TRITON_ALLOC_PRIVATE),
               "an export's share key follows its description");
_Static_assert(offsetof(TRITON12_PLACEHOLDER_PRIVATE, key) ==
                  sizeof(VIRTIO_WDDM_CreateAllocation),
               "a placeholder's share key follows the kernel driver's part");

void
triton12_deallocate_km(PTRITON12_DEVICE p, HANDLE rt_resource,
                       D3DKMT_HANDLE *allocation)
{
    if (!p || !allocation || !*allocation)
        return;
    /* D3DDDICB_DEALLOCATE: a non-NULL hResource releases the allocations
     * associated with that resource (the allocation itself is ignored); the
     * allocation alone is for one minted without a resource, which this
     * driver never makes. */
    struct wddm_bo bo = {
        .resource.d3d = (uintptr_t)rt_resource,
        .allocation = *allocation,
    };
    const NTSTATUS status = wddm_destroy_bo(p->km.km.wddm, &bo);
    if (!NT_SUCCESS(status))
        TR_LOG("12.dealloc: alloc=0x%x res=%p failed 0x%08lx",
               *allocation, rt_resource, (unsigned long)status);
    *allocation = 0;
}

BOOL
triton12_register_shared_blob(PTRITON12_DEVICE p, PTRITON12_RESOURCE r,
                              BOOL primary, ID3D12Resource *surf)
{
    /* D3D12 leaves the legacy D3DDDI_DEVICECALLBACKS.pfnAllocateCb NULL;
     * allocation rides the corelayer callback instead. */
    if (!surf)
        surf = r->core.resource;
    if (!surf)
        return FALSE;

    TRITON_KM_SHARED_DESC d;
    memset(&d, 0, sizeof(d));
    d.width          = r->core.desc.Width;
    d.height         = r->core.desc.Height;
    d.mip_levels     = r->core.desc.MipLevels;
    d.array_size     = r->core.desc.DepthOrArraySize;
    d.format         = r->core.desc.Format;
    /* The companion always has one sample. Resolve multisampled sources
     * before presentation. */
    d.sample_count     = surf == r->core.resource ? r->core.desc.SampleDesc.Count : 1;
    d.is_2d            = r->core.desc.ResourceType == D3D12DDI_RT_TEXTURE2D;
    d.usage            = D3D11_USAGE_DEFAULT;
    d.bind_flags       = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    d.cpu_access_flags = 0;
    d.misc_flags       = D3D11_RESOURCE_MISC_SHARED;

    TRITON_ALLOC_PRIVATE ap;
    if (!triton_npt_fill_shared_alloc(&ap, surf, &d, primary))
        return FALSE;
    const VIRTIO_WDDM_CreateResource res_priv = {
        .tag = VIRTIO_WDDM_CREATE_RESOURCE_TAG,
    };

    /* Private data ends in the share key (triton_share12.c). */
    TRITON12_EXPORT_PRIVATE pd;
    pd.ap = ap;
    triton12_share_key(p, &r->km.share, &pd.key);

    D3D12DDI_ALLOCATION_INFO_0022 ai;
    memset(&ai, 0, sizeof(ai));
    ai.pPrivateDriverData    = &pd;
    ai.PrivateDriverDataSize = sizeof(pd);
    if (primary) {
        ai.Flags = D3D12DDI_ALLOCATION_INFO_FLAGS_0022_PRIMARY;
        /* D3D12 supplies no video present source in
         * D3D12DDIARG_CREATERESOURCE. Use the KMD's single source. */
        ai.VidPnSourceId = 0;
    }

    D3D12DDICB_ALLOCATE_0022 cb;
    memset(&cb, 0, sizeof(cb));
    cb.pPrivateDriverData    = &res_priv;
    cb.PrivateDriverDataSize = sizeof(res_priv);
    cb.hResource        = r->core.rt_resource.handle;
    cb.NumAllocations   = 1;
    cb.pAllocationInfo  = &ai;

    simple_mtx_lock(&p->km.km_alloc_lock);
    /* A concurrent caller already exported the resource. Keep the allocation
     * the kernel may be using. */
    if (r->km.km_allocation && !r->km.residency_only_alloc) {
        simple_mtx_unlock(&p->km.km_alloc_lock);
        return TRUE;
    }
    /* Free the placeholder first. The runtime deallocates by resource and
     * would also release an export created before this call. Restore the
     * placeholder if export fails. */
    const BOOL had_placeholder = r->km.km_allocation != 0;
    triton12_deallocate_km(p, r->core.rt_resource.handle, &r->km.km_allocation);
    r->km.residency_only_alloc = FALSE;
    HRESULT hr = p->core.um_callbacks->pfnAllocateCb(p->core.rt_device, &cb);
    if (FAILED(hr) || !ai.hAllocation) {
        TR_LOG("12.shared: pfnAllocateCb failed hr=0x%08lx",
               (unsigned long)hr);
        if (had_placeholder)
            triton12_register_residency_alloc(p, r);
        simple_mtx_unlock(&p->km.km_alloc_lock);
        return FALSE;
    }
    r->km.km_allocation = ai.hAllocation;
    r->core.km_surface = primary;
    simple_mtx_unlock(&p->km.km_alloc_lock);
    triton_km_request_residency(&p->km.km, ai.hAllocation);
    TR_LOG_HOT("12.shared: exporter blob_id=0x%llx alloc=0x%x %llux%u primary=%d",
           (unsigned long long)ap.kmd.base.blob.id, ai.hAllocation,
           (unsigned long long)r->core.desc.Width, r->core.desc.Height, primary);
    return TRUE;
}

/* ---------- residency-only KM allocation ---------- */

D3DKMT_HANDLE
triton12_alloc_residency_only(PTRITON12_DEVICE p, HANDLE rt_resource,
                              const TRITON12_SHARE_REF *share)
{
    if (!p || !rt_resource)
        return 0;
    /* A blob without memory: the kernel driver makes an allocation which
     * exists for dxgkrnl only, with no resource on the host and nothing on
     * the wire.  One page of the segment's address space is the whole cost;
     * thousands of these come and go while a title loads. */
    /* Private data ends in the share key (triton_share12.c). */
    TRITON12_PLACEHOLDER_PRIVATE pd;
    memset(&pd, 0, sizeof(pd));
    pd.ap.base.blob.tag  = VIRTIO_WDDM_ALLOCATE_BLOB_TAG;
    pd.ap.base.blob.size = 4096;
    pd.ap.modifier       = 0x00ffffffffffffffull; /* DRM_FORMAT_MOD_INVALID */
    triton12_share_key(p, share, &pd.key);
    const VIRTIO_WDDM_CreateResource res_priv = {
        .tag = VIRTIO_WDDM_CREATE_RESOURCE_TAG,
    };

    D3D12DDI_ALLOCATION_INFO_0022 ai;
    memset(&ai, 0, sizeof(ai));
    ai.pPrivateDriverData    = &pd;
    ai.PrivateDriverDataSize = sizeof(pd);

    D3D12DDICB_ALLOCATE_0022 cb;
    memset(&cb, 0, sizeof(cb));
    cb.pPrivateDriverData    = &res_priv;
    cb.PrivateDriverDataSize = sizeof(res_priv);
    cb.hResource       = rt_resource;
    cb.NumAllocations  = 1;
    cb.pAllocationInfo = &ai;

    HRESULT hr = p->core.um_callbacks->pfnAllocateCb(p->core.rt_device, &cb);
    if (FAILED(hr) || !ai.hAllocation) {
        /* Log only once because applications can create thousands of
         * resources during loading. */
        TR_LOG_ONCE("12.residency: pfnAllocateCb failed hr=0x%08lx",
                    (unsigned long)hr);
        return 0;
    }
    return ai.hAllocation;
}

BOOL
triton12_register_residency_alloc(PTRITON12_DEVICE p, PTRITON12_RESOURCE r)
{
    if (!p || !r || r->km.km_allocation)
        return FALSE;
    r->km.km_allocation = triton12_alloc_residency_only(p, r->core.rt_resource.handle,
                                                  &r->km.share);
    if (!r->km.km_allocation)
        return FALSE;
    r->km.residency_only_alloc = TRUE;
    return TRUE;
}

/* Swapchain buffers arrive as ordinary render targets. Defer export until
 * pfnCheckResourceAllocationHandle requests a kernel allocation, for example
 * when creating a shared handle for DWM. */

D3DKMT_HANDLE APIENTRY
t12_check_resource_allocation_handle(D3D12DDI_HDEVICE device,
                                     D3D10DDI_HRESOURCE resource)
{
    PTRITON12_DEVICE p = triton12_device(device);
    PTRITON12_RESOURCE r = (PTRITON12_RESOURCE)resource.pDrvPrivate;
    if (!p || !r)
        return 0;
    /* An opened resource has the allocation it was opened with. */
    if (r->km.opened_alloc)
        return r->km.km_allocation;
    /* Replace a residency-only placeholder with a real export. */
    if (!r->km.km_allocation || r->km.residency_only_alloc) {
        if (triton12_register_shared_blob(p, r, FALSE, NULL))
            r->km.residency_only_alloc = FALSE;
    }
    /* A placeholder cannot back a swapchain buffer. Return no allocation if
     * export still fails. */
    if (r->km.residency_only_alloc)
        return 0;
    TR_LOG_HOT("12.CheckResourceAllocationHandle: r=%p -> 0x%x", (void *)r,
           r->km.km_allocation);
    return r->km.km_allocation;
}

UINT APIENTRY
t12_get_present_private_driver_data_size(D3D12DDI_HDEVICE device,
                                         const D3D12DDIARG_PRESENT_0001 *args)
{
    /* No per-present private driver data; the KMD present path reads
     * everything it needs from the allocation. */
    (void)device; (void)args;
    return 0;
}

/* ---------- list-table pfnPresent ---------- */

/* Suppress presentation of an unordered frame by returning no allocation. */
static void
t12_present_ungated(PTRITON12_QUEUE q, D3D12DDI_PRESENT_0003 *out,
                    const char *what)
{
    PTRITON12_DEVICE p = q->core.device;
    out->hSrcAllocation = 0;
    out->hDstAllocation = 0;
    npt_log("present: cannot queue gate for %s, device lost", what);
    if (!p)
        return;
    npt_device_set_lost(p->km.npt_device);
    triton12_report_lost(p);
}

/* Fill src's companion from its frame.  A single-sample source is copied
 * under implicit promotion (see t12_present_companion_copy).  A multisampled
 * source is resolved: the companion is always single-sample, and the
 * resolve states are not promotable, so both resources are transitioned
 * explicitly and returned to PRESENT (COMMON), where the copy path also
 * leaves the source. */
static void
t12_record_companion_fill(ID3D12GraphicsCommandList10 *list,
                          PTRITON12_RESOURCE src)
{
    if (src->core.desc.SampleDesc.Count <= 1) {
        ID3D12GraphicsCommandList10_CopyResource(list, src->km.companion,
                                               src->core.resource);
        return;
    }
    D3D12_RESOURCE_BARRIER b[2];
    memset(b, 0, sizeof(b));
    b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b[0].Transition.pResource = src->core.resource;
    b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
    b[1] = b[0];
    b[1].Transition.pResource = src->km.companion;
    b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_RESOLVE_DEST;
    ID3D12GraphicsCommandList10_ResourceBarrier(list, 2, b);
    ID3D12GraphicsCommandList10_ResolveSubresource(
        list, src->km.companion, 0, src->core.resource, 0,
        (DXGI_FORMAT)src->core.desc.Format);
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_RESOLVE_DEST;
    b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    ID3D12GraphicsCommandList10_ResourceBarrier(list, 2, b);
}

/* How long a present waits for a companion copy's allocator. */
#define TRITON12_COPY_WAIT_MS 5000

/* Copy the native render target into the shared companion before the present
 * gate. DWM must wait for the copy as well as rendering. The runtime executes
 * a flip's AddedGpuWork list after pfnPresent returns, too late to include it
 * in this gate.
 *
 * The source promotes from PRESENT to COPY_SOURCE and decays after the copy.
 * The destination promotes to COPY_DEST on first use and stays there. If list
 * creation or reset fails, the compositor sees the previous frame. A failure
 * to build the copy resources sets copy_rig_dead. */
static void
t12_present_companion_copy(PTRITON12_QUEUE q, PTRITON12_RESOURCE src,
                           D3D12DDI_PRESENT_0003 *out)
{
    PTRITON12_DEVICE p = q->core.device;
    UINT i;
    if (q->km.copy_rig_dead || !p || !p->core.device)
        return;

    /* Reuse an allocator only after the GPU completes its last recorded drain
     * value. */
    UINT idx = TRITON12_COPY_ALLOCS;
    const UINT64 done = q->km.drain_fence
                            ? ID3D12Fence_GetCompletedValue(q->km.drain_fence) : 0;
    for (i = 0; i < q->km.copy_alloc_count; i++) {
        if (q->km.copy_alloc_value[i] <= done) {
            idx = i;
            break;
        }
    }
    if (idx == TRITON12_COPY_ALLOCS &&
        q->km.copy_alloc_count == TRITON12_COPY_ALLOCS) {
        UINT64 oldest = UINT64_MAX;
        for (i = 0; i < TRITON12_COPY_ALLOCS; i++) {
            if (q->km.copy_alloc_value[i] < oldest) {
                oldest = q->km.copy_alloc_value[i];
                idx = i;
            }
        }
        /* UINT64_MAX marks a copy that was never submitted. */
        if (oldest == UINT64_MAX || !q->km.drain_fence) {
            TR_LOG("12.CompanionCopy: no allocator can complete; skipping copy");
            return;
        }
        ULONGLONG deadline = 0;
        for (UINT spins = 0;
             ID3D12Fence_GetCompletedValue(q->km.drain_fence) < oldest; ++spins) {
            if (npt_device_lost(p->km.npt_device)) {
                t12_present_ungated(q, out, "companion copy");
                return;
            }
            if (spins < 64) {
                SwitchToThread();
                continue;
            }
            const ULONGLONG now = GetTickCount64();
            if (!deadline) {
                deadline = now + TRITON12_COPY_WAIT_MS;
            } else if (now >= deadline) {
                static int once;
                if (!p_atomic_xchg(&once, 1))
                    npt_log("companion copy: no allocator available after "
                            "%u ms, skipping frame copy",
                            (unsigned)TRITON12_COPY_WAIT_MS);
                return;
            }
            Sleep(1);
        }
    }
    if (idx == TRITON12_COPY_ALLOCS) {
        idx = q->km.copy_alloc_count;
        if (FAILED(ID3D12Device14_CreateCommandAllocator(
                p->core.device, D3D12_COMMAND_LIST_TYPE_DIRECT,
                &IID_ID3D12CommandAllocator, (void **)&q->km.copy_alloc[idx])) ||
            !q->km.copy_alloc[idx]) {
            q->km.copy_alloc[idx] = NULL;
            TR_LOG("12.CompanionCopy: allocator create FAILED; skipping copy");
            return;
        }
        q->km.copy_alloc_value[idx] = 0;
        q->km.copy_alloc_count++;
    }

    if (!q->km.copy_list) {
        if (SUCCEEDED(ID3D12Device14_CreateCommandList(
                p->core.device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                q->km.copy_alloc[idx], NULL, &IID_ID3D12GraphicsCommandList10,
                (void **)&q->km.copy_list)) && q->km.copy_list)
            ID3D12GraphicsCommandList10_Close(q->km.copy_list);
        if (!q->km.copy_list) {
            q->km.copy_rig_dead = TRUE;
            TR_LOG("12.CompanionCopy: rig build FAILED; presents on this "
                   "queue will show stale companions");
            npt_log("companion-copy rig build FAILED (queue %p)", (void *)q);
            return;
        }
        TR_LOG("12.CompanionCopy: rig built");
    }

    if (FAILED(ID3D12CommandAllocator_Reset(q->km.copy_alloc[idx])) ||
        FAILED(ID3D12GraphicsCommandList10_Reset(q->km.copy_list,
                                               q->km.copy_alloc[idx], NULL))) {
        TR_LOG("12.CompanionCopy: list reset FAILED; skipping copy");
        npt_log("companion-copy list reset FAILED");
        return;
    }
    t12_record_companion_fill(q->km.copy_list, src);
    if (FAILED(ID3D12GraphicsCommandList10_Close(q->km.copy_list)))
        return;
    ID3D12CommandList *lists[1] = { (ID3D12CommandList *)q->km.copy_list };
    /* Submit behind application waits and record the batch's drain value. */
    const UINT64 start = triton12_hw_queue_batch_begin(q);
    ID3D12CommandQueue_ExecuteCommandLists(q->core.queue, 1, lists);
    /* The allocation names the companion written by this copy. */
    const D3DKMT_HANDLE written = src->km.km_allocation;
    const UINT64 v = triton12_hw_queue_batch_end(q, start, &written, written ? 1 : 0);
    /* A zero value means submission failed. Retire this allocator because it
     * has no completion signal. */
    q->km.copy_alloc_value[idx] = v ? v : UINT64_MAX;
    if (!v) {
        out->hSrcAllocation = 0;
        out->hDstAllocation = 0;
    }
}

/* The present, with the handles in the _0003 out struct; the entry point of
 * the table is t12_present below. */
static VOID
t12_present_impl(D3D12DDI_HCOMMANDLIST list, D3D12DDI_HCOMMANDQUEUE queue,
           const D3D12DDIARG_PRESENT_0001 *args, D3D12DDI_PRESENT_0003 *out)
{
    PTRITON12_QUEUE q = (PTRITON12_QUEUE)queue.pDrvPrivate;
    PTRITON12_LIST l = (PTRITON12_LIST)list.pDrvPrivate;
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    if (!args || !q || triton12_report_lost(q->core.device))
        return;

    PTRITON12_RESOURCE src = NULL;
    if (args->SurfacesToPresent && args->phSurfacesToPresent)
        src = (PTRITON12_RESOURCE)
            args->phSurfacesToPresent[0].hSurface.pDrvPrivate;
    PTRITON12_RESOURCE dst =
        (PTRITON12_RESOURCE)args->hDstResource.pDrvPrivate;

    /* D3D9On12 can present a plain texture without RENDER_TARGET. Create its
     * single-sample companion on the first present and resolve multisampled
     * sources only when the format supports it. Exclude ROW_MAJOR textures
     * because the opaque companion can have a different size.
     *
     * Remember unsupported shapes and rejected creates. Retry allocation or
     * export failures on a later frame. */
    if (src && src->core.resource && !src->km.companion && !src->km.companion_failed &&
        q->core.device && (src->km.residency_only_alloc || !src->km.km_allocation)) {
        D3D12_RESOURCE_DESC desc;
        ID3D12Resource_GetDesc(src->core.resource, &desc);
        HRESULT hr = E_INVALIDARG;
        BOOL resolvable = desc.SampleDesc.Count <= 1;
        if (!resolvable) {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT fs;
            memset(&fs, 0, sizeof(fs));
            fs.Format = desc.Format;
            resolvable = SUCCEEDED(ID3D12Device14_CheckFeatureSupport(
                             q->core.device->core.device, D3D12_FEATURE_FORMAT_SUPPORT, &fs,
                             sizeof(fs))) &&
                         (fs.Support1 &
                          D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE);
        }
        if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
            desc.MipLevels <= 1 && desc.DepthOrArraySize <= 1 &&
            resolvable && desc.Layout != D3D12_TEXTURE_LAYOUT_ROW_MAJOR) {
            D3D12_HEAP_PROPERTIES props;
            memset(&props, 0, sizeof(props));
            props.Type = D3D12_HEAP_TYPE_DEFAULT;
            hr = triton12_create_companion(q->core.device, src, &props, &desc);
        }
        if (SUCCEEDED(hr)) {
            src->km.residency_only_alloc = FALSE;
        } else if (hr == E_INVALIDARG || hr == E_NOTIMPL) {
            src->km.companion_failed = TRUE;
            npt_log("present: no companion for source %llux%u fmt=%d "
                    "dim=%d mips=%u array=%u samples=%u layout=%d; it "
                    "presents nothing", (unsigned long long)desc.Width,
                    desc.Height, (int)desc.Format, (int)desc.Dimension,
                    (unsigned)desc.MipLevels, (unsigned)desc.DepthOrArraySize,
                    (unsigned)desc.SampleDesc.Count, (int)desc.Layout);
        }
    }

    /* A residency placeholder has no storage for the kernel to present. */
    out->hSrcAllocation =
        src && !src->km.residency_only_alloc ? src->km.km_allocation : 0;
    out->hDstAllocation =
        dst && !dst->km.residency_only_alloc ? dst->km.km_allocation : 0;
    out->hContext        = q->km.km_context;
    out->AddedGpuWork    = FALSE;
    out->BackBufferMultiplicity = 1;

    static int present_count;
    const int n = p_atomic_inc_return(&present_count);

    /* Copy the rendered frame to the shared surface used for presentation. */
    const BOOL blt = args->Flags.Blt ? TRUE : FALSE;
    if (src && src->km.companion && src->core.resource) {
        if (blt && l && l->list && !l->awaiting_reset) {
            t12_record_companion_fill(l->list, src);
            t12_list_wrote(l, &src->core, TRUE);
            out->AddedGpuWork = TRUE;
        } else if (q->core.queue) {
            /* Submit the copy on the hardware queue and order the kernel blt
             * behind it. */
            t12_present_companion_copy(q, src, out);
        }
    }
    if (blt &&
        !triton12_queue_blt_follows(q, l && l->list && !l->awaiting_reset ? l : NULL))
        t12_present_ungated(q, out, "blt");

    /* After this call the runtime submits the kernel present on
     * out->hContext. A flip needs a gate so the scheduler delays both scanout
     * and DWM's frame-ready signal until GPU completion. The CPU waits only
     * for a reusable companion copy allocator, with a timeout. */
    if (!blt && q->core.queue && q->km.drain_fence) {
        /* The flip shows the source: the gate names it, whichever
         * submission wrote it last. */
        if (!triton12_queue_gate(q, &out->hSrcAllocation,
                                 out->hSrcAllocation ? 1 : 0))
            t12_present_ungated(q, out, "flip");
    }
    if (n <= 8 || (n & 255) == 0)
        TR_LOG("12.Present #%d: src=0x%x dst=0x%x ctx=%p surfaces=%u "
               "flipInterval=%d", (long)n,
               src ? src->km.km_allocation : 0, dst ? dst->km.km_allocation : 0,
               q->km.km_context, args->SurfacesToPresent,
               (int)args->FlipInterval);
}

/* _0051 drops hSrc/hDst/hContext from the out struct: the allocations go
 * to slot 0 of the broadcast arrays and the context to the optional
 * contexts struct, with the queue's hardware queue. */
VOID APIENTRY
t12_present(D3D12DDI_HCOMMANDLIST list, D3D12DDI_HCOMMANDQUEUE queue,
               const D3D12DDIARG_PRESENT_0001 *args, D3D12DDI_PRESENT_0051 *out,
               D3D12DDI_PRESENT_CONTEXTS_0051 *contexts,
               D3D12DDI_PRESENT_HWQUEUES_0051 *hw_queues)
{
    D3D12DDI_PRESENT_0003 legacy;
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    if (contexts)
        memset(contexts, 0, sizeof(*contexts));
    if (hw_queues)
        memset(hw_queues, 0, sizeof(*hw_queues));
    memset(&legacy, 0, sizeof(legacy));
    t12_present_impl(list, queue, args, &legacy);
    out->BroadcastSrcAllocation[0] = legacy.hSrcAllocation;
    out->BroadcastDstAllocation[0] = legacy.hDstAllocation;
    out->AddedGpuWork          = legacy.AddedGpuWork;
    out->BackBufferMultiplicity = legacy.BackBufferMultiplicity;
    if (contexts) {
        contexts->hContext = legacy.hContext;
        contexts->BroadcastContextCount = 0;
    }
    PTRITON12_QUEUE q = (PTRITON12_QUEUE)queue.pDrvPrivate;
    if (hw_queues && q) {
        /* Include the current queue in the queue count. The context count
         * excludes it. */
        hw_queues->hHwQueues[0] = (HANDLE)q->km.hw_queue.hw.d3d;
        hw_queues->BroadcastQueueCount = 1;
    }
}
