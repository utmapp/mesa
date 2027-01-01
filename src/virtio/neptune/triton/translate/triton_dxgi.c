/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * DXGI DDI entry points shared by the Direct3D drivers. Delegate
 * device-specific presentation and resource operations to the winsys.
 */

#include "triton_core.h"
#include "triton_log.h"

#include <dxgiddi.h>

/* Call pfnPerformAmortizedProcessingCb at submission to drain the runtime's
 * pending Destroy calls. Otherwise RotateResourceIdentities can rebuild
 * released back buffer views on every flip. The callback can reenter the
 * driver's Destroy entry points. */
static HRESULT
frame_done(TRITON_DEVICE_CORE *dev, HRESULT hr)
{
   if (SUCCEEDED(hr))
      dev->um_callbacks->pfnPerformAmortizedProcessingCb(dev->rt_core_layer);
   return hr;
}

/* A presentation blit has no subsequent pfnPresentCb. Order the next kernel
 * packet after GPU completion here. Submit other blits promptly because
 * another device may read the destination. */
static HRESULT
blt_done(TRITON_DEVICE_CORE *dev, DXGI_DDI_ARG_BLT_FLAGS flags)
{
   if (flags.Present)
      return frame_done(dev, dev->winsys->sync(dev));
   dev->winsys->flush(dev);
   return S_OK;
}

/* The handles of the DXGI DDI are the D3D11 DDI's pDrvPrivate. */
static HRESULT
present(DXGI_DDI_HDEVICE device, DXGI_DDI_HRESOURCE src_handle, DXGI_DDI_HRESOURCE dst,
        void *dxgi_context)
{
   TRITON_DEVICE_CORE *dev = (TRITON_DEVICE_CORE *)(uintptr_t)device;
   TRITON_RESOURCE_CORE *src = (TRITON_RESOURCE_CORE *)(uintptr_t)src_handle;
   if (!dev || !src)
      return E_INVALIDARG;
   return frame_done(dev, dev->winsys->present(dev, src,
                                               (TRITON_RESOURCE_CORE *)(uintptr_t)dst,
                                               dxgi_context));
}

static HRESULT APIENTRY
triton_dxgi_present(DXGI_DDI_ARG_PRESENT *args)
{
   if (!args)
      return E_INVALIDARG;
   return present(args->hDevice, args->hSurfaceToPresent, args->hDstResource,
                  args->pDXGIContext);
}

static HRESULT APIENTRY
triton_dxgi_present1(DXGI_DDI_ARG_PRESENT1 *args)
{
   /* The first surface is the primary plane; the others are stereo. */
   if (!args || !args->SurfacesToPresent || !args->phSurfacesToPresent)
      return E_INVALIDARG;
   return present(args->hDevice, args->phSurfacesToPresent[0].hSurface,
                  args->hDstResource, args->pDXGIContext);
}

static HRESULT APIENTRY
triton_dxgi_get_gamma_caps(DXGI_DDI_ARG_GET_GAMMA_CONTROL_CAPS *args)
{
   if (!args || !args->pGammaCapabilities) return E_INVALIDARG;
   /* Identity gamma: no scale/offset support and no control points, so the
    * runtime does not attempt gamma programming on this adapter. */
   DXGI_GAMMA_CONTROL_CAPABILITIES *c = args->pGammaCapabilities;
   c->ScaleAndOffsetSupported = FALSE;
   c->MaxConvertedValue       = 1.0f;
   c->MinConvertedValue       = 0.0f;
   c->NumGammaControlPoints   = 0;
   return S_OK;
}

static HRESULT APIENTRY
triton_dxgi_set_display_mode(DXGI_DDI_ARG_SETDISPLAYMODE *args)
{
   TRITON_DEVICE_CORE *dev = args ? (TRITON_DEVICE_CORE *)(uintptr_t)args->hDevice : NULL;
   TRITON_RESOURCE_CORE *r = args ? (TRITON_RESOURCE_CORE *)(uintptr_t)args->hResource : NULL;
   if (!dev || !r)
      return E_INVALIDARG;
   return frame_done(dev, dev->winsys->set_display_mode(dev, r));
}

