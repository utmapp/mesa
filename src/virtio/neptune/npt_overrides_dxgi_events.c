/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The DXGI calls which take a Win32 event: with the other event overrides
 * (npt_overrides_event_handles.c) in the builds in which Neptune is the
 * DXGI implementation, and left out of the one which is a driver under a
 * runtime that is.
 */

#include <stdatomic.h>

#include "npt_com.h"
#include "npt_device.h"
#include "npt_event.h"
#include "npt_overrides.h"
#include "npt_ring.h"

#include "neptune-protocol/npt_protocol_client_idxgiadapter.h"
#include "neptune-protocol/npt_protocol_client_idxgidevice.h"
#include "neptune-protocol/npt_protocol_defs.h"
#include "neptune-protocol/npt_protocol_guest_idxgidevice.h"

/* ---------- IDXGIDevice2::EnqueueSetEvent ---------- */

static HRESULT NPT_STDMETHODCALLTYPE
dxgidev2_EnqueueSetEvent_override(void *self, HANDLE hEvent)
{
   if (!hEvent)
      return NPT_E_INVALIDARG;
   const uint64_t token = npt_event_arm(npt_com_self_device(self), hEvent);
   if (!token)
      return NPT_E_OUTOFMEMORY;
   npt_async_IDXGIDevice2_EnqueueSetEvent(npt_event_call_ring(self),
                                          npt_com_self_id(self),
                                          (HANDLE)(uintptr_t)token);
   return NPT_S_OK;
}

/* ---------- IDXGIAdapter3 budget notification ---------- */

static _Atomic DWORD budget_cookie_next = 1;

static HRESULT NPT_STDMETHODCALLTYPE
adp3_RegisterVideoMemoryBudgetChangeNotificationEvent_override(
   void *self, HANDLE hEvent, DWORD *pdwCookie)
{
   (void)self;
   if (!hEvent || !pdwCookie)
      return NPT_E_INVALIDARG;
   *pdwCookie = atomic_fetch_add(&budget_cookie_next, 1);
   return NPT_S_OK;
}

static void NPT_STDMETHODCALLTYPE
adp3_UnregisterVideoMemoryBudgetChangeNotification_override(void *self,
                                                            DWORD dwCookie)
{
   (void)self;
   (void)dwCookie;
}

void
npt_overrides_dxgi_events_init(void)
{
   NPT_REGISTER_OVERRIDE(idxgidevice2, EnqueueSetEvent,
                         dxgidev2_EnqueueSetEvent_override);
   NPT_REGISTER_OVERRIDE(
      idxgiadapter3, RegisterVideoMemoryBudgetChangeNotificationEvent,
      adp3_RegisterVideoMemoryBudgetChangeNotificationEvent_override);
   NPT_REGISTER_OVERRIDE(
      idxgiadapter3, UnregisterVideoMemoryBudgetChangeNotification,
      adp3_UnregisterVideoMemoryBudgetChangeNotification_override);
}
