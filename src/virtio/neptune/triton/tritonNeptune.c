/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Neptune-internals side of the Triton shared-resource bridge (see
 * tritonSharedBridge.h).  Speaks the Neptune transport (ring, SHARED
 * subgroup dispatch, COM wrapper cache) that the Triton DDI TUs cannot.
 */

#include "tritonSharedBridge.h"
#include "tritonWaConfig.h"

#include <string.h>

#include "npt_com.h"
#include "npt_common.h"
#include "npt_device.h"
#include "npt_dispatch.h"
#include "npt_env.h"
#include "npt_event.h"
#include "npt_overrides.h"
#include "npt_renderer.h"
#include "npt_shared_texture.h"
#include "npt_workaround.h"
#include "neptune-protocol/npt_protocol_transport.h"

#include "neptune-protocol/npt_protocol_defs.h"

/* The two descs carry the same export half but are copied field by
 * field, so only the plane-array bound has to agree. */
_Static_assert(TRITON_SHARED_MAX_PLANES == NPT_SHARED_TEXTURE_MAX_PLANES,
               "shared texture plane count mismatch");

/* caps_flags crosses this bridge verbatim, and the Triton TUs cannot
 * include npt headers, so the bit assignment is spelled out twice.  This
 * TU sees both copies; pin them together here. */
_Static_assert(TRITON_HOSTCAP_D3D12 == NPT_CAPSET_CAP_D3D12 &&
               TRITON_HOSTCAP_TBDR == NPT_CAPSET_CAP_TBDR &&
               TRITON_HOSTCAP_EXTENDED_RESOURCE_SHARING ==
                  NPT_CAPSET_CAP_EXTENDED_RESOURCE_SHARING &&
               TRITON_HOSTCAP_MAP_DEFAULT_BUFFERS ==
                  NPT_CAPSET_CAP_MAP_DEFAULT_BUFFERS &&
               TRITON_HOSTCAP_SHADER_CACHE == NPT_CAPSET_CAP_SHADER_CACHE &&
               TRITON_HOSTCAP_DXIL == NPT_CAPSET_CAP_DXIL &&
               TRITON_HOSTCAP_D3D11_TIR == NPT_CAPSET_CAP_D3D11_TIR,
               "host capset bit assignment mismatch");

_Static_assert(TRITON_BACKEND_UNKNOWN == NPT_HOST_BACKEND_UNKNOWN &&
               TRITON_BACKEND_D3DMETAL == NPT_HOST_BACKEND_D3DMETAL &&
               TRITON_BACKEND_DXMT == NPT_HOST_BACKEND_DXMT &&
               TRITON_BACKEND_DXVK == NPT_HOST_BACKEND_DXVK &&
               TRITON_BACKEND_VKD3D_PROTON == NPT_HOST_BACKEND_VKD3D_PROTON,
               "back end identity mismatch");

/* The workarounds the host asks for, in its protocol's bits, as Triton's
 * own keys (tritonWaConfig.h): each protocol bit names the patch of the
 * same name. */
uint32_t
triton_npt_wa_flags(uint32_t npt_flags)
{
   static const struct { uint32_t npt, triton; } map[] = {
      { NPT_WA_WIDEN_SCALAR_VS_INPUT_MASK, TRITON_WA_WIDEN_SCALAR_VS_INPUT_MASK },
      { NPT_WA_TYPE_VS_INPUT_FROM_VERTEX_FORMAT,
        TRITON_WA_TYPE_VS_INPUT_FROM_VERTEX_FORMAT },
      { NPT_WA_LINEARIZE_NOPERSPECTIVE_PS_INPUT,
        TRITON_WA_LINEARIZE_NOPERSPECTIVE_PS_INPUT },
      { NPT_WA_FILL_PS_INPUT_COVERAGE_UNDER_TIR,
        TRITON_WA_FILL_PS_INPUT_COVERAGE_UNDER_TIR },
      { NPT_WA_OM_SAMPLE_MASK_WITHOUT_TARGETS,
        TRITON_WA_OM_SAMPLE_MASK_WITHOUT_TARGETS },
      { NPT_WA_STREAM_OUTPUT_GAPS, TRITON_WA_STREAM_OUTPUT_GAPS },
      { NPT_WA_LIFT_MSAA_FAMILY, TRITON_WA_LIFT_MSAA_FAMILY },
      { NPT_WA_CONSERVATIVE_RASTER_TIER1_LABEL,
        TRITON_WA_CONSERVATIVE_RASTER_TIER1_LABEL },
   };
   /* Every workaround is the host's to ask for. */
   _Static_assert(sizeof(map) / sizeof(map[0]) == TRITON_WA_ID_COUNT,
                  "a workaround without a protocol bit");
   uint32_t flags = 0;
   for (unsigned i = 0; i < sizeof(map) / sizeof(map[0]); i++)
      if (npt_flags & map[i].npt)
         flags |= map[i].triton;
   return flags;
}

