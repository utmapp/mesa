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
typedef struct TRITON_DEVICE_CORE {
    D3D10DDI_HRTDEVICE              hRTDevice;
    UINT                            uIfVersion;

    /* The Neptune device and its immediate context, at the newest
     * interfaces (D3D11.4).  Every DDI generation is translated to them;
     * without them there is no device. */
    ID3D11Device5                  *pDev;
    ID3D11DeviceContext4           *pCtx;

    /* Currently-bound VS and element layout. Used to lazily create the
     * ID3D11InputLayout the first time both are known. Weak refs: the
     * owning TRITON_SHADER / TRITON_ELEMENTLAYOUT may be destroyed while
     * still referenced here; we clear from those destroy paths. */
    struct TRITON_SHADER           *pCurrentVS;
    struct TRITON_ELEMENTLAYOUT    *pCurrentLayout;

    /* Runtime callback handle + table. The DDI is mostly VOID-returning;
     * to signal asynchronous failures we route through pfnSetErrorCb. */
    D3D10DDI_HRTCORELAYER                            hRTCoreLayer;
    const D3D11DDI_CORELAYER_DEVICECALLBACKS        *pUMCallbacks;
    /* The workaround state below, for the code which is given the core. */
    struct TRITON_WA_DEVICE        *pWa;
    /* The immediate context is not free-threaded, and presentation uses it
     * from threads of its own: a use of pCtx off the runtime's thread is
     * between these two. */
    void (*pfnContextLock)(struct TRITON_DEVICE_CORE *pD);
    void (*pfnContextUnlock)(struct TRITON_DEVICE_CORE *pD);
} TRITON_DEVICE_CORE;

static inline void tritonSetError(TRITON_DEVICE_CORE *pD, HRESULT hr)
{
    pD->pUMCallbacks->pfnSetErrorCb(pD->hRTCoreLayer, hr);
}

/* Create and Open DDIs may report only E_OUTOFMEMORY or
 * D3DDDIERR_DEVICEREMOVED; the runtime treats any other code as a driver bug
 * and removes the device.  E_OUTOFMEMORY is what the app's create then
 * returns.  The runtime does not call the matching Destroy after either. */
static inline void tritonSetCreateError(TRITON_DEVICE_CORE *pD, HRESULT hr)
{
    tritonSetError(pD, hr == D3DDDIERR_DEVICEREMOVED ? hr : E_OUTOFMEMORY);
}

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

/* Whether the host can make a texture of a format at all.  A host create
 * reports nothing back, so one it cannot make has to be refused before it
 * is asked (tritonFormat.c). */
BOOL tritonFormatCreatable(TRITON_DEVICE_CORE *pD, DXGI_FORMAT Format);

/* A capability of the adapter which is the host's to answer
 * (tritonCaps.c), of the host `cfg` describes; tirCoverage says that the
 * host asks for the coverage patch for target-independent rasterization
 * (the workaround code's triton_wa_enabled, which the translation does not
 * call).  pData is zeroed, DataSize bytes of it. */
struct triton_wa_config;
struct triton_host_caps11;
void tritonGetCapsFromHost(const struct triton_wa_config *cfg, BOOL tirCoverage,
                           const struct triton_host_caps11 *hc, D3D10_2DDICAPS_TYPE Type,
                           void *pData, UINT DataSize);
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
