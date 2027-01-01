/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Per-thread event and timer for blocking waits on Windows. The host signals
 * the event. The timer paces polls of shared memory.
 */

#include "npt_common.h"
#include "npt_event.h"
#include "util/u_memory.h"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

/* Each thread that waits has one entry, or each fiber in a program that uses
 * fibers. When the thread exits, the entry goes to npt_idle_waits, and the next
 * thread that waits takes it. Do not close the event at thread exit. The host
 * can still signal it for a wait that ended early (npt_event_arm), and by then
 * the handle value may refer to another object. */
struct npt_thread_waits {
   SLIST_ENTRY entry;
   HANDLE event;
   /* INVALID_HANDLE_VALUE after a failed creation */
   HANDLE timer;
};

static SLIST_HEADER npt_idle_waits;
static npt_tss_t npt_waits_key;
static bool npt_waits_key_ok;
static _Atomic int npt_waits_key_state;

/* Use a lock-free list. ExitProcess terminates the other threads before this
 * runs, and a lock that one of them held would never be released. */
static void
npt_thread_waits_put(struct npt_thread_waits *waits)
{
   InterlockedPushEntrySList(&npt_idle_waits, &waits->entry);
}

static void NPT_TSS_DTOR
npt_thread_waits_exit(void *data)
{
   /* Clear the slot before another thread can take the entry, because
    * npt_ring_stage_thread_exit may run later on this thread and wait. After
    * DeleteFiber the slot belongs to the running fiber, not to the deleted
    * one. */
   if (npt_waits_key_ok && npt_tss_get(npt_waits_key) == data)
      npt_tss_set(npt_waits_key, NULL);
   npt_thread_waits_put(data);
}

void
npt_thread_waits_release(void)
{
   void *waits = npt_waits_key_ok ? npt_tss_get(npt_waits_key) : NULL;
   if (waits && npt_tss_set(npt_waits_key, NULL) == thrd_success)
      npt_thread_waits_put(waits);
}

static bool
npt_thread_waits_init(void)
{
   InitializeSListHead(&npt_idle_waits);
   return npt_tss_create(&npt_waits_key, npt_thread_waits_exit) ==
          thrd_success;
}

/* Return the calling thread's entry, or NULL if it cannot be created. */
static struct npt_thread_waits *
npt_thread_waits_get(void)
{
   NPT_CALL_ONCE(npt_waits_key_state,
                 npt_waits_key_ok = npt_thread_waits_init());
   if (!npt_waits_key_ok)
      return NULL;

   struct npt_thread_waits *waits = npt_tss_get(npt_waits_key);
   if (waits)
      return waits;

   waits = (struct npt_thread_waits *)InterlockedPopEntrySList(&npt_idle_waits);
   if (!waits)
      waits = align_calloc(sizeof(*waits), MEMORY_ALLOCATION_ALIGNMENT);
   else if (waits->timer == INVALID_HANDLE_VALUE)
      waits->timer = NULL; /* retry the failed creation */
   if (waits && npt_tss_set(npt_waits_key, waits) != thrd_success) {
      npt_thread_waits_put(waits);
      return NULL;
   }
   return waits;
}

void *
npt_event_thread_temp_event(void)
{
   struct npt_thread_waits *waits = npt_thread_waits_get();
   if (!waits)
      return NULL;
   if (!waits->event)
      waits->event = CreateEventW(NULL, FALSE /* auto-reset */, FALSE, NULL);
   return waits->event;
}

/* Sleep can round a short delay up to 15.6 ms in processes such as dwm.exe.
 * Use a high-resolution timer. Round delays up to 1 ms to limit wakeups on
 * small guests. Fall back to Sleep if timer creation fails. */
void
npt_relax_sleep_us(unsigned us)
{
   if (us < 1000u)
      us = 1000u;
   struct npt_thread_waits *waits = npt_thread_waits_get();
   if (waits && !waits->timer) {
      waits->timer = CreateWaitableTimerExW(
         NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
      if (!waits->timer)
         waits->timer = INVALID_HANDLE_VALUE;
   }
   if (waits && waits->timer != INVALID_HANDLE_VALUE) {
      LARGE_INTEGER due;
      due.QuadPart = -(LONGLONG)us * 10; /* relative, 100ns units */
      if (SetWaitableTimer(waits->timer, &due, 0, NULL, NULL, FALSE)) {
         /* Bounded backstop wait in case the timer never fires. */
         WaitForSingleObject(waits->timer, (us / 1000u) + 2u);
         return;
      }
   }
   Sleep(us / 1000u);
}

void
npt_thread_waits_unload(void)
{
   if (!npt_waits_key_ok)
      return;
   npt_waits_key_ok = false;
   /* FlsFree runs the destructor for every thread's entry. */
   npt_tss_delete(npt_waits_key);

   struct npt_thread_waits *waits;
   while ((waits = (struct npt_thread_waits *)InterlockedPopEntrySList(
              &npt_idle_waits))) {
      if (waits->event)
         CloseHandle(waits->event);
      if (waits->timer && waits->timer != INVALID_HANDLE_VALUE)
         CloseHandle(waits->timer);
      align_free(waits);
   }
}
