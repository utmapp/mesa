/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D12 present path.  The runtime performs the kernel
 * present itself; our list-table pfnPresent fills D3D12DDI_PRESENT_0003
 * with the backbuffer's shared-blob KM allocation and the presenting
 * queue's kernel context.  Presentable committed resources (PRIMARY
 * heap flag) get their KM allocation via the same shared-bridge blob
 * export + pfnAllocateCb flow as Triton D3D11 primaries; the host exports its resources through
 * ID3D12Device::CreateSharedHandle natively.
 */

#include "tritonDevice12.h"
#include "tritonSharedBridge.h"
#include "tritonResourceNpt.h"
#include "npt_shared_texture.h"
#include "virtio/virtio-gpu/virtio_wddm_uapi.h"   /* VIOGPU escape / allocation ABI */
#include "triton_log.h"

#include "npt_env.h"
#include "npt_common.h"   /* npt_log: stderr mirrors for rare present-path
                           * failures, so launcher-spawned games (no ODS
                           * listener) still leave evidence */

/* The private data of a D3D12 allocation: an export's (the texture's
 * description) or a residency placeholder's (the kernel driver's part
 * alone), each ending in the share key an open of this process finds
 * (tritonShare12.c).  Nothing comes between the parts. */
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
triton12DeallocateKM(PTRITON12_DEVICE p, HANDLE hRTResource,
                     D3DKMT_HANDLE *phAllocation)
{
    if (!p || !phAllocation || !*phAllocation)
        return;
    /* D3DDDICB_DEALLOCATE: a non-NULL hResource releases the allocations
     * associated with that resource (the allocation itself is ignored); the
     * allocation alone is for one minted without a resource, which this
     * driver never makes. */
    struct wddm_bo bo = {
        .resource.d3d = (uintptr_t)hRTResource,
        .allocation = *phAllocation,
    };
    const NTSTATUS status = wddm_destroy_bo(p->km.Km.pWddm, &bo);
    if (!NT_SUCCESS(status))
        TR_LOG("12.dealloc: alloc=0x%x res=%p failed 0x%08lx",
               *phAllocation, hRTResource, (unsigned long)status);
    *phAllocation = 0;
}