static HRESULT APIENTRY
triton_dxgi_set_resource_priority(DXGI_DDI_ARG_SETRESOURCEPRIORITY *args)
{
   (void)args;
   /* Priority is advisory; the KMD WDDM scheduler is free to ignore it. */
   return S_OK;
}

static HRESULT APIENTRY
triton_dxgi_query_resource_residency(DXGI_DDI_ARG_QUERYRESOURCERESIDENCY *args)
{
   if (!args || !args->pStatus) return E_INVALIDARG;
   TRITON_DEVICE_CORE *dev = (TRITON_DEVICE_CORE *)(uintptr_t)args->hDevice;
   if (!dev) return E_INVALIDARG;
   for (UINT i = 0; i < args->Resources; i++) {
      TRITON_RESOURCE_CORE *r = args->pResources
         ? (TRITON_RESOURCE_CORE *)(uintptr_t)args->pResources[i] : NULL;
      D3DDDI_RESIDENCYSTATUS status = D3DDDI_RESIDENCYSTATUS_RESIDENTINGPUMEMORY;
      const HRESULT hr = r ? dev->winsys->query_residency(dev, r, &status) : S_OK;
      if (FAILED(hr))
         return hr;
      switch (status) {
      case D3DDDI_RESIDENCYSTATUS_RESIDENTINSHAREDMEMORY:
         args->pStatus[i] = DXGI_DDI_RESIDENCY_RESIDENT_IN_SHARED_MEMORY;
         break;
      case D3DDDI_RESIDENCYSTATUS_NOTRESIDENT:
         args->pStatus[i] = DXGI_DDI_RESIDENCY_EVICTED_TO_DISK;
         break;
      default:
         args->pStatus[i] = DXGI_DDI_RESIDENCY_FULLY_RESIDENT;
         break;
      }
   }
   return S_OK;
}

/* Rotate storage one position, moving the first allocation to the last
 * resource. */
static HRESULT APIENTRY
triton_dxgi_rotate_resource_identities(DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES *args)
{
   if (!args)
      return E_INVALIDARG;
   TRITON_DEVICE_CORE *dev = (TRITON_DEVICE_CORE *)(uintptr_t)args->hDevice;
   TRITON_RESOURCE_CORE *const *res = (TRITON_RESOURCE_CORE *const *)args->pResources;
   const UINT n = args->Resources;
   if (!dev || n <= 1 || !res)
      return S_OK;

   for (UINT i = 0; i < n; ++i) {
      if (!res[i] || !res[i]->resource) {
         TR_LOG("RotateResourceIdentities: buffer %u has no backing; "
                "flip chain left unrotated", i);
         return S_OK;
      }
   }

   /* Flush pending writes before rotating allocation identities. Present
    * already accounted for bound outputs, so reporting those alone would
    * create an unnecessary submission per frame. */
   if (dev->written_count)
      dev->winsys->flush(dev);

   const TRITON_RESOURCE_CORE first = *res[0];
   for (UINT i = 0; i < n; ++i) {
      const TRITON_RESOURCE_CORE *from = i + 1 < n ? res[i + 1] : &first;
      res[i]->resource = from->resource;
      res[i]->host_format = from->host_format;
      res[i]->host_render_target = from->host_render_target;
      res[i]->host_mutable = from->host_mutable;
   }
   dev->winsys->rotate_resources(dev, res, n);

   /* Host views wrapping these resources still target the pre-rotation
    * textures; rebuild them in place. */
   for (UINT i = 0; i < n; ++i)
      triton_resource_recreate_views(dev, res[i]);

   /* Have the runtime replay current bindings through the DDI so the
    * host context picks up the recreated views ("the driver might be
    * required to reapply currently bound views" -- MSDN). */
   const D3D11DDI_CORELAYER_DEVICECALLBACKS *cb = dev->um_callbacks;
   const UINT srvs = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
   cb->pfnStateVsSrvCb(dev->rt_core_layer, 0, srvs);
   cb->pfnStateGsSrvCb(dev->rt_core_layer, 0, srvs);
   cb->pfnStatePsSrvCb(dev->rt_core_layer, 0, srvs);
   cb->pfnStateHsSrvCb(dev->rt_core_layer, 0, srvs);
   cb->pfnStateDsSrvCb(dev->rt_core_layer, 0, srvs);
   cb->pfnStateCsSrvCb(dev->rt_core_layer, 0, srvs);
   cb->pfnStateCsUavCb(dev->rt_core_layer, 0, D3D11_1_UAV_SLOT_COUNT);
   cb->pfnStateOmRenderTargetsCb(dev->rt_core_layer);
   return S_OK;
}

