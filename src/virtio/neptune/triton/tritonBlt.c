/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The blit the DXGI Blt DDI needs where a copy will not do: a different size
 * or a different format.  The host has no blit of its own in D3D11, so it is
 * drawn: a full-target triangle with a shader which samples the source.
 */

#include "triton.h"
#include "triton_log.h"
#include "tritonDxgi.h"
#include "tritonPresent.h"
#include "npt_common.h"            /* npt_relax_sleep_us */
#include "npt_shared_texture.h"   /* host format of a primary */
#include <dxgiddi.h>
#include "tritonBlitShaders.h"
#include "tritonSharedBridge.h"

/* Lazily create the stretch/convert blit objects (see the pBlit* block in
 * triton.h).  Caller holds presentLock.  A failed init latches
 * blitInitFailed so it is attempted once; partially created objects are
 * released by DestroyDevice. */
static BOOL
tritonBlitEnsureLocked(PTRITON_DEVICE pD)
{
   if (pD->km.pBlitVS && pD->km.pBlitPS && pD->km.pBlitSampler && pD->km.pBlitCB)
      return TRUE;
   if (pD->km.blitInitFailed)
      return FALSE;
   pD->km.blitInitFailed = TRUE;

   HRESULT hr = ID3D11Device5_CreateVertexShader(pD->core.pDev,
                                                 g_tritonBlitVS,
                                                 sizeof(g_tritonBlitVS),
                                                 NULL, &pD->km.pBlitVS);
   if (FAILED(hr) || !pD->km.pBlitVS) {
      TR_LOG("blit: CreateVertexShader failed 0x%08lx", hr);
      return FALSE;
   }
   hr = ID3D11Device5_CreatePixelShader(pD->core.pDev,
                                        g_tritonBlitPS,
                                        sizeof(g_tritonBlitPS),
                                        NULL, &pD->km.pBlitPS);
   if (FAILED(hr) || !pD->km.pBlitPS) {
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
   hr = ID3D11Device5_CreateSamplerState(pD->core.pDev, &sd, &pD->km.pBlitSampler);
   if (FAILED(hr) || !pD->km.pBlitSampler) {
      TR_LOG("blit: CreateSamplerState failed 0x%08lx", hr);
      return FALSE;
   }
   D3D11_BUFFER_DESC bd;
   memset(&bd, 0, sizeof(bd));
   bd.ByteWidth = 16;
   bd.Usage     = D3D11_USAGE_DEFAULT;
   bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
   hr = ID3D11Device5_CreateBuffer(pD->core.pDev, &bd, NULL, &pD->km.pBlitCB);
   if (FAILED(hr) || !pD->km.pBlitCB) {
      TR_LOG("blit: CreateBuffer(cb) failed 0x%08lx", hr);
      return FALSE;
   }
   pD->km.blitInitFailed = FALSE;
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

/* The format a resource's host texture was created with: primaries take the
 * shared-texture host format (sRGB stripped), see tritonCreateResource. */
static DXGI_FORMAT
tritonBltHostFormat(const TRITON_RESOURCE *r)
{
   return r->km.IsPresentable
      ? (DXGI_FORMAT)npt_shared_texture_host_format(r->core.Format) : r->core.Format;
}

/* GPU stretch/convert blit: draw the source box into the dst rect through a
 * fullscreen triangle.  CopySubresourceRegion cannot stretch, and the host
 * D3D stack silently copies ZEROS across format families -- the runtime's
 * blt-model exclusive-fullscreen present (R8G8B8A8 back buffer ->
 * B8G8R8A8 primary, Convert|Stretch) therefore left the primary
 * zero-filled and the display scanned out pure black.
 *
 * Pipeline state is driven directly on the shared immediate context under
 * presentLock; afterwards every touched binding is dirtied through the
 * runtime's pfnState*Cb callbacks so the runtime replays the app's state
 * through the ordinary DDI before its next draw (the same mechanism
 * RotateResourceIdentities uses above).  Predication is deliberately left
 * alone: there is no dirty callback for it, and a present-path blt under
 * active predication does not occur in practice. */
HRESULT
tritonDxgiBltStretch(PTRITON_DEVICE pD,
                     PTRITON_RESOURCE dst, UINT DstSubresource,
                     UINT DstLeft, UINT DstTop, UINT DstRight, UINT DstBottom,
                     PTRITON_RESOURCE src, UINT SrcSubresource,
                     const D3D11_BOX *box)
{
   ID3D11ShaderResourceView *srv = NULL;
   ID3D11RenderTargetView   *rtv = NULL;
   HRESULT hr;

   const UINT srcMips  = src->core.MipLevels ? src->core.MipLevels : 1;
   const UINT srcMip   = SrcSubresource % srcMips;
   const UINT srcSlice = SrcSubresource / srcMips;
   const UINT dstMips  = dst->core.MipLevels ? dst->core.MipLevels : 1;
   const UINT dstMip   = DstSubresource % dstMips;
   const UINT dstSlice = DstSubresource / dstMips;

   /* Subresource 0 (every present blt): NULL view descs, so the views
    * inherit the host texture's real format -- primaries are created with
    * a host-normalised format that can differ from dst->Format. */
   if (SrcSubresource == 0) {
      hr = ID3D11Device5_CreateShaderResourceView(pD->core.pDev, src->core.pResource,
                                                  NULL, &srv);
   } else {
      D3D11_SHADER_RESOURCE_VIEW_DESC sdc;
      memset(&sdc, 0, sizeof(sdc));
      sdc.Format = tritonBltHostFormat(src);
      if (src->core.ArraySize > 1) {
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
      hr = ID3D11Device5_CreateShaderResourceView(pD->core.pDev, src->core.pResource,
                                                  &sdc, &srv);
   }
   if (FAILED(hr) || !srv) {
      static LONG svN;
      LONG n = InterlockedIncrement(&svN);
      if (n == 1 || (n & 255) == 0)
         TR_LOG("blit: CreateShaderResourceView failed 0x%08lx #%ld (fmt=%d bind=0x%x)",
                hr, n, (int)src->core.Format, src->core.BindFlags);
      return FAILED(hr) ? hr : E_FAIL;
   }

   const DXGI_FORMAT dstHost = tritonBltHostFormat(dst);
   /* An sRGB view of a UNORM texture needs the mutable-format storage the
    * shared and presentable textures are created with. */
   const DXGI_FORMAT encodeFmt = (dst->km.IsShared || dst->km.IsPresentable)
      ? tritonBltEncodeFormat(tritonBltHostFormat(src), dstHost)
      : DXGI_FORMAT_UNKNOWN;
   if (DstSubresource == 0 && encodeFmt == DXGI_FORMAT_UNKNOWN) {
      hr = ID3D11Device5_CreateRenderTargetView(pD->core.pDev, dst->core.pResource,
                                                NULL, &rtv);
   } else {
      D3D11_RENDER_TARGET_VIEW_DESC rdc;
      memset(&rdc, 0, sizeof(rdc));
      rdc.Format = encodeFmt != DXGI_FORMAT_UNKNOWN ? encodeFmt : dstHost;
      if (dst->core.ArraySize > 1) {
         rdc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
         rdc.Texture2DArray.MipSlice        = dstMip;
         rdc.Texture2DArray.FirstArraySlice = dstSlice;
         rdc.Texture2DArray.ArraySize       = 1;
      } else {
         rdc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
         rdc.Texture2D.MipSlice = dstMip;
      }
      hr = ID3D11Device5_CreateRenderTargetView(pD->core.pDev, dst->core.pResource,
                                                &rdc, &rtv);
   }
   if (FAILED(hr) || !rtv) {
      static LONG rvN;
      LONG n = InterlockedIncrement(&rvN);
      if (n == 1 || (n & 255) == 0)
         TR_LOG("blit: CreateRenderTargetView failed 0x%08lx #%ld (fmt=%d bind=0x%x)",
                hr, n, (int)dst->core.Format, dst->core.BindFlags);
      ID3D11ShaderResourceView_Release(srv);
      return FAILED(hr) ? hr : E_FAIL;
   }

   /* Quad UV [0,1]^2 -> source box in normalised source-texture coords. */
   UINT sw = src->core.Width  >> srcMip;  if (!sw) sw = 1;
   UINT sh = src->core.Height >> srcMip;  if (!sh) sh = 1;
   FLOAT consts[4];
   consts[0] = (FLOAT)(box->right - box->left) / (FLOAT)sw;
   consts[1] = (FLOAT)(box->bottom - box->top) / (FLOAT)sh;
   consts[2] = (FLOAT)box->left / (FLOAT)sw;
   consts[3] = (FLOAT)box->top  / (FLOAT)sh;

   tritonPresentLock(pD);
   if (!tritonBlitEnsureLocked(pD)) {
      tritonPresentUnlock(pD);
      ID3D11ShaderResourceView_Release(srv);
      ID3D11RenderTargetView_Release(rtv);
      return E_FAIL;
   }
   ID3D11DeviceContext4 *c = pD->core.pCtx;
   ID3D11DeviceContext4_UpdateSubresource(c, (ID3D11Resource *)pD->km.pBlitCB,
                                          0, NULL, consts, 0, 0);
   ID3D11DeviceContext4_OMSetRenderTargets(c, 1, &rtv, NULL);
   ID3D11DeviceContext4_OMSetBlendState(c, NULL, NULL, 0xFFFFFFFFu);
   ID3D11DeviceContext4_OMSetDepthStencilState(c, NULL, 0);
   ID3D11DeviceContext4_RSSetState(c, NULL);
   {
      D3D11_VIEWPORT vp;
      vp.TopLeftX = (FLOAT)DstLeft;
      vp.TopLeftY = (FLOAT)DstTop;
      vp.Width    = (FLOAT)(DstRight - DstLeft);
      vp.Height   = (FLOAT)(DstBottom - DstTop);
      vp.MinDepth = 0.0f;
      vp.MaxDepth = 1.0f;
      ID3D11DeviceContext4_RSSetViewports(c, 1, &vp);
   }
   ID3D11DeviceContext4_IASetInputLayout(c, NULL);
   ID3D11DeviceContext4_IASetPrimitiveTopology(c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   ID3D11DeviceContext4_VSSetShader(c, pD->km.pBlitVS, NULL, 0);
   ID3D11DeviceContext4_PSSetShader(c, pD->km.pBlitPS, NULL, 0);
   ID3D11DeviceContext4_GSSetShader(c, NULL, NULL, 0);
   ID3D11DeviceContext4_HSSetShader(c, NULL, NULL, 0);
   ID3D11DeviceContext4_DSSetShader(c, NULL, NULL, 0);
   ID3D11DeviceContext4_PSSetShaderResources(c, 0, 1, &srv);
   ID3D11DeviceContext4_PSSetSamplers(c, 0, 1, &pD->km.pBlitSampler);
   ID3D11DeviceContext4_PSSetConstantBuffers(c, 0, 1, &pD->km.pBlitCB);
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
   tritonPresentUnlock(pD);

   ID3D11ShaderResourceView_Release(srv);
   ID3D11RenderTargetView_Release(rtv);

   /* Have the runtime replay the app's bindings for everything touched. */
   {
      const D3D11DDI_CORELAYER_DEVICECALLBACKS *cb = pD->core.pUMCallbacks;
      cb->pfnStateOmRenderTargetsCb(pD->core.hRTCoreLayer);
      cb->pfnStateOmBlendStateCb(pD->core.hRTCoreLayer);
      cb->pfnStateOmDepthStateCb(pD->core.hRTCoreLayer);
      cb->pfnStateRsRastStateCb(pD->core.hRTCoreLayer);
      cb->pfnStateRsViewportsCb(pD->core.hRTCoreLayer);
      cb->pfnStateIaInputLayoutCb(pD->core.hRTCoreLayer);
      cb->pfnStateIaPrimitiveTopologyCb(pD->core.hRTCoreLayer);
      cb->pfnStateVsShaderCb(pD->core.hRTCoreLayer);
      cb->pfnStatePsShaderCb(pD->core.hRTCoreLayer);
      cb->pfnStateGsShaderCb(pD->core.hRTCoreLayer);
      cb->pfnStateHsShaderCb(pD->core.hRTCoreLayer);
      cb->pfnStateDsShaderCb(pD->core.hRTCoreLayer);
      cb->pfnStatePsSrvCb(pD->core.hRTCoreLayer, 0, 1);
      cb->pfnStatePsSamplerCb(pD->core.hRTCoreLayer, 0, 1);
      cb->pfnStatePsConstBufCb(pD->core.hRTCoreLayer, 0, 1);
   }
   return S_OK;
}