BOOL
triton12RegisterSharedBlob(PTRITON12_DEVICE p, PTRITON12_RESOURCE r,
                           BOOL primary, ID3D12Resource *pSurf)
{
    /* D3D12 leaves the legacy D3DDDI_DEVICECALLBACKS.pfnAllocateCb NULL;
     * allocation rides the corelayer callback instead. */
    if (!pSurf)
        pSurf = r->core.pResource;
    if (!pSurf)
        return FALSE;

    TRITON_KM_SHARED_DESC d;
    memset(&d, 0, sizeof(d));
    d.Width          = r->core.Desc.Width;
    d.Height         = r->core.Desc.Height;
    d.MipLevels      = r->core.Desc.MipLevels;
    d.ArraySize      = r->core.Desc.DepthOrArraySize;
    d.Format         = r->core.Desc.Format;
    /* A companion is single-sample whatever the frame it carries. */
    d.SampleCount    = pSurf == r->core.pResource ? r->core.Desc.SampleDesc.Count : 1;
    d.Is2D           = r->core.Desc.ResourceType == D3D12DDI_RT_TEXTURE2D;
    d.Usage          = D3D11_USAGE_DEFAULT;
    d.BindFlags      = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    d.CpuAccessFlags = 0;
    d.MiscFlags      = D3D11_RESOURCE_MISC_SHARED;

    TRITON_ALLOC_PRIVATE ap;
    if (!tritonNptFillSharedAlloc(&ap, pSurf, &d, primary))
        return FALSE;
    const VIRTIO_WDDM_CreateResource resPriv = {
        .tag = VIRTIO_WDDM_CREATE_RESOURCE_TAG,
    };

    /* Private data ends in the share key (tritonShare12.c). */
    TRITON12_EXPORT_PRIVATE pd;
    pd.ap = ap;
    triton12ShareKey(p, &r->km.Share, &pd.key);

    D3D12DDI_ALLOCATION_INFO_0022 ai;
    memset(&ai, 0, sizeof(ai));
    ai.pPrivateDriverData    = &pd;
    ai.PrivateDriverDataSize = sizeof(pd);
    if (primary) {
        ai.Flags = D3D12DDI_ALLOCATION_INFO_FLAGS_0022_PRIMARY;
        /* The D3D12 runtime names no video present source for a resource
         * (D3D12DDIARG_CREATERESOURCE has no primary description, unlike
         * D3D11's pPrimaryDesc): the one source the kernel driver has. */
        ai.VidPnSourceId = 0;
    }

    D3D12DDICB_ALLOCATE_0022 cb;
    memset(&cb, 0, sizeof(cb));
    cb.pPrivateDriverData    = &resPriv;
    cb.PrivateDriverDataSize = sizeof(resPriv);
    cb.hResource        = r->core.hRTResource.handle;
    cb.NumAllocations   = 1;
    cb.pAllocationInfo  = &ai;

    AcquireSRWLockExclusive(&p->km.KmAllocLock);
    /* Another thread exported it first: an export is never replaced (the
     * free below would take it, and the kernel may already be presenting
     * it), so the existing one is the answer. */
    if (r->km.hKMAllocation && !r->km.ResidencyOnlyAlloc) {
        ReleaseSRWLockExclusive(&p->km.KmAllocLock);
        return TRUE;
    }
    /* The residency-only placeholder being replaced by the real export.
     * Release it before minting the export: the free is by resource (the
     * only form the runtime accepts for an allocation minted on one), so
     * after the allocation it would take the export too.  The placeholder
     * itself has to be on the resource for the runtime's residency calls,
     * so the two cannot be swapped round; on failure the placeholder is
     * minted again. */
    const BOOL hadPlaceholder = r->km.hKMAllocation != 0;
    triton12DeallocateKM(p, r->core.hRTResource.handle, &r->km.hKMAllocation);
    r->km.ResidencyOnlyAlloc = FALSE;
    HRESULT hr = p->core.pUMCallbacks->pfnAllocateCb(p->core.hRTDevice, &cb);
    if (FAILED(hr) || !ai.hAllocation) {
        TR_LOG("12.shared: pfnAllocateCb failed hr=0x%08lx",
               (unsigned long)hr);
        if (hadPlaceholder)
            triton12RegisterResidencyAlloc(p, r);
        ReleaseSRWLockExclusive(&p->km.KmAllocLock);
        return FALSE;
    }
    r->km.hKMAllocation = ai.hAllocation;
    r->core.KmSurface = primary;
    ReleaseSRWLockExclusive(&p->km.KmAllocLock);
    tritonKmRequestResidency(&p->km.Km, ai.hAllocation);
    TR_LOG_HOT("12.shared: exporter blob_id=0x%llx alloc=0x%x %llux%u primary=%d",
           (unsigned long long)ap.Kmd.base.blob.id, ai.hAllocation,
           (unsigned long long)r->core.Desc.Width, r->core.Desc.Height, primary);
    return TRUE;
}

/* ---------- residency-only KM allocation ---------- */

