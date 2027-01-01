/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D11 workaround entry points. Each operation checks the relevant backend
 * flag.
 */

#ifndef TRITON_WA_H
#define TRITON_WA_H

#include "triton_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Replace the shader container if a workaround modifies it. A NULL coverage
 * argument preserves the original input coverage. */
HRESULT triton_wa_patch_shader(const struct triton_wa_config *cfg, const uint32_t *coverage, void **container,
                               size_t *size);

/* Whether a pixel shader reads its input coverage, on a back end which needs
 * a fixed one under target-independent rasterization. */
bool triton_wa_patches_coverage(const struct triton_wa_config *cfg, const TRITON_SHADER_DESC *desc);

/* Compute the fixed input coverage and host sample mask for the current
 * bindings. Zero coverage discards every sample. */
bool triton_wa_fixed_coverage(const TRITON_DEVICE_CORE *dev, uint32_t *coverage);
UINT triton_wa_sample_mask(const TRITON_DEVICE_CORE *dev);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_WA_H */