/* The extent of a texture subresource's mip. */
static void
triton_dxgi_subresource_extent(const TRITON_RESOURCE_CORE *r, UINT subresource, UINT *width, UINT *height)
{
   const UINT mip = subresource % (r->mip_levels ? r->mip_levels : 1);
   *width = r->width   >> mip ? r->width  >> mip : 1;
   *height = r->height >> mip ? r->height >> mip : 1;
}

/* Shared body for Blt and Blt1.  Blt has no explicit source rectangle
 * (the whole source subresource is the implied src); Blt1 passes one. */
static HRESULT
triton_dxgi_blt_common(DXGI_DDI_HDEVICE device,
                       DXGI_DDI_HRESOURCE dst_handle, UINT dst_subresource,
                       UINT dst_left, UINT dst_top, UINT dst_right, UINT dst_bottom,
                       DXGI_DDI_HRESOURCE src_handle, UINT src_subresource,
                       UINT src_left, UINT src_top, UINT src_right, UINT src_bottom,
                       DXGI_DDI_ARG_BLT_FLAGS flags, DXGI_DDI_MODE_ROTATION rotate)
{
   TRITON_DEVICE_CORE        *dev = (TRITON_DEVICE_CORE *)(uintptr_t)device;
   TRITON_RESOURCE_CORE      *dst = (TRITON_RESOURCE_CORE *)(uintptr_t)dst_handle;
   TRITON_RESOURCE_CORE      *src = (TRITON_RESOURCE_CORE *)(uintptr_t)src_handle;
   if (!dev || !dev->context || !dst || !src || !dst->resource || !src->resource)
      return E_INVALIDARG;

   /* Keep both rectangles inside their subresources: an inverted or
    * oversized source would wrap the extents below and reach the host as
    * an out-of-bounds box.  An empty destination stays "no rectangle". */
   if (!flags.Resolve) {
      UINT w, h;
      triton_dxgi_subresource_extent(src, src_subresource, &w, &h);
      src_right  = src_right  < w ? src_right  : w;
      src_bottom = src_bottom < h ? src_bottom : h;
      triton_dxgi_subresource_extent(dst, dst_subresource, &w, &h);
      dst_right  = dst_right  < w ? dst_right  : w;
      dst_bottom = dst_bottom < h ? dst_bottom : h;
      if (src_left >= src_right || src_top >= src_bottom)
         return E_INVALIDARG;
   }

   /* MSAA resolve blt. */
   if (flags.Resolve) {
      ID3D11DeviceContext4_ResolveSubresource(dev->context,
                                              dst->resource, dst_subresource,
                                              src->resource, src_subresource,
                                              (DXGI_FORMAT)dst->format);
      triton_mark_written(dev, dst);
      return blt_done(dev, flags);
   }

   /* A blt with no destination rectangle which has to be drawn -- a rotated
    * display mode, a stretch or a conversion, which a copy cannot do (it
    * copies zeros across format families) -- draws into the whole
    * destination. */
   if ((rotate == DXGI_DDI_MODE_ROTATION_ROTATE90 ||
        rotate == DXGI_DDI_MODE_ROTATION_ROTATE180 ||
        rotate == DXGI_DDI_MODE_ROTATION_ROTATE270 ||
        flags.Stretch || flags.Convert ||
        src->format != dst->format) &&
       (dst_right <= dst_left || dst_bottom <= dst_top)) {
      UINT dw, dh;
      triton_dxgi_subresource_extent(dst, dst_subresource, &dw, &dh);
      dst_left = dst_top = 0;
      dst_right = dw;
      dst_bottom = dh;
   }

   const UINT dst_w = (dst_right  > dst_left) ? dst_right  - dst_left : 0;
   const UINT dst_h = (dst_bottom > dst_top)  ? dst_bottom - dst_top  : 0;

   D3D11_BOX box;
   box.left   = src_left;
   box.top    = src_top;
   box.front  = 0;
   box.right  = src_right;
   box.bottom = src_bottom;
   box.back   = 1;

   /* Stretching and cross-format blts cannot ride CopySubresourceRegion:
    * it has no stretch semantics, and the host silently copies ZEROS
    * between different format families (the blt-model exclusive-fullscreen
    * present is exactly such a blt -- see triton_blt_stretch).  Route
    * them through the winsys's blit or the driver's draw; same-format
    * 1:1 blts (DWM's redirection copies) keep the plain copy below. */
   {
      const UINT bw = box.right  - box.left;
      const UINT bh = box.bottom - box.top;
      /* A rotated display mode: the picture is turned on its way to the
       * primary, which a copy cannot do. */
      const BOOL turned = rotate == DXGI_DDI_MODE_ROTATION_ROTATE90 ||
                          rotate == DXGI_DDI_MODE_ROTATION_ROTATE180 ||
                          rotate == DXGI_DDI_MODE_ROTATION_ROTATE270;
      const BOOL need_stretch = flags.Stretch || flags.Convert || turned ||
                                (dst_w && bw != dst_w) ||
                                (dst_h && bh != dst_h) ||
                                src->format != dst->format;
      if (need_stretch && dst_w && dst_h && bw && bh &&
          src->sample_desc.Count <= 1 && dst->sample_desc.Count <= 1) {
         const RECT dst_rect = { (LONG)dst_left, (LONG)dst_top,
                                 (LONG)dst_right, (LONG)dst_bottom };
         const RECT src_rect = { (LONG)box.left, (LONG)box.top,
                                 (LONG)box.right, (LONG)box.bottom };
         /* Prefer the backend blit to avoid modifying application pipeline
          * state. */
         HRESULT shr = S_OK;
         if (triton_blt_reencodes(dst, src) ||
             !dev->winsys->blt(dev, dst, dst_subresource, &dst_rect,
                               src, src_subresource, &src_rect, rotate))
            shr = triton_blt_stretch(dev, dst, dst_subresource, &dst_rect,
                                     src, src_subresource, &src_rect, rotate);
         if (SUCCEEDED(shr)) {
            triton_mark_written(dev, dst);
            return blt_done(dev, flags);
         }
         /* Fall through to the clamped copy as a last resort. */
      }
   }

   /* Clamp the copied extent to the smaller of src box and dst rect (only
    * reachable when neither blit could run). */
   if (dst_w && (box.right - box.left) != dst_w) {
      TR_STUB("DxgiBlt stretch width (copy clamped)");
      if (box.right - box.left > dst_w)
         box.right = box.left + dst_w;
   }
   if (dst_h && (box.bottom - box.top) != dst_h) {
      TR_STUB("DxgiBlt stretch height (copy clamped)");
      if (box.bottom - box.top > dst_h)
         box.bottom = box.top + dst_h;
   }

   /* Clip the copy to the remaining destination extent from dst_left and
    * dst_top. */
   UINT dw, dh;
   triton_dxgi_subresource_extent(dst, dst_subresource, &dw, &dh);
   if (dst_left < dw && dst_top < dh) {
      if (box.right - box.left > dw - dst_left)
         box.right = box.left + (dw - dst_left);
      if (box.bottom - box.top > dh - dst_top)
         box.bottom = box.top + (dh - dst_top);
      ID3D11DeviceContext4_CopySubresourceRegion(dev->context,
                                                 dst->resource, dst_subresource,
                                                 dst_left, dst_top, 0,
                                                 src->resource, src_subresource,
                                                 &box);
   }
   triton_mark_written(dev, dst);
   return blt_done(dev, flags);
}

