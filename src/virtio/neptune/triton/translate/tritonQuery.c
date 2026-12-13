/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Queries, predication, format / multisample / counter / direct-flip
 * checks, D3D11.1 Discard/ClearView, WDDM 1.3 markers, WDDM 2.0 Query
 * with ContextType.
 *
 * D3D10DDI_QUERY enum values match D3D11_QUERY 1:1 for everything we
 * expose: EVENT=0, OCCLUSION=1, TIMESTAMP=2, TIMESTAMP_DISJOINT=3,
 * PIPELINE_STATISTICS=4, OCCLUSION_PREDICATE=5, SO_STATISTICS=6,
 * SO_OVERFLOW_PREDICATE=7.
 */

#include "triton.h"
#include "tritonDdiMacros.h"
#include "tritonConvert.h"
#include "triton_log.h"
#include "tritonSharedBridge.h"

/* The runtime reaches CreateQuery for ID3D11Device::CreatePredicate too; the
 * query type, not the PREDICATEHINT misc flag, says which the app called.
 * SetPredication takes an ID3D11Predicate, so a predicate type made as a
 * plain host query is a type confusion there: the draw is dropped whenever
 * the predicate should have let it through. */
static bool tritonQueryIsPredicate(D3D11_QUERY q)
{
    switch (q) {
    case D3D11_QUERY_OCCLUSION_PREDICATE:
    case D3D11_QUERY_SO_OVERFLOW_PREDICATE:
    case D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM0:
    case D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM1:
    case D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM2:
    case D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM3:
        return true;
    default:
        return false;
    }
}

/* The COM client probes each query type's first create with a sync
 * round trip and latches a host refusal, so a failed create here is the
 * host's own answer.  It must not be swallowed: the runtime thinks the
 * query exists and its GetData never completes.  E_OUTOFMEMORY is a
 * create error the runtime hands back to the app instead of removing
 * the device.  Both create entry points call this. */
static void tritonQueryCreateFailed(TRITON_DEVICE_CORE *pD, D3D11_QUERY q,
                                    HRESULT hr)
{
    TR_LOG("CreateQuery: type %d failed 0x%08lx; refused", (int)q, hr);
    tritonSetCreateError(pD, hr);
}

static void tritonCreateQueryCommon(TRITON_DEVICE_CORE *pD, PTRITON_QUERY q,
                                    const D3DWDDM2_0DDIARG_CREATEQUERY *a);

void APIENTRY
tritonDestroyQuery(D3D10DDI_HDEVICE hDev, D3D10DDI_HQUERY hQuery)
{
    PTRITON_QUERY q = (PTRITON_QUERY)(hQuery.pDrvPrivate);
    if (!q) return;
    if (q->pQuery) { ID3D11Query_Release(q->pQuery); q->pQuery = NULL; }
}

void APIENTRY
tritonQueryGetData(D3D10DDI_HDEVICE hDevice, D3D10DDI_HQUERY hQuery,
                   VOID *pData, UINT DataSize, UINT Flags)
{
    TRITON_DEVICE_CORE *pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    PTRITON_QUERY  q  = (PTRITON_QUERY)(hQuery.pDrvPrivate);
    if (!pD || !q || !q->pQuery) return;
    /* DDI's D3D10_DDI_GET_DATA_FLAG values match D3D11_ASYNC_GETDATA_DONOTFLUSH.
     * GetData returns S_FALSE when the query result isn't ready. The DDI's
     * QueryGetData is VOID, so we propagate that via pfnSetErrorCb so the
     * app doesn't read stale pData. */
    HRESULT hr;
    if (q->Stats10 && pData && DataSize < sizeof(D3D11_QUERY_DATA_PIPELINE_STATISTICS)) {
        /* The D3D11 counters begin with the 8 of D3D10, in the same order. */
        D3D11_QUERY_DATA_PIPELINE_STATISTICS s;
        hr = ID3D11DeviceContext4_GetData(pD->pCtx, (ID3D11Asynchronous *)q->pQuery,
                                          &s, sizeof(s), Flags);
        if (hr == S_OK)
            memcpy(pData, &s, DataSize);
    } else {
        hr = ID3D11DeviceContext4_GetData(pD->pCtx, (ID3D11Asynchronous *)q->pQuery,
                                          pData, DataSize, Flags);
    }
    if (hr == S_FALSE)
        tritonSetError(pD, DXGI_DDI_ERR_WASSTILLDRAWING);
    else if (FAILED(hr))
        tritonSetError(pD, D3DDDIERR_DEVICEREMOVED);
}

/* ---------- Format / multisample / counter checks ---------- */