D3DKMT_HANDLE
triton12AllocResidencyOnly(PTRITON12_DEVICE p, HANDLE hRTResource,
                           const TRITON12_SHARE_REF *share)
{
    if (!p || !hRTResource)
        return 0;
    /* A blob without memory: the kernel driver makes an allocation which
     * exists for dxgkrnl only, with no resource on the host and nothing on
     * the wire.  One page of the segment's address space is the whole cost;
     * thousands of these come and go while a title loads. */
    /* Private data ends in the share key (tritonShare12.c). */
    TRITON12_PLACEHOLDER_PRIVATE pd;
    memset(&pd, 0, sizeof(pd));
    pd.ap.base.blob.tag  = VIRTIO_WDDM_ALLOCATE_BLOB_TAG;
    pd.ap.base.blob.size = 4096;
    pd.ap.modifier       = 0x00ffffffffffffffull; /* DRM_FORMAT_MOD_INVALID */
    triton12ShareKey(p, share, &pd.key);
    const VIRTIO_WDDM_CreateResource resPriv = {
        .tag = VIRTIO_WDDM_CREATE_RESOURCE_TAG,
    };

    D3D12DDI_ALLOCATION_INFO_0022 ai;
    memset(&ai, 0, sizeof(ai));
    ai.pPrivateDriverData    = &pd;
    ai.PrivateDriverDataSize = sizeof(pd);

    D3D12DDICB_ALLOCATE_0022 cb;
    memset(&cb, 0, sizeof(cb));
    cb.pPrivateDriverData    = &resPriv;
    cb.PrivateDriverDataSize = sizeof(resPriv);
    cb.hResource       = hRTResource;
    cb.NumAllocations  = 1;
    cb.pAllocationInfo = &ai;

    HRESULT hr = p->core.pUMCallbacks->pfnAllocateCb(p->core.hRTDevice, &cb);
    if (FAILED(hr) || !ai.hAllocation) {
        /* Once: thousands of creates take this path while a title loads,
         * and a debug string per create stalls them. */
        static LONG once;
        if (!InterlockedExchange(&once, 1))
            TR_LOG("12.residency: pfnAllocateCb failed hr=0x%08lx",
                   (unsigned long)hr);
        return 0;
    }
    return ai.hAllocation;
}

BOOL
triton12RegisterResidencyAlloc(PTRITON12_DEVICE p, PTRITON12_RESOURCE r)
{
    if (!p || !r || r->km.hKMAllocation)
        return FALSE;
    r->km.hKMAllocation = triton12AllocResidencyOnly(p, r->core.hRTResource.handle,
                                                  &r->km.Share);
    if (!r->km.hKMAllocation)
        return FALSE;
    r->km.ResidencyOnlyAlloc = TRUE;
    return TRUE;
}

/* ---------- lazy KM allocation on demand ----------
 *
 * No DDI flag marks swapchain backbuffers at create time (they arrive
 * as plain RT textures, heapFlags=0x20 resFlags=0x11).  The runtime
 * asks the driver for a resource's kernel allocation through
 * pfnCheckResourceAllocationHandle when it needs one (CreateSharedHandle
 * for the DWM bind) -- create the shared-blob allocation lazily there,
 * so ordinary resources stay host-only. */

D3DKMT_HANDLE APIENTRY
t12CheckResourceAllocationHandle(D3D12DDI_HDEVICE hDevice,
                                 D3D10DDI_HRESOURCE hResource)
{
    PTRITON12_DEVICE p = triton12Device(hDevice);
    PTRITON12_RESOURCE r = (PTRITON12_RESOURCE)hResource.pDrvPrivate;
    if (!p || !r)
        return 0;
    /* An opened resource has the allocation it was opened with. */
    if (r->km.OpenedAlloc)
        return r->km.hKMAllocation;
    /* Replace a residency-only placeholder with a real export. */
    if (!r->km.hKMAllocation || r->km.ResidencyOnlyAlloc) {
        if (triton12RegisterSharedBlob(p, r, FALSE, NULL))
            r->km.ResidencyOnlyAlloc = FALSE;
    }
    /* A placeholder that survived the export retry names no memory: report
     * no allocation, so a swapchain create fails cleanly instead of
     * presenting it. */
    if (r->km.ResidencyOnlyAlloc)
        return 0;
    TR_LOG_HOT("12.CheckResourceAllocationHandle: r=%p -> 0x%x", (void *)r,
           r->km.hKMAllocation);
    return r->km.hKMAllocation;
}

