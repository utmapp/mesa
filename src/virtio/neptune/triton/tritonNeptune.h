/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * What Triton's translation and workaround code may ask of the Neptune
 * client: the host's identity, its capabilities and the workarounds it asks
 * for.  The client's own headers declare the wire protocol's DirectX types,
 * which collide with the SDK's, so nothing here is of them: this header
 * includes <stdint.h> and <stdbool.h> alone, and tritonSharedBridge.c, which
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

/* The bits the host reported for the device's back end; 0 before a device
 * has brought a ring up. */
uint32_t triton_npt_workaround_flags(void);

/* Which D3D implementation the host has behind an API (NPT_HOST_BACKEND_*).
 * Unknown is what a host predating the report says: what is done for one
 * back end's sake is then done as for any. */
enum triton_backend {
    TRITON_BACKEND_UNKNOWN      = 0,
    TRITON_BACKEND_D3DMETAL     = 1,
    TRITON_BACKEND_DXMT         = 2,
    TRITON_BACKEND_DXVK         = 3,
    TRITON_BACKEND_VKD3D_PROTON = 4,
};

/* api: 11 or 12.  From the adapter's capset, so it answers before any
 * device exists. */
enum triton_backend triton_npt_backend(int api);

/* Whether NPT_DEBUG names `name` (a token of npt_env.c).  A lookup by
 * string: ask once and keep the answer. */
bool triton_npt_debug(const char *name);

/* The format the host creates a shared or presentable texture of a DXGI
 * format with. */
uint32_t triton_npt_shared_host_format(uint32_t dxgi_format);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_NEPTUNE_H */
