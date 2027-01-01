/*
 * Copyright 2026 Turing Software, LLC
 * SPDX-License-Identifier: MIT
 */

/* The answer to a D3D11 buffer or texture create with a NULL output
 * pointer. */

#include <stdio.h>

#include "npt_d3d11_validate.h"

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
   const UINT srv = D3D11_BIND_SHADER_RESOURCE;

   /* Validate the arguments even when the caller omits initial data. */
   CHECK(npt_d3d11_validate_create(D3D11_USAGE_DYNAMIC,
                                   D3D11_BIND_VERTEX_BUFFER,
                                   D3D11_CPU_ACCESS_WRITE, 1, true) ==
         NPT_S_FALSE);
   CHECK(npt_d3d11_validate_create(D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_UNORDERED_ACCESS, 0, 1,
                                   false) == NPT_S_FALSE);
   CHECK(npt_d3d11_validate_create(D3D11_USAGE_IMMUTABLE,
                                   srv | D3D11_BIND_CONSTANT_BUFFER, 0, 1,
                                   true) == NPT_S_FALSE);

   /* IMMUTABLE: initial data is required (CreateBuffer, CreateTexture2D). */
   CHECK(npt_d3d11_validate_create(D3D11_USAGE_IMMUTABLE, srv, 0, 1,
                                   false) == NPT_E_INVALIDARG);

   /* IMMUTABLE: no CPU access and no GPU write, so no output binding
    * (D3D11_USAGE). */
   const UINT writes[] = {
      D3D11_BIND_STREAM_OUTPUT, D3D11_BIND_RENDER_TARGET,
      D3D11_BIND_DEPTH_STENCIL, D3D11_BIND_UNORDERED_ACCESS,
   };
   for (unsigned i = 0; i < sizeof(writes) / sizeof(writes[0]); i++)
      CHECK(npt_d3d11_validate_create(D3D11_USAGE_IMMUTABLE, srv | writes[i],
                                      0, 1, true) == NPT_E_INVALIDARG);
   CHECK(npt_d3d11_validate_create(D3D11_USAGE_IMMUTABLE, srv,
                                   D3D11_CPU_ACCESS_READ, 1, true) ==
         NPT_E_INVALIDARG);

   /* A multisampled texture takes no initial data (CreateTexture2D). */
   CHECK(npt_d3d11_validate_create(D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_RENDER_TARGET, 0, 4, true) ==
         NPT_E_INVALIDARG);
   CHECK(npt_d3d11_validate_create(D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_RENDER_TARGET, 0, 4, false) ==
         NPT_S_FALSE);

   if (failures)
      fprintf(stderr, "%d check(s) failed\n", failures);
   return failures ? 1 : 0;
}
