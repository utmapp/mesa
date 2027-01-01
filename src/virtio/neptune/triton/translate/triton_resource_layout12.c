/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Compute CPU-visible texture layouts, including row pitches and subresource
 * offsets.
 */

#include "triton_core12.h"
#include "triton_ddi_macros.h"
#include "triton_convert12.h"
#include "triton_log.h"

/* A single-slice, single-mip TEXTURE2D: one plane of pixels with nothing
 * else to address.  Both the ROW_MAJOR layout rule and the host's shared-
 * surface path are limited to this shape. */
BOOL
t12_is_simple_texture2d(const D3D12DDIARG_CREATERESOURCE_0003 *res)
{
    return res->ResourceType == D3D12DDI_RT_TEXTURE2D &&
           res->MipLevels <= 1 &&
           res->DepthOrArraySize <= 1;
}

/* Formats a ROW_MAJOR texture cannot take.  D3D12 forbids the YUV and
 * palettized video formats (D3D12_TEXTURE_LAYOUT), and depth formats exist
 * only for depth-stencil use, which the layout also forbids. */
static BOOL
t12_row_major_format(DXGI_FORMAT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_AYUV: case DXGI_FORMAT_Y410: case DXGI_FORMAT_Y416:
    case DXGI_FORMAT_NV12: case DXGI_FORMAT_P010: case DXGI_FORMAT_P016:
    case DXGI_FORMAT_420_OPAQUE: case DXGI_FORMAT_YUY2:
    case DXGI_FORMAT_Y210: case DXGI_FORMAT_Y216: case DXGI_FORMAT_NV11:
    case DXGI_FORMAT_AI44: case DXGI_FORMAT_IA44: case DXGI_FORMAT_P8:
    case DXGI_FORMAT_A8P8: case DXGI_FORMAT_P208: case DXGI_FORMAT_V208:
    case DXGI_FORMAT_V408:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_D16_UNORM:
        return FALSE;
    default:
        return TRUE;
    }
}

/* The only shape and formats D3D12 permits a ROW_MAJOR -- and therefore
 * CPU-accessible -- texture to have.  Anything else (mipped, arrayed,
 * volume, multisampled, a render/depth target, or a format above) can only
 * be laid out opaquely, so answering ROW_MAJOR for it would describe a
 * resource that cannot exist. */
BOOL
t12_row_major_capable(const D3D12DDIARG_CREATERESOURCE_0003 *res)
{
    return t12_is_simple_texture2d(res) &&
           res->SampleDesc.Count <= 1 &&
           !(res->Flags & (D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET |
                           D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL)) &&
           t12_row_major_format(res->Format);
}

/* A texture on a CPU-visible heap -- committed, or placed on an app heap --
 * is reached by the runtime through the layout this driver reports (Map,
 * WriteToSubresource -- the UMA upload path), so it needs a linear layout:
 * only ROW_MAJOR has a CPU address.  The DDI does not say so -- the runtime
 * passes D3D12DDI_TL_UNDEFINED and expects the driver to know -- and
 * t12_resource_desc maps UNDEFINED to D3D12_TEXTURE_LAYOUT_UNKNOWN, which
 * builds a host resource with an opaque swizzle and no mappable pointer.
 * When the back end gives a texture no CPU address (it refuses ROW_MAJOR
 * textures there; row_major_on_cpu_heap) it stays opaque and
 * t12_check_resource_allocation_info_impl reports it so. */
static void
t12_force_row_major_on_cpu_heap(BOOL cpu_visible_textures,
                                const D3D12DDIARG_CREATERESOURCE_0003 *res,
                                const D3D12_HEAP_PROPERTIES *props,
                                D3D12_RESOURCE_DESC *desc)
{
    if (!cpu_visible_textures ||
        desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        !t12_row_major_capable(res))
        return;
    /* t12_heap_props always builds a CUSTOM heap, mapping the DDI's
     * CPUPageProperty by +1, so NOT_AVAILABLE is the only non-visible value
     * it can produce. */
    const BOOL cpu_visible =
        props->CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE ||
        props->CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
    if (cpu_visible)
        desc->Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
}

/* t12_force_row_major_on_cpu_heap for a create on a heap with props, recording
 * the layout used in r->desc: the allocation-info and subresource-info
 * DDIs answer from it, and the runtime refuses CPU access to a resource it
 * believes is swizzled. */
void
t12_resource_layout(TRITON12_DEVICE_CORE *p, TRITON12_RESOURCE_CORE *r,
                    const D3D12DDIARG_CREATERESOURCE_0003 *res,
                    const D3D12_HEAP_PROPERTIES *props,
                    D3D12_RESOURCE_DESC *desc)
{
    t12_force_row_major_on_cpu_heap(p->row_major_on_cpu_heap, res, props, desc);
    if (r && desc->Layout == D3D12_TEXTURE_LAYOUT_ROW_MAJOR &&
        res->ResourceType != D3D12DDI_RT_BUFFER)
        r->desc.Layout = D3D12DDI_TL_ROW_MAJOR;
}
