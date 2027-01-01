/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D11 operations on existing resources, including mapping and layout
 * queries.
 */

#include "triton_core.h"
#include "triton_ddi_macros.h"
#include "triton_convert.h"
#include "triton_log.h"

#include <stdlib.h>

/* The initial data of a create, as the API takes it.  NULL in *data when
 * the create has none; E_OUTOFMEMORY when the array cannot be allocated. */
HRESULT
triton_build_init_data(const D3D11DDIARG_CREATERESOURCE *a,
                       D3D11_SUBRESOURCE_DATA **data)
{
    *data = NULL;
    if (!a->pInitialDataUP) return S_OK;
    /* Subresource count is MipLevels * ArraySize. A cube may arrive with
     * ArraySize==0 meaning one 6-face cube; triton_translate_resource_desc
     * substitutes 6 for the desc, so mirror that here or the faces would
     * be created without their supplied initial data. */
    UINT array_size = a->ArraySize;
    if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE && array_size == 0)
        array_size = 6;
    const UINT count = a->MipLevels * array_size;
    if (count == 0) return S_OK;
    D3D11_SUBRESOURCE_DATA *p = malloc(count * sizeof(D3D11_SUBRESOURCE_DATA));
    if (!p) return E_OUTOFMEMORY;
    for (UINT i = 0; i < count; ++i) {
        p[i].pSysMem          = a->pInitialDataUP[i].pSysMem;
        p[i].SysMemPitch      = a->pInitialDataUP[i].SysMemPitch;
        p[i].SysMemSlicePitch = a->pInitialDataUP[i].SysMemSlicePitch;
    }
    *data = p;
    return S_OK;
}

void
triton_free_init_data(D3D11_SUBRESOURCE_DATA *data)
{
    free(data);
}

HRESULT
triton_translate_resource_desc(const D3D11DDIARG_CREATERESOURCE *args,
                               TRITON_RESOURCE_DESC *desc)
{
    memset(desc, 0, sizeof(*desc));
    switch (args->ResourceDimension) {
    case D3D10DDIRESOURCE_BUFFER:
    case D3D11DDIRESOURCE_BUFFEREX:
        desc->dimension = D3D11_RESOURCE_DIMENSION_BUFFER;
        CONVERT_DISPATCH(BUFFER_DESC, D3D11DDIARG, D3D11, args, &desc->buffer);
        return S_OK;
    case D3D10DDIRESOURCE_TEXTURE1D:
        desc->dimension = D3D11_RESOURCE_DIMENSION_TEXTURE1D;
        CONVERT_DISPATCH(TEXTURE1D_DESC, D3D11DDIARG, D3D11, args, &desc->texture1d);
        return S_OK;
    case D3D10DDIRESOURCE_TEXTURE2D:
        desc->dimension = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
        CONVERT_DISPATCH(TEXTURE2D_DESC, D3D11DDIARG, D3D11, args, &desc->texture2d);
        return S_OK;
    case D3D10DDIRESOURCE_TEXTURECUBE:
        desc->dimension = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
        CONVERT_DISPATCH(TEXTURECUBE_DESC, D3D11DDIARG, D3D11, args, &desc->texture2d);
        return S_OK;
    case D3D10DDIRESOURCE_TEXTURE3D:
        desc->dimension = D3D11_RESOURCE_DIMENSION_TEXTURE3D;
        CONVERT_DISPATCH(TEXTURE3D_DESC, D3D11DDIARG, D3D11, args, &desc->texture3d);
        return S_OK;
    default:
        return E_INVALIDARG;
    }
}

/* The fields of a new resource which its description gives.  The size is
 * that of the first mip. */
void
triton_resource_core_init(TRITON_RESOURCE_CORE *r,
                          const D3D11DDIARG_CREATERESOURCE *args,
                          D3D10DDI_HRTRESOURCE rt_resource)
{
    r->rt_resource = rt_resource;
    r->format      = args->Format;
    r->mip_levels  = args->MipLevels;
    r->array_size  = args->ArraySize;
    r->bind_flags  = args->BindFlags;
    r->misc_flags  = args->MiscFlags;
    r->map_flags   = args->MapFlags;
    r->usage       = args->Usage;
    r->sample_desc = args->SampleDesc;
    r->byte_stride = args->ByteStride;
    r->resource    = NULL;
    r->host_format = r->format;
    r->host_render_target = false;
    r->host_mutable = false;
    list_inithead(&r->views);
    if (args->pMipInfoList) {
        r->width  = args->pMipInfoList[0].TexelWidth;
        r->height = args->pMipInfoList[0].TexelHeight;
        r->depth  = args->pMipInfoList[0].TexelDepth;
    } else {
        r->width = r->height = r->depth = 0;
    }
}

