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

#include "triton_core.h"
#include "triton_ddi_macros.h"
#include "triton_convert.h"
#include "triton_log.h"

/* CreateQuery also handles CreatePredicate. Select the interface by query
 * type because PREDICATEHINT is optional. SetPredication requires an
 * ID3D11Predicate. */
static bool triton_query_is_predicate(D3D11_QUERY q)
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
static void triton_query_create_failed(TRITON_DEVICE_CORE *dev, D3D11_QUERY q,
                                       HRESULT hr)
{
    TR_LOG("CreateQuery: type %d failed 0x%08lx; refused", (int)q, hr);
    triton_set_create_error(dev, hr);
}

static void triton_create_query_common(TRITON_DEVICE_CORE *dev, PTRITON_QUERY q,
                                       const D3DWDDM2_0DDIARG_CREATEQUERY *a);

void APIENTRY
triton_destroy_query(D3D10DDI_HDEVICE device, D3D10DDI_HQUERY query)
{
    PTRITON_QUERY q = (PTRITON_QUERY)(query.pDrvPrivate);
    if (!q) return;
    if (q->query) { ID3D11Query_Release(q->query); q->query = NULL; }
}

void APIENTRY
triton_query_get_data(D3D10DDI_HDEVICE device, D3D10DDI_HQUERY query,
                      VOID *data, UINT data_size, UINT flags)
{
    TRITON_DEVICE_CORE *dev = (TRITON_DEVICE_CORE *)device.pDrvPrivate;
    PTRITON_QUERY  q  = (PTRITON_QUERY)(query.pDrvPrivate);
    if (!q->query) return;
    /* DDI's D3D10_DDI_GET_DATA_FLAG values match D3D11_ASYNC_GETDATA_DONOTFLUSH.
     * GetData returns S_FALSE when the query result isn't ready. The DDI's
     * QueryGetData is VOID, so we propagate that via pfnSetErrorCb so the
     * app doesn't read stale data. */
    HRESULT hr;
    if (q->stats10 && data && data_size < sizeof(D3D11_QUERY_DATA_PIPELINE_STATISTICS)) {
        /* The D3D11 counters begin with the 8 of D3D10, in the same order. */
        D3D11_QUERY_DATA_PIPELINE_STATISTICS s;
        hr = ID3D11DeviceContext4_GetData(dev->context, (ID3D11Asynchronous *)q->query,
                                          &s, sizeof(s), flags);
        if (hr == S_OK)
            memcpy(data, &s, data_size);
    } else {
        hr = ID3D11DeviceContext4_GetData(dev->context, (ID3D11Asynchronous *)q->query,
                                          data, data_size, flags);
    }
    if (hr == S_FALSE)
        triton_set_error(dev, DXGI_DDI_ERR_WASSTILLDRAWING);
    else if (FAILED(hr))
        triton_set_error(dev, D3DDDIERR_DEVICEREMOVED);
}

/* ---------- Format / multisample / counter checks ---------- */


/* No counter is exposed: CheckCounterInfo reports none of the device's own,
 * and CheckCounter answers ERR_UNSUPPORTED for any it is asked about
 * (PFND3D10DDI_CHECKCOUNTER: for a well-known counter the device does not
 * support). */
void APIENTRY
triton_check_counter_info(D3D10DDI_HDEVICE device, D3D10DDI_COUNTER_INFO *info)
{
    if (!info) return;
    info->LastDeviceDependentCounter    = (D3D10DDI_QUERY)0;
    info->NumSimultaneousCounters       = 0;
    info->NumDetectableParallelUnits    = 0;
}

void APIENTRY
triton_check_counter(D3D10DDI_HDEVICE device, D3D10DDI_QUERY q, D3D10DDI_COUNTER_TYPE *type,
                     UINT *active_counters,
                     LPSTR name,              UINT *name_length,
                     LPSTR units,             UINT *units_length,
                     LPSTR description,       UINT *description_length)
{
    if (type)               *type = D3D10DDI_COUNTER_TYPE_UINT32;
    if (active_counters)    *active_counters = 0;
    if (name_length)        *name_length = 0;
    if (units_length)       *units_length = 0;
    if (description_length) *description_length = 0;
    (void)q; (void)name; (void)units; (void)description;
    triton_set_error(device.pDrvPrivate, DXGI_DDI_ERR_UNSUPPORTED);
}

/* ---------- D3D11.1 Discard + ClearView ---------- */

void APIENTRY
triton_discard(D3D10DDI_HDEVICE device, D3D11DDI_HANDLETYPE handle_type,
               VOID *resource_or_view, const D3D10_DDI_RECT *rects, UINT num_rects)
{
    TRITON_DEVICE_CORE *dev = (TRITON_DEVICE_CORE *)device.pDrvPrivate;
    if (!resource_or_view) return;
    ID3D11View *view = NULL;
    switch (handle_type) {
    case D3D10DDI_HT_RESOURCE: {
        TRITON_RESOURCE_CORE *r = (TRITON_RESOURCE_CORE *)(resource_or_view);
        if (r->resource)
            ID3D11DeviceContext4_DiscardResource(dev->context, r->resource);
        return;
    }
    case D3D10DDI_HT_SHADERRESOURCEVIEW:
    case D3D10DDI_HT_RENDERTARGETVIEW:
    case D3D10DDI_HT_DEPTHSTENCILVIEW:
    case D3D11DDI_HT_UNORDEREDACCESSVIEW:
        view = ((TRITON_VIEW *)resource_or_view)->view;
        break;
    default:
        return;
    }
    if (!view)
        return;
    /* With rectangles only those regions are discarded; the rest of the
     * view keeps its contents. */
    if (rects && num_rects)
        ID3D11DeviceContext4_DiscardView1(dev->context, view,
                                          (const D3D11_RECT *)rects, num_rects);
    else
        ID3D11DeviceContext4_DiscardView(dev->context, view);
}

