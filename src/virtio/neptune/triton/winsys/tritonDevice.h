/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The D3D10/11 driver's device and resources whole: each core with what
 * working around the host keeps and with the kernel side.
 */

#ifndef TRITON_DEVICE_H
#define TRITON_DEVICE_H

#ifdef TRITON_LAYER_NO_WINSYS
#error "winsys headers are not for the translation and workaround layers"
#endif

#include "tritonWa.h"

#include <d3dkmthk.h>

#include "tritonKm.h"

#ifdef __cplusplus
extern "C" {
#endif

struct triton_host_caps11;

typedef struct TRITON_ADAPTER {
    D3D10DDI_HRTADAPTER          hRTAdapter;
    /* A copy: OpenAdapter's argument block is only an input. */
    D3DDDI_ADAPTERCALLBACKS      AdapterCallbacks;
    const D3DDDI_ADAPTERCALLBACKS *pAdapterCallbacks;
    /* Host feature snapshot (tritonHostCaps.h), taken on the first
     * GetCaps; every host-backed cap answer translates out of it. */
    INIT_ONCE                    HostCapsOnce;
    struct triton_host_caps11   *pHostCaps11;
    /* The device (+ immediate context) the snapshot stood up.  No device
     * adopts it, but it keeps the process's own transport up until
     * CloseAdapter, which a later adapter's snapshot reuses: releasing it
     * at once made each D3D11 device creation ~65 ms slower (D3DMetal). */
    ID3D11Device                *pCapsDev;
    ID3D11DeviceContext         *pCapsCtx;
} TRITON_ADAPTER, *PTRITON_ADAPTER;

/* The kernel side: the runtime's kernel device, the transport on it and
 * presentation. */
typedef struct TRITON_KMD_DEVICE {
    PTRITON_ADAPTER                 pAdapter;
    D3DDDI_DEVICECALLBACKS          KTCallbacks;
    /* A reference to the transport pDev runs on, dropped at DestroyDevice
     * (npt_device_unref_runtime_destroyed): wrappers which outlive this
     * runtime device must not reach it afterwards. */
    struct npt_device              *pNptDevice;

    /* Kernel context for present submission, created with the device
     * (tritonPresentCreateKernelContext). pfnPresentCb (recorded from
     * DXGIBaseDDI.pDXGIBaseCallbacks) consumes it to reach the KMD's
     * DxgkDdiPresent / DxgkDdiSetVidPnSourceAddress. NULL when the create
     * failed: present is then unavailable but rendering still works. */
    HANDLE                                           hKMContext;
    PFNDDXGIDDI_PRESENTCB                            pfnPresentCb;

    /* Escapes, runtime virtio context and residency requests on the
     * runtime's kernel device (tritonKm.h); its lock is kmCtxLock. */
    TRITON_KM                                        Km;

    /* Present GPU-done fence: gates the flip on the producing context's
     * actual GPU completion.  The presentable blob and the host's render
     * target alias the same shmem across a process boundary, and Metal has
     * no implicit cross-device sync, so without an explicit fence the
     * KMD/DWM scans out a half-rendered backbuffer.  Lazily created on
     * first present; *Disabled if the host cannot create it, in which case
     * present falls back to a bare Flush. */
    ID3D11Fence                    *pPresentFence;
    UINT64                          presentFenceValue;
    /* Size of the flip chain's rotation set, recorded by
     * pfnRotateResourceIdentities; 0 until the first rotation.  Feeds the
     * run-ahead depth (see TRITON_PRESENT_MAX_AHEAD).  Plain UINT store:
     * advisory, single-writer per swapchain, torn reads impossible. */
    UINT                            lastFlipChainLength;
    /* Last pacing depth reported to TR_LOG, so the depth line is emitted
     * only when it changes. */
    UINT                            lastPaceDepthLogged;
    BOOL                            presentFenceReady;
    BOOL                            presentFenceDisabled;
    /* The present context refused to wait for the transport's kernel fence:
     * presents wait for their frame themselves (tritonPresentFlushAndGate). */
    BOOL                            presentSyncDisabled;
    /* Reusable auto-reset events for the GPU-done waits, guarded by
     * presentLock.  Each concurrent present waiter takes its own event: a
     * shared auto-reset event releases only one waiter per signal, so one
     * present thread would consume another's completion and strand it until
     * the timeout. */
#define TRITON_PRESENT_EVENT_POOL 8
    HANDLE                          presentEventPool[TRITON_PRESENT_EVENT_POOL];
    UINT                            presentEventPoolCount;
    BOOL                            presentEventPoolArmed[TRITON_PRESENT_EVENT_POOL];
    /* Stretch/convert blit rig for the DXGI Blt DDI (triton_blt_stretch):
     * a plain CopySubresourceRegion cannot stretch and the host silently
     * copies ZEROS across formats, so Convert/Stretch blts draw a
     * fullscreen triangle instead.  Lazily created under presentLock;
     * released by DestroyDevice.  blitInitFailed latches a failed init so
     * it is attempted once, falling back to the clamped copy. */
    ID3D11VertexShader             *pBlitVS;
    ID3D11PixelShader              *pBlitPS;
    ID3D11SamplerState             *pBlitSampler;
    ID3D11Buffer                   *pBlitCB;
    BOOL                            blitInitFailed;
    /* Serialises the present-fence protocol and every use of the shared
     * internal immediate context (lazy fence init/teardown, the fence-value
     * increment, Signal/Flush, SetEventOnCompletion, the event pool): DWM
     * composites several flip swapchains through one device, so the DXGI
     * present DDI runs concurrently on multiple present threads, and the
     * internal npt immediate context has no locking of its own.  The long
     * GPU-done wait runs outside this lock so concurrent presents overlap
     * their waits. */
    CRITICAL_SECTION                presentLock;
    /* Serialises pfnPresentCb and every other call on the device's kernel
     * contexts.
     * MSDN ("Changes from Direct3D 10"): only a single thread may work
     * against an HCONTEXT at a time, and when multiple threads call
     * pfnPresentCb with the same HCONTEXT "the driver must synchronize the
     * calls to the callback functions".  Separate from presentLock so a
     * kernel present blocked in dxgkrnl doesn't stall other presents' fence
     * signalling; never held together with presentLock. */
    CRITICAL_SECTION                kmCtxLock;
    /* TRUE once both critical sections above are initialised. */
    BOOL                            presentLockInit;
    /* DXGI DDI calls currently driving the present path (pfnPresent,
     * pfnPresent1, pfnBlt, pfnBlt1).  Such a call drops presentLock for the
     * GPU wait and then re-takes it, and drives pfnPresentCb under kmCtxLock,
     * so DestroyDevice must wait for this to reach zero before touching
     * anything it uses. */
    volatile LONG                   presentInFlight;
} TRITON_KMD_DEVICE;

typedef struct TRITON_DEVICE {
    TRITON_DEVICE_CORE              core;
    TRITON_WA_DEVICE                wa;
    TRITON_KMD_DEVICE               km;
} TRITON_DEVICE, *PTRITON_DEVICE;

/* Present GPU-done gate timing.  DestroyDevice's drain must outlast the gate's
 * own worst case, so both are derived from these.
 *
 * The deadline distinguishes "GPU is slow" from "device is gone"; only the
 * second justifies scanning out an unfinished frame.  A cold host shader
 * compile can legitimately outlast one budget, so it may be extended while the
 * device still reports healthy, bounded so a real hang still surfaces.  The
 * grace period is granted to one fresh registration once the extensions run
 * out with the fence still short: long enough to catch a merely late
 * completion, short enough not to add a second visible stall. */
#define TRITON_PRESENT_DEADLINE_MS    1000
/* Bounded run-ahead for presents which are queued behind their frame
 * (tritonPresentFlushAndGate): present N sleeps until frame N-depth is
 * complete on the GPU.  Nothing else paces such an app (sync-interval-0
 * presents are taken in any number, and the render stream travels the
 * shared-memory ring, invisible to dxgkrnl/DXGI accounting); unpaced it runs
 * seconds ahead of GPU execution -- a synchronous call then waits for all
 * of it, and the frame on screen is seconds old.  The depth is
 * min(lastFlipChainLength, TRITON_PRESENT_MAX_AHEAD):
 * pfnRotateResourceIdentities' Resources count is the runtime's rotation
 * set for the flip chain -- all rotated back buffers, one extra in windowed
 * flip-sequential, doubled for stereo -- so it is always >= the app's
 * BufferCount and the min() can only tighten the bound when the chain
 * itself is shallower than the cap.  The cap matches DXGI's default
 * MaximumFrameLatency (which has no DDI channel): deep enough for full
 * CPU/GPU overlap, shallow enough that queued flips retire within a couple
 * of frames.  Mirrors npt_swapchain.c's latency ring
 * (cap = min(max_frame_latency, NPT_SC_PRESENT_LATENCY)). */
#define TRITON_PRESENT_MAX_AHEAD      3
#define TRITON_PRESENT_MAX_EXTENSIONS 4
#define TRITON_PRESENT_GRACE_MS       100

/* Bound on how long the gate can hold one present, plus a margin for the
 * pfnPresentCb that follows it. */
#define TRITON_PRESENT_DRAIN_MS \
    (TRITON_PRESENT_DEADLINE_MS * (TRITON_PRESENT_MAX_EXTENSIONS + 1) + \
     TRITON_PRESENT_GRACE_MS + 1000)

/* The transport lost its host (its worker died): the runtime removes the
 * device, so the application sees DEVICE_REMOVED instead of waiting out
 * timeouts against a device which is gone.  TRUE when it was lost. */
static inline BOOL tritonReportLost(PTRITON_DEVICE pD)
{
    if (!npt_device_lost(pD->km.pNptDevice))
        return FALSE;
    tritonSetError(&pD->core, D3DDDIERR_DEVICEREMOVED);
    return TRUE;
}

/* TRITON_RESOURCE: the kernel side. */
typedef struct TRITON_RESOURCE_KM {
    /* TRUE when this resource is a display primary (BIND_PRESENT with
     * pPrimaryDesc): its host texture is a linear dmabuf export and its
     * KM allocation is a flippable scanout primary the KMD scans out
     * via SET_SCANOUT_BLOB. */
    BOOL                   IsPresentable;

    /* KM allocation backing this resource's virtio-gpu blob (shared
     * textures and primaries; 0 otherwise).  Owned by the creator;
     * consumers leave it 0 and release their opened allocation by
     * resource (IsOpened). */
    D3DKMT_HANDLE          hKMAllocation;
    /* An allocation was minted on this resource's runtime handle
     * (ALLOCATE.hResource, tritonRegisterSharedBlob).  Not rotated with
     * hKMAllocation: the runtime keeps an allocation with the resource it
     * was minted on, and DestroyResource frees it by that resource, so it
     * is this flag, not whichever allocation rotation left here, which says
     * whether there is one to free. */
    BOOL                   AllocMinted;

    /* TRUE when the resource is shared (creator) or opened (consumer). */
    BOOL                   IsShared;

    /* TRUE for a resource made by OpenResource: DestroyResource releases
     * the runtime resource's opened allocations by hRTResource. */
    BOOL                   IsOpened;

    /* Single-sample, single-mip, single-slice shared texture a back buffer of
     * any other shape presents through (the host exports only that shape);
     * hKMAllocation then names its blob.  NULL otherwise. */
    ID3D11Resource        *pPresentCompanion;
} TRITON_RESOURCE_KM;

typedef struct TRITON_RESOURCE {
    TRITON_RESOURCE_CORE         core;
    TRITON_RESOURCE_KM           km;
} TRITON_RESOURCE, *PTRITON_RESOURCE;

/* Fill r's present companion, if any (tritonResourceKm.c). */
void tritonResourceSyncPresentCompanion(TRITON_DEVICE_CORE *pD, PTRITON_RESOURCE r);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TRITON_DEVICE_H */