/* The fields of an opened 2D texture which its description gives: the
 * open's counterpart of triton_resource_core_init, for a winsys which opens
 * the object itself (a texture another device or process shared) and sets
 * resource to it. */
void
triton_resource_core_init_opened(TRITON_RESOURCE_CORE *r,
                                 const D3D11_TEXTURE2D_DESC *desc,
                                 D3D10DDI_HRTRESOURCE rt_resource)
{
    r->rt_resource = rt_resource;
    r->format      = desc->Format;
    r->width       = desc->Width;
    r->height      = desc->Height;
    r->depth       = 1;
    r->mip_levels  = desc->MipLevels ? desc->MipLevels : 1;
    r->array_size  = desc->ArraySize ? desc->ArraySize : 1;
    r->bind_flags  = desc->BindFlags;
    r->misc_flags  = desc->MiscFlags;
    r->map_flags   = 0;
    r->usage       = (UINT)desc->Usage; /* the DDI and API values agree */
    r->sample_desc.Count   = desc->SampleDesc.Count ? desc->SampleDesc.Count : 1;
    r->sample_desc.Quality = desc->SampleDesc.Quality;
    r->byte_stride = 0;
    r->resource    = NULL;
    r->host_format = r->format;
    r->host_render_target = false;
    r->host_mutable = false;
    list_inithead(&r->views);
}

/* Create the host object of a resource as its description says, a 2D
 * texture with the bind and misc flags the caller adds to it. */
HRESULT
triton_resource_create_host(TRITON_DEVICE_CORE *dev, TRITON_RESOURCE_CORE *r,
                            const D3D11DDIARG_CREATERESOURCE *args,
                            UINT extra_bind, UINT extra_misc)
{
    TRITON_RESOURCE_DESC desc;
    HRESULT hr = triton_translate_resource_desc(args, &desc);
    if (FAILED(hr)) {
        TR_LOG("CreateResource: unsupported resource dimension");
        return hr;
    }
    if (args->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) {
        desc.texture2d.BindFlags |= extra_bind;
        desc.texture2d.MiscFlags |= extra_misc;
    }
    D3D11_SUBRESOURCE_DATA *init_data;
    hr = triton_build_init_data(args, &init_data);
    if (FAILED(hr))
        return hr;

    switch (desc.dimension) {
    case D3D11_RESOURCE_DIMENSION_BUFFER: {
        ID3D11Buffer *buf = NULL;
        hr = ID3D11Device5_CreateBuffer(dev->device, &desc.buffer, init_data, &buf);
        if (SUCCEEDED(hr) && buf) r->resource = (ID3D11Resource *)buf;
        break;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D: {
        ID3D11Texture1D *tex = NULL;
        hr = ID3D11Device5_CreateTexture1D(dev->device, &desc.texture1d, init_data, &tex);
        if (SUCCEEDED(hr) && tex) r->resource = (ID3D11Resource *)tex;
        break;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
        ID3D11Texture2D *tex = NULL;
        hr = ID3D11Device5_CreateTexture2D(dev->device, &desc.texture2d, init_data, &tex);
        if (SUCCEEDED(hr) && tex) r->resource = (ID3D11Resource *)tex;
        break;
    }
    default: {
        ID3D11Texture3D *tex = NULL;
        hr = ID3D11Device5_CreateTexture3D(dev->device, &desc.texture3d, init_data, &tex);
        if (SUCCEEDED(hr) && tex) r->resource = (ID3D11Resource *)tex;
        break;
    }
    }

    triton_free_init_data(init_data);

    if (SUCCEEDED(hr) && !r->resource)
        hr = E_OUTOFMEMORY;
    return hr;
}

void APIENTRY
triton_resource_map(D3D10DDI_HDEVICE device, D3D10DDI_HRESOURCE resource,
                    UINT subresource, D3D10_DDI_MAP map_type, UINT flags,
                    D3D10DDI_MAPPED_SUBRESOURCE *mapped)
{
    TRITON_DEVICE_CORE *  dev = (TRITON_DEVICE_CORE *)device.pDrvPrivate;
    TRITON_RESOURCE_CORE *r   = (TRITON_RESOURCE_CORE *)(resource.pDrvPrivate);
    if (!mapped) return;

    UINT map_flags = 0;
    if (flags & D3D10_DDI_MAP_FLAG_DONOTWAIT) map_flags |= D3D11_MAP_FLAG_DO_NOT_WAIT;

    D3D11_MAPPED_SUBRESOURCE m = {};
    HRESULT hr = ID3D11DeviceContext4_Map(dev->context, r->resource, subresource,
                                          (D3D11_MAP)map_type, map_flags, &m);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
        /* DO_NOT_WAIT + GPU busy: propagate to runtime so the app gets the
         * DXGI status from the next API call instead of reading garbage. */
        triton_set_error(dev, DXGI_DDI_ERR_WASSTILLDRAWING);
        mapped->pData = NULL;
        mapped->RowPitch = mapped->DepthPitch = 0;
        return;
    }
    if (FAILED(hr)) {
        /* Map permits only WASSTILLDRAWING and DEVICEREMOVED on failure. Log
         * unexpected failures and report removal because the application has
         * no usable pointer. */
        TR_LOG("Map: sub=%u type=%u flags=0x%x hr=0x%08lx", subresource,
               (unsigned)map_type, flags, hr);
        triton_set_error(dev, D3DDDIERR_DEVICEREMOVED);
        mapped->pData = NULL;
        mapped->RowPitch = mapped->DepthPitch = 0;
        return;
    }
    if (map_type != D3D10_DDI_MAP_READ)
        triton_mark_written(dev, r);
    mapped->pData       = m.pData;
    mapped->RowPitch    = m.RowPitch;
    mapped->DepthPitch  = m.DepthPitch;
}

