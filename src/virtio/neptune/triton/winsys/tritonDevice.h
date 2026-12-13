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
#include "tritonAdapterInfo.h"

#ifdef __cplusplus
extern "C" {
#endif

struct triton_host_caps11;

typedef struct TRITON_ADAPTER {
    D3D10DDI_HRTADAPTER          hRTAdapter;
    /* A copy: OpenAdapter's argument block is only an input. */
    D3DDDI_ADAPTERCALLBACKS      AdapterCallbacks;
    const D3DDDI_ADAPTERCALLBACKS *pAdapterCallbacks;
    /* What the host is: read when the adapter is opened. */
    struct triton_adapter_info   Info;
    /* Host feature snapshot (tritonHostCaps.h), taken on the first
     * GetCaps; every host-backed cap answer translates out of it. */
    INIT_ONCE                    HostCapsOnce;
    struct triton_host_caps11   *pHostCaps11;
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
     * DxgkDdiPresent / DxgkDdiSetVidPnSourceAddress.  Made with the device,
     * which is not created without it. */
    HANDLE                                           hKMContext;
    /* A context that runs nothing of its own: the runtime's waits for the
     * device -- a fence's Wait is a sync token (tritonAcquireResource) --
     * are put on it as well, and the raise which lets the GPU run what the
     * device records after one waits for a signal there
     * (npt_device_set_order_context).  Apart from hKMContext, whose frame
     * gates would hold that signal behind the GPU.  Its kernel calls take
     * kmCtxLock too. */
    HANDLE                                           hKMOrderContext;
    PFNDDXGIDDI_PRESENTCB                            pfnPresentCb;

    /* Escapes, runtime virtio context and residency requests on the
     * runtime's kernel device (tritonKm.h); its lock is kmCtxLock. */
    TRITON_KM                                        Km;

    /* Present GPU-done fence: gates the flip on the producing context's
     * actual GPU completion.  The presentable blob and the host's render
     * target alias the same shmem across a process boundary, and Metal has
     * no implicit cross-device sync, so without an explicit fence the
     * KMD/DWM scans out a half-rendered backbuffer.  Made with the device,
     * which is not created without it: there is no present without the
     * gate (tritonPresentSync).  A Flush gates the kernel context on it
     * the same way (tritonSubmitGate). */
    ID3D11Fence                    *pPresentFence;
    UINT64                          presentFenceValue;
    /* The fence the device's GPU work waits on behind the runtime's waits
     * (npt_d3d11_order_init); NULL on a host which cannot raise it. */
    ID3D11Fence                    *pOrderFence;
    /* The stream's position (npt_d3d11_context_position) when the last
     * flush ordered the kernel context behind it: a flush the runtime
     * asks for only if there are commands is not made while the stream
     * has not moved from it. */
    UINT                            flushedPosition;
    /* The host back end's blit, where it has one (ID3D11NeptuneExtContext,
     * asked for once when the device is made); NULL: the driver draws its
     * blits itself. */
    void                           *pBltExt;
    /* Serialises the present fence's values and every use of the shared
     * internal immediate context from the present path (the fence-value
     * increment, Signal, Flush and the gate's submission, which go out in
     * the order of the values; the blit objects): DWM composites several
     * flip swapchains through one device, so the DXGI present DDI runs
     * concurrently on multiple present threads, and the internal npt
     * immediate context has no locking of its own.  Nothing waits for the
     * GPU or the host under it. */
    CRITICAL_SECTION                presentLock;
    /* Serialises pfnPresentCb and every other call on the device's kernel
     * contexts.
     * MSDN ("Changes from Direct3D 10"): only a single thread may work
     * against an HCONTEXT at a time, and when multiple threads call
     * pfnPresentCb with the same HCONTEXT "the driver must synchronize the
     * calls to the callback functions".  Separate from presentLock so a
     * kernel present blocked in dxgkrnl doesn't stall other presents' fence
     * signalling, except a gate or flush which takes an order point: that
     * takes kmCtxLock inside presentLock (presentLock, then the ring order's
     * raise_mutex, the renderer's order_cs, kmCtxLock;
     * npt_vgw32_order_point) and can wait behind a kernel present.  It is
     * the innermost lock: nothing is taken, and no driver code runs, under
     * it, so the wait cannot go the other way round. */
    CRITICAL_SECTION                kmCtxLock;
    /* TRUE once both critical sections above are initialised. */
    BOOL                            presentLockInit;
    /* DXGI DDI calls inside the present path (Present, Present1, Blt, Blt1,
     * SetDisplayMode, ResolveSharedResource).  They take presentLock and
     * kmCtxLock and may block in pfnPresentCb, so DestroyDevice waits for
     * this to reach zero before tearing either down. */
    volatile LONG                   presentInFlight;
} TRITON_KMD_DEVICE;

typedef struct TRITON_DEVICE {
    TRITON_DEVICE_CORE              core;
    TRITON_WA_DEVICE                wa;
    TRITON_KMD_DEVICE               km;
} TRITON_DEVICE, *PTRITON_DEVICE;
/* The translation and workaround layers reach the core through the
 * runtime's handle (pDrvPrivate), which points at the whole object. */
_Static_assert(offsetof(TRITON_DEVICE, core) == 0, "core first");

/* How often DestroyDevice reports the DXGI DDI calls it waits for, and how
 * long it waits for them once the device is lost: the host's gates are
 * retired then, so a call still inside after that is a counter which is
 * unbalanced. */
#define TRITON_PRESENT_DRAIN_MS 2000
/* How long DestroyDevice waits for them while the device is not lost: long
 * enough for a frame the GPU is slow to finish (a long shader compile on
 * the host), short of an application which never exits. */
#define TRITON_PRESENT_WEDGE_MS 60000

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
     * via SET_SCANOUT_BLOB.  It describes the storage, so identity
     * rotation moves it with hKMAllocation. */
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
    /* The companion was copied to since the last flush named it
     * (tritonSubmitFlush). */
    BOOL                   CompanionWritten;
} TRITON_RESOURCE_KM;

typedef struct TRITON_RESOURCE {
    TRITON_RESOURCE_CORE         core;
    TRITON_RESOURCE_KM           km;
} TRITON_RESOURCE, *PTRITON_RESOURCE;
_Static_assert(offsetof(TRITON_RESOURCE, core) == 0, "core first");

/* Fill r's present companion, if any (tritonResourceKm.c). */
void tritonResourceSyncPresentCompanion(TRITON_DEVICE_CORE *pD, PTRITON_RESOURCE r);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TRITON_DEVICE_H */
