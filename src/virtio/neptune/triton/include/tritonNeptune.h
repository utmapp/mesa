/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * What Triton's translation and workaround code may ask of the Neptune
 * client: the host's identity, its capabilities and the workarounds it asks
 * for.  The client's own headers declare the wire protocol's DirectX types,
 * which collide with the SDK's, so nothing here is of them: this header
 * includes <stdint.h> and <stdbool.h> alone, and tritonNeptune.c, which
 * sees both sides, asserts that the values written out here are the
 * client's.
 */

#ifndef TRITON_NEPTUNE_H
#define TRITON_NEPTUNE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The host's capabilities, as its capset says (NPT_CAPSET_CAP_*).  A clear
 * bit always means "not supported". */
#define TRITON_HOSTCAP_D3D12                     (1u << 0)
#define TRITON_HOSTCAP_TBDR                      (1u << 1)
#define TRITON_HOSTCAP_EXTENDED_RESOURCE_SHARING (1u << 3)
#define TRITON_HOSTCAP_MAP_DEFAULT_BUFFERS       (1u << 4)
#define TRITON_HOSTCAP_SHADER_CACHE              (1u << 5)
/* Host D3D12 backend consumes DXIL containers (SM 6.x) directly. */
#define TRITON_HOSTCAP_DXIL                      (1u << 6)
/* The host does target-independent rasterization by itself. */
#define TRITON_HOSTCAP_D3D11_TIR                 (1u << 8)

uint32_t triton_npt_capset_flags(void);

/* What the host's back end asks the guest to work around (NPT_WA_*): each
 * names a patch applied only when its bit is set. */
#define TRITON_WA_WIDEN_SCALAR_VS_INPUT_MASK        (1u << 0)
#define TRITON_WA_TYPE_VS_INPUT_FROM_VERTEX_FORMAT  (1u << 1)
#define TRITON_WA_LINEARIZE_NOPERSPECTIVE_PS_INPUT  (1u << 2)
#define TRITON_WA_FILL_PS_INPUT_COVERAGE_UNDER_TIR  (1u << 3)
#define TRITON_WA_OM_SAMPLE_MASK_WITHOUT_TARGETS    (1u << 4)
#define TRITON_WA_STREAM_OUTPUT_GAPS                (1u << 5)

/* The bits the host reported for the device's back end; 0 before a device
 * has brought a ring up. */
uint32_t triton_npt_workaround_flags(void);

/* Which D3D implementation the host has behind an API (NPT_HOST_BACKEND_*),
 * as the caps ledger names it. */
enum triton_backend {
    TRITON_BACKEND_UNKNOWN      = 0,
    TRITON_BACKEND_D3DMETAL     = 1,
    TRITON_BACKEND_DXMT         = 2,
    TRITON_BACKEND_DXVK         = 3,
    TRITON_BACKEND_VKD3D_PROTON = 4,
};

/* The format the host creates a shared or presentable texture of a DXGI
 * format with. */
uint32_t triton_npt_shared_host_format(uint32_t dxgi_format);

/* Reads a Neptune capset, whose ID is TRITON_CAPSET_ID.  It starts with a
 * structure of TRITON_CAPSET_STRUCT_SIZE bytes, and the host's list of D3D
 * capabilities follows.  Returns false if the capset is too short or uses a
 * different wire format than this driver.
 *
 * *backend holds the D3D11 back end in bits 0-7 and the D3D12 back end in bits
 * 8-15.  *list points into the buffer that the caller passed. */
#define TRITON_CAPSET_ID 7u
#define TRITON_CAPSET_STRUCT_SIZE 60u
bool triton_npt_parse_capset(const void *capset, uint32_t len,
                             uint32_t *caps_flags,
                             uint32_t *backend, const void **list,
                             uint32_t *list_size);

/* The list: an entry is the answer of one API (TRITON_D3DCAPS_API_*) to one
 * query, the API's own structure for it; `feature` is the API's number for
 * the query, or one of ours below, each a uint32_t.  Copies the entry to
 * out when it is there with exactly out_size bytes; false otherwise. */
#define TRITON_D3DCAPS_API_D3D11 11u
#define TRITON_D3DCAPS_API_D3D12 12u
#define TRITON_D3DCAPS_FEATURE_LEVEL         0x8000u
#define TRITON_D3DCAPS_REALTIME_QUEUE_TYPES  0x8001u
#define TRITON_D3DCAPS_HIGHEST_SHADER_MODEL  0x8002u
#define TRITON_D3DCAPS_ROW_MAJOR_ON_CPU_HEAP 0x8003u
#define TRITON_D3DCAPS_WORKAROUND_FLAGS      0x8004u
bool triton_npt_d3d_caps_entry(const void *list, uint32_t list_size,
                               unsigned api, unsigned feature, void *out,
                               uint32_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_NEPTUNE_H */
