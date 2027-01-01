/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * DXBC container helpers for DXIL shaders.
 */

#ifndef TRITON_CONTAINER_H_INCLUDED
#define TRITON_CONTAINER_H_INCLUDED

#include <windows.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TRITON_FOURCC(a, b, c, d) \
    ((UINT)(BYTE)(a) | (UINT)(BYTE)(b) << 8 | (UINT)(BYTE)(c) << 16 | (UINT)(BYTE)(d) << 24)

typedef struct {
    UINT        fourcc;
    const void *data;
    size_t      size;
} TRITON_CONTAINER_PART;

/* The size a container states in its header, for a caller which is given no
 * length; 0 when data is not one.  Whoever reads the rest checks it. */
size_t triton_get_container_size(const void *data);

/* Builds a container of the parts; NULL when it cannot be.  The caller frees
 * it. */
void *triton_build_container(const TRITON_CONTAINER_PART *parts, UINT count, size_t *size);

/* The contents of a part of a container; NULL when it has no such part. */
const void *triton_find_container_part(const void *data, size_t size, UINT fourcc, size_t *part_size);

/* Writes the digest of a complete container into its header. */
bool triton_sign_container(void *data, size_t size);

/* The contents of an input signature part (ISGN) with a four-component float
 * for each of the names; NULL when out of memory.  The caller frees it. */
void *triton_build_input_signature_part(const char *const *names, const UINT *indices, const UINT *registers, UINT count,
                                        size_t *size);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_CONTAINER_H_INCLUDED */