/* UpdateSubresourceUP, the copies, ResolveSubresource and the binding of
 * constant buffers are generated: gen/triton_ddi_gen.py. */
/* Tiled resources are not offered (D3DWDDM1_3DDICAPS_D3D11_OPTIONS1 reports
 * no tier), so the runtime never creates one and the tile DDIs are never
 * reached; GetMipPacking still answers "no packed mips". */
void APIENTRY
triton_get_mip_packing(D3D10DDI_HDEVICE device, D3D10DDI_HRESOURCE tiled_res,
                       UINT *num_packed_mips, UINT *num_tiles_for_packed_mips)
{
    (void)device; (void)tiled_res;
    if (num_packed_mips)           *num_packed_mips = 0;
    if (num_tiles_for_packed_mips) *num_tiles_for_packed_mips = 0;
}

void APIENTRY
triton_get_resource_layout(D3D10DDI_HDEVICE device, D3D10DDI_HRESOURCE resource, UINT subresource_count,
                           D3DKMT_HANDLE *allocation,
                           D3DWDDM2_0DDI_TEXTURE_LAYOUT *layout,
                           UINT *mip_level_swizzle_transition,
                           D3DWDDM2_0DDI_SUBRESOURCE_LAYOUT *subresources)
{
    TR_STUB("GetResourceLayout (no D3D11 equivalent)");
    if (allocation)                   *allocation = 0;
    if (layout)                       *layout = D3DWDDM2_0DDI_TL_UNDEFINED;
    if (mip_level_swizzle_transition) *mip_level_swizzle_transition = 0;
    if (subresources)
        memset(subresources, 0, subresource_count * sizeof(*subresources));
}

void APIENTRY
triton_set_hardware_protection(D3D10DDI_HDEVICE device, D3D10DDI_HRESOURCE resource, BOOL flag)
{
    TR_STUB("SetHardwareProtection (no D3D11 equivalent)");
}

void APIENTRY
triton_set_hardware_protection_state(D3D10DDI_HDEVICE device, BOOL flag)
{
    TR_STUB("SetHardwareProtectionState (no D3D11 equivalent)");
}

/* D3D11 tracks hazards on the immediate context; nothing to do here. */

void APIENTRY
triton_resource_read_after_write_hazard(D3D10DDI_HDEVICE device, D3D10DDI_HRESOURCE resource)
{
    (void)device; (void)resource;
}

void APIENTRY
triton_shader_resource_view_read_after_write_hazard(D3D10DDI_HDEVICE device,
                                                    D3D10DDI_HSHADERRESOURCEVIEW srv,
                                                    D3D10DDI_HRESOURCE resource)
{
    (void)device; (void)srv; (void)resource;
}
