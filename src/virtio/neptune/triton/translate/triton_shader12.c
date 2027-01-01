/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Translate DXIL shaders for D3D12. The runtime converts older shader models
 * before calling the driver.
 */

#include "triton_core12.h"
#include "triton_container.h"
#include "triton_wa12.h"
#include "triton_log.h"

#include <stdlib.h>

#include "util/bitscan.h"
#include "util/macros.h"

#define FOURCC_ISGN TRITON_FOURCC('I', 'S', 'G', 'N')
#define FOURCC_ISG1 TRITON_FOURCC('I', 'S', 'G', '1')

/* Reject sizes beyond the shader size limit. */
#define MAX_PROGRAM_SIZE (128u << 20)

static void *
copy_container(const void *data, size_t size)
{
    static const BYTE no_digest[16];

    void *copy = malloc(size);
    if (!copy)
        return NULL;
    memcpy(copy, data, size);

    /* An app's container may come without a digest (DXIL built without
     * dxil.dll, experimental shader models), which the host does not take. */
    if (!memcmp((const BYTE *)copy + 4, no_digest, sizeof(no_digest)))
        triton_sign_container(copy, size);
    return copy;
}

VOID
t12_create_shader_common(const D3D12DDIARG_CREATE_SHADER_0010 *args, D3D12DDI_HSHADER shader_handle, const char *stage)
{
    TRITON12_SHADER *shader = shader_handle.pDrvPrivate;
    memset(shader, 0, sizeof(*shader));
    if (!args->pShaderCode)
        return;

    const UINT *code = args->pShaderCode;
    const size_t container_size = triton_get_container_size(code);
    if (container_size) {
        if (container_size < 32 || container_size > MAX_PROGRAM_SIZE) {
            TR_LOG("12.CreateShader(%s): a container of %zu bytes", stage, container_size);
            return;
        }
        shader->container = copy_container(code, container_size);
        shader->size = container_size;
        return;
    }

    /* A program part states its length in DWORDs, then its magic. */
    const size_t program_size = (size_t)code[1] * sizeof(UINT);
    if (code[2] != FOURCC_DXIL || program_size < 16 || program_size > MAX_PROGRAM_SIZE) {
        TR_LOG("12.CreateShader(%s): not a DXIL program (0x%08x 0x%08x 0x%08x)", stage, code[0], code[1], code[2]);
        return;
    }
    const TRITON_CONTAINER_PART part = { FOURCC_DXIL, code, program_size };
    shader->container = triton_build_container(&part, 1, &shader->size);
}

/* The host ignores vertex elements missing from the input signature. Add one
 * entry per input register if the container contains only the program. */
static void
add_input_signature(TRITON12_SHADER *shader)
{
    if (triton_find_container_part(shader->container, shader->size, FOURCC_ISGN, NULL) ||
        triton_find_container_part(shader->container, shader->size, FOURCC_ISG1, NULL))
        return;

    const char *names[32];
    UINT indices[32], registers[32], count = 0;
    for (UINT i = 0; i < shader->inputs->count; i++) {
        const TritonDxilInput *input = &shader->inputs->elems[i];
        /* SV_VertexID and SV_InstanceID are generated. A vertex shader
         * fetches SV_Position from the input layout. */
        if (input->start_row < 0 || input->semantic_kind != 0)
            continue;
        for (UINT row = 0; row < input->rows && count < ARRAY_SIZE(names); row++) {
            names[count] = input->name;
            indices[count] = input->semantic_index[row];
            registers[count] = input->start_row + row;
            count++;
        }
    }
    if (!count)
        return;

    TRITON_CONTAINER_PART parts[2] = { { FOURCC_ISGN }, { FOURCC_DXIL } };
    void *signature = triton_build_input_signature_part(names, indices, registers, count, &parts[0].size);
    if (!signature)
        return;
    parts[0].data = signature;
    parts[1].data = triton_find_container_part(shader->container, shader->size, FOURCC_DXIL, &parts[1].size);

    size_t size = 0;
    void *container = triton_build_container(parts, ARRAY_SIZE(parts), &size);
    free(signature);
    if (!container)
        return;
    free(shader->container);
    shader->container = container;
    shader->size = size;
}

VOID APIENTRY
t12_create_vertex_shader(D3D12DDI_HDEVICE device, const D3D12DDIARG_CREATE_SHADER_0026 *args, D3D12DDI_HSHADER shader_handle)
{
    TRITON12_SHADER *shader = shader_handle.pDrvPrivate;

    t12_create_shader_common(T12_SHADER_0010(args), shader_handle, "vs");
    if (!shader->container)
        return;

    /* Read once for every pipeline state built on it. */
    size_t size = 0;
    const void *program = triton_find_container_part(shader->container, shader->size, FOURCC_DXIL, &size);
    shader->inputs = program ? triton_dxil_read_input_sig(program, size) : NULL;
    if (shader->inputs)
        add_input_signature(shader);
    else
        TR_LOG("12.CreateShader(vs): DXIL input signature unreadable (container %zu bytes)", shader->size);
}