/* No counter is exposed: CheckCounterInfo reports none of the device's own,
 * and CheckCounter answers ERR_UNSUPPORTED for any it is asked about
 * (PFND3D10DDI_CHECKCOUNTER: for a well-known counter the device does not
 * support). */
void APIENTRY
tritonCheckCounterInfo(D3D10DDI_HDEVICE hDev, D3D10DDI_COUNTER_INFO *pInfo)
{
    if (!pInfo) return;
    pInfo->LastDeviceDependentCounter   = (D3D10DDI_QUERY)0;
    pInfo->NumSimultaneousCounters      = 0;
    pInfo->NumDetectableParallelUnits   = 0;
}

void APIENTRY
tritonCheckCounter(D3D10DDI_HDEVICE hDev, D3D10DDI_QUERY q, D3D10DDI_COUNTER_TYPE *pType,
                   UINT *pActiveCounters,
                   LPSTR pName,             UINT *pNameLength,
                   LPSTR pUnits,            UINT *pUnitsLength,
                   LPSTR pDescription,      UINT *pDescriptionLength)
{
    if (pType)              *pType = D3D10DDI_COUNTER_TYPE_UINT32;
    if (pActiveCounters)    *pActiveCounters = 0;
    if (pNameLength)        *pNameLength = 0;
    if (pUnitsLength)       *pUnitsLength = 0;
    if (pDescriptionLength) *pDescriptionLength = 0;
    (void)q; (void)pName; (void)pUnits; (void)pDescription;
    tritonSetError(hDev.pDrvPrivate, DXGI_DDI_ERR_UNSUPPORTED);
}

/* ---------- D3D11.1 Discard + ClearView ---------- */

void APIENTRY
tritonDiscard(D3D10DDI_HDEVICE hDevice, D3D11DDI_HANDLETYPE HandleType,
              VOID *hResourceOrView, const D3D10_DDI_RECT *pRects, UINT NumRects)
{
    TRITON_DEVICE_CORE *pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    if (!pD || !hResourceOrView) return;
    ID3D11View *pView = NULL;
    switch (HandleType) {
    case D3D10DDI_HT_RESOURCE: {
        PTRITON_RESOURCE r = (PTRITON_RESOURCE)(hResourceOrView);
        if (r->core.pResource)
            ID3D11DeviceContext4_DiscardResource(pD->pCtx, r->core.pResource);
        return;
    }
    case D3D10DDI_HT_SHADERRESOURCEVIEW:
        pView = (ID3D11View *)((PTRITON_SRVIEW)hResourceOrView)->pSRV;
        break;
    case D3D10DDI_HT_RENDERTARGETVIEW:
        pView = (ID3D11View *)((PTRITON_RTVIEW)hResourceOrView)->pRTV;
        break;
    case D3D10DDI_HT_DEPTHSTENCILVIEW:
        pView = (ID3D11View *)((PTRITON_DSVIEW)hResourceOrView)->pDSV;
        break;
    case D3D11DDI_HT_UNORDEREDACCESSVIEW:
        pView = (ID3D11View *)((PTRITON_UAVIEW)hResourceOrView)->pUAV;
        break;
    default:
        return;
    }
    if (!pView)
        return;
    /* With rectangles only those regions are discarded; the rest of the
     * view keeps its contents. */
    if (pRects && NumRects)
        ID3D11DeviceContext4_DiscardView1(pD->pCtx, pView,
                                          (const D3D11_RECT *)pRects, NumRects);
    else
        ID3D11DeviceContext4_DiscardView(pD->pCtx, pView);
}

void APIENTRY
tritonClearView(D3D10DDI_HDEVICE hDevice, D3D11DDI_HANDLETYPE HandleType,
                VOID *hView, const FLOAT Color[4],
                const D3D10_DDI_RECT *pRect, UINT NumRects)
{
    TRITON_DEVICE_CORE *pD = (TRITON_DEVICE_CORE *)hDevice.pDrvPrivate;
    if (!pD || !hView) return;
    /* PFND3D11_1DDI_CLEARVIEW: valid types are RTV, UAV, and the video
     * view family. DSV uses pfnClearDepthStencilView instead. */
    ID3D11View *pView = NULL;
    switch (HandleType) {
    case D3D10DDI_HT_RENDERTARGETVIEW: {
        PTRITON_RTVIEW v = (PTRITON_RTVIEW)(hView);
        pView = v ? (ID3D11View *)v->pRTV : NULL; break;
    }
    case D3D11DDI_HT_UNORDEREDACCESSVIEW: {
        PTRITON_UAVIEW v = (PTRITON_UAVIEW)(hView);
        pView = v ? (ID3D11View *)v->pUAV : NULL; break;
    }
    default: break;
    }
    if (pView) {
        ID3D11DeviceContext4_ClearView(pD->pCtx, pView, Color,
                                       (const D3D11_RECT *)(pRect), NumRects);
    }
}

