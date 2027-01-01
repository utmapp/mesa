/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * DllMain for d3d11.dll, d3d12.dll and dxgi.dll. The display driver has its own
 * in triton/triton.c.
 */

#include "npt_common.h"
#include "npt_ring.h"

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void *reserved);

/* On FreeLibrary (reserved is NULL), free the FLS indices while their callbacks
 * are still mapped. Otherwise Windows calls them when a thread exits later. */
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void *reserved)
{
   if (reason == DLL_PROCESS_ATTACH)
      npt_process_exiting_init();
   if (reason == DLL_PROCESS_DETACH && !reserved) {
      npt_ring_unload();
      npt_thread_waits_unload();
   }
   return TRUE;
}