_Static_assert(TRITON_CAPSET_ID == NPT_CAPSET_ID &&
               TRITON_CAPSET_STRUCT_SIZE == sizeof(struct npt_capset) &&
               TRITON_D3DCAPS_API_D3D11 == NPT_CAPSET_D3D_API_D3D11 &&
               TRITON_D3DCAPS_API_D3D12 == NPT_CAPSET_D3D_API_D3D12 &&
               TRITON_D3DCAPS_FEATURE_LEVEL == NPT_CAPSET_D3D_FEATURE_LEVEL &&
               TRITON_D3DCAPS_REALTIME_QUEUE_TYPES ==
                  NPT_CAPSET_D3D_REALTIME_QUEUE_TYPES &&
               TRITON_D3DCAPS_HIGHEST_SHADER_MODEL ==
                  NPT_CAPSET_D3D_HIGHEST_SHADER_MODEL &&
               TRITON_D3DCAPS_ROW_MAJOR_ON_CPU_HEAP ==
                  NPT_CAPSET_D3D_ROW_MAJOR_ON_CPU_HEAP &&
               TRITON_D3DCAPS_WORKAROUND_FLAGS ==
                  NPT_CAPSET_D3D_WORKAROUND_FLAGS,
               "capset mirror mismatch");

bool
triton_npt_parse_capset(const void *capset, uint32_t len,
                        uint32_t *caps_flags, uint32_t *backend,
                        const void **list, uint32_t *list_size)
{
   struct npt_capset c;
   if (len < sizeof(c))
      return false;
   memcpy(&c, capset, sizeof(c));
   if (c.wire_format_version != NPT_PROTOCOL_WIRE_VERSION) {
      npt_log("capset: host wire format 0x%08x, ours 0x%08x",
              c.wire_format_version, (unsigned)NPT_PROTOCOL_WIRE_VERSION);
      return false;
   }
   *caps_flags = c.caps_flags;
   *backend = (c.backend_d3d11 & 0xffu) | ((c.backend_d3d12 & 0xffu) << 8);
   *list = (const uint8_t *)capset + sizeof(c);
   /* A list cut short by the caller's buffer is read as far as it goes:
    * the walker stops at the first entry that does not fit. */
   *list_size = c.d3d_caps_size <= len - sizeof(c) ? c.d3d_caps_size
                                                   : len - (uint32_t)sizeof(c);
   return true;
}

bool
triton_npt_d3d_caps_entry(const void *list, uint32_t list_size, unsigned api,
                          unsigned feature, void *out, uint32_t out_size)
{
   for (const struct npt_capset_d3d_entry *e =
           npt_capset_d3d_next(list, list_size, NULL);
        e; e = npt_capset_d3d_next(list, list_size, e)) {
      if (e->api == api && e->feature == feature && e->size == out_size) {
         memcpy(out, npt_capset_d3d_data(e), out_size);
         return true;
      }
   }
   return false;
}


uint32_t
triton_npt_shared_host_format(uint32_t dxgi_format)
{
   return npt_shared_texture_host_format(dxgi_format);
}

