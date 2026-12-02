/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * What the workaround code offers the D3D12 half of the driver: the places
 * where something is done for the host's sake, each behind one call.
 */

#ifndef TRITON_WA12_H
#define TRITON_WA12_H

#include "tritonCore12.h"

#ifdef __cplusplus
extern "C" {
#endif

/* What creating a pipeline state takes of the shader code
 * (tritonShader12.c): the stream output description of its geometry
 * shader, and its vertex shader as the host needs it for the layout.  Each
 * hands back what the pipeline's description then points into, for the
 * caller to free once the pipeline is created. */
HRESULT triton12_pso_stream_output(const struct triton_wa_config *cfg,
                                   const TRITON12_SHADER *gs,
                                   const TRITON12_SHADER *src,
                                   D3D12_STREAM_OUTPUT_DESC *pOut, void **ppFree);
void *triton12_wa_pso_vertex_shader(const struct triton_wa_config *cfg,
                                    const TRITON12_SHADER *vs,
                                    const TRITON12_ELAYOUT *el,
                                    D3D12_SHADER_BYTECODE *pVS);
/* The sample mask the host is to be given for the pipeline: the
 * description's, but under target-independent rasterization all samples
 * or none. */
UINT triton12_wa_pso_sample_mask(const struct triton_wa_config *cfg,
                                 const D3D12_GRAPHICS_PIPELINE_STATE_DESC *gd);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_WA12_H */
