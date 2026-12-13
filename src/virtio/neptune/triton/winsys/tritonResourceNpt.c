/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The Neptune half of resource creation: what a create does because the
 * D3D implementation underneath is a Neptune host's.  The kernel half
 * (tritonResourceKm.c, tritonResourceKm12.c, tritonPresent12.c) decides
 * what is a primary, what is shared, which surface needs a companion, and
 * makes the kernel allocations; it asks this half what to ask of the host
 * and how the host's export of a texture reads as an allocation's private
 * data.
 *
 * The two halves are files of one winsys rather than libraries of their
 * own: the kernel half's allocation is made of the host's export, which
 * only the Neptune client can make, and a winsys on another D3D
 * implementation (virtio-d3d11's on dxvk) has a kernel half of its own
 * shape for the same reason (a VkImage's export).  What another winsys can
 * reuse as it is is the kernel-call library (util/wddm) under both.
 */

#include "tritonResourceNpt.h"
#include "triton_log.h"
#include "tritonSharedBridge.h"
#include "npt_shared_texture.h"

#include "virtio/virtio-gpu/virgl_hw.h"

/* ---------- D3D10/11 ---------- */

BOOL
tritonNptRefusesFormat(PTRITON_DEVICE pD, DXGI_FORMAT Format)
{
    /* A host create is asynchronous and reports nothing back, so a texture
     * whose format the host cannot make must be refused here: forwarded,
     * the app holds a texture that never existed, its first Map comes back
     * DEVICE_REMOVED, and a test then recreates its device per case until
     * the host GPU runs out of memory.  The video, palettized and R1
     * formats have no Metal pixel format and report no support bits at
     * all. */
    return !tritonFormatCreatable(&pD->core, Format);
}

void
tritonNptPrimaryDesc(const TRITON_RESOURCE_CORE *r, D3D11_TEXTURE2D_DESC *d)
{
    memset(d, 0, sizeof(*d));
    d->Width            = r->Width;
    d->Height           = r->Height;
    d->MipLevels        = 1;
    d->ArraySize        = 1;
    /* The host's shared textures reject *_SRGB and TYPELESS formats: a
     * primary of an sRGB back buffer is made of its UNORM base (gamma is
     * applied through sRGB views, which dxvk permits on UNORM textures via
     * its mutable view-format list). */
    d->Format           = (DXGI_FORMAT)npt_shared_texture_host_format(r->Format);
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
t12NptExportHeapFlags(void)
{
    /* SHARED so the host can CreateSharedHandle the resource for the blob
     * export, plus the host's private EXPORT_LINEAR_DMABUF flag: without it
     * the native shared descriptor build E_NOTIMPLs on OPTIMAL tiling. */
    return D3D12_HEAP_FLAG_ALLOW_DISPLAY | D3D12_HEAP_FLAG_SHARED |
           (D3D12_HEAP_FLAGS)NPT_D3D12_HEAP_FLAG_EXPORT_LINEAR_DMABUF;
}

/* ---------- the host's export as an allocation's private data ---------- */

/* Export the host texture behind pResourceWrapper (a Neptune COM wrapper) as
 * its context's pending blob and fill the private data the kernel half
 * hands to pfnAllocateCb. */
BOOL
tritonNptFillSharedAlloc(TRITON_ALLOC_PRIVATE *ap, void *pResourceWrapper,
                         const TRITON_KM_SHARED_DESC *d, BOOL primary)
{
    memset(ap, 0, sizeof(*ap));

    struct triton_shared_texture_desc exp;
    memset(&exp, 0, sizeof(exp));
    if (!tritonSharedBridgeExportBlob(pResourceWrapper, &exp)) {
        TR_LOG("km: shared export failed %llux%u fmt=%d",
               (unsigned long long)d->Width, d->Height, (int)d->Format);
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
    const uint32_t copyFmt = (d->Is2D && d->SampleCount <= 1)
        ? npt_shared_texture_virgl_copy_format(d->Format) : 0;

    VIRTIO_WDDM_CreateAllocation *k = &ap->Kmd;
    k->base.blob.tag         = VIRTIO_WDDM_ALLOCATE_BLOB_TAG;
    k->base.blob.id          = exp.blob_id;
    k->base.blob.mem         = VIRTIO_WDDM_BLOB_MEM_HOST3D;
    k->base.blob.flags       = VIRTIO_WDDM_BLOB_FLAG_SHAREABLE;
    k->base.blob.size        = size;
    k->base.blob.info.width  = (uint32_t)d->Width;
    k->base.blob.info.height = d->Height;
    k->base.blob.info.format =
        copyFmt ? copyFmt : npt_shared_texture_virgl_format(d->Format);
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

    ap->Magic          = TRITON_ALLOC_MAGIC;
    ap->Size           = sizeof(*ap);
    ap->Width          = (UINT32)d->Width;
    ap->Height         = d->Height;
    ap->MipLevels      = d->MipLevels ? d->MipLevels : 1;
    ap->ArraySize      = d->ArraySize ? d->ArraySize : 1;
    ap->Format         = (UINT32)d->Format;
    ap->SampleCount    = d->SampleCount ? d->SampleCount : 1;
    ap->Usage          = d->Usage;
    ap->BindFlags      = d->BindFlags;
    ap->CpuAccessFlags = d->CpuAccessFlags;
    ap->MiscFlags      = d->MiscFlags;
    ap->TextureLayout  = exp.texture_layout;
    ap->Flags          = (primary ? TRITON_ALLOC_PRIMARY : 0u) |
                         (d->AppShared ? TRITON_ALLOC_APP_SHARED : 0u);
    ap->ExportSize     = exp.allocation_size;
    return TRUE;
}