VOID APIENTRY
t12_destroy_shader(D3D12DDI_HDEVICE device, D3D12DDI_HSHADER shader_handle)
{
    TRITON12_SHADER *shader = shader_handle.pDrvPrivate;

    free(shader->container);
    triton_dxil_free_input_sig(shader->inputs);
    free(shader->so_decl);
    shader->container = NULL;
    shader->size = 0;
    shader->inputs = NULL;
    shader->so_decl = NULL;
}

/* Resolve stream output names against the output signature. The names borrow
 * storage from outputs. Fail if an entry cannot be resolved and the backend
 * rejects gaps. */
static bool
get_so_declaration(const struct triton_wa_config *cfg, const TRITON12_SHADER *shader,
                   const TritonDxilInputSig *outputs, D3D12_SO_DECLARATION_ENTRY *entries)
{
    for (UINT i = 0; i < shader->so_decl_count; i++) {
        const D3D12DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *decl = &shader->so_decl[i];
        const UINT mask = decl->RegisterMask & 0xF;
        const UINT first = mask ? ffs(mask) - 1 : 0;

        const TritonDxilInput *element = NULL;
        for (UINT k = 0; outputs && k < outputs->count && !element; k++) {
            const TritonDxilInput *output = &outputs->elems[k];
            if (output->start_row >= 0 && output->stream == decl->Stream &&
                decl->RegisterIndex >= (UINT)output->start_row &&
                decl->RegisterIndex - output->start_row < output->rows &&
                first >= output->start_col && first < output->start_col + output->cols)
                element = output;
        }

        entries[i] = (D3D12_SO_DECLARATION_ENTRY) {
            .Stream = decl->Stream,
            .StartComponent = first,
            .ComponentCount = util_bitcount(mask),
            .OutputSlot = decl->OutputSlot,
        };
        if (element) {
            entries[i].SemanticName = element->name;
            entries[i].SemanticIndex = element->semantic_index[decl->RegisterIndex - element->start_row];
            /* Counted within the element, not the register */
            entries[i].StartComponent = first - element->start_col;
        } else {
            TR_LOG("12.CreatePipelineState: stream-output entry %u (stream %u register %u mask 0x%x) is no output",
                   i, decl->Stream, decl->RegisterIndex, mask);
            if (triton_wa_refuses_so_gap(cfg))
                return false;
        }
    }
    return true;
}

/* Use the geometry shader's output signature, or the preceding vertex or
 * domain shader's signature when the geometry shader has no bytecode. Keep
 * *to_free and *outputs alive until pipeline creation completes. Pipelines
 * without stream output return S_OK with empty outputs.
 *
 * Disable stream output without geometry bytecode for hosts with the
 * STREAM_OUTPUT_GAPS workaround. D3DMetal renders incorrectly in that case
 * even with a valid declaration. */
HRESULT
triton12_pso_stream_output(const struct triton_wa_config *cfg, const TRITON12_SHADER *gs, const TRITON12_SHADER *src,
                           D3D12_STREAM_OUTPUT_DESC *out, void **to_free, TritonDxilInputSig **outputs)
{
    *to_free = NULL;
    *outputs = NULL;
    if (!gs || !gs->has_so || !gs->so_decl_count)
        return S_OK;
    if (!gs->container && triton_wa_refuses_so_gap(cfg))
        return S_OK;

    D3D12_SO_DECLARATION_ENTRY *entries = malloc(gs->so_decl_count * sizeof(*entries));
    if (!entries)
        return E_OUTOFMEMORY;

    if (src && src->container) {
        size_t size = 0;
        const void *program = triton_find_container_part(src->container, src->size, FOURCC_DXIL, &size);
        *outputs = program ? triton_dxil_read_output_sig(program, size) : NULL;
    }
    if (!get_so_declaration(cfg, gs, *outputs, entries)) {
        free(entries);
        triton_dxil_free_input_sig(*outputs);
        *outputs = NULL;
        return E_INVALIDARG;
    }

    out->pSODeclaration = entries;
    out->NumEntries = gs->so_decl_count;
    out->pBufferStrides = gs->so_strides;
    out->NumStrides = gs->so_stride_count;
    out->RasterizedStream = gs->so_rasterized_stream;
    *to_free = entries;
    return S_OK;
}
