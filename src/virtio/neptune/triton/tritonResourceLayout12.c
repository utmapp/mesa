/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The layout of a texture the CPU reads: a host which maps its textures in
 * rows is asked for that layout, so what the application maps is what the
 * runtime's row-major description says.
 */

#include "triton12.h"
#include "tritonDdiMacros.h"
#include "tritonConvert12.h"
#include "triton_log.h"

/* A single-slice, single-mip TEXTURE2D: one plane of pixels with nothing
 * else to address.  Both the ROW_MAJOR layout rule and the host's shared-
 * surface path are limited to this shape. */
BOOL
t12IsSimpleTexture2D(const D3D12DDIARG_CREATERESOURCE_0003 *pRes)
{
    return pRes->ResourceType == D3D12DDI_RT_TEXTURE2D &&
           pRes->MipLevels <= 1 &&
           pRes->DepthOrArraySize <= 1;
}

/* Formats a ROW_MAJOR texture cannot take.  D3D12 forbids the YUV and
 * palettized video formats (D3D12_TEXTURE_LAYOUT), and depth formats exist
 * only for depth-stencil use, which the layout also forbids. */
static BOOL
t12RowMajorFormat(DXGI_FORMAT fmt)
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
t12RowMajorCapable(const D3D12DDIARG_CREATERESOURCE_0003 *pRes)
{
    return t12IsSimpleTexture2D(pRes) &&
           pRes->SampleDesc.Count <= 1 &&
           !(pRes->Flags & (D3D12DDI_RESOURCE_FLAG_0003_RENDER_TARGET |
                            D3D12DDI_RESOURCE_FLAG_0003_DEPTH_STENCIL)) &&
           t12RowMajorFormat(pRes->Format);
}

/* A texture on a CPU-visible heap -- committed, or placed on an app heap --
 * is reached by the runtime through the layout this driver reports (Map,
 * WriteToSubresource -- the UMA upload path), so it needs a linear layout:
 * only ROW_MAJOR has a CPU address.  The DDI does not say so -- the runtime
 * passes D3D12DDI_TL_UNDEFINED and expects the driver to know -- and
 * t12ResourceDesc maps UNDEFINED to D3D12_TEXTURE_LAYOUT_UNKNOWN, which
 * builds a host resource with an opaque swizzle and no mappable pointer.
 * When the host gives a texture no CPU address (its backend refuses
 * ROW_MAJOR textures; triton12CpuVisibleTextures) it stays opaque and
 * t12CheckResourceAllocationInfo reports it so. */
static void
t12ForceRowMajorOnCpuHeap(BOOL cpuVisibleTextures,
                          const D3D12DDIARG_CREATERESOURCE_0003 *pRes,
                          const D3D12_HEAP_PROPERTIES *pProps,
                          D3D12_RESOURCE_DESC *pDesc)
{
    if (!cpuVisibleTextures ||
        pDesc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        !t12RowMajorCapable(pRes))
        return;
    /* t12HeapProps always builds a CUSTOM heap, mapping the DDI's
     * CPUPageProperty by +1, so NOT_AVAILABLE is the only non-visible value
     * it can produce. */
    const BOOL cpuVisible =
        pProps->CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE ||
        pProps->CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
    if (cpuVisible)
        pDesc->Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
}

/* t12ForceRowMajorOnCpuHeap for a create on a heap with props, recording
 * the layout used in r->Desc: the allocation-info and subresource-info
 * DDIs answer from it, and the runtime refuses CPU access to a resource it
 * believes is swizzled. */
void
t12UseCpuLayout(PTRITON12_DEVICE p, PTRITON12_RESOURCE r,
                const D3D12DDIARG_CREATERESOURCE_0003 *pRes,
                const D3D12_HEAP_PROPERTIES *pProps, D3D12_RESOURCE_DESC *pDesc)
{
    t12ForceRowMajorOnCpuHeap(triton12CpuVisibleTextures(p->km.pAdapter), pRes,
                              pProps, pDesc);
    if (r && pDesc->Layout == D3D12_TEXTURE_LAYOUT_ROW_MAJOR &&
        pRes->ResourceType != D3D12DDI_RT_BUFFER)
        r->core.Desc.Layout = D3D12DDI_TL_ROW_MAJOR;
}
