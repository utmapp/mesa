/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The blit the DXGI Blt DDI needs where a copy will not do: a different size
 * or a different format, drawn: a full-target triangle with a shader which
 * samples the source.  Plain D3D11 on the device under the driver, for any
 * winsys; one whose back end has a blit of its own may use that instead
 * where it takes the pair (Neptune's context blit extension, tritonDxgi.c).
 */

#include "tritonCore.h"
#include "triton_log.h"
#include <dxgiddi.h>
#include "tritonBlitShaders.h"

/* Lazily create the stretch/convert blit objects (the pBlit* block of
 * TRITON_DEVICE_CORE).  Caller holds the device's
 * context lock (pfnContextLock).  A failed init latches
 * blitInitFailed so it is attempted once; partially created objects are
 * released by DestroyDevice. */
static BOOL
tritonBlitEnsureLocked(TRITON_DEVICE_CORE *pD)
{
   if (pD->pBlitVS && pD->pBlitPS && pD->pBlitSampler && pD->pBlitCB)
      return TRUE;
   if (pD->blitInitFailed)
      return FALSE;
   pD->blitInitFailed = TRUE;

   HRESULT hr = ID3D11Device5_CreateVertexShader(pD->pDev,
                                                 g_tritonBlitVS,
                                                 sizeof(g_tritonBlitVS),
                                                 NULL, &pD->pBlitVS);
   if (FAILED(hr) || !pD->pBlitVS) {
      TR_LOG("blit: CreateVertexShader failed 0x%08lx", hr);
      return FALSE;
   }
   hr = ID3D11Device5_CreatePixelShader(pD->pDev,
                                        g_tritonBlitPS,
                                        sizeof(g_tritonBlitPS),
                                        NULL, &pD->pBlitPS);
   if (FAILED(hr) || !pD->pBlitPS) {
      TR_LOG("blit: CreatePixelShader failed 0x%08lx", hr);
      return FALSE;
   }
   D3D11_SAMPLER_DESC sd;
   memset(&sd, 0, sizeof(sd));
   sd.Filter   = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
   sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
   sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
   sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
   sd.MaxLOD   = D3D11_FLOAT32_MAX;
   hr = ID3D11Device5_CreateSamplerState(pD->pDev, &sd, &pD->pBlitSampler);
   if (FAILED(hr) || !pD->pBlitSampler) {
      TR_LOG("blit: CreateSamplerState failed 0x%08lx", hr);
      return FALSE;
   }
   D3D11_BUFFER_DESC bd;
   memset(&bd, 0, sizeof(bd));
   bd.ByteWidth = 32;
   bd.Usage     = D3D11_USAGE_DEFAULT;
   bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
   hr = ID3D11Device5_CreateBuffer(pD->pDev, &bd, NULL, &pD->pBlitCB);
   if (FAILED(hr) || !pD->pBlitCB) {
      TR_LOG("blit: CreateBuffer(cb) failed 0x%08lx", hr);
      return FALSE;
   }
   pD->blitInitFailed = FALSE;
   TR_LOG("blit: stretch/convert pipeline created");
   return TRUE;
}

/* BltDXGI gamma rules (DXGI_DDI_BASE_FUNCTIONS): sRGB content copied to a
 * non-sRGB destination stays unchanged, and a float source written to an
 * integer destination gets gamma encoded.  The blit samples through an SRV
 * in the source's own format, which decodes sRGB to linear, so both cases
 * come down to writing through the destination's sRGB twin.  Returns
 * DXGI_FORMAT_UNKNOWN when the destination's own format is right. */
static DXGI_FORMAT
tritonBltEncodeFormat(DXGI_FORMAT srcHost, DXGI_FORMAT dstHost)
{
   BOOL decoded = FALSE, isFloat = FALSE;
   switch (srcHost) {
   case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
   case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
   case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
      decoded = TRUE;
      break;
   case DXGI_FORMAT_R16G16B16A16_FLOAT:
   case DXGI_FORMAT_R32G32B32A32_FLOAT:
   case DXGI_FORMAT_R11G11B10_FLOAT:
      isFloat = TRUE;
      break;
   default:
      break;
   }
   if (!decoded && !isFloat)
      return DXGI_FORMAT_UNKNOWN;
   switch (dstHost) {
   case DXGI_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
   case DXGI_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
   case DXGI_FORMAT_B8G8R8X8_UNORM: return DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
   default:                         return DXGI_FORMAT_UNKNOWN;
   }
}

/* The format a resource's host texture was created with: a primary's is the
 * winsys's format of a shared texture (pfnSharedFormat), see
 * tritonCreateResource. */
static DXGI_FORMAT
tritonBltHostFormat(const TRITON_DEVICE_CORE *pD, const TRITON_RESOURCE_CORE *r,
                    BOOL shared)
{
   return shared && pD->pfnSharedFormat ? pD->pfnSharedFormat(r->Format)
                                        : r->Format;
}

/* Whether triton_blt_stretch would write through another format than the
 * destination's own (the gamma rules above).  A blit which makes its views
 * in the textures' own formats gives the same picture only when not. */
BOOL
triton_blt_reencodes(const TRITON_DEVICE_CORE *pD, const TRITON_RESOURCE_CORE *dst,
                     const TRITON_RESOURCE_CORE *src, UINT flags)
{
   return ((flags & TRITON_BLT_DST_MUTABLE) ||
           (!(dst->BindFlags & D3D10_DDI_BIND_RENDER_TARGET) &&
            !(flags & TRITON_BLT_DST_SHARED_FORMAT))) &&
          tritonBltEncodeFormat(
             tritonBltHostFormat(pD, src, flags & TRITON_BLT_SRC_SHARED_FORMAT),
             tritonBltHostFormat(pD, dst, flags & TRITON_BLT_DST_SHARED_FORMAT)) !=
             DXGI_FORMAT_UNKNOWN;
}


/* GPU stretch/convert blit: draw the source box into the dst rect through a
 * fullscreen triangle.  CopySubresourceRegion cannot stretch, and the host
 * D3D stack silently copies ZEROS across format families -- the runtime's
 * blt-model exclusive-fullscreen present (R8G8B8A8 back buffer ->
 * B8G8R8A8 primary, Convert|Stretch) therefore left the primary
 * zero-filled and the display scanned out pure black.
 *
 * Pipeline state is driven directly on the shared immediate context under
 * the device's context lock; afterwards every touched binding is dirtied through the
 * runtime's pfnState*Cb callbacks so the runtime replays the app's state
 * through the ordinary DDI before its next draw (the same mechanism
 * RotateResourceIdentities uses above).  Predication is deliberately left
 * alone: there is no dirty callback for it, and a present-path blt under
 * active predication does not occur in practice. */
HRESULT
triton_blt_stretch(TRITON_DEVICE_CORE *pD,
                   TRITON_RESOURCE_CORE *dst, UINT DstSubresource,
                   const RECT *pDst,
                   TRITON_RESOURCE_CORE *src, UINT SrcSubresource,
                   const RECT *box, UINT Rotation, UINT flags)
{
   const UINT DstLeft = pDst->left, DstTop = pDst->top;
   const UINT DstRight = pDst->right, DstBottom = pDst->bottom;
   ID3D11ShaderResourceView *srv = NULL;
   ID3D11RenderTargetView   *rtv = NULL;
   HRESULT hr;

   const UINT srcMips  = src->MipLevels ? src->MipLevels : 1;
   const UINT srcMip   = SrcSubresource % srcMips;
   const UINT srcSlice = SrcSubresource / srcMips;
   const UINT dstMips  = dst->MipLevels ? dst->MipLevels : 1;
   const UINT dstMip   = DstSubresource % dstMips;
   const UINT dstSlice = DstSubresource / dstMips;

   /* Subresource 0 (every present blt): NULL view descs, so the views
    * inherit the host texture's real format -- primaries are created with
    * a host-normalised format that can differ from dst->Format. */
   if (SrcSubresource == 0) {
      hr = ID3D11Device5_CreateShaderResourceView(pD->pDev, src->pResource,
                                                  NULL, &srv);
   } else {
      D3D11_SHADER_RESOURCE_VIEW_DESC sdc;
      memset(&sdc, 0, sizeof(sdc));
      sdc.Format = tritonBltHostFormat(pD, src, flags & TRITON_BLT_SRC_SHARED_FORMAT);
      if (src->ArraySize > 1) {
         sdc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
         sdc.Texture2DArray.MostDetailedMip  = srcMip;
         sdc.Texture2DArray.MipLevels        = 1;
         sdc.Texture2DArray.FirstArraySlice  = srcSlice;
         sdc.Texture2DArray.ArraySize        = 1;
      } else {
         sdc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
         sdc.Texture2D.MostDetailedMip = srcMip;
         sdc.Texture2D.MipLevels       = 1;
      }
      hr = ID3D11Device5_CreateShaderResourceView(pD->pDev, src->pResource,
                                                  &sdc, &srv);
   }
   if (FAILED(hr) || !srv) {
      static LONG svN;
      LONG n = InterlockedIncrement(&svN);
      if (n == 1 || (n & 255) == 0)
         TR_LOG("blit: CreateShaderResourceView failed 0x%08lx #%ld (fmt=%d bind=0x%x)",
                hr, n, (int)src->Format, src->BindFlags);
      return FAILED(hr) ? hr : E_FAIL;
   }

   const DXGI_FORMAT dstHost =
      tritonBltHostFormat(pD, dst, flags & TRITON_BLT_DST_SHARED_FORMAT);
   const DXGI_FORMAT srcHost =
      tritonBltHostFormat(pD, src, flags & TRITON_BLT_SRC_SHARED_FORMAT);
   /* The destination is viewed as a render target where its description
    * says it is one, or it is presentable, whose host storage always is.
    * Otherwise, or where that view fails on a destination not described
    * as one, the blit is drawn into a render target of the rect's size and
    * copied into the destination.  A copy keeps the bits, so that target
    * takes the format the draw writes through, the destination's or its
    * sRGB twin, of the same family, and needs no mutable-format storage;
    * an sRGB view of the destination itself needs the mutable storage the
    * shared and presentable textures are created with. */
   const BOOL describedRt = (dst->BindFlags & D3D10_DDI_BIND_RENDER_TARGET) != 0;
   BOOL viaCopy = !describedRt && !(flags & TRITON_BLT_DST_SHARED_FORMAT);
   DXGI_FORMAT encodeFmt = DXGI_FORMAT_UNKNOWN;
   ID3D11Texture2D *tmp = NULL;
   hr = E_FAIL;
   if (!viaCopy) {
      encodeFmt = (flags & TRITON_BLT_DST_MUTABLE)
         ? tritonBltEncodeFormat(srcHost, dstHost)
         : DXGI_FORMAT_UNKNOWN;
      if (DstSubresource == 0 && encodeFmt == DXGI_FORMAT_UNKNOWN) {
         hr = ID3D11Device5_CreateRenderTargetView(pD->pDev, dst->pResource,
                                                   NULL, &rtv);
      } else {
         D3D11_RENDER_TARGET_VIEW_DESC rdc;
         memset(&rdc, 0, sizeof(rdc));
         rdc.Format = encodeFmt != DXGI_FORMAT_UNKNOWN ? encodeFmt : dstHost;
         if (dst->ArraySize > 1) {
            rdc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
            rdc.Texture2DArray.MipSlice        = dstMip;
            rdc.Texture2DArray.FirstArraySlice = dstSlice;
            rdc.Texture2DArray.ArraySize       = 1;
         } else {
            rdc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            rdc.Texture2D.MipSlice = dstMip;
         }
         hr = ID3D11Device5_CreateRenderTargetView(pD->pDev, dst->pResource,
                                                   &rdc, &rtv);
      }
      viaCopy = (FAILED(hr) || !rtv) && !describedRt;
   }
   if (viaCopy) {
      encodeFmt = tritonBltEncodeFormat(srcHost, dstHost);
      D3D11_TEXTURE2D_DESC td;
      memset(&td, 0, sizeof(td));
      td.Width            = DstRight - DstLeft;
      td.Height           = DstBottom - DstTop;
      td.MipLevels        = 1;
      td.ArraySize        = 1;
      td.Format           = encodeFmt != DXGI_FORMAT_UNKNOWN ? encodeFmt : dstHost;
      td.SampleDesc.Count = 1;
      td.Usage            = D3D11_USAGE_DEFAULT;
      td.BindFlags        = D3D11_BIND_RENDER_TARGET;
      /* A copy into a multisampled destination takes a multisampled
       * source; a typeless format has no view to draw through but a typed
       * one, which the destination does not name; and a format the host
       * cannot render to (block-compressed, say) is not asked for: a
       * refused create is not free. */
      hr = dst->SampleDesc.Count > 1 || !td.Width || !td.Height ||
           tritonFormatTypeless(td.Format) ||
           !tritonFormatRenderable(pD, td.Format)
         ? E_INVALIDARG
         : ID3D11Device5_CreateTexture2D(pD->pDev, &td, NULL, &tmp);
      if (SUCCEEDED(hr))
         hr = ID3D11Device5_CreateRenderTargetView(pD->pDev, (ID3D11Resource *)tmp,
                                                   NULL, &rtv);
   }
   if (FAILED(hr) || !rtv) {
      static LONG rvN;
      LONG n = InterlockedIncrement(&rvN);
      if (n == 1 || (n & 255) == 0)
         TR_LOG("blit: CreateRenderTargetView%s failed 0x%08lx #%ld (fmt=%d bind=0x%x)",
                viaCopy ? " of a render target to copy from" : "", hr, n,
                (int)dst->Format, dst->BindFlags);
      if (tmp)
         ID3D11Texture2D_Release(tmp);
      ID3D11ShaderResourceView_Release(srv);
      return FAILED(hr) ? hr : E_FAIL;
   }

   /* Quad UV [0,1]^2 -> source box in normalised source-texture coords. */
   UINT sw = src->Width  >> srcMip;  if (!sw) sw = 1;
   UINT sh = src->Height >> srcMip;  if (!sh) sh = 1;
   const FLOAT du = (FLOAT)(box->right - box->left) / (FLOAT)sw;
   const FLOAT dv = (FLOAT)(box->bottom - box->top) / (FLOAT)sh;
   const FLOAT u0 = (FLOAT)box->left / (FLOAT)sw;
   const FLOAT v0 = (FLOAT)box->top  / (FLOAT)sh;
   /* m (the rows of a 2x2 matrix) and o of tritonBlit.hlsl.  A rotated
    * display mode turns the picture as its pictures are turned, which is
    * counter-clockwise by the mode's angle (DEVMODE.dmDisplayOrientation;
    * the same convention as the host's own blit, dxn_embedder.h):
    * ROTATE90 puts the source's top left corner at the destination's
    * bottom left. */
   FLOAT consts[8] = { du, 0.f, 0.f, dv, u0, v0, 0.f, 0.f };
   switch (Rotation) {
   case DXGI_DDI_MODE_ROTATION_ROTATE90:   /* u = 1 - y, v = x */
      consts[0] = 0.f; consts[1] = -du; consts[2] = dv; consts[3] = 0.f;
      consts[4] = u0 + du; consts[5] = v0;
      break;
   case DXGI_DDI_MODE_ROTATION_ROTATE180:  /* u = 1 - x, v = 1 - y */
      consts[0] = -du; consts[3] = -dv;
      consts[4] = u0 + du; consts[5] = v0 + dv;
      break;
   case DXGI_DDI_MODE_ROTATION_ROTATE270:  /* u = y, v = 1 - x */
      consts[0] = 0.f; consts[1] = du; consts[2] = -dv; consts[3] = 0.f;
      consts[4] = u0; consts[5] = v0 + dv;
      break;
   default:
      break;
   }

   tritonContextLock(pD);
   if (!tritonBlitEnsureLocked(pD)) {
      tritonContextUnlock(pD);
      if (tmp)
         ID3D11Texture2D_Release(tmp);
      ID3D11ShaderResourceView_Release(srv);
      ID3D11RenderTargetView_Release(rtv);
      return E_FAIL;
   }
   ID3D11DeviceContext4 *c = pD->pCtx;
   ID3D11DeviceContext4_UpdateSubresource(c, (ID3D11Resource *)pD->pBlitCB,
                                          0, NULL, consts, 0, 0);
   ID3D11DeviceContext4_OMSetRenderTargets(c, 1, &rtv, NULL);
   ID3D11DeviceContext4_OMSetBlendState(c, NULL, NULL, 0xFFFFFFFFu);
   ID3D11DeviceContext4_OMSetDepthStencilState(c, NULL, 0);
   ID3D11DeviceContext4_RSSetState(c, NULL);
   {
      D3D11_VIEWPORT vp;
      vp.TopLeftX = tmp ? 0.0f : (FLOAT)DstLeft;
      vp.TopLeftY = tmp ? 0.0f : (FLOAT)DstTop;
      vp.Width    = (FLOAT)(DstRight - DstLeft);
      vp.Height   = (FLOAT)(DstBottom - DstTop);
      vp.MinDepth = 0.0f;
      vp.MaxDepth = 1.0f;
      ID3D11DeviceContext4_RSSetViewports(c, 1, &vp);
   }
   ID3D11DeviceContext4_IASetInputLayout(c, NULL);
   ID3D11DeviceContext4_IASetPrimitiveTopology(c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   ID3D11DeviceContext4_VSSetShader(c, pD->pBlitVS, NULL, 0);
   ID3D11DeviceContext4_PSSetShader(c, pD->pBlitPS, NULL, 0);
   ID3D11DeviceContext4_GSSetShader(c, NULL, NULL, 0);
   ID3D11DeviceContext4_HSSetShader(c, NULL, NULL, 0);
   ID3D11DeviceContext4_DSSetShader(c, NULL, NULL, 0);
   ID3D11DeviceContext4_PSSetShaderResources(c, 0, 1, &srv);
   ID3D11DeviceContext4_PSSetSamplers(c, 0, 1, &pD->pBlitSampler);
   ID3D11DeviceContext4_PSSetConstantBuffers(c, 0, 1, &pD->pBlitCB);
   ID3D11DeviceContext4_Draw(c, 3, 0);
   {
      /* Unbind our views before the runtime replays app state, so the
       * primary is never simultaneously bound as PS resource and render
       * target across the replay. */
      ID3D11ShaderResourceView *nullSrv = NULL;
      ID3D11RenderTargetView   *nullRtv = NULL;
      ID3D11DeviceContext4_PSSetShaderResources(c, 0, 1, &nullSrv);
      ID3D11DeviceContext4_OMSetRenderTargets(c, 1, &nullRtv, NULL);
   }
   if (tmp)
      ID3D11DeviceContext4_CopySubresourceRegion(c, dst->pResource, DstSubresource,
                                                 DstLeft, DstTop, 0,
                                                 (ID3D11Resource *)tmp, 0, NULL);
   tritonContextUnlock(pD);

   if (tmp)
      ID3D11Texture2D_Release(tmp);
   ID3D11ShaderResourceView_Release(srv);
   ID3D11RenderTargetView_Release(rtv);

   /* Have the runtime replay the app's bindings for everything touched. */
   {
      const D3D11DDI_CORELAYER_DEVICECALLBACKS *cb = pD->pUMCallbacks;
      cb->pfnStateOmRenderTargetsCb(pD->hRTCoreLayer);
      cb->pfnStateOmBlendStateCb(pD->hRTCoreLayer);
      cb->pfnStateOmDepthStateCb(pD->hRTCoreLayer);
      cb->pfnStateRsRastStateCb(pD->hRTCoreLayer);
      cb->pfnStateRsViewportsCb(pD->hRTCoreLayer);
      cb->pfnStateIaInputLayoutCb(pD->hRTCoreLayer);
      cb->pfnStateIaPrimitiveTopologyCb(pD->hRTCoreLayer);
      cb->pfnStateVsShaderCb(pD->hRTCoreLayer);
      cb->pfnStatePsShaderCb(pD->hRTCoreLayer);
      cb->pfnStateGsShaderCb(pD->hRTCoreLayer);
      cb->pfnStateHsShaderCb(pD->hRTCoreLayer);
      cb->pfnStateDsShaderCb(pD->hRTCoreLayer);
      cb->pfnStatePsSrvCb(pD->hRTCoreLayer, 0, 1);
      cb->pfnStatePsSamplerCb(pD->hRTCoreLayer, 0, 1);
      cb->pfnStatePsConstBufCb(pD->hRTCoreLayer, 0, 1);
   }
   return S_OK;
}
