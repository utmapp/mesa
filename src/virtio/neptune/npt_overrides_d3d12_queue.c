/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * ID3D12CommandQueue overrides.
 *
 * ExecuteCommandLists: the submission consumes everything the app did
 * before calling it -- the listed lists' recording and Close on their
 * recording threads, descriptor writes and resource updates on
 * whichever threads made them -- and the app's own synchronisation
 * ordered all of that before this call.  Threads hold such commands in
 * staging buffers, so every stage is published first and ring FIFO does
 * the rest.
 */

#include "npt_com.h"
#include "npt_device.h"
#include "npt_ring.h"
#include "npt_overrides.h"

#include "neptune-protocol/npt_protocol_client_id3d12commandqueue.h"
#include "neptune-protocol/npt_protocol_guest_id3d12commandqueue.h"
#include "neptune-protocol/npt_protocol_defs.h"

/* npt_overrides_d3d12_resource.c: push persistently-sync-mapped buffer
 * shadows to the host before the GPU consumes them.  Fire-and-forget:
 * the flush commands ride the queue ring so ring FIFO orders them
 * ahead of the ExecuteCommandLists submitted below. */
void npt_d3d12_sync_maps_flush(struct npt_ring *queue_ring);
/* npt_overrides_d3d12_list.c */
void npt_d3d12_list_hand_over(void *list_wrapper);

/* npt_overrides_d3d12_fence.c: record a queued Signal value so a rewind
 * (Signal below the fence's high-water mark) disables the snapshot
 * fast paths. */
void npt_d3d12_fence_note_signal(void *fence_wrapper, UINT64 value);

static void NPT_STDMETHODCALLTYPE
queue12_ExecuteCommandLists_override(void *self, UINT NumCommandLists,
                                     ID3D12CommandList **ppCommandLists)
{
   struct npt_ring *queue_ring = npt_com_self_ring(self);

   npt_ring_stage_flush_all(queue_ring);
   npt_d3d12_sync_maps_flush(queue_ring);

   /* Recorded lists: references to their recordings, which the host runs
    * -- records the lists -- before it decodes the submission. */
   for (UINT i = 0; i < NumCommandLists; i++)
      npt_d3d12_list_hand_over(ppCommandLists[i]);
   /* A list whose recording did not reach the host lost the device: the
    * host is not to run what it has of the list instead. */
   if (queue_ring->renderer && npt_renderer_is_lost(queue_ring->renderer))
      return;

   struct npt_ring_submit_command submit;
   npt_submit_ID3D12CommandQueue_ExecuteCommandLists(
      queue_ring, 0, npt_com_self_id(self),
      NumCommandLists, ppCommandLists, &submit);
}

static HRESULT NPT_STDMETHODCALLTYPE
queue12_Signal_override(void *self, ID3D12Fence *pFence, UINT64 Value)
{
   if (pFence)
      npt_d3d12_fence_note_signal(pFence, Value);
   return npt_id3d12commandqueue_default_Signal(self, pFence, Value);
}

void
npt_overrides_d3d12_queue_init(void)
{
   NPT_REGISTER_OVERRIDE(id3d12commandqueue, ExecuteCommandLists,
                         queue12_ExecuteCommandLists_override);
   NPT_REGISTER_OVERRIDE(id3d12commandqueue, Signal,
                         queue12_Signal_override);
}