static HRESULT APIENTRY
triton_dxgi_blt(DXGI_DDI_ARG_BLT *args)
{
   if (!args)
      return E_INVALIDARG;
   const TRITON_RESOURCE_CORE *src = (TRITON_RESOURCE_CORE *)(uintptr_t)args->hSrcResource;
   if (!src)
      return E_INVALIDARG;
   /* The implied source box is the whole source subresource, which for a
    * mip above 0 is that mip's extent. */
   UINT src_w, src_h;
   triton_dxgi_subresource_extent(src, args->SrcSubresource, &src_w, &src_h);
   return triton_dxgi_blt_common(args->hDevice,
                                 args->hDstResource, args->DstSubresource,
                                 args->DstLeft, args->DstTop,
                                 args->DstRight, args->DstBottom,
                                 args->hSrcResource, args->SrcSubresource,
                                 0, 0, src_w, src_h,
                                 args->Flags, args->Rotate);
}

static HRESULT APIENTRY
triton_dxgi_resolve_shared_resource(DXGI_DDI_ARG_RESOLVESHAREDRESOURCE *args)
{
   /* The consumer already shares the host texture. This operation
    * synchronizes completion of rendering. */
   TRITON_DEVICE_CORE *dev = args ? (TRITON_DEVICE_CORE *)(uintptr_t)args->hDevice : NULL;
   if (!dev)
      return E_INVALIDARG;
   return dev->winsys->sync(dev);
}

