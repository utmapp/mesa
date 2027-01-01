/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * DXGI blits requiring scaling or format conversion. Prefer the backend blit
 * when available and fall back to drawing a textured quad.
 */

#include "triton_core.h"
#include "triton_log.h"
#include <dxgiddi.h>
#include "triton_blit_shaders.h"

#include "util/u_atomic.h"

/* Lazily create the stretch/convert blit objects (the blit_* block of
 * TRITON_DEVICE_CORE).  A failed init latches
 * blit_init_failed so it is attempted once; partially created objects are
 * released by DestroyDevice. */
static BOOL
triton_blit_ensure(TRITON_DEVICE_CORE *dev)
{
   if (dev->blit_vs && dev->blit_ps && dev->blit_sampler && dev->blit_cb)
      return TRUE;
   if (dev->blit_init_failed)
      return FALSE;
   dev->blit_init_failed = TRUE;

   HRESULT hr = ID3D11Device5_CreateVertexShader(dev->device,
                                                 triton_blit_vs,
                                                 sizeof(triton_blit_vs),
                                                 NULL, &dev->blit_vs);
   if (FAILED(hr) || !dev->blit_vs) {
      TR_LOG("blit: CreateVertexShader failed 0x%08lx", hr);
      return FALSE;
   }
   hr = ID3D11Device5_CreatePixelShader(dev->device,
                                        triton_blit_ps,
                                        sizeof(triton_blit_ps),
                                        NULL, &dev->blit_ps);
   if (FAILED(hr) || !dev->blit_ps) {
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
   hr = ID3D11Device5_CreateSamplerState(dev->device, &sd, &dev->blit_sampler);
   if (FAILED(hr) || !dev->blit_sampler) {
      TR_LOG("blit: CreateSamplerState failed 0x%08lx", hr);
      return FALSE;
   }
   D3D11_BUFFER_DESC bd;
   memset(&bd, 0, sizeof(bd));
   bd.ByteWidth = 32;
   bd.Usage     = D3D11_USAGE_DEFAULT;
   bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
   hr = ID3D11Device5_CreateBuffer(dev->device, &bd, NULL, &dev->blit_cb);
   if (FAILED(hr) || !dev->blit_cb) {
      TR_LOG("blit: CreateBuffer(cb) failed 0x%08lx", hr);
      return FALSE;
   }
   dev->blit_init_failed = FALSE;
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
triton_blt_encode_format(DXGI_FORMAT src_host, DXGI_FORMAT dst_host)
{
   BOOL decoded = FALSE, is_float = FALSE;
   switch (src_host) {
   case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
   case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
   case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
      decoded = TRUE;
      break;
   case DXGI_FORMAT_R16G16B16A16_FLOAT:
   case DXGI_FORMAT_R32G32B32A32_FLOAT:
   case DXGI_FORMAT_R11G11B10_FLOAT:
      is_float = TRUE;
      break;
   default:
      break;
   }
   if (!decoded && !is_float)
      return DXGI_FORMAT_UNKNOWN;
   switch (dst_host) {
   case DXGI_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
   case DXGI_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
   case DXGI_FORMAT_B8G8R8X8_UNORM: return DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
   default:                         return DXGI_FORMAT_UNKNOWN;
   }
}

/* Check whether gamma conversion requires a different destination view
 * format. A native-format blit is equivalent only if the view format stays
 * the same. */
BOOL
triton_blt_reencodes(const TRITON_RESOURCE_CORE *dst, const TRITON_RESOURCE_CORE *src)
{
   return (dst->host_mutable || (!(dst->bind_flags & D3D10_DDI_BIND_RENDER_TARGET) &&
                                 !dst->host_render_target)) &&
          triton_blt_encode_format(src->host_format, dst->host_format) !=
             DXGI_FORMAT_UNKNOWN;
}

/* GPU stretch/convert blit: draw the source box into the dst rect through a
 * fullscreen triangle.  CopySubresourceRegion cannot stretch, and the host
 * D3D stack silently copies ZEROS across format families -- the runtime's
 * blt-model exclusive-fullscreen present (R8G8B8A8 back buffer ->
 * B8G8R8A8 primary, Convert|Stretch) therefore left the primary
 * zero-filled and the display scanned out pure black.
 *
 * Pipeline state is driven directly on the immediate context; afterwards
 * every touched binding is dirtied through the runtime's pfnState*Cb callbacks so the runtime replays the app's state
 * through the ordinary DDI before its next draw (the same mechanism
 * RotateResourceIdentities uses above).  Predication is deliberately left
 * alone: there is no dirty callback for it, and a present-path blt under
 * active predication does not occur in practice. */
HRESULT
triton_blt_stretch(TRITON_DEVICE_CORE *dev,
                   TRITON_RESOURCE_CORE *dst, UINT dst_subresource,
                   const RECT *dst_rect,
                   TRITON_RESOURCE_CORE *src, UINT src_subresource,
                   const RECT *box, UINT rotation)
{
   const UINT dst_left = dst_rect->left, dst_top = dst_rect->top;
   const UINT dst_right = dst_rect->right, dst_bottom = dst_rect->bottom;
   ID3D11ShaderResourceView *srv = NULL;
   ID3D11RenderTargetView   *rtv = NULL;
   HRESULT hr;

   const UINT src_mips  = src->mip_levels ? src->mip_levels : 1;
   const UINT src_mip   = src_subresource % src_mips;
   const UINT src_slice = src_subresource / src_mips;
   const UINT dst_mips  = dst->mip_levels ? dst->mip_levels : 1;
   const UINT dst_mip   = dst_subresource % dst_mips;
   const UINT dst_slice = dst_subresource / dst_mips;

   /* Subresource 0 (every present blt): NULL view descs, so the views
    * inherit the host texture's real format -- primaries are created with
    * a host-normalised format that can differ from dst->format. */
   if (src_subresource == 0) {
      hr = ID3D11Device5_CreateShaderResourceView(dev->device, src->resource,
                                                  NULL, &srv);
   } else {
      D3D11_SHADER_RESOURCE_VIEW_DESC sdc;
      memset(&sdc, 0, sizeof(sdc));
      sdc.Format = src->host_format;
      if (src->array_size > 1) {
         sdc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
         sdc.Texture2DArray.MostDetailedMip  = src_mip;
         sdc.Texture2DArray.MipLevels        = 1;
         sdc.Texture2DArray.FirstArraySlice  = src_slice;
         sdc.Texture2DArray.ArraySize        = 1;
      } else {
         sdc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
         sdc.Texture2D.MostDetailedMip = src_mip;
         sdc.Texture2D.MipLevels       = 1;
      }
      hr = ID3D11Device5_CreateShaderResourceView(dev->device, src->resource,
                                                  &sdc, &srv);
   }
   if (FAILED(hr) || !srv) {
      static int srv_log_count;
      const int n = p_atomic_inc_return(&srv_log_count);
      if (n == 1 || (n & 255) == 0)
         TR_LOG("blit: CreateShaderResourceView failed 0x%08lx #%d (fmt=%d bind=0x%x)",
                hr, n, (int)src->format, src->bind_flags);
      return FAILED(hr) ? hr : E_FAIL;
   }

   const DXGI_FORMAT dst_host = dst->host_format;
   const DXGI_FORMAT src_host = src->host_format;
   /* Draw directly into a renderable or presentable destination when its view
    * is available. Otherwise draw into a temporary target and copy the
    * rectangle. The copy preserves bits, so choose the temporary format for
    * the draw, including any sRGB conversion. */
   const BOOL described_rt = (dst->bind_flags & D3D10_DDI_BIND_RENDER_TARGET) != 0;
   BOOL via_copy = !described_rt && !dst->host_render_target;
   DXGI_FORMAT encode_fmt = DXGI_FORMAT_UNKNOWN;
   ID3D11Texture2D *tmp = NULL;
   hr = E_FAIL;
   if (!via_copy) {
      encode_fmt = dst->host_mutable
         ? triton_blt_encode_format(src_host, dst_host)
         : DXGI_FORMAT_UNKNOWN;
      if (dst_subresource == 0 && encode_fmt == DXGI_FORMAT_UNKNOWN) {
         hr = ID3D11Device5_CreateRenderTargetView(dev->device, dst->resource,
                                                   NULL, &rtv);
      } else {
         D3D11_RENDER_TARGET_VIEW_DESC rdc;
         memset(&rdc, 0, sizeof(rdc));
         rdc.Format = encode_fmt != DXGI_FORMAT_UNKNOWN ? encode_fmt : dst_host;
         if (dst->array_size > 1) {
            rdc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
            rdc.Texture2DArray.MipSlice        = dst_mip;
            rdc.Texture2DArray.FirstArraySlice = dst_slice;
            rdc.Texture2DArray.ArraySize       = 1;
         } else {
            rdc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            rdc.Texture2D.MipSlice = dst_mip;
         }
         hr = ID3D11Device5_CreateRenderTargetView(dev->device, dst->resource,
                                                   &rdc, &rtv);
      }
      via_copy = (FAILED(hr) || !rtv) && !described_rt;
   }
   if (via_copy) {
      encode_fmt = triton_blt_encode_format(src_host, dst_host);
      D3D11_TEXTURE2D_DESC td;
      memset(&td, 0, sizeof(td));
      td.Width            = dst_right - dst_left;
      td.Height           = dst_bottom - dst_top;
      td.MipLevels        = 1;
      td.ArraySize        = 1;
      td.Format           = encode_fmt != DXGI_FORMAT_UNKNOWN ? encode_fmt : dst_host;
      td.SampleDesc.Count = 1;
      td.Usage            = D3D11_USAGE_DEFAULT;
      td.BindFlags        = D3D11_BIND_RENDER_TARGET;
      /* A copy into a multisampled destination takes a multisampled
       * source; a typeless format has no view to draw through but a typed
       * one, which the destination does not name; and a format the host
       * cannot render to (block-compressed, say) is not asked for: a
       * refused create is not free. */
      hr = dst->sample_desc.Count > 1 || !td.Width || !td.Height ||
           triton_format_typeless(td.Format) ||
           !triton_format_renderable(dev, td.Format)
         ? E_INVALIDARG
         : ID3D11Device5_CreateTexture2D(dev->device, &td, NULL, &tmp);
      if (SUCCEEDED(hr))
         hr = ID3D11Device5_CreateRenderTargetView(dev->device, (ID3D11Resource *)tmp,
                                                   NULL, &rtv);
   }
   if (FAILED(hr) || !rtv) {
      static int rtv_log_count;
      const int n = p_atomic_inc_return(&rtv_log_count);
      if (n == 1 || (n & 255) == 0)
         TR_LOG("blit: CreateRenderTargetView%s failed 0x%08lx #%d (fmt=%d bind=0x%x)",
                via_copy ? " of a render target to copy from" : "", hr, n,
                (int)dst->format, dst->bind_flags);
      if (tmp)
         ID3D11Texture2D_Release(tmp);
      ID3D11ShaderResourceView_Release(srv);
      return FAILED(hr) ? hr : E_FAIL;
   }

   /* Quad UV [0,1]^2 -> source box in normalised source-texture coords. */
   UINT sw = src->width  >> src_mip; if (!sw) sw = 1;
   UINT sh = src->height >> src_mip; if (!sh) sh = 1;
   const FLOAT du = (FLOAT)(box->right - box->left) / (FLOAT)sw;
   const FLOAT dv = (FLOAT)(box->bottom - box->top) / (FLOAT)sh;
   const FLOAT u0 = (FLOAT)box->left / (FLOAT)sw;
   const FLOAT v0 = (FLOAT)box->top  / (FLOAT)sh;
   /* Supply the transform rows and offset for triton_blit.hlsl. Match the
    * backend blit's counterclockwise display rotation. ROTATE90 maps the top
    * left corner to the bottom left. */
   FLOAT consts[8] = { du, 0.f, 0.f, dv, u0, v0, 0.f, 0.f };
   switch (rotation) {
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

   if (!triton_blit_ensure(dev)) {
      if (tmp)
         ID3D11Texture2D_Release(tmp);
      ID3D11ShaderResourceView_Release(srv);
      ID3D11RenderTargetView_Release(rtv);
      return E_FAIL;
   }
   ID3D11DeviceContext4 *c = dev->context;
   ID3D11DeviceContext4_UpdateSubresource(c, (ID3D11Resource *)dev->blit_cb,
                                          0, NULL, consts, 0, 0);
   ID3D11DeviceContext4_OMSetRenderTargets(c, 1, &rtv, NULL);
   ID3D11DeviceContext4_OMSetBlendState(c, NULL, NULL, 0xFFFFFFFFu);
   ID3D11DeviceContext4_OMSetDepthStencilState(c, NULL, 0);
   ID3D11DeviceContext4_RSSetState(c, NULL);
   {
      D3D11_VIEWPORT vp;
      vp.TopLeftX = tmp ? 0.0f : (FLOAT)dst_left;
      vp.TopLeftY = tmp ? 0.0f : (FLOAT)dst_top;
      vp.Width    = (FLOAT)(dst_right - dst_left);
      vp.Height   = (FLOAT)(dst_bottom - dst_top);
      vp.MinDepth = 0.0f;
      vp.MaxDepth = 1.0f;
      ID3D11DeviceContext4_RSSetViewports(c, 1, &vp);
   }
   ID3D11DeviceContext4_IASetInputLayout(c, NULL);
   ID3D11DeviceContext4_IASetPrimitiveTopology(c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   ID3D11DeviceContext4_VSSetShader(c, dev->blit_vs, NULL, 0);
   ID3D11DeviceContext4_PSSetShader(c, dev->blit_ps, NULL, 0);
   ID3D11DeviceContext4_GSSetShader(c, NULL, NULL, 0);
   ID3D11DeviceContext4_HSSetShader(c, NULL, NULL, 0);
   ID3D11DeviceContext4_DSSetShader(c, NULL, NULL, 0);
   ID3D11DeviceContext4_PSSetShaderResources(c, 0, 1, &srv);
   ID3D11DeviceContext4_PSSetSamplers(c, 0, 1, &dev->blit_sampler);
   ID3D11DeviceContext4_PSSetConstantBuffers(c, 0, 1, &dev->blit_cb);
   ID3D11DeviceContext4_Draw(c, 3, 0);
   {
      /* Unbind our views before the runtime replays app state, so the
       * primary is never simultaneously bound as PS resource and render
       * target across the replay. */
      ID3D11ShaderResourceView *null_srv = NULL;
      ID3D11RenderTargetView   *null_rtv = NULL;
      ID3D11DeviceContext4_PSSetShaderResources(c, 0, 1, &null_srv);
      ID3D11DeviceContext4_OMSetRenderTargets(c, 1, &null_rtv, NULL);
   }
   if (tmp)
      ID3D11DeviceContext4_CopySubresourceRegion(c, dst->resource, dst_subresource,
                                                 dst_left, dst_top, 0,
                                                 (ID3D11Resource *)tmp, 0, NULL);

   if (tmp)
      ID3D11Texture2D_Release(tmp);
   ID3D11ShaderResourceView_Release(srv);
   ID3D11RenderTargetView_Release(rtv);

   /* Have the runtime replay the app's bindings for everything touched. */
   {
      const D3D11DDI_CORELAYER_DEVICECALLBACKS *cb = dev->um_callbacks;
      cb->pfnStateOmRenderTargetsCb(dev->rt_core_layer);
      cb->pfnStateOmBlendStateCb(dev->rt_core_layer);
      cb->pfnStateOmDepthStateCb(dev->rt_core_layer);
      cb->pfnStateRsRastStateCb(dev->rt_core_layer);
      cb->pfnStateRsViewportsCb(dev->rt_core_layer);
      cb->pfnStateIaInputLayoutCb(dev->rt_core_layer);
      cb->pfnStateIaPrimitiveTopologyCb(dev->rt_core_layer);
      cb->pfnStateVsShaderCb(dev->rt_core_layer);
      cb->pfnStatePsShaderCb(dev->rt_core_layer);
      cb->pfnStateGsShaderCb(dev->rt_core_layer);
      cb->pfnStateHsShaderCb(dev->rt_core_layer);
      cb->pfnStateDsShaderCb(dev->rt_core_layer);
      cb->pfnStatePsSrvCb(dev->rt_core_layer, 0, 1);
      cb->pfnStatePsSamplerCb(dev->rt_core_layer, 0, 1);
      cb->pfnStatePsConstBufCb(dev->rt_core_layer, 0, 1);
   }
   return S_OK;
}
