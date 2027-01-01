/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * DllMain.  The Neptune client is linked into the driver, so there is no
 * other library to load.
 */

#include <windows.h>

#include "npt_common.h"
#include "npt_ring.h"
#include "triton_log.h"

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    switch (reason) {
    case DLL_PROCESS_ATTACH:
        DisableThreadLibraryCalls(instance);
        npt_process_exiting_init();
        TR_LOG("DllMain DLL_PROCESS_ATTACH");
        break;
    case DLL_PROCESS_DETACH:
        TR_LOG("DllMain DLL_PROCESS_DETACH");
        /* On FreeLibrary, delete the thread-local keys while their destructors
         * are still mapped. Process termination keeps this image mapped. */
        if (!reserved) {
            npt_ring_unload();
            npt_thread_waits_unload();
        }
        break;
    default:
        break;
    }
    return TRUE;
}
