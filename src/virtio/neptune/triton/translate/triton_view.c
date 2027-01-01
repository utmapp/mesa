/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * SRV / RTV / DSV / UAV create + destroy, clear handlers, flush,
 * SetRenderTargets, and per-stage SRV/UAV binding.
 *
 * View dimensions are picked from the RESOURCE, not from the view: a
 * single-slice view (ArraySize=1) of an array resource still needs an
 * *ARRAY dimension to expose FirstArraySlice, and a cube resource is a
 * cube array iff ArraySize > 6 (a cube is 6 faces). D3D11 has no cube
 * RTV/DSV dimension, so cubes bind as TEXTURE2DARRAY with the faces as
 * array slices.
 */

#include "triton_core.h"
#include "triton_ddi_macros.h"
#include "triton_convert.h"
#include "triton_log.h"

/* Create the host view v describes. */
static HRESULT
create_host_view(TRITON_DEVICE_CORE *dev, TRITON_VIEW *v)
{
    ID3D11Resource *resource = v->resource->resource;
    switch (v->kind) {
    case TRITON_VIEW_RTV:
        return ID3D11Device5_CreateRenderTargetView1(dev->device, resource, &v->desc.rtv, &v->rtv);
    case TRITON_VIEW_SRV:
        return ID3D11Device5_CreateShaderResourceView1(dev->device, resource, &v->desc.srv, &v->srv);
    case TRITON_VIEW_DSV:
        return ID3D11Device5_CreateDepthStencilView(dev->device, resource, &v->desc.dsv, &v->dsv);
    case TRITON_VIEW_UAV:
        return ID3D11Device5_CreateUnorderedAccessView1(dev->device, resource, &v->desc.uav, &v->uav);
    }
    return E_INVALIDARG;
}

/* Make every host view of r anew, of the host resource a rotation gave it.
 * The views and their DDI handles stay. */
HRESULT
triton_resource_recreate_views(TRITON_DEVICE_CORE *dev, TRITON_RESOURCE_CORE *r)
{
    HRESULT worst = S_OK;
    list_for_each_entry(TRITON_VIEW, v, &r->views, link) {
        if (v->view)
            ID3D11View_Release(v->view);
        v->view = NULL;
        HRESULT hr = create_host_view(dev, v);
        if (FAILED(hr)) {
            TR_LOG("RecreateViews: kind=%d hr=0x%08lx", v->kind, hr);
            v->view = NULL;
            worst = hr;
        }
    }
    return worst;
}

/* A view whose description was converted, or could not be. */
static void
create_view(D3D10DDI_HDEVICE device, TRITON_VIEW *v, TRITON_VIEW_KIND kind,
            TRITON_RESOURCE_CORE *resource, BOOL converted)
{
    TRITON_DEVICE_CORE *dev = (TRITON_DEVICE_CORE *)device.pDrvPrivate;
    v->resource = resource;
    v->kind = kind;
    v->view = NULL;
    list_inithead(&v->link);

    HRESULT hr = converted ? create_host_view(dev, v) : E_INVALIDARG;
    if (FAILED(hr) || !v->view) {
        TR_LOG("CreateView: kind=%d 0x%08lx", kind, hr);
        v->view = NULL;
        triton_set_create_error(dev, FAILED(hr) ? hr : E_FAIL);
        return;
    }
    list_add(&v->link, &resource->views);
}

static void
destroy_view(TRITON_VIEW *v)
{
    if (!v)
        return;
    list_delinit(&v->link);
    if (v->view)
        ID3D11View_Release(v->view);
    v->view = NULL;
    v->resource = NULL;
}

void APIENTRY
triton_create_render_target_view(D3D10DDI_HDEVICE device, const D3DWDDM2_0DDIARG_CREATERENDERTARGETVIEW *args,
                                     D3D10DDI_HRENDERTARGETVIEW view, D3D10DDI_HRTRENDERTARGETVIEW rt_view)
{
    (void)rt_view;
    TRITON_VIEW *v = (TRITON_VIEW *)view.pDrvPrivate;
    TRITON_RESOURCE_CORE *r = (TRITON_RESOURCE_CORE *)args->hDrvResource.pDrvPrivate;
    create_view(device, v, TRITON_VIEW_RTV, r,
                convert_RENDER_TARGET_VIEW_DESC1(args, r->array_size, r->sample_desc.Count, &v->desc.rtv));
}