static HRESULT APIENTRY
triton_dxgi_blt1(DXGI_DDI_ARG_BLT1 *args)
{
   if (!args)
      return E_INVALIDARG;
   return triton_dxgi_blt_common(args->hDevice,
                                 args->hDstResource, args->DstSubresource,
                                 args->DstLeft, args->DstTop,
                                 args->DstRight, args->DstBottom,
                                 args->hSrcResource, args->SrcSubresource,
                                 args->SrcLeft, args->SrcTop,
                                 args->SrcRight, args->SrcBottom,
                                 args->Flags, args->Rotate);
}

static HRESULT APIENTRY
triton_dxgi_offer_resources(DXGI_DDI_ARG_OFFERRESOURCES *args)
{
   (void)args;
   /* DXGI 1.2 budget-aware paging hint; advisory. */
   return S_OK;
}

static HRESULT APIENTRY
triton_dxgi_reclaim_resources(DXGI_DDI_ARG_RECLAIMRESOURCES *args)
{
   if (!args) return E_INVALIDARG;
   /* No resources are ever discarded, so every reclaim succeeds. */
   if (args->pDiscarded)
      for (UINT i = 0; i < args->Resources; i++)
         args->pDiscarded[i] = FALSE;
   return S_OK;
}

/* DXGI 1.5 variants: the offer gains D3DDDI_OFFER_FLAGS (still advisory
 * here) and the reclaim reports a per-resource D3DDDI_RECLAIM_RESULT
 * instead of a BOOL. */
static HRESULT APIENTRY
triton_dxgi_offer_resources1(DXGI_DDI_ARG_OFFERRESOURCES1 *args)
{
   (void)args;
   return S_OK;
}

static HRESULT APIENTRY
triton_dxgi_reclaim_resources1(DXGI_DDI_ARG_RECLAIMRESOURCES1 *args)
{
   if (!args) return E_INVALIDARG;
   /* No resources are ever discarded, so every reclaim finds the content
    * intact. */
   if (args->pResults)
      for (UINT i = 0; i < args->Resources; i++)
         args->pResults[i] = D3DDDI_RECLAIM_RESULT_OK;
   return S_OK;
}

static HRESULT APIENTRY
triton_dxgi_present1_6_1(DXGI1_6_1_DDI_ARG_PRESENT *args)
{
   /* DXGI1_6_1_DDI_ARG_PRESENT is DXGI_DDI_ARG_PRESENT1 with the trailing
    * UINT Reserved repurposed as DXGI_DDI_MODE_ROTATION RotationHint
    * (dxgiddi.h) -- every field this driver reads is at the same offset,
    * and the hint (advisory pre-rotation) is ignored like Reserved was. */
   return triton_dxgi_present1((DXGI_DDI_ARG_PRESENT1 *)args);
}

static HRESULT APIENTRY
triton_dxgi_check_present_duration_support(DXGI_DDI_ARG_CHECKPRESENTDURATIONSUPPORT *args)
{
   if (!args) return E_INVALIDARG;
   /* No custom present-duration support — runtime falls back to vblank. */
   args->ClosestSmallerDuration  = 0;
   args->ClosestLargerDuration   = 0;
   return S_OK;
}