UINT APIENTRY
t12GetPresentPrivateDriverDataSize(D3D12DDI_HDEVICE hDevice,
                                   const D3D12DDIARG_PRESENT_0001 *pArgs)
{
    /* No per-present private driver data; the KMD present path reads
     * everything it needs from the allocation. */
    (void)hDevice; (void)pArgs;
    return 0;
}

/* ---------- list-table pfnPresent ---------- */

/* A frame which cannot be queued behind a gate is not shown: the present
 * names no allocation, as a residency placeholder's does.  The gate fails
 * only when the host or the kernel device is gone, so the device is lost
 * and the runtime told. */
static void
t12PresentUngated(PTRITON12_QUEUE q, D3D12DDI_PRESENT_0003 *pOut,
                  const char *what)
{
    PTRITON12_DEVICE p = q->core.pDev;
    pOut->hSrcAllocation = 0;
    pOut->hDstAllocation = 0;
    npt_log("present: no gate for the %s; the device is lost", what);
    if (!p)
        return;
    npt_device_set_lost(p->km.pNptDevice);
    triton12ReportLost(p);
}

/* Fill src's companion from its frame.  A single-sample source is copied
 * under implicit promotion (see t12PresentCompanionCopy).  A multisampled
 * source is resolved: the companion is always single-sample, and the
 * resolve states are not promotable, so both resources are transitioned
 * explicitly and returned to PRESENT (COMMON), where the copy path also
 * leaves the source. */
static void
t12RecordCompanionFill(ID3D12GraphicsCommandList10 *list,
                       PTRITON12_RESOURCE src)
{
    if (src->core.Desc.SampleDesc.Count <= 1) {
        ID3D12GraphicsCommandList10_CopyResource(list, src->km.pCompanion,
                                               src->core.pResource);
        return;
    }
    D3D12_RESOURCE_BARRIER b[2];
    memset(b, 0, sizeof(b));
    b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b[0].Transition.pResource = src->core.pResource;
    b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
    b[1] = b[0];
    b[1].Transition.pResource = src->km.pCompanion;
    b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_RESOLVE_DEST;
    ID3D12GraphicsCommandList10_ResourceBarrier(list, 2, b);
    ID3D12GraphicsCommandList10_ResolveSubresource(
        list, src->km.pCompanion, 0, src->core.pResource, 0,
        (DXGI_FORMAT)src->core.Desc.Format);
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_RESOLVE_DEST;
    b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    ID3D12GraphicsCommandList10_ResourceBarrier(list, 2, b);
}

/* How long a present waits for a companion copy's allocator. */
#define TRITON12_COPY_WAIT_MS 5000

/* ---------- companion present copy ----------
 *
 * Companion-backed back buffers (tritonResourceKm12.c) render into a NATIVE
 * host texture; the KM allocation the runtime's kernel present names is the
 * shared linear companion.  Copy the finished frame into it here, on the
 * presenting queue, BEFORE the present's GPU-done gate -- the drain-fence
 * arm for a flip, the queue gate for a blt -- whose signal is then queued
 * behind this copy, so the waits and KMD packet gates that key on it stay
 * GPU-true for the copy too: the compositor must never sample a mid-copy
 * companion.
 *
 * A flip present cannot use the DDI's own AddedGpuWork/hCommandList
 * mechanism for this: the runtime executes that list only after
 * pfnPresent returns, which is after the arm -- the copy would land
 * outside the gate.  A blt present does use it (t12Present); its kernel
 * packet is ordered by the queue gate the list's ExecuteCommandLists
 * submits instead.
 *
 * The copy relies on implicit state promotion with no barriers: the source
 * sits in PRESENT (== COMMON), is promoted to COPY_SOURCE and decays back
 * after the copy; the companion is promoted to COPY_DEST by its first copy
 * and stays there.  The host accepts exactly this shape (native
 * optimally-tiled source, substituted linear dest, no barriers).
 *
 * Failure policy: a failure to make or reset the list skips the copy for
 * this frame -- the compositor shows the previous frame's companion
 * contents, which beats tearing down the present.  A rig build failure
 * latches CopyRigDead. */