void APIENTRY
triton_destroy_render_target_view(D3D10DDI_HDEVICE device, D3D10DDI_HRENDERTARGETVIEW view)
{
    (void)device;
    destroy_view((TRITON_VIEW *)view.pDrvPrivate);
}

void APIENTRY
triton_create_shader_resource_view(D3D10DDI_HDEVICE device, const D3DWDDM2_0DDIARG_CREATESHADERRESOURCEVIEW *args,
                        D3D10DDI_HSHADERRESOURCEVIEW view, D3D10DDI_HRTSHADERRESOURCEVIEW rt_view)
{
    (void)rt_view;
    TRITON_VIEW *v = (TRITON_VIEW *)view.pDrvPrivate;
    TRITON_RESOURCE_CORE *r = (TRITON_RESOURCE_CORE *)args->hDrvResource.pDrvPrivate;
    create_view(device, v, TRITON_VIEW_SRV, r,
                convert_SHADER_RESOURCE_VIEW_DESC1(args, r->array_size, r->sample_desc.Count, &v->desc.srv));
}

void APIENTRY
triton_destroy_shader_resource_view(D3D10DDI_HDEVICE device, D3D10DDI_HSHADERRESOURCEVIEW view)
{
    (void)device;
    destroy_view((TRITON_VIEW *)view.pDrvPrivate);
}

void APIENTRY
triton_create_depth_stencil_view(D3D10DDI_HDEVICE device, const D3D11DDIARG_CREATEDEPTHSTENCILVIEW *args,
                D3D10DDI_HDEPTHSTENCILVIEW view, D3D10DDI_HRTDEPTHSTENCILVIEW rt_view)
{
    (void)rt_view;
    TRITON_VIEW *v = (TRITON_VIEW *)view.pDrvPrivate;
    TRITON_RESOURCE_CORE *r = (TRITON_RESOURCE_CORE *)args->hDrvResource.pDrvPrivate;
    create_view(device, v, TRITON_VIEW_DSV, r,
                convert_DEPTH_STENCIL_VIEW_DESC(args, r->array_size, r->sample_desc.Count, &v->desc.dsv));
}

void APIENTRY
triton_destroy_depth_stencil_view(D3D10DDI_HDEVICE device, D3D10DDI_HDEPTHSTENCILVIEW view)
{
    (void)device;
    destroy_view((TRITON_VIEW *)view.pDrvPrivate);
}

void APIENTRY
triton_create_unordered_access_view(D3D10DDI_HDEVICE device, const D3DWDDM2_0DDIARG_CREATEUNORDEREDACCESSVIEW *args,
                        D3D11DDI_HUNORDEREDACCESSVIEW view, D3D11DDI_HRTUNORDEREDACCESSVIEW rt_view)
{
    (void)rt_view;
    TRITON_VIEW *v = (TRITON_VIEW *)view.pDrvPrivate;
    TRITON_RESOURCE_CORE *r = (TRITON_RESOURCE_CORE *)args->hDrvResource.pDrvPrivate;
    create_view(device, v, TRITON_VIEW_UAV, r,
                convert_UNORDERED_ACCESS_VIEW_DESC1(args, r->array_size, r->sample_desc.Count, &v->desc.uav));
}

void APIENTRY
triton_destroy_unordered_access_view(D3D10DDI_HDEVICE device, D3D11DDI_HUNORDEREDACCESSVIEW view)
{
    (void)device;
    destroy_view((TRITON_VIEW *)view.pDrvPrivate);
}