void APIENTRY
triton_clear_view(D3D10DDI_HDEVICE device, D3D11DDI_HANDLETYPE handle_type,
                  VOID *view, const FLOAT color[4],
                  const D3D10_DDI_RECT *rect, UINT num_rects)
{
    TRITON_DEVICE_CORE *dev = (TRITON_DEVICE_CORE *)device.pDrvPrivate;
    if (!view) return;
    /* PFND3D11_1DDI_CLEARVIEW: valid types are RTV, UAV, and the video
     * view family. DSV uses pfnClearDepthStencilView instead. */
    if (handle_type != D3D10DDI_HT_RENDERTARGETVIEW &&
        handle_type != D3D11DDI_HT_UNORDEREDACCESSVIEW)
        return;
    TRITON_VIEW *v = (TRITON_VIEW *)view;
    triton_mark_written(dev, v->resource);
    if (v->view)
        ID3D11DeviceContext4_ClearView(dev->context, v->view, color,
                                       (const D3D11_RECT *)rect, num_rects);
}

void APIENTRY
triton_check_direct_flip_support(D3D10DDI_HDEVICE device, D3D10DDI_HRESOURCE resource, D3D10DDI_HRESOURCE resource2,
                                 UINT flags, BOOL *supported)
{
    if (supported) *supported = FALSE;
}

void APIENTRY
triton_assign_debug_binary(D3D10DDI_HDEVICE device, D3D10DDI_HSHADER shader, UINT size, const VOID *data) {}

/* WDDM 1.3 CheckMultisampleQualityLevels (Flags-aware). The DDI's
 * D3DWDDM1_3DDI_CHECK_MULTISAMPLE_QUALITY_LEVELS_TILED_RESOURCE bit
 * matches D3D11's, so pass through. */


/* WDDM 1.3 profiling markers. The DDI provides no name string with
 * pfnSetMarker and signals mode via pfnSetMarkerMode; the public D3D11
 * marker API (ID3DUserDefinedAnnotation) requires LPCWSTR names and has
 * no mode concept, so DDI semantics can't be reconstructed on top of it. */

void APIENTRY
triton_set_marker(D3D10DDI_HDEVICE device)
{
    TR_STUB("SetMarker (DDI has no name; D3D11 marker API requires one)");
}

void APIENTRY
triton_set_marker_mode(D3D10DDI_HDEVICE device, D3DWDDM1_3DDI_MARKER_TYPE type, UINT flags)
{
    TR_STUB("SetMarkerMode (driver-internal; no D3D11 equivalent)");
}

/* Queries go through ID3D11Device3::CreateQuery1, so ContextType reaches the
 * host (converted from the DDI's bit flag by convert_CONTEXT_TYPE: the two
 * diverge at COPY and VIDEO).  ID3D11Query1 derives from ID3D11Query, so the
 * result fits the TRITON_QUERY slot.  There is no CreatePredicate1, so predicates take the 11.0 call with
 * ContextType dropped. */
static void
triton_create_query_common(TRITON_DEVICE_CORE *dev, PTRITON_QUERY q,
                           const D3DWDDM2_0DDIARG_CREATEQUERY *a)
{
    q->query = NULL;
    q->stats10 = a->Query == D3D10DDI_QUERY_PIPELINESTATS;

    CONVERT(QUERY_DESC1, D3DWDDM2_0DDIARG, D3D11, a, d);

    HRESULT hr;
    if (triton_query_is_predicate(d.Query)) {
        /* CreatePredicate returns an ID3D11Predicate, which derives from
         * ID3D11Query, so the result fits the existing slot. */
        D3D11_QUERY_DESC d0 = { d.Query, d.MiscFlags };
        ID3D11Predicate *pred = NULL;
        hr = ID3D11Device5_CreatePredicate(dev->device, &d0, &pred);
        q->query = (ID3D11Query *)pred;
    } else {
        ID3D11Query1 *query1 = NULL;
        hr = ID3D11Device5_CreateQuery1(dev->device, &d, &query1);
        q->query = (ID3D11Query *)query1;
    }
    if (FAILED(hr)) { triton_query_create_failed(dev, d.Query, hr); q->query = NULL; }
}

void APIENTRY
triton_create_query(D3D10DDI_HDEVICE device,
                          const D3DWDDM2_0DDIARG_CREATEQUERY *args,
                          D3D10DDI_HQUERY query, D3D10DDI_HRTQUERY rt_query)
{
    triton_create_query_common((TRITON_DEVICE_CORE *)device.pDrvPrivate,
                               (PTRITON_QUERY)query.pDrvPrivate, args);
}
