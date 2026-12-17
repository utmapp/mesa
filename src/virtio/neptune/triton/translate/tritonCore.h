/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The D3D10/11 driver's objects as translating a DDI call sees them: the
 * device's core and the cores of its objects, which the runtime's handles
 * point at.  Nothing here is of the kernel side.
 */

#ifndef TRITON_CORE_H
#define TRITON_CORE_H

/* The triton .c files use C-style COM method invocations (e.g.
 * ID3D11Device1_Release(p)); the COBJMACROS define switches d3d*.h
 * into emitting those wrapper macros. */
#define COBJMACROS

#include <stdbool.h>
#include <windows.h>
/* The DDI headers declare signatures which return NTSTATUS; winternl.h
 * is the standard user-mode source for that typedef. */
#include <winternl.h>

/* Suppress d3d10effect.h: Triton doesn't use the D3D10 effects runtime,
 * and the SDK header pulls in slot-count macros lazily in a way that
 * breaks under our include order. */
#define __D3D10EFFECT_H__

#include <d3d10umddi.h>
#include <d3d11_3.h>
#include <d3d11_4.h>
/* DXGI DDI types; must follow d3d10umddi.h. */
#include <dxgiddi.h>

#ifdef __cplusplus
extern "C" {
#endif

struct TRITON_SHADER;
struct TRITON_ELEMENTLAYOUT;

/* The device, in the three parts its users are in.  The runtime's handle
 * points at the whole, which begins with the core.
 *
 * The core: what translating a DDI call into a D3D11 call needs. */
/* As many primaries as one submission names. */
#define TRITON_WRITTEN_MAX       16
#define TRITON_BOUND_OUTPUT_MAX  16

typedef struct TRITON_DEVICE_CORE {
    D3D10DDI_HRTDEVICE              hRTDevice;
    UINT                            uIfVersion;

    /* The D3D11 device under the driver and its immediate context, at the
     * newest interfaces (D3D11.4), made by the winsys.  Every DDI generation is translated to them;
     * without them there is no device. */
    ID3D11Device5                  *pDev;
    ID3D11DeviceContext4           *pCtx;

    /* Currently-bound VS and element layout. Used to lazily create the
     * ID3D11InputLayout the first time both are known. Weak refs: the
     * owning TRITON_SHADER / TRITON_ELEMENTLAYOUT may be destroyed while
     * still referenced here; we clear from those destroy paths. */
    struct TRITON_SHADER           *pCurrentVS;
    struct TRITON_ELEMENTLAYOUT    *pCurrentLayout;
    /* Bound GS and DS, for a stream-output-only GS (tritonShader.c): its
     * host object is made from the DS's, else the VS's, bytecode, so a change
     * of either stage rebinds it; and the bound PS.  Weak refs, cleared from
     * the destroy path. */
    struct TRITON_SHADER           *pCurrentGS;
    struct TRITON_SHADER           *pCurrentDS;
    struct TRITON_SHADER           *pCurrentPS;
    /* Signature entries for input-layout resolution and stream-output
     * declarations (TRITON_SIG_SCRATCH of them, tritonSigScratch): too big
     * for the stack of an application thread, and the device is not
     * free-threaded, so one per device does.  Freed by the winsys with the
     * device. */
    struct TritonDxbcSig           *pSigScratch;
    /* Monotonic per-device shader-instance counter. Each shader gets a
     * unique cookie at create; the input-layout cache keys on it so a
     * freed VS bytecode pointer reused at the same heap address cannot
     * alias a layout built against the old VS's input signature. */
    UINT64                          nextShaderCookie;

    /* Runtime callback handle + table. The DDI is mostly VOID-returning;
     * to signal asynchronous failures we route through pfnSetErrorCb. */
    D3D10DDI_HRTCORELAYER                            hRTCoreLayer;
    const D3D11DDI_CORELAYER_DEVICECALLBACKS        *pUMCallbacks;
    /* The workaround state (tritonWa.h), for the code which is given the
     * core; NULL on a device of a winsys which keeps none, which then asks
     * for no workaround. */
    struct TRITON_WA_DEVICE        *pWa;
    /* The immediate context is not free-threaded, and presentation uses it
     * from threads of its own: a use of pCtx off the runtime's thread is
     * between these two (tritonContextLock).  NULL: the winsys uses the
     * context on the runtime's thread alone. */
    void (*pfnContextLock)(struct TRITON_DEVICE_CORE *pD);
    void (*pfnContextUnlock)(struct TRITON_DEVICE_CORE *pD);

    /* What a flush may have to tell the kernel it wrote (WrittenPrimaries):
     * the resources made to be presented which a call has written since the
     * last flush, and the ones bound for output, which a draw writes.
     * Which of them are primaries, and their allocations, is the flush's
     * business (tritonSubmitFlush).  A present's flush reads them on a
     * thread of its own, so they are used between pfnContextLock and
     * pfnContextUnlock; only resources made to be presented get that far. */
    struct TRITON_RESOURCE_CORE    *apWritten[TRITON_WRITTEN_MAX];
    UINT                            cWritten;
    struct TRITON_RESOURCE_CORE    *apBoundOutput[TRITON_BOUND_OUTPUT_MAX];
    UINT                            cBoundOutput;
    /* Flushes when apWritten is full. */
    void (*pfnFlushWritten)(struct TRITON_DEVICE_CORE *pD);

    /* The format the winsys creates a shared or presentable texture of a
     * DXGI format with, where it is not the format itself (a Neptune host
     * strips sRGB); NULL: the format itself.  The drawn blit makes its
     * views of such a texture in it (tritonBlt.c). */
    DXGI_FORMAT (*pfnSharedFormat)(DXGI_FORMAT Format);
    /* Stretch/convert blit rig for the DXGI Blt DDI (triton_blt_stretch):
     * a plain CopySubresourceRegion cannot stretch or convert, so
     * Convert/Stretch blts draw a fullscreen triangle instead.  Lazily
     * created under the context lock; released by the winsys with the
     * device.  blitInitFailed latches a failed init so it is attempted
     * once. */
    ID3D11VertexShader             *pBlitVS;
    ID3D11PixelShader              *pBlitPS;
    ID3D11SamplerState             *pBlitSampler;
    ID3D11Buffer                   *pBlitCB;
    BOOL                            blitInitFailed;
} TRITON_DEVICE_CORE;

/* Report hr to the runtime from a DDI which returns nothing
 * (pfnSetErrorCb), and log it with the name of the function which failed
 * (tritonError.c).  The macros pass their caller's name. */
void tritonSetErrorIn(TRITON_DEVICE_CORE *pD, HRESULT hr, const char *fn);
#define tritonSetError(pD, hr) tritonSetErrorIn((pD), (hr), __func__)

/* Create and Open DDIs may report only E_OUTOFMEMORY or
 * D3DDDIERR_DEVICEREMOVED; the runtime treats any other code as a driver bug
 * and removes the device.  E_OUTOFMEMORY is what the app's create then
 * returns.  The runtime does not call the matching Destroy after either. */
void tritonSetCreateErrorIn(TRITON_DEVICE_CORE *pD, HRESULT hr, const char *fn);
#define tritonSetCreateError(pD, hr) tritonSetCreateErrorIn((pD), (hr), __func__)

/* Map the DDI's D3DWDDM2_0DDI_CONTEXTTYPE_FLAG bit flag to the sequential
 * D3D11_CONTEXT_TYPE enum (they diverge at COPY/VIDEO). Defined in
 * tritonQuery.c; shared with the WDDM 2.0 Flush path in tritonView.c. */
/* Intrusive per-resource view list.  RotateResourceIdentities must
 * recreate every host view wrapping a rotated resource, so each view
 * links itself onto its owning resource at create and unlinks at
 * destroy. */
typedef enum TRITON_VIEW_KIND {
    TRITON_VIEW_RTV = 0,
    TRITON_VIEW_SRV,
    TRITON_VIEW_DSV,
    TRITON_VIEW_UAV,
} TRITON_VIEW_KIND;

typedef struct TRITON_VIEWLINK {
    struct TRITON_VIEWLINK  *pNext;
    struct TRITON_VIEWLINK **ppPrev;  /* NULL when not linked */
    TRITON_VIEW_KIND         kind;
} TRITON_VIEWLINK;

/* TRITON_RESOURCE: what translating a DDI call needs. */
typedef struct TRITON_RESOURCE_CORE {
    D3D10DDI_HRTRESOURCE   hRTResource;
    DXGI_FORMAT            Format;
    UINT                   Width;
    UINT                   Height;
    UINT                   Depth;
    UINT                   MipLevels;
    UINT                   ArraySize;
    UINT                   BindFlags;
    UINT                   MiscFlags;
    UINT                   MapFlags;     /* D3D10_DDI_CPU_ACCESS_* */
    UINT                   Usage;        /* D3D10_DDI_USAGE_* */
    DXGI_SAMPLE_DESC       SampleDesc;
    UINT                   ByteStride;

    ID3D11Resource        *pResource;

    /* Head of the intrusive list of live views wrapping this resource. */
    TRITON_VIEWLINK       *pViewList;
} TRITON_RESOURCE_CORE;

/* The immediate context's lock, for a use of pCtx off the runtime's
 * thread; nothing for a winsys which uses the context on no other thread
 * (pfnContextLock NULL). */
static inline void
tritonContextLock(TRITON_DEVICE_CORE *pD)
{
    if (pD->pfnContextLock)
        pD->pfnContextLock(pD);
}

static inline void
tritonContextUnlock(TRITON_DEVICE_CORE *pD)
{
    if (pD->pfnContextUnlock)
        pD->pfnContextUnlock(pD);
}

/* A call wrote r.  Only a resource made to be presented can be a primary;
 * nothing else is remembered. */
static inline void
tritonMarkWritten(TRITON_DEVICE_CORE *pD, TRITON_RESOURCE_CORE *r)
{
    if (!pD || !r || !(r->BindFlags & D3D10_DDI_BIND_PRESENT))
        return;
    tritonContextLock(pD);
    UINT i = 0;
    while (i < pD->cWritten && pD->apWritten[i] != r)
        ++i;
    if (i == pD->cWritten) {
        if (pD->cWritten == TRITON_WRITTEN_MAX && pD->pfnFlushWritten)
            pD->pfnFlushWritten(pD);
        if (pD->cWritten < TRITON_WRITTEN_MAX)
            pD->apWritten[pD->cWritten++] = r;
    }
    tritonContextUnlock(pD);
}

/* r is going away, or changes what it stands for. */
static inline void
tritonForgetWritten(TRITON_DEVICE_CORE *pD, const TRITON_RESOURCE_CORE *r)
{
    if (!(r->BindFlags & D3D10_DDI_BIND_PRESENT))
        return;
    tritonContextLock(pD);
    for (UINT i = 0; i < pD->cWritten; ++i)
        if (pD->apWritten[i] == r)
            pD->apWritten[i--] = pD->apWritten[--pD->cWritten];
    for (UINT i = 0; i < pD->cBoundOutput; ++i)
        if (pD->apBoundOutput[i] == r)
            pD->apBoundOutput[i--] = pD->apBoundOutput[--pD->cBoundOutput];
    tritonContextUnlock(pD);
}

/* Views keep the host desc they were created with, so recreating them after
 * a back-buffer rotation (tritonResourceRecreateViews, every flip-model
 * present) needs no GetDesc round trip to the host. */
typedef struct TRITON_RTVIEW {
    TRITON_RESOURCE_CORE *pResource;
    ID3D11RenderTargetView         *pRTV;
    TRITON_VIEWLINK                 link;
    D3D11_RENDER_TARGET_VIEW_DESC1  Desc1;
} TRITON_RTVIEW, *PTRITON_RTVIEW;

typedef struct TRITON_SRVIEW {
    TRITON_RESOURCE_CORE *pResource;
    ID3D11ShaderResourceView       *pSRV;
    TRITON_VIEWLINK                 link;
    D3D11_SHADER_RESOURCE_VIEW_DESC1 Desc1;
} TRITON_SRVIEW, *PTRITON_SRVIEW;

typedef struct TRITON_DSVIEW {
    TRITON_RESOURCE_CORE *pResource;
    ID3D11DepthStencilView         *pDSV;
    TRITON_VIEWLINK                 link;
    D3D11_DEPTH_STENCIL_VIEW_DESC   Desc;
} TRITON_DSVIEW, *PTRITON_DSVIEW;

typedef struct TRITON_UAVIEW {
    TRITON_RESOURCE_CORE *pResource;
    ID3D11UnorderedAccessView      *pUAV;
    TRITON_VIEWLINK                 link;
    D3D11_UNORDERED_ACCESS_VIEW_DESC1 Desc1;
} TRITON_UAVIEW, *PTRITON_UAVIEW;

/* For the generated entry points: the destination a call names. */
static inline void
tritonMarkWrittenResource(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource)
{
    tritonMarkWritten((TRITON_DEVICE_CORE *)hDevice.pDrvPrivate,
                      (TRITON_RESOURCE_CORE *)hResource.pDrvPrivate);
}

static inline void
tritonMarkWrittenRtv(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRENDERTARGETVIEW hView)
{
    const TRITON_RTVIEW *v = (const TRITON_RTVIEW *)hView.pDrvPrivate;
    tritonMarkWritten((TRITON_DEVICE_CORE *)hDevice.pDrvPrivate,
                      v ? v->pResource : NULL);
}

static inline void
tritonMarkWrittenSrv(D3D10DDI_HDEVICE hDevice, D3D10DDI_HSHADERRESOURCEVIEW hView)
{
    const TRITON_SRVIEW *v = (const TRITON_SRVIEW *)hView.pDrvPrivate;
    tritonMarkWritten((TRITON_DEVICE_CORE *)hDevice.pDrvPrivate,
                      v ? v->pResource : NULL);
}

static inline void
tritonMarkWrittenUav(D3D10DDI_HDEVICE hDevice, D3D11DDI_HUNORDEREDACCESSVIEW hView)
{
    const TRITON_UAVIEW *v = (const TRITON_UAVIEW *)hView.pDrvPrivate;
    tritonMarkWritten((TRITON_DEVICE_CORE *)hDevice.pDrvPrivate,
                      v ? v->pResource : NULL);
}

/* Compute shader UAVs: the dispatches after the bind write them. */
static inline void
tritonMarkWrittenUavs(D3D10DDI_HDEVICE hDevice,
                      const D3D11DDI_HUNORDEREDACCESSVIEW *phViews, UINT NumViews)
{
    for (UINT i = 0; phViews && i < NumViews; ++i)
        tritonMarkWrittenUav(hDevice, phViews[i]);
}

typedef struct TRITON_BLENDSTATE {
    ID3D11BlendState1       *pState;
} TRITON_BLENDSTATE, *PTRITON_BLENDSTATE;

typedef struct TRITON_DEPTHSTENCILSTATE {
    ID3D11DepthStencilState        *pState;
} TRITON_DEPTHSTENCILSTATE, *PTRITON_DEPTHSTENCILSTATE;

typedef struct TRITON_RASTERIZERSTATE {
    ID3D11RasterizerState2       *pState;
    UINT                          ForcedSampleCount;
} TRITON_RASTERIZERSTATE, *PTRITON_RASTERIZERSTATE;

typedef struct TRITON_SAMPLER {
    ID3D11SamplerState   *pState;
} TRITON_SAMPLER, *PTRITON_SAMPLER;

/* One host input layout built for one VS (see tritonResolveInputLayout). */
typedef struct TRITON_IL_ENTRY {
    UINT64                          VsCookie;   /* cookie of the VS it was built against; 0 = empty */
    ID3D11InputLayout              *pLayout;
    /* Reconciled VS: a private copy of that VS whose input-signature
     * component types are retyped from this layout's vertex formats, so
     * D3DMetal's shader-side fetch reads integer inputs correctly. Bound in
     * place of the app's VS. NULL when no retyping is needed. */
    ID3D11VertexShader             *pReconVS;
    UINT64                          LastUse;    /* LRU stamp from IlClock */
} TRITON_IL_ENTRY;

/* Input layouts built per element layout: apps routinely pair one layout
 * with several vertex shaders, and building a host layout is costly
 * (signature parse, synthesized DXBC + MD5, host CreateInputLayout), so a
 * small LRU set keeps the ones for the recently bound shaders. */
#define TRITON_IL_CACHE_SIZE 8

typedef struct TRITON_ELEMENTLAYOUT {
    UINT                            NumElements;
    D3D10DDIARG_INPUT_ELEMENT_DESC *pElements;  /* heap copy (driver-owned) */
    TRITON_IL_ENTRY                 aIl[TRITON_IL_CACHE_SIZE];
    UINT64                          IlClock;
} TRITON_ELEMENTLAYOUT, *PTRITON_ELEMENTLAYOUT;

typedef enum TRITON_SHADER_KIND {
    TRITON_SHADER_VS = 0,
    TRITON_SHADER_PS,
    TRITON_SHADER_GS,
    TRITON_SHADER_HS,
    TRITON_SHADER_DS,
    TRITON_SHADER_CS,
} TRITON_SHADER_KIND;

typedef struct TRITON_QUERY {
    ID3D11Query       *pQuery;
    /* A D3D10 pipeline-statistics query: the app's data is the 8 counters
     * of D3D10_QUERY_DATA_PIPELINE_STATISTICS, the host's the 11 of D3D11. */
    BOOL               Stats10;
} TRITON_QUERY, *PTRITON_QUERY;

/* TRITON_SHADER: what translating a DDI call needs. */
typedef struct TRITON_SHADER_CORE {
    TRITON_SHADER_KIND     kind;
    union {
        ID3D11DeviceChild       *pDeviceChild;
        ID3D11VertexShader      *pVS;
        ID3D11PixelShader       *pPS;
        ID3D11GeometryShader    *pGS;
        ID3D11HullShader        *pHS;
        ID3D11DomainShader      *pDS;
        ID3D11ComputeShader     *pCS;
    } u;
} TRITON_SHADER_CORE;

/* TRITON_SHADER: the shader as the translation keeps it (tritonShader.c). */
typedef struct TRITON_SHADER {
    TRITON_SHADER_CORE           core;
    void                  *pBytecode;   /* heap copy; freed on destroy */
    SIZE_T                 cbBytecode;
    UINT64                 cookie;       /* unique instance id; input-layout cache key */
    /* Stream-output-only GS (created without bytecode): no GS runs, the
     * bound VS/DS output is streamed. The DDI declaration is kept as given;
     * the host object is made from the source stage's bytecode once both are
     * bound and remade when the source changes (SoSourceCookie). */
    BOOL                   fSoOnly;
    D3D11DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *pSoDecl;
    UINT                   cSoDecl;
    UINT                   SoStrides[D3D11_SO_BUFFER_SLOT_COUNT];
    UINT                   cSoStrides;
    UINT                   SoRasterizedStream;
    ID3D11GeometryShader  *pSoOnlyGS;
    UINT64                 SoSourceCookie;
    /* The coverage workaround's (tritonWaShader.c), set only on a device
     * whose back end asks for it.  A PS that reads vCoverage keeps its
     * bytecode for the copies bound under target-independent rasterization:
     * per ForcedSampleCount N, in slot log2(N) - 1 (N = 2, 4, 8, 16), the
     * last TRITON_TIR_COVERAGES copies made, each for the coverage beside it
     * (the N samples under the sample mask), so that blend states which
     * alternate masks reuse them.  TirMade counts a slot's copies, the
     * oldest replaced first; an entry whose copy could not be made is NULL
     * and keeps the original PS. */
    BOOL                   fReadsCoverage;
#define TRITON_TIR_COVERAGES 4
    ID3D11PixelShader     *apTirPS[4][TRITON_TIR_COVERAGES];
    UINT                   TirCoverage[4][TRITON_TIR_COVERAGES];
    UINT                   TirMade[4];
} TRITON_SHADER, *PTRITON_SHADER;

/* A blit which a copy cannot do: the source box drawn into the destination
 * rectangle, stretched, converted and turned by Rotation, a
 * DXGI_DDI_MODE_ROTATION (tritonBlt.c), drawn on the device's
 * immediate context under its lock (pfnContextLock).  What the caller knows of the
 * two textures and the description does not say: */
/* its host texture has the host's format of a shared texture, not its own */
#define TRITON_BLT_SRC_SHARED_FORMAT (1u << 0)
#define TRITON_BLT_DST_SHARED_FORMAT (1u << 1)
/* the destination's storage takes a view of its format's sRGB twin */
#define TRITON_BLT_DST_MUTABLE       (1u << 2)

HRESULT triton_blt_stretch(TRITON_DEVICE_CORE *pD,
                           TRITON_RESOURCE_CORE *dst, UINT DstSubresource,
                           const RECT *pDst,
                           TRITON_RESOURCE_CORE *src, UINT SrcSubresource,
                           const RECT *pSrc, UINT Rotation, UINT flags);

BOOL triton_blt_reencodes(const TRITON_DEVICE_CORE *pD,
                          const TRITON_RESOURCE_CORE *dst,
                          const TRITON_RESOURCE_CORE *src, UINT flags);

/* Binds the geometry shader the host makes of the bound vertex or domain
 * shader when stream output is bound with none (tritonShader.c). */
void tritonBindSoOnlyGS(TRITON_DEVICE_CORE *pD);

/* View-list plumbing + rotation support (tritonView.c). */
void tritonResourceLinkView(TRITON_RESOURCE_CORE *r, TRITON_VIEWLINK *l,
                            TRITON_VIEW_KIND kind);
void tritonViewUnlink(TRITON_VIEWLINK *l);
HRESULT tritonResourceRecreateViews(TRITON_DEVICE_CORE *pD, TRITON_RESOURCE_CORE *r);

/* The plain entry points the patch's own follow (tritonState.c,
 * tritonView.c). */
void APIENTRY tritonSetRasterizerState(D3D10DDI_HDEVICE, D3D10DDI_HRASTERIZERSTATE);

/* The entry points' prototypes, each from the type of its DDI table slot,
 * and the table fills (generated, gen/triton_ddi_gen.py). */
#include "tritonDdiGen.h"

/* What creating a resource takes of the translation (tritonResourceOps.c). */
void tritonResourceCoreInit(TRITON_RESOURCE_CORE *r,
                            const D3D11DDIARG_CREATERESOURCE *pArgs,
                            D3D10DDI_HRTRESOURCE hRTResource);
HRESULT tritonResourceCreateHost(TRITON_DEVICE_CORE *pD, TRITON_RESOURCE_CORE *r,
                                 const D3D11DDIARG_CREATERESOURCE *pArgs,
                                 UINT extraBind, UINT extraMisc);
/* What opening one takes: the fields of a 2D texture the winsys opens
 * itself, from its description; the winsys then sets pResource. */
void tritonResourceCoreInitOpened(TRITON_RESOURCE_CORE *r,
                                  const D3D11_TEXTURE2D_DESC *desc,
                                  D3D10DDI_HRTRESOURCE hRTResource);

/* A DDI create in the API's terms, for a winsys which makes the object
 * itself (from an image of its own, say) rather than through
 * tritonResourceCreateHost.  The description: its dimension (a cube is a
 * 2D array of six) and the desc of that dimension.  E_INVALIDARG for a
 * dimension the API has no create of. */
typedef struct TRITON_RESOURCE_DESC {
    D3D11_RESOURCE_DIMENSION Dimension;
    union {
        D3D11_BUFFER_DESC    Buffer;
        D3D11_TEXTURE1D_DESC Texture1D;
        D3D11_TEXTURE2D_DESC Texture2D;
        D3D11_TEXTURE3D_DESC Texture3D;
    };
} TRITON_RESOURCE_DESC;
HRESULT tritonTranslateResourceDesc(const D3D11DDIARG_CREATERESOURCE *pArgs,
                                    TRITON_RESOURCE_DESC *pDesc);
/* Its initial data: *ppData is NULL when it has none, and is freed with
 * tritonFreeInitData; E_OUTOFMEMORY when the array cannot be allocated. */
HRESULT tritonBuildInitData(const D3D11DDIARG_CREATERESOURCE *pArgs,
                            D3D11_SUBRESOURCE_DATA **ppData);
void tritonFreeInitData(D3D11_SUBRESOURCE_DATA *pData);

/* Whether the device under the driver can make a texture of a format at
 * all, by its CheckFormatSupport (tritonFormat.c).  An implementation which
 * creates asynchronously (a Neptune host) reports a create's failure to no
 * one, so one it cannot make has to be refused before it is asked; any
 * other would refuse the create itself the same way.  And whether it can
 * make a render target of one, the same way. */
BOOL tritonFormatCreatable(TRITON_DEVICE_CORE *pD, DXGI_FORMAT Format);
BOOL tritonFormatRenderable(TRITON_DEVICE_CORE *pD, DXGI_FORMAT Format);
BOOL tritonFormatTypeless(DXGI_FORMAT Format);

/* A capability of the adapter which is the back end's to answer
 * (tritonCaps.c): what its snapshot `hc` says, with the workarounds of
 * `cfg` (NULL: none).  pData is zeroed, DataSize bytes of it. */
struct triton_wa_config;
struct triton_host_caps11;
void tritonGetCapsFromHost(const struct triton_wa_config *cfg,
                           const struct triton_host_caps11 *hc, D3D10_2DDICAPS_TYPE Type,
                           void *pData, UINT DataSize);

/* The adapter's pfnGetCaps as the translation answers it, for a winsys to
 * call from its own: pData zeroed, every type answered from the back end's
 * snapshot `hc` with the workarounds of `cfg` (NULL: none), and the
 * driver's own threading.  A winsys answers before it what its kernel
 * driver decides (MEMORY_ARCHITECTURE, GPUVA_CAPS), where the back end's
 * answers are not the guest's. */
HRESULT tritonGetCaps(const struct triton_wa_config *cfg,
                      const struct triton_host_caps11 *hc,
                      const D3D10_2DDIARG_GETCAPS *pArgs);
#ifdef __cplusplus
} /* extern "C" */
#endif

BOOL tritonResolveInputLayout(TRITON_DEVICE_CORE *pD);
void tritonUnbindReconVs(TRITON_DEVICE_CORE *pD);
/* The output merger's targets (tritonView.c): bound for the entry point,
 * and for the one a workaround puts in its place to follow the binding
 * (tritonWaOm.c). */
BOOL tritonOmBindTargets(D3D10DDI_HDEVICE hDevice,
                         const D3D10DDI_HRENDERTARGETVIEW *phRTVs,
                         UINT NumRTVs, UINT ClearSlots,
                         D3D10DDI_HDEPTHSTENCILVIEW hDSV,
                         const D3D11DDI_HUNORDEREDACCESSVIEW *phUAVs,
                         const UINT *pUAVInitialCounts, UINT UAVStartSlot,
                         UINT NumUAVs, UINT UAVRangeStart, UINT UAVRangeSize,
                         BOOL *pHasTargets);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TRITON_CORE_H */