void APIENTRY
triton_set_render_targets(D3D10DDI_HDEVICE device,
                          const D3D10DDI_HRENDERTARGETVIEW *rtv_handles,
                          UINT num_rtvs, UINT clear_slots,
                          D3D10DDI_HDEPTHSTENCILVIEW dsv_handle,
                          const D3D11DDI_HUNORDEREDACCESSVIEW *uav_handles,
                          const UINT *uav_initial_counts, UINT uav_start_slot,
                          UINT num_uavs, UINT uav_range_start, UINT uav_range_size)
{
    TRITON_DEVICE_CORE *dev = (TRITON_DEVICE_CORE *)device.pDrvPrivate;
    /* D3D11 automatically unbinds render targets above num_rtvs. Adding
     * clear_slots to the count could overlap the first UAV slot, which the
     * DDI permits immediately after the active targets. */
    if (num_rtvs > D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT) {
        TR_LOG("SetRenderTargets: NumRTVs %u exceeds max %u",
               num_rtvs, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
        return;
    }
    (void)clear_slots;
    ID3D11RenderTargetView *rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    for (UINT i = 0; i < num_rtvs; ++i) {
        const TRITON_VIEW *v = rtv_handles ? (const TRITON_VIEW *)rtv_handles[i].pDrvPrivate : NULL;
        rtvs[i] = v ? (ID3D11RenderTargetView *)v->rtv : NULL;
    }
    const TRITON_VIEW *depth_view = (const TRITON_VIEW *)dsv_handle.pDrvPrivate;
    ID3D11DepthStencilView *dsv = depth_view ? depth_view->dsv : NULL;

    /* The DDI replaces all output bindings. With zero UAVs, explicitly clear
     * the previous UAV bindings through the combined API entry point. */
    (void)uav_range_start; (void)uav_range_size;
    if (num_uavs == 0)
        uav_start_slot = num_rtvs;
    if (uav_start_slot > D3D11_1_UAV_SLOT_COUNT ||
        num_uavs > D3D11_1_UAV_SLOT_COUNT - uav_start_slot)
        return;
    ID3D11UnorderedAccessView *uavs[D3D11_1_UAV_SLOT_COUNT] = {};
    for (UINT i = 0; i < num_uavs; ++i) {
        const TRITON_VIEW *v = uav_handles ? (const TRITON_VIEW *)uav_handles[i].pDrvPrivate : NULL;
        uavs[i] = v ? (ID3D11UnorderedAccessView *)v->uav : NULL;
    }
    ID3D11DeviceContext4_OMSetRenderTargetsAndUnorderedAccessViews(
        dev->context, num_rtvs, rtvs, dsv,
        uav_start_slot, num_uavs, uavs, num_uavs ? uav_initial_counts : NULL);
    /* Preserve writes to former targets and track the new output bindings for
     * later draws. */
    TRITON_RESOURCE_CORE *outputs[TRITON_BOUND_OUTPUT_MAX];
    UINT output_count = 0;
    for (UINT i = 0; i < num_rtvs + num_uavs; ++i) {
        const TRITON_VIEW *v = NULL;
        if (i < num_rtvs)
            v = rtv_handles ? (const TRITON_VIEW *)rtv_handles[i].pDrvPrivate : NULL;
        else
            v = uav_handles ? (const TRITON_VIEW *)uav_handles[i - num_rtvs].pDrvPrivate : NULL;
        TRITON_RESOURCE_CORE *r = v ? v->resource : NULL;
        if (r && (r->bind_flags & D3D10_DDI_BIND_PRESENT) &&
            output_count < TRITON_BOUND_OUTPUT_MAX)
            outputs[output_count++] = r;
    }
    for (UINT i = 0; i < dev->bound_output_count; ++i)
        triton_mark_written(dev, dev->bound_output[i]);
    for (UINT i = 0; i < output_count; ++i)
        dev->bound_output[i] = outputs[i];
    dev->bound_output_count = output_count;
    bool has_targets = dsv != NULL;
    for (UINT i = 0; i < num_rtvs; ++i)
        has_targets |= rtvs[i] != NULL;
    if (has_targets != dev->state.has_targets) {
        dev->state.has_targets = has_targets;
        dev->state.dirty |= TRITON_DIRTY_PS | TRITON_DIRTY_BLEND;
    }
}