void APIENTRY
tritonCheckDirectFlipSupport(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes, D3D10DDI_HRESOURCE hRes2,
                             UINT flags, BOOL *pSupported)
{
    if (pSupported) *pSupported = FALSE;
}

void APIENTRY
tritonAssignDebugBinary(D3D10DDI_HDEVICE hDev, D3D10DDI_HSHADER hShader, UINT size, const VOID *pData) {}

/* WDDM 1.3 CheckMultisampleQualityLevels (Flags-aware). The DDI's
 * D3DWDDM1_3DDI_CHECK_MULTISAMPLE_QUALITY_LEVELS_TILED_RESOURCE bit
 * matches D3D11's, so pass through. */


/* WDDM 1.3 profiling markers. The DDI provides no name string with
 * pfnSetMarker and signals mode via pfnSetMarkerMode; the public D3D11
 * marker API (ID3DUserDefinedAnnotation) requires LPCWSTR names and has
 * no mode concept, so DDI semantics can't be reconstructed on top of it. */

void APIENTRY
tritonSetMarker(D3D10DDI_HDEVICE hDev)
{
    TR_STUB("SetMarker (DDI has no name; D3D11 marker API requires one)");
}

void APIENTRY
tritonSetMarkerMode(D3D10DDI_HDEVICE hDev, D3DWDDM1_3DDI_MARKER_TYPE type, UINT flags)
{
    TR_STUB("SetMarkerMode (driver-internal; no D3D11 equivalent)");
}

/* WDDM 2.0 Query / Flush with ContextType.
 *
 * The DDI's D3DWDDM2_0DDI_CONTEXTTYPE_FLAG is a BIT flag (ALL=0, 3D=1,
 * COMPUTE=2, COPY=4, VIDEO=8); D3D11_CONTEXT_TYPE is a SEQUENTIAL enum
 * (ALL=0, 3D=1, COMPUTE=2, COPY=3, VIDEO=4). They diverge at COPY/VIDEO,
 * so a raw cast mis-maps them — convert explicitly. ID3D11Query1 derives
 * from ID3D11Query so the result fits the existing TRITON_QUERY slot.
 * Non-static: shared with tritonFlush_WDDM2_0 in tritonView.c. */


/* Queries go through ID3D11Device3::CreateQuery1, so ContextType reaches the
 * host.  There is no CreatePredicate1, so predicates take the 11.0 call with
 * ContextType dropped. */
static void
tritonCreateQueryCommon(TRITON_DEVICE_CORE *pD, PTRITON_QUERY q,
                        const D3DWDDM2_0DDIARG_CREATEQUERY *a)
{
    if (!pD || !q) return;
    q->pQuery = NULL;
    q->Stats10 = a->Query == D3D10DDI_QUERY_PIPELINESTATS;

    CONVERT(QUERY_DESC1, D3DWDDM2_0DDIARG, D3D11, a, d);

    HRESULT hr;
    if (tritonQueryIsPredicate(d.Query)) {
        /* CreatePredicate returns an ID3D11Predicate, which derives from
         * ID3D11Query, so the result fits the existing slot. */
        D3D11_QUERY_DESC d0 = { d.Query, d.MiscFlags };
        ID3D11Predicate *pPred = NULL;
        hr = ID3D11Device5_CreatePredicate(pD->pDev, &d0, &pPred);
        q->pQuery = (ID3D11Query *)pPred;
    } else {
        ID3D11Query1 *pQuery1 = NULL;
        hr = ID3D11Device5_CreateQuery1(pD->pDev, &d, &pQuery1);
        q->pQuery = (ID3D11Query *)pQuery1;
    }
    if (FAILED(hr)) { tritonQueryCreateFailed(pD, d.Query, hr); q->pQuery = NULL; }
}

void APIENTRY
tritonCreateQuery_WDDM2_0(D3D10DDI_HDEVICE hDevice,
                          const D3DWDDM2_0DDIARG_CREATEQUERY *pArgs,
                          D3D10DDI_HQUERY hQuery, D3D10DDI_HRTQUERY hRTQuery)
{
    tritonCreateQueryCommon((TRITON_DEVICE_CORE *)hDevice.pDrvPrivate,
                            (PTRITON_QUERY)hQuery.pDrvPrivate, pArgs);
}