static HRESULT APIENTRY
triton_dxgi_trim_residency_set(DXGI_DDI_ARG_TRIMRESIDENCYSET *args)
{
   (void)args;
   /* The WDDM2 residency contract: the OS asks the driver to shrink its
    * device residency set under memory pressure.  The only residency this
    * driver holds is the per-allocation request the winsys makes at create
    * time so the OS's redirected blt-model
    * present may reference the allocation; evicting one would make its
    * window unpresentable, so there is nothing safely trimmable.
    *
    * The runtime calls this from a thread of its own, during any other call
    * of the device: it must not touch the device's state. */
   return S_OK;
}

static HRESULT APIENTRY
triton_dxgi_check_multiplane_overlay_color_space_support(
   DXGI_DDI_ARG_CHECKMULTIPLANEOVERLAYCOLORSPACESUPPORT *args)
{
   if (!args) return E_INVALIDARG;
   /* MPO is unsupported (caps entries are NULL), so no colorspace is. */
   args->Supported = FALSE;
   return S_OK;
}

/* ---------- Installer ---------- */

/* Cover the lowest-tier base function table fields (DXGI_DDI_BASE_FUNCTIONS).
 * Each later variant strictly extends this prefix layout, so a tier-1
 * fill is the foundation for tier-2 / tier-3 / tier-4 etc. */
static void
triton_fill_base(DXGI_DDI_BASE_FUNCTIONS *p)
{
   p->pfnPresent                = triton_dxgi_present;
   p->pfnGetGammaCaps           = triton_dxgi_get_gamma_caps;
   p->pfnSetDisplayMode         = triton_dxgi_set_display_mode;
   p->pfnSetResourcePriority    = triton_dxgi_set_resource_priority;
   p->pfnQueryResourceResidency = triton_dxgi_query_resource_residency;
   p->pfnRotateResourceIdentities = triton_dxgi_rotate_resource_identities;
   p->pfnBlt                    = triton_dxgi_blt;
}

static void
triton_fill_1_1(DXGI1_1_DDI_BASE_FUNCTIONS *p)
{
   triton_fill_base((DXGI_DDI_BASE_FUNCTIONS *)p);
   p->pfnResolveSharedResource = triton_dxgi_resolve_shared_resource;
}

static void
triton_fill_1_2(DXGI1_2_DDI_BASE_FUNCTIONS *p)
{
   triton_fill_1_1((DXGI1_1_DDI_BASE_FUNCTIONS *)p);
   p->pfnBlt1                            = triton_dxgi_blt1;
   p->pfnOfferResources                  = triton_dxgi_offer_resources;
   p->pfnReclaimResources                = triton_dxgi_reclaim_resources;
   /* Multiplane-overlay entries stay NULL: MPO is unsupported, and a
    * NULL pfnGetMultiplaneOverlayCaps is how the runtime detects that.
    * DWM then presents through the ordinary flip path (pfnPresent1 +
    * pfnRotateResourceIdentities). */
   p->pfnGetMultiplaneOverlayCaps        = NULL;
   p->pfnGetMultiplaneOverlayFilterRange = NULL;
   p->pfnCheckMultiplaneOverlaySupport   = NULL;
   p->pfnPresentMultiplaneOverlay        = NULL;
}

/* The 1.3 table keeps the 1.2 slots through pfnReclaimResources in place;
 * its MPO block is one slot longer (all NULL here), then Present1 and
 * CheckPresentDurationSupport follow. */
_Static_assert(offsetof(DXGI1_3_DDI_BASE_FUNCTIONS, pfnReclaimResources) ==
               offsetof(DXGI1_2_DDI_BASE_FUNCTIONS, pfnReclaimResources),
               "DXGI 1.2/1.3 base tables diverge before the MPO block");
static void
triton_fill_1_3(DXGI1_3_DDI_BASE_FUNCTIONS *p)
{
   triton_fill_1_2((DXGI1_2_DDI_BASE_FUNCTIONS *)p);
   p->pfnReserved2                   = NULL;
   p->pfnPresent1                    = triton_dxgi_present1;
   p->pfnCheckPresentDurationSupport = triton_dxgi_check_present_duration_support;
}

