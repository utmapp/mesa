/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Reconstruct shader containers from DDI tokens and signatures.
 */

#ifndef TRITON_DXBC_H_INCLUDED
#define TRITON_DXBC_H_INCLUDED

#include "triton_core.h"

#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A shader as the DDI gives it. */
struct TRITON_SHADER_DESC {
    /* The token stream: a version token, the length in DWORDs, the code */
    const UINT *code;

    const D3D11_1DDIARG_SIGNATURE_ENTRY2 *input;
    const D3D11_1DDIARG_SIGNATURE_ENTRY2 *output;
    const D3D11_1DDIARG_SIGNATURE_ENTRY2 *patch;
    uint32_t input_count;
    uint32_t output_count;
    uint32_t patch_count;

    const D3D11DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *so_decl;
    uint32_t so_decl_count;
};

/* Builds the container of a shader, which the caller frees.  With entries,
 * desc's stream output declaration is given in the API's terms: an entry
 * for each of so_decl, one which is no output of the shader without a name. */
HRESULT triton_rebuild_dxbc_container(const TRITON_SHADER_DESC *desc, D3D11_SO_DECLARATION_ENTRY *entries,
                                      void **container, size_t *size);

/* Build a caller-owned container with only the input signature needed by
 * CreateInputLayout. */
HRESULT triton_build_input_signature(const D3D10DDIARG_INPUT_ELEMENT_DESC *elements, uint32_t count,
                                     void **container, size_t *size);

/* A copy of desc and all it points to, but its stream output declaration,
 * in one piece of memory which the caller frees.  Its signatures have every
 * register the shader declares, which those of the DDI may not: a shader is
 * built from a copy.  E_INVALIDARG when its code is damaged. */
HRESULT triton_copy_shader_desc(const TRITON_SHADER_DESC *desc, TRITON_SHADER_DESC **copy);

/* The semantic index of the attribute (ATTRIB) in a register: vertex
 * elements and vertex shader inputs are matched by it, and the outputs of
 * a stage with the inputs of the next by it and their first component. */
static inline uint32_t
triton_attribute_index(uint32_t reg)
{
    return reg * 4;
}

/* ---------- The types of vertex inputs ----------
 *
 * A D3D10_SB_REGISTER_COMPONENT_TYPE for each of the 32 input registers, 0
 * for one which is not there. */

static inline uint64_t
triton_input_type(uint32_t reg, D3D10_SB_REGISTER_COMPONENT_TYPE type)
{
    return reg < 32 ? (uint64_t)type << (reg * 2) : 0;
}

/* The type a vertex format is read as. */
D3D10_SB_REGISTER_COMPONENT_TYPE triton_get_format_type(DXGI_FORMAT format);

/* The types of a vertex shader's inputs, and setting them. */
uint64_t triton_get_input_types(const TRITON_SHADER_DESC *desc);
void triton_set_input_types(TRITON_SHADER_DESC *desc, uint64_t types);

/* The types of a shader with those of the layout where both have a register. */
static inline uint64_t
triton_merge_input_types(uint64_t shader, uint64_t layout)
{
    const uint64_t in_both = (shader | shader >> 1) & (layout | layout >> 1) & 0x5555555555555555ull;
    const uint64_t mask = in_both * 3;
    return (shader & ~mask) | (layout & mask);
}

#ifdef __cplusplus
}
#endif

#endif /* TRITON_DXBC_H_INCLUDED */
