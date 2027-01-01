/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Publish recorded commands before submitting their lists to the host queue.
 * Keep queue fence operations ordered with execution.
 */

#include "npt_com.h"
#include "npt_device.h"
#include "npt_driver.h"
#include "npt_ring.h"
#include "npt_overrides.h"

#include "neptune-protocol/npt_protocol_client_id3d12commandqueue.h"
#include "neptune-protocol/npt_protocol_guest_id3d12commandqueue.h"
#include "neptune-protocol/npt_protocol_defs.h"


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
   npt_d3d12_sync_maps_flush(queue_ring, npt_com_self_device(self));

   /* Recorded lists: references to their recordings, which the host runs
    * -- records the lists -- before it decodes the submission. */
   for (UINT i = 0; i < NumCommandLists; i++)
      npt_d3d12_list_hand_over(ppCommandLists[i]);
   /* Treat an incomplete recording as device loss to prevent the host from
    * replaying stale commands. */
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