static void
t12PresentCompanionCopy(PTRITON12_QUEUE q, PTRITON12_RESOURCE src,
                        D3D12DDI_PRESENT_0003 *pOut)
{
    PTRITON12_DEVICE p = q->core.pDev;
    UINT i;
    if (q->km.CopyRigDead || !p || !p->core.pDev)
        return;

    /* An allocator whose list the GPU has finished: the drain value
     * stamped at its last use has completed (the fence's completed value is
     * read from shared memory, no call to the host).  One still in flight
     * cannot be reset -- that would pull the commands out from under the
     * GPU.  A present which returns with its copy in flight is the normal
     * case, so while there is room another is made.  Past
     * TRITON12_COPY_ALLOCS the present waits for the oldest copy: a queue
     * which runs that far ahead of a slow host (a long shader compile) is
     * paced, not lost.  The device's loss ends the wait early; a host which
     * has completed nothing for TRITON12_COPY_WAIT_MS skips the copy, as a
     * present does when it cannot make an allocator, rather than hold the
     * application's present forever. */
    UINT idx = TRITON12_COPY_ALLOCS;
    const UINT64 done = q->km.pDrainFence
                            ? ID3D12Fence_GetCompletedValue(q->km.pDrainFence) : 0;
    for (i = 0; i < q->km.CopyAllocCount; i++) {
        if (q->km.CopyAllocValue[i] <= done) {
            idx = i;
            break;
        }
    }
    if (idx == TRITON12_COPY_ALLOCS &&
        q->km.CopyAllocCount == TRITON12_COPY_ALLOCS) {
        UINT64 oldest = UINT64_MAX;
        for (i = 0; i < TRITON12_COPY_ALLOCS; i++) {
            if (q->km.CopyAllocValue[i] < oldest) {
                oldest = q->km.CopyAllocValue[i];
                idx = i;
            }
        }
        /* UINT64_MAX: copies which were never submitted, which nothing
         * completes. */
        if (oldest == UINT64_MAX || !q->km.pDrainFence) {
            TR_LOG("12.CompanionCopy: no allocator can complete; skipping copy");
            return;
        }
        ULONGLONG deadline = 0;
        for (UINT spins = 0;
             ID3D12Fence_GetCompletedValue(q->km.pDrainFence) < oldest; ++spins) {
            if (npt_device_lost(p->km.pNptDevice)) {
                t12PresentUngated(q, pOut, "companion copy");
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
                static LONG once;
                if (!InterlockedExchange(&once, 1))
                    npt_log("companion copy: the host completed no copy in "
                            "%u ms; the present goes without one",
                            (unsigned)TRITON12_COPY_WAIT_MS);
                return;
            }
            Sleep(1);
        }
    }
    if (idx == TRITON12_COPY_ALLOCS) {
        idx = q->km.CopyAllocCount;
        if (FAILED(ID3D12Device14_CreateCommandAllocator(
                p->core.pDev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                &IID_ID3D12CommandAllocator, (void **)&q->km.pCopyAlloc[idx])) ||
            !q->km.pCopyAlloc[idx]) {
            q->km.pCopyAlloc[idx] = NULL;
            TR_LOG("12.CompanionCopy: allocator create FAILED; skipping copy");
            return;
        }
        q->km.CopyAllocValue[idx] = 0;
        q->km.CopyAllocCount++;
    }

    if (!q->km.pCopyList) {
        if (SUCCEEDED(ID3D12Device14_CreateCommandList(
                p->core.pDev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                q->km.pCopyAlloc[idx], NULL, &IID_ID3D12GraphicsCommandList10,
                (void **)&q->km.pCopyList)) && q->km.pCopyList)
            ID3D12GraphicsCommandList10_Close(q->km.pCopyList);
        if (!q->km.pCopyList) {
            q->km.CopyRigDead = TRUE;
            TR_LOG("12.CompanionCopy: rig build FAILED; presents on this "
                   "queue will show stale companions");
            npt_log("companion-copy rig build FAILED (queue %p)", (void *)q);
            return;
        }
        TR_LOG("12.CompanionCopy: rig built");
    }

    if (FAILED(ID3D12CommandAllocator_Reset(q->km.pCopyAlloc[idx])) ||
        FAILED(ID3D12GraphicsCommandList10_Reset(q->km.pCopyList,
                                               q->km.pCopyAlloc[idx], NULL))) {
        TR_LOG("12.CompanionCopy: list reset FAILED; skipping copy");
        npt_log("companion-copy list reset FAILED");
        return;
    }
    t12RecordCompanionFill(q->km.pCopyList, src);
    if (FAILED(ID3D12GraphicsCommandList10_Close(q->km.pCopyList)))
        return;
    ID3D12CommandList *lists[1] = { (ID3D12CommandList *)q->km.pCopyList };
    if (q->km.HasHwQueue) {
        /* A batch of the hardware queue: behind the application's waits,
         * and stamped with the drain value it ends with. */
        const UINT64 start = triton12HwQueueBatchBegin(q);
        ID3D12CommandQueue_ExecuteCommandLists(q->core.pQueue, 1, lists);
        /* The copy writes the companion, which is what the surface's
         * allocation names. */
        const D3DKMT_HANDLE written = src->km.hKMAllocation;
        const UINT64 v = triton12HwQueueBatchEnd(q, start, &written, written ? 1 : 0);
        /* No value: the batch could not be submitted, which lost the
         * device; the allocator is then never reused, and the frame, which
         * nothing gates, is not shown. */
        q->km.CopyAllocValue[idx] = v ? v : UINT64_MAX;
        if (!v) {
            pOut->hSrcAllocation = 0;
            pOut->hDstAllocation = 0;
        }
        return;
    }
    ID3D12CommandQueue_ExecuteCommandLists(q->core.pQueue, 1, lists);
    /* Stamp the allocator with its own drain value so the reuse gate above
     * has something to key on.  This signal also floors the present arm's
     * value: the arm increments past it, keeping values monotonic. */
    q->km.CopyAllocValue[idx] = UINT64_MAX;
    if (q->km.pDrainFence) {
        UINT64 v;
        if (SUCCEEDED(t12DrainSignal(q, &v)))
            q->km.CopyAllocValue[idx] = v;
    }
}

