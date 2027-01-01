/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Keep ID3DBlob data in the guest. Root signature serialization returns the
 * bytes directly, so accessing the blob needs no host call.
 */

#ifndef NPT_BLOB_H
#define NPT_BLOB_H

#include "npt_com.h"

/* Allocates a blob that owns a copy of `data` (size bytes; data may be
 * NULL when size is 0).  Returns NULL on allocation failure. */
ID3DBlob *
npt_blob_create(const void *data, SIZE_T size);

#endif /* NPT_BLOB_H */
