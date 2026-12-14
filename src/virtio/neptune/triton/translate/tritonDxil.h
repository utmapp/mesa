/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * DXIL signature reader (tritonDxil.c).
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
    const char     *Name;           /* SemanticName, NUL-terminated */
    const uint32_t *SemanticIndex;  /* one per row */
    int32_t         StartRow;       /* -1: not register-allocated (SV_VertexID) */
    uint32_t        Rows;
    uint32_t        StartCol;
    uint32_t        SemanticKind;   /* DXIL SemanticKind; 0 = arbitrary */
    uint32_t        Cols;
    uint32_t        Stream;         /* geometry-shader output stream */
} TritonDxilInput;

typedef struct TritonDxilInputSig {
    uint32_t         Count;
    TritonDxilInput *Elems;
} TritonDxilInputSig;

/* Read the input signature of a DXIL program part (DxilProgramHeader onward)
 * from its dx.entryPoints metadata.  NULL when the part is malformed or
 * carries no entry point; a shader without inputs yields Count == 0. */
TritonDxilInputSig *tritonDxilReadInputSig(const void *program,
                                           size_t cbProgram);

/* The same for the output signature, which stream output names its
 * registers against. */
TritonDxilInputSig *tritonDxilReadOutputSig(const void *program,
                                            size_t cbProgram);

void tritonDxilFreeInputSig(TritonDxilInputSig *sig);

/* Semantic name and index the shader reads at input register reg, or NULL
 * when no element occupies that register. */
const char *tritonDxilInputSemantic(const TritonDxilInputSig *sig,
                                    uint32_t reg, uint32_t *pSemIndex);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_DXIL_H_INCLUDED */