bool
tritonSharedBridgeExportBlob(void *pResourceWrapper,
                             struct triton_shared_texture_desc *opts)
{
   if (!opts)
      return false;

   /* Export via the shared helper, then copy the export half into the
    * Triton-side desc. */
   struct npt_shared_texture_desc exp;
   memset(&exp, 0, sizeof(exp));
   if (!npt_shared_texture_export_blob(pResourceWrapper, &exp))
      return false;

   opts->blob_id = exp.blob_id;
   opts->create_ctx_id = exp.create_ctx_id;
   opts->plane_count = exp.plane_count;
   opts->texture_layout = exp.texture_layout;
   opts->modifier = exp.modifier;
   opts->allocation_size = exp.allocation_size;
   for (uint32_t i = 0;
        i < exp.plane_count && i < TRITON_SHARED_MAX_PLANES; i++) {
      opts->planes[i].offset = exp.planes[i].offset;
      opts->planes[i].pitch = exp.planes[i].pitch;
   }
   return true;
}

static void *
tritonSharedBridgeOpen(void *pDeviceWrapper, uint32_t res_id,
                       const struct triton_shared_texture_desc *opts,
                       const GUID *wrap_iid)
{
   if (!pDeviceWrapper || !res_id || !opts)
      return NULL;
   struct npt_device *dev = npt_com_self_device(pDeviceWrapper);
   if (!dev)
      return NULL;
   if (opts->plane_count < 1 ||
       opts->plane_count > NPT_BLOB_EXPORT_MAX_PLANES)
      return NULL;

   /* Mint the consumer-side object id up front; the host registers the
    * imported texture under it, so the wrapper we build below resolves
    * to the same host object on subsequent calls. */
   uint64_t mint = npt_com_allocate_next_id();

   struct npt_cmd_shared_open_res cmd;
   memset(&cmd, 0, sizeof(cmd));
   cmd.mint_object_id = mint;
   cmd.res_id = res_id;
   cmd.width = opts->width;
   cmd.height = opts->height;
   cmd.mip_levels = opts->mip_levels;
   cmd.array_size = opts->array_size;
   cmd.format = opts->format;
   cmd.sample_count = opts->sample_count;
   cmd.usage = opts->usage;
   cmd.bind_flags = opts->bind_flags;
   cmd.cpu_access_flags = opts->cpu_access_flags;
   cmd.misc_flags = opts->misc_flags;
   cmd.export_info.modifier = opts->modifier;
   cmd.export_info.allocation_size = opts->allocation_size;
   cmd.export_info.plane_count = opts->plane_count;
   cmd.export_info.texture_layout = opts->texture_layout;
   for (uint32_t i = 0; i < opts->plane_count; i++) {
      cmd.export_info.planes[i].offset = opts->planes[i].offset;
      cmd.export_info.planes[i].pitch = opts->planes[i].pitch;
   }

   HRESULT hr = npt_dispatch_shared_open_res(
      npt_com_self_ring(pDeviceWrapper),
      npt_com_self_id(pDeviceWrapper), &cmd);
   if (NPT_FAILED(hr)) {
      npt_log("shared bridge: open res_id=%u failed hr=0x%x", res_id,
              (unsigned)hr);
      return NULL;
   }

   return npt_com_get_or_wrap(dev, wrap_iid, mint,
                              (struct npt_com_base *)pDeviceWrapper);
}

void *
tritonSharedBridgeOpenRes(void *pDeviceWrapper, uint32_t res_id,
                          const struct triton_shared_texture_desc *opts)
{
   return tritonSharedBridgeOpen(pDeviceWrapper, res_id, opts,
                                 &NPT_IID_ID3D11Texture2D);
}

void *
tritonSharedBridgeOpenRes12(void *pDeviceWrapper, uint32_t res_id,
                            const struct triton_shared_texture_desc *opts)
{
   return tritonSharedBridgeOpen(pDeviceWrapper, res_id, opts,
                                 &NPT_IID_ID3D12Resource);
}

