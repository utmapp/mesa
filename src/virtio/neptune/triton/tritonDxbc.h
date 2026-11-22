/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * DXBC container builders and the bounds-checked signature parser shared by
 * the D3D10/11 and D3D12 UMDs (tritonDxbc.c).
 */

#ifndef TRITON_DXBC_H_INCLUDED
#define TRITON_DXBC_H_INCLUDED

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Wrap a DDI token stream plus its DDI signature arrays in a DXBC
 * container.  entryStride is the DDI signature-entry size. */
void *tritonBuildDxbc(const UINT *pTokens, SIZE_T cbTokens,
                      const void *pInEntries,    UINT cInSigs,
                      const void *pOutEntries,   UINT cOutSigs,
                      const void *pPatchEntries, UINT cPatchSigs,
                      UINT entryStride,
                      SIZE_T *pcbOut);

/* Synthetic ISGN-only container describing exactly the given elements. */
void *tritonBuildInputSigDxbc(const char *const *pNames,
                              const UINT *pSemanticIndices,
                              const UINT *pRegisters,
                              UINT cEntries, SIZE_T *pcbOut);

/* Whether a pixel shader program (SM5 token stream) declares the vCoverage
 * input, and a copy of its tritonBuildDxbc container with every vCoverage
 * read replaced by `value`: NULL when there is none, or one sits inside a
 * relative index, where no immediate can go; see tritonDxbc.c for the
 * target-independent-rasterization use. */
BOOL tritonDxbcReadsInputCoverage(const UINT *pTokens, SIZE_T cbTokens);
void *tritonDxbcFixInputCoverage(const void *pDxbc, SIZE_T cbDxbc, UINT value,
                                 SIZE_T *pcbOut);

/* VS input-signature reconciler (see tritonDxbc.c for rationale). */
void *tritonReconcileVsInputSig(const void *pDxbc, SIZE_T cbDxbc,
                                const unsigned char compReg[32],
                                SIZE_T *pcbOut);

/* The DXBC input-signature component type (2 = sint, 1 = uint, 0 = leave as
 * built) a VS register needs for a vertex element of the given DXGI format,
 * the per-register input to tritonReconcileVsInputSig. */
unsigned char tritonDxbcFormatCompType(UINT dxgiFormat);

typedef struct TritonDxbcSig {
    UINT Stream;
    UINT Register;
    UINT SemanticIndex;
    UINT Mask;          /* 4-bit xyzw component mask */
    char Name[64];
} TritonDxbcSig;

/* Parse the input (ISG1/ISGN) or output (OSG1/OSG5/OSGN) signature of a
 * DXBC or DXIL container into pOut.  Returns the number of entries written;
 * 0 when the container or the chunk is malformed. */
UINT tritonDxbcParseSig(const void *pBytecode, SIZE_T cbBytecode, BOOL fInput,
                        TritonDxbcSig *pOut, UINT maxEntries);

/* Writes the container's digest (the modified MD5 of everything after it)
 * into its header.  Hosts key their shader caches on it, so a container
 * built or changed here must carry its own: with a zero one, two programs
 * of the same size can be taken for each other.  The old digest is cleared
 * first, so a container which cannot be signed (not DXBC, or a header size
 * which is not the buffer's) is left with a zero one, never with another
 * program's; FALSE then. */
BOOL tritonDxbcSign(void *pContainer, SIZE_T cbContainer);

/* Resolves one DDI stream-output declaration entry, which names an output
 * register and a component mask of it, against an output signature: returns
 * the element it writes (NULL when none covers it) and, in *pStart and
 * *pCount, the components counted from the element's own first component, as
 * the API's StartComponent and ComponentCount are.  Without an element,
 * *pStart is register-relative. */
const TritonDxbcSig *tritonSoResolve(const TritonDxbcSig *sigs, UINT cSigs,
                                     UINT stream, UINT reg, BYTE regMask,
                                     BYTE *pStart, BYTE *pCount);

/* The semantic name of the input-signature entry for register reg, pointing
 * into the container (valid for its lifetime), or NULL.  *pSemIndex receives
 * its semantic index. */
const char *tritonDxbcInputSemantic(const void *pBytecode, SIZE_T cbBytecode,
                                    UINT reg, UINT *pSemIndex);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_DXBC_H_INCLUDED */
