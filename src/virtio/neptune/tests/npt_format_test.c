/*
 * Copyright 2026 Turing Software, LLC
 * SPDX-License-Identifier: MIT
 */

/* The rows of memory an update of a planar YUV texture carries: luma, then
 * chroma at the same pitch, for a box as for a whole subresource. */

#include <stdio.h>

#include "npt_format_planar.h"

static int failures;

#define CHECK(cond)                                                          \
   do {                                                                      \
      if (!(cond)) {                                                         \
         fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond);         \
         failures++;                                                         \
      }                                                                      \
   } while (0)

int
main(void)
{
   /* A whole 64-row NV12 subresource: 64 luma rows and 32 of chroma. */
   CHECK(npt_dxgi_format_chroma_rows(DXGI_FORMAT_NV12, 64) == 32);
   /* A box of 16 rows of a taller texture carries its 8 chroma rows too. */
   CHECK(npt_dxgi_format_chroma_rows(DXGI_FORMAT_NV12, 16) == 8);
   CHECK(npt_dxgi_format_chroma_rows(DXGI_FORMAT_P010, 16) == 8);
   CHECK(npt_dxgi_format_chroma_rows(DXGI_FORMAT_P016, 16) == 8);
   CHECK(npt_dxgi_format_chroma_rows(DXGI_FORMAT_420_OPAQUE, 16) == 8);
   /* An odd box height has a last chroma row of its own. */
   CHECK(npt_dxgi_format_chroma_rows(DXGI_FORMAT_NV12, 5) == 3);
   /* NV11: a chroma row for every luma row. */
   CHECK(npt_dxgi_format_chroma_rows(DXGI_FORMAT_NV11, 16) == 16);
   /* One plane: nothing after the rows. */
   CHECK(npt_dxgi_format_chroma_rows(DXGI_FORMAT_R8G8B8A8_UNORM, 16) == 0);
   CHECK(npt_dxgi_format_chroma_rows(DXGI_FORMAT_YUY2, 16) == 0);

   if (failures)
      fprintf(stderr, "%d check(s) failed\n", failures);
   return failures ? 1 : 0;
}
