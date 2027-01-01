/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Create host resources through Neptune and export the textures that need
 * shared kernel allocations.
 */

#include "triton_resource_npt.h"
#include "triton_log.h"
#include "triton_shared_bridge.h"
#include "npt_shared_texture.h"

#include "virtio/virtio-gpu/virgl_hw.h"

/* ---------- D3D10/11 ---------- */

BOOL
triton_npt_refuses_format(PTRITON_DEVICE dev, DXGI_FORMAT format)
{
    /* Check format support before asynchronous creation. Otherwise a missing
     * host texture can first surface as device loss at Map. Video, palettized
     * and R1 formats without a Metal equivalent have no support bits. */
    return !triton_format_creatable(&dev->core, format);
}

void
triton_npt_primary_desc(const TRITON_RESOURCE_CORE *r, D3D11_TEXTURE2D_DESC *d)
{
    memset(d, 0, sizeof(*d));
    d->Width            = r->width;
    d->Height           = r->height;
    d->MipLevels        = 1;
    d->ArraySize        = 1;
    /* The host's shared textures reject *_SRGB and TYPELESS formats: a
     * primary of an sRGB back buffer is made of its UNORM base (gamma is
     * applied through sRGB views, which dxvk permits on UNORM textures via
     * its mutable view-format list). */
    d->Format           = (DXGI_FORMAT)npt_shared_texture_host_format(r->format);
    d->SampleDesc.Count = 1;
    d->Usage            = D3D11_USAGE_DEFAULT;
    d->BindFlags        = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    /* MISC_SHARED gives the texture exportable dedicated storage; the
     * vendor LINEAR_EXPORT bit (NPT_D3D11_MISC_LINEAR_EXPORT, dxvk's) says
     * the texture is scanned out, which on dxvk forces
     * DRM_FORMAT_MOD_LINEAR so the scanout consumer (QEMU, no modifier
     * plumbing) can import it.  The host passes it to a dxvk back end
     * only; the others export their own way.  SHADER_RESOURCE lets
     * copy/composite paths sample it. */
    d->MiscFlags        = D3D11_RESOURCE_MISC_SHARED | NPT_D3D11_MISC_LINEAR_EXPORT;
}

/* ---------- D3D12 ---------- */

D3D12_HEAP_FLAGS
t12_npt_export_heap_flags(void)
{
    /* SHARED so the host can CreateSharedHandle the resource for the blob
     * export, plus the host's private EXPORT_LINEAR_DMABUF flag: without it
     * the native shared descriptor build E_NOTIMPLs on OPTIMAL tiling. */
    return D3D12_HEAP_FLAG_ALLOW_DISPLAY | D3D12_HEAP_FLAG_SHARED |
           (D3D12_HEAP_FLAGS)NPT_D3D12_HEAP_FLAG_EXPORT_LINEAR_DMABUF;
}

/* ---------- the host's export as an allocation's private data ---------- */

/* Export the host texture behind resource_wrapper (a Neptune COM wrapper) as
 * its context's pending blob and fill the private data the kernel half
 * hands to pfnAllocateCb. */
BOOL
triton_npt_fill_shared_alloc(TRITON_ALLOC_PRIVATE *ap, void *resource_wrapper,
                             const TRITON_KM_SHARED_DESC *d, BOOL primary)
{
    memset(ap, 0, sizeof(*ap));

    struct triton_shared_texture_desc exp;
    memset(&exp, 0, sizeof(exp));
    if (!triton_shared_bridge_export_blob(resource_wrapper, &exp)) {
        TR_LOG("km: shared export failed %llux%u fmt=%d",
               (unsigned long long)d->width, d->height, (int)d->format);
        return FALSE;
    }
    if (exp.plane_count < 1 || exp.plane_count > 4) {
        TR_LOG("km: shared export has %u planes", exp.plane_count);
        return FALSE;
    }

    /* The export refuses a size of 0. */
    const UINT64 size = (exp.allocation_size + 4095ull) & ~4095ull;

    /* Every shared blob carries a texture description for the host's virgl
     * context: without one the kernel driver has nothing to type the blob
     * with when it is the source of a blt present or a scanout.  A
     * single-sample 2D texture is typed with its exact copy format, so the
     * blt reads it in the layout it was rendered in -- a primary too, whose
     * scanout formats it maps to themselves, and whose others (an FP16
     * flip-model buffer) it must not label 8-bit BGRA; anything else takes
     * the scanout mapping. */
    const uint32_t copy_fmt = (d->is_2d && d->sample_count <= 1)
        ? npt_shared_texture_virgl_copy_format(d->format) : 0;

    VIRTIO_WDDM_CreateAllocation *k = &ap->kmd;
    k->base.blob.tag         = VIRTIO_WDDM_ALLOCATE_BLOB_TAG;
    k->base.blob.id          = exp.blob_id;
    k->base.blob.mem         = VIRTIO_WDDM_BLOB_MEM_HOST3D;
    k->base.blob.flags       = VIRTIO_WDDM_BLOB_FLAG_SHAREABLE;
    k->base.blob.size        = size;
    k->base.blob.info.width  = (uint32_t)d->width;
    k->base.blob.info.height = d->height;
    k->base.blob.info.format =
        copy_fmt ? copy_fmt : npt_shared_texture_virgl_format(d->format);
    k->base.blob.info.bind   = VIRGL_BIND_RENDER_TARGET |
                               VIRGL_BIND_SAMPLER_VIEW |
                               VIRGL_BIND_SHARED |
                               (primary ? VIRGL_BIND_SCANOUT : 0);
    k->num_planes            = exp.plane_count;
    /* 0 is DRM_FORMAT_MOD_LINEAR, which the kernel driver's scanout and
     * the host's import (macOS: always linear) take it as. */
    k->modifier              = exp.modifier;
    for (UINT i = 0; i < exp.plane_count; i++) {
        k->planes[i].offset = exp.planes[i].offset;
        k->planes[i].stride = exp.planes[i].pitch;
        k->planes[i].size   = i == 0 ? size : 0;
    }

    ap->magic            = TRITON_ALLOC_MAGIC;
    ap->size             = sizeof(*ap);
    ap->width            = (UINT32)d->width;
    ap->height           = d->height;
    ap->mip_levels       = d->mip_levels ? d->mip_levels : 1;
    ap->array_size       = d->array_size ? d->array_size : 1;
    ap->format           = (UINT32)d->format;
    ap->sample_count     = d->sample_count ? d->sample_count : 1;
    ap->usage            = d->usage;
    ap->bind_flags       = d->bind_flags;
    ap->cpu_access_flags = d->cpu_access_flags;
    ap->misc_flags       = d->misc_flags;
    ap->texture_layout   = exp.texture_layout;
    ap->flags            = (primary ? TRITON_ALLOC_PRIMARY : 0u) |
                           (d->app_shared ? TRITON_ALLOC_APP_SHARED : 0u);
    ap->export_size     = exp.allocation_size;
    return TRUE;
}