/* The 1.4 table is the 1.3 prefix plus the WDDM2.0 entries. */
static void
triton_fill_1_4(DXGI1_4_DDI_BASE_FUNCTIONS *p)
{
   triton_fill_1_3((DXGI1_3_DDI_BASE_FUNCTIONS *)p);
   p->pfnTrimResidencySet = triton_dxgi_trim_residency_set;
   p->pfnCheckMultiplaneOverlayColorSpaceSupport =
      triton_dxgi_check_multiplane_overlay_color_space_support;
   /* NULL like the other MPO entries; see triton_fill_1_2. */
   p->pfnPresentMultiplaneOverlay1 = NULL;
}

/* The 1.5 table (WDDM 2.1+, also handed to WDDM 2.2 pre-build-5 callers as
 * "1.6") is the 1.4 layout with the offer slot RETYPED to
 * pfnOfferResources1 (DXGI_DDI_ARG_OFFERRESOURCES1) and a trailing
 * pfnReclaimResources1 (D3DDDI_RECLAIM_RESULT out-array) appended.
 * Installing the 1.4 filler here would put an OFFERRESOURCES-typed handler
 * in an OFFERRESOURCES1 slot and leave pfnReclaimResources1 unwritten. */
static void
triton_fill_1_5(DXGI1_5_DDI_BASE_FUNCTIONS *p)
{
   triton_fill_1_4((DXGI1_4_DDI_BASE_FUNCTIONS *)p);
   p->pfnOfferResources1   = triton_dxgi_offer_resources1;
   p->pfnReclaimResources1 = triton_dxgi_reclaim_resources1;
}

/* The 1.6.1 table (WDDM 2.2 build >= 5 -- always selected once
 * D3DWDDM2_2_DDI_SUPPORTED is advertised, since its BUILD_VERSION is 5) is
 * the 1.5 layout with pfnPresent1 and pfnPresentMultiplaneOverlay1 retyped
 * to the 1.6.1 arg structs. */
static void
triton_fill_1_6_1(DXGI1_6_1_DDI_BASE_FUNCTIONS *p)
{
   triton_fill_1_5((DXGI1_5_DDI_BASE_FUNCTIONS *)p);
   p->pfnPresent1                  = triton_dxgi_present1_6_1;
   p->pfnPresentMultiplaneOverlay1 = NULL; /* MPO unsupported */
}

void
triton_install_dxgi_funcs(const D3D10DDIARG_CREATEDEVICE *args)
{
   if (!args->DXGIBaseDDI.pDXGIDDIBaseFunctions) {
      TR_LOG("InstallDXGIFuncs: no DXGI base table pointer (interface 0x%08x)",
             args->Interface);
      return;
   }

   /* Pick the tier matching the runtime-requested DDI interface.  The
    * SDK overlays the version-specific pointers as a union inside
    * DXGI_DDI_BASE_ARGS, so the chosen field aliases the same storage.
    * ORDER MATTERS: the IS_* macros are >= comparisons, so the highest
    * tier must be tested first (a lower tier's test is also true at every
    * later interface version). */
   if (IS_DXGI1_6_1_BASE_FUNCTIONS(args->Interface, args->Version)) {
      triton_fill_1_6_1(args->DXGIBaseDDI.pDXGIDDIBaseFunctions6_1);
      TR_LOG("InstallDXGIFuncs: tier DXGI1_6_1");
   } else if (IS_DXGI1_5_BASE_FUNCTIONS(args->Interface, args->Version)) {
      /* Also covers IS_DXGI1_6 (WDDM 2.2 build < 5), which reuses the
       * 1.5 struct via pDXGIDDIBaseFunctions6. */
      triton_fill_1_5(args->DXGIBaseDDI.pDXGIDDIBaseFunctions6);
      TR_LOG("InstallDXGIFuncs: tier DXGI1_5");
   } else {
      /* WDDM 2.0: CreateDevice takes no interface older than that, so
       * no runtime asks for a table older than 1.4. */
      triton_fill_1_4(args->DXGIBaseDDI.pDXGIDDIBaseFunctions5);
      TR_LOG("InstallDXGIFuncs: tier DXGI1_4");
   }
}
