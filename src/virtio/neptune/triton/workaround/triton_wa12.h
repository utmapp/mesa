/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D12 workaround entry points selected by backend flags.
 */

#ifndef TRITON_WA12_H
#define TRITON_WA12_H

#include "triton_core12.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Build the stream output description for pipeline creation. Free *to_free
 * and *outputs after creating the pipeline. */
HRESULT triton12_pso_stream_output(const struct triton_wa_config *cfg,
                                   const TRITON12_SHADER *gs,
                                   const TRITON12_SHADER *src,
                                   D3D12_STREAM_OUTPUT_DESC *out, void **to_free,
                                   TritonDxilInputSig **outputs);
/* Convert the sample mask to all or no samples when emulating
 * target-independent rasterization. */
UINT triton12_wa_pso_sample_mask(const struct triton_wa_config *cfg,
                                 const D3D12_GRAPHICS_PIPELINE_STATE_DESC *gd);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_WA12_H */