/* The present, with the handles in the _0003 out struct; the entry point of
 * the table is t12Present0051 below. */
static VOID
t12Present(D3D12DDI_HCOMMANDLIST hList, D3D12DDI_HCOMMANDQUEUE hQueue,
           const D3D12DDIARG_PRESENT_0001 *pArgs, D3D12DDI_PRESENT_0003 *pOut)
{
    PTRITON12_QUEUE q = (PTRITON12_QUEUE)hQueue.pDrvPrivate;
    PTRITON12_LIST l = (PTRITON12_LIST)hList.pDrvPrivate;
    if (!pOut)
        return;
    memset(pOut, 0, sizeof(*pOut));
    if (!pArgs || !q || triton12ReportLost(q->core.pDev))
        return;

    PTRITON12_RESOURCE src = NULL;
    if (pArgs->SurfacesToPresent && pArgs->phSurfacesToPresent)
        src = (PTRITON12_RESOURCE)
            pArgs->phSurfacesToPresent[0].hSurface.pDrvPrivate;
    PTRITON12_RESOURCE dst =
        (PTRITON12_RESOURCE)pArgs->hDstResource.pDrvPrivate;

    /* A source still holding its residency-only placeholder names no memory
     * for the kernel present to copy from.  D3D9On12 presents plain textures
     * (no RENDER_TARGET flag, e.g. its A2R10G10B10 back buffer), which the
     * create path gives no companion; build one here, once.  The companion
     * takes the same shape rule as the create path's -- one plane -- and is
     * single-sample: a multisampled source (a D3D9 MSAA back buffer) is
     * resolved into it, so its format must support the resolve.  A
     * ROW_MAJOR source is left alone: CopyResource needs
     * both resources the same size, which a linear source and an opaque
     * companion need not be.  A shape the rule rejects, or a create the
     * host refuses, is latched so it costs one attempt rather than a host
     * create per frame; any other failure (host memory, the blob export)
     * is retried at the next present. */
    if (src && src->core.pResource && !src->km.pCompanion && !src->km.CompanionFailed &&
        q->core.pDev && (src->km.ResidencyOnlyAlloc || !src->km.hKMAllocation)) {
        D3D12_RESOURCE_DESC desc;
        ID3D12Resource_GetDesc(src->core.pResource, &desc);
        HRESULT hr = E_INVALIDARG;
        BOOL resolvable = desc.SampleDesc.Count <= 1;
        if (!resolvable) {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT fs;
            memset(&fs, 0, sizeof(fs));
            fs.Format = desc.Format;
            resolvable = SUCCEEDED(ID3D12Device14_CheckFeatureSupport(
                             q->core.pDev->core.pDev, D3D12_FEATURE_FORMAT_SUPPORT, &fs,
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
            hr = triton12CreateCompanion(q->core.pDev, src, &props, &desc);
        }
        if (SUCCEEDED(hr)) {
            src->km.ResidencyOnlyAlloc = FALSE;
        } else if (hr == E_INVALIDARG || hr == E_NOTIMPL) {
            src->km.CompanionFailed = TRUE;
            npt_log("present: no companion for source %llux%u fmt=%d "
                    "dim=%d mips=%u array=%u samples=%u layout=%d; it "
                    "presents nothing", (unsigned long long)desc.Width,
                    desc.Height, (int)desc.Format, (int)desc.Dimension,
                    (unsigned)desc.MipLevels, (unsigned)desc.DepthOrArraySize,
                    (unsigned)desc.SampleDesc.Count, (int)desc.Layout);
        }
    }

    /* A residency placeholder names no memory, and the kernel driver refuses
     * to present it: such a surface presents nothing, as before it had one. */
    pOut->hSrcAllocation =
        src && !src->km.ResidencyOnlyAlloc ? src->km.hKMAllocation : 0;
    pOut->hDstAllocation =
        dst && !dst->km.ResidencyOnlyAlloc ? dst->km.hKMAllocation : 0;
    pOut->hContext       = q->km.hKMContext;
    pOut->AddedGpuWork   = FALSE;
    pOut->BackBufferMultiplicity = 1;

    static LONG s_presentN;
    LONG n = InterlockedIncrement(&s_presentN);

    /* Companion-backed back buffer: copy the rendered native frame into
     * the shared companion the KM allocation names, before the arm below
     * so the GPU-done gate covers the copy.  A blt present instead records
     * the copy at the end of the open list the runtime executes ahead of
     * the kernel present: a downlevel presenter (D3D9On12, D3D11On12)
     * records the frame's last writes there, so a copy issued now would
     * read the previous frame.  The kernel driver claims DirectFlip and
     * independent flip, so the flip copy below is a live path.  A flip
     * whose open list carries the frame's writes (a D3D11On12 swapchain
     * records its clear, update and draw there) would show the previous
     * frame. */
    const BOOL blt = pArgs->Flags.Blt ? TRUE : FALSE;
    if (src && src->km.pCompanion && src->core.pResource) {
        if (blt && l && l->pList && !l->AwaitingReset) {
            t12RecordCompanionFill(l->pList, src);
            t12ListWrote(l, &src->core, TRUE);
            pOut->AddedGpuWork = TRUE;
        } else if (q->core.pQueue) {
            t12PresentCompanionCopy(q, src, pOut);
            /* A blt present's copy went to the host queue directly.  On a
             * hardware queue it went as a batch, which is a submission with
             * its own gate, and the kernel present is queued behind that.
             * Without one the gate ExecuteCommandLists would have submitted
             * behind it is submitted here. */
            if (blt && !q->km.HasHwQueue &&
                !triton12QueueGate(q, &pOut->hSrcAllocation,
                                   pOut->hSrcAllocation ? 1 : 0))
                t12PresentUngated(q, pOut, "blt copy");
        }
    }

    /* The runtime submits the kernel present on the queue's kernel context
     * (pOut->hContext) when this returns.
     *
     * A blt present needs nothing more here: the frame's last writes sit in
     * the open list the runtime executes between this DDI and the kernel
     * present, and that ExecuteCommandLists submits a gate behind which
     * the present is queued.
     *
     * A flip present gets a gate of its own, so that the scheduler
     * holds the flip, and the frame-ready signal DWM acts on for a
     * composited window, until the GPU has finished what this queue was
     * given.  This thread does not wait for it, here or anywhere else in a
     * present; the one wait in a present is for a companion copy's
     * allocator, and it is bounded (t12PresentCompanionCopy). */
    if (!blt && q->core.pQueue && q->km.pDrainFence) {
        /* The flip shows the source: the gate names it, whichever
         * submission wrote it last. */
        if (!triton12QueueGate(q, &pOut->hSrcAllocation,
                               pOut->hSrcAllocation ? 1 : 0))
            t12PresentUngated(q, pOut, "flip");
    }
    if (n <= 8 || (n & 255) == 0)
        TR_LOG("12.Present #%ld: src=0x%x dst=0x%x ctx=%p surfaces=%u "
               "flipInterval=%d", (long)n,
               src ? src->km.hKMAllocation : 0, dst ? dst->km.hKMAllocation : 0,
               q->km.hKMContext, pArgs->SurfacesToPresent,
               (int)pArgs->FlipInterval);
}

/* _0051 drops hSrc/hDst/hContext from the out struct: the allocations go
 * to slot 0 of the broadcast arrays and the context to the optional
 * contexts struct, with the queue's hardware queue when it has one. */
VOID APIENTRY
t12Present0051(D3D12DDI_HCOMMANDLIST hList, D3D12DDI_HCOMMANDQUEUE hQueue,
               const D3D12DDIARG_PRESENT_0001 *pArgs, D3D12DDI_PRESENT_0051 *pOut,
               D3D12DDI_PRESENT_CONTEXTS_0051 *pContexts,
               D3D12DDI_PRESENT_HWQUEUES_0051 *pHwQueues)
{
    D3D12DDI_PRESENT_0003 legacy;
    if (!pOut)
        return;
    memset(pOut, 0, sizeof(*pOut));
    if (pContexts)
        memset(pContexts, 0, sizeof(*pContexts));
    if (pHwQueues)
        memset(pHwQueues, 0, sizeof(*pHwQueues));
    memset(&legacy, 0, sizeof(legacy));
    t12Present(hList, hQueue, pArgs, &legacy);
    pOut->BroadcastSrcAllocation[0] = legacy.hSrcAllocation;
    pOut->BroadcastDstAllocation[0] = legacy.hDstAllocation;
    pOut->AddedGpuWork          = legacy.AddedGpuWork;
    pOut->BackBufferMultiplicity = legacy.BackBufferMultiplicity;
    if (pContexts) {
        pContexts->hContext = legacy.hContext;
        pContexts->BroadcastContextCount = 0;
    }
    PTRITON12_QUEUE q = (PTRITON12_QUEUE)hQueue.pDrvPrivate;
    if (pHwQueues && q && q->km.HasHwQueue) {
        /* The count is of all queues, this one included (the context
         * count above is of the others). */
        pHwQueues->hHwQueues[0] = (HANDLE)q->km.HwQueue.hw.d3d;
        pHwQueues->BroadcastQueueCount = 1;
    }
}

