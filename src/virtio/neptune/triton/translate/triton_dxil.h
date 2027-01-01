/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * DXIL signature reader (triton_dxil.c).
 */

#ifndef TRITON_DXIL_H_INCLUDED
#define TRITON_DXIL_H_INCLUDED

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The fourcc of a container's DXIL part, and of the DxilProgramHeader at
 * its dword 2: 'DXIL'. */
#define FOURCC_DXIL 0x4C495844u

typedef struct TritonDxilInput {
    const char     *name;           /* SemanticName, NUL-terminated */
    const uint32_t *semantic_index; /* one per row */
    int32_t         start_row;      /* -1: not register-allocated (SV_VertexID) */
    uint32_t        rows;
    uint32_t        start_col;
    uint32_t        semantic_kind;   /* DXIL SemanticKind; 0 = arbitrary */
    uint32_t        cols;
    uint32_t        stream;         /* geometry-shader output stream */
} TritonDxilInput;

typedef struct TritonDxilInputSig {
    uint32_t         count;
    TritonDxilInput *elems;
} TritonDxilInputSig;

/* Read the input signature of a DXIL program part (DxilProgramHeader onward)
 * from its dx.entryPoints metadata.  NULL when the part is malformed or
 * carries no entry point; a shader without inputs yields count == 0. */
TritonDxilInputSig *triton_dxil_read_input_sig(const void *program,
                                               size_t program_size);

/* The same for the output signature, which stream output names its
 * registers against. */
TritonDxilInputSig *triton_dxil_read_output_sig(const void *program,
                                                size_t program_size);

void triton_dxil_free_input_sig(TritonDxilInputSig *sig);

/* Semantic name and index the shader reads at input register reg, or NULL
 * when no element occupies that register. */
const char *triton_dxil_input_semantic(const TritonDxilInputSig *sig,
                                       uint32_t reg, uint32_t *sem_index);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_DXIL_H_INCLUDED */
