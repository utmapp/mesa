/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * ID3D12Fence{,1} overrides:
 *  - SetEventOnCompletion is skip_default: the NULL-event form blocks
 *    the calling thread on a sync round trip that the host waits
 *    out, and the event form pre-arms the host eventfd proxy so the
 *    host signals it on GPU completion.
 *  - GetCompletedValue reads the per-fence feedback slot (plain
 *    snapshot; D3D12 fences may be rewound, so the value is whatever
 *    the host last observed, not a monotonic max).
 *  - Device::CreateFence defers to the default thunk, then seeds +
 *    registers the feedback slot.
 */

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "npt_com.h"
#include "npt_overrides_d3d11_feedback.h"
#include "npt_device.h"
#include "npt_dispatch.h"
#include "npt_env.h"
#include "npt_event.h"
#include "npt_overrides.h"
#include "npt_ring.h"
#include "neptune-protocol/npt_protocol_transport.h"

#include "neptune-protocol/npt_protocol_client_id3d12device.h"
#include "neptune-protocol/npt_protocol_client_id3d12fence.h"
#include "neptune-protocol/npt_protocol_defs.h"
#include "neptune-protocol/npt_protocol_guest_id3d12fence.h"
#include "neptune-protocol/npt_protocol_guest_id3d12commandqueue.h"

static const GUID *const fence12_tiers[] = {
   &NPT_IID_ID3D12Fence, &NPT_IID_ID3D12Fence1, NULL,
};

/* Slot layout shared with D3D11 (npt_d3d11_fence_feedback_slot). */
struct npt_d3d12_fence_aux {
   struct npt_d3d11_feedback_aux base;
   /* Highest value ever requested through Fence::Signal or
    * CommandQueue::Signal; used to detect a rewind (D3D12 permits
    * Signal to a lower value). */
   _Atomic uint64_t signal_high;
   /* Sticky once any Signal decreases below signal_high.  The feedback
    * slot is a non-monotonic snapshot, so after a rewind it can read
    * stale-high; a latching wait decision (SetEventOnCompletion) off
    * that snapshot would fire early.  Rewound fences bypass the
    * snapshot fast paths and use the host-authoritative arm / sync. */
   _Atomic bool rewound;
};

static void npt_d3d12_fence_aux_destroy(void *aux_raw);

static void
npt_d3d12_fence_aux_init(struct npt_com_base *com,
                         struct npt_device *dev, uint64_t host_id)
{
   struct npt_d3d12_fence_aux *aux = com->aux;
   aux->base.com = com;
   aux->base.fb_shmem = NULL;
   aux->base.fb_offset = 0;
   aux->base.registered = false;
   atomic_store_explicit(&aux->signal_high, 0, memory_order_relaxed);
   atomic_store_explicit(&aux->rewound, false, memory_order_relaxed);
   com->aux_destroy = npt_d3d12_fence_aux_destroy;
   /* Slot alloc + REGISTER happen post-Create (aux_init has no
    * InitialValue).  A fence opened from a shared handle stays
    * unregistered and takes the sync GetCompletedValue: another device
    * can signal it out of the guest's sight. */
   (void)dev; (void)host_id;
}

/* Record a requested Signal value and flag the fence non-monotonic on
 * any decrease.  Cross-TU: the queue's Signal override reaches the
 * fence aux through npt_d3d12_fence_note_signal below. */
static void
fence12_note_signal(struct npt_d3d12_fence_aux *aux, UINT64 value)
{
   if (!aux)
      return;
   uint64_t hi = atomic_load_explicit(&aux->signal_high, memory_order_relaxed);
   for (;;) {
      if (value < hi) {
         atomic_store_explicit(&aux->rewound, true, memory_order_release);
         return;
      }
      if (atomic_compare_exchange_weak_explicit(
             &aux->signal_high, &hi, value, memory_order_relaxed,
             memory_order_relaxed))
         return;
   }
}

static void
npt_d3d12_fence_aux_destroy(void *aux_raw)
{
   struct npt_d3d12_fence_aux *aux = aux_raw;
   /* Host-side unregister piggybacks on COM_RELEASE. */
   if (aux->base.fb_shmem && aux->base.com && aux->base.com->base.device) {
      npt_renderer_shmem_unref(aux->base.com->base.device->renderer,
                               aux->base.fb_shmem);
   }
   free(aux);
}

static void
npt_d3d12_fence_finalize_create(struct npt_device *dev, void *wrapper,
                                UINT64 initial_value)
{
   if (NPT_PERF(NO_FENCE_FEEDBACK))
      return;
   if (!dev || !wrapper)
      return;
   struct npt_com_base *com = wrapper;
   struct npt_d3d12_fence_aux *aux = com->aux;
   if (!aux || aux->base.registered)
      return;

   atomic_store_explicit(&aux->signal_high, initial_value,
                         memory_order_relaxed);

   uint32_t fb_offset = 0;
   struct npt_renderer_shmem *shmem =
      npt_device_alloc_feedback_slot(dev, NPT_FENCE_FEEDBACK_SLOT_SIZE,
                                     &fb_offset);
   if (!shmem)
      return;

   /* Seed with InitialValue: the host poll only writes after a
    * Signal, so pre-Signal reads would otherwise see memset-zero. */
   struct npt_d3d11_fence_feedback_slot *slot =
      (struct npt_d3d11_fence_feedback_slot *)
      ((uint8_t *)shmem->mmap_ptr + fb_offset);
   atomic_store_explicit(&slot->completed_value, initial_value,
                         memory_order_relaxed);

   aux->base.fb_shmem = shmem;
   aux->base.fb_offset = fb_offset;

   npt_ring_ensure_shmem_visible(dev->ring, shmem);

   if (npt_dispatch_feedback_register_fence(dev->ring, com->base.id,
                                            shmem->res_id, fb_offset,
                                            NPT_FENCE_FEEDBACK_API_D3D12))
      aux->base.registered = true;
}

/* NULL on wrappers outside the fence family. */
static struct npt_d3d12_fence_aux *
fence12_aux(void *self)
{
   return npt_com_family_aux(self, npt_d3d12_fence_aux_destroy);
}

static struct npt_d3d11_fence_feedback_slot *
fence12_slot(struct npt_d3d12_fence_aux *aux)
{
   if (!aux || !aux->base.fb_shmem)
      return NULL;
   return (struct npt_d3d11_fence_feedback_slot *)
      ((uint8_t *)aux->base.fb_shmem->mmap_ptr + aux->base.fb_offset);
}

static UINT64 NPT_STDMETHODCALLTYPE
fence12_GetCompletedValue_override(void *self)
{
   struct npt_d3d12_fence_aux *aux = fence12_aux(self);
   struct npt_d3d11_fence_feedback_slot *slot = fence12_slot(aux);
   if (!slot || !aux->base.registered ||
       atomic_load_explicit(&aux->rewound, memory_order_acquire)) {
      /* Env opt-out, pool OOM, a fence not made by CreateFence, or a
       * rewound fence
       * whose snapshot can read stale-high -- take the authoritative
       * sync read. */
      return npt_id3d12fence_default_GetCompletedValue(self);
   }
   /* Acquire pairs with the host's release store.  Monotonic fence:
    * the snapshot is a valid lower bound, matching the API contract. */
   return atomic_load_explicit(&slot->completed_value,
                               memory_order_acquire);
}

static bool
fence12_reached(void *self, uint64_t value)
{
   struct npt_d3d12_fence_aux *aux = fence12_aux(self);
   struct npt_d3d11_fence_feedback_slot *slot = fence12_slot(aux);
   if (slot && aux->base.registered &&
       !atomic_load_explicit(&aux->rewound, memory_order_acquire)) {
      return atomic_load_explicit(&slot->completed_value,
                                  memory_order_acquire) >= value;
   }
   /* Rewound fence (snapshot can read stale-high) or no slot: take the
    * authoritative sync read. */
   return npt_id3d12fence_default_GetCompletedValue(self) >= value;
}

static bool
fence12_reached_sync(void *self, uint64_t value)
{
   return npt_id3d12fence_default_GetCompletedValue(self) >= value;
}

static void
fence12_block_arm(void *self, uint64_t value, uint64_t token)
{
   struct npt_device *dev = npt_com_self_device(self);
   npt_async_ID3D12Fence_SetEventOnCompletion(
      npt_device_method_ring(dev), npt_com_self_id(self), value,
      (HANDLE)(uintptr_t)token);
}

static const struct npt_event_block_ops fence12_block_ops = {
   .reached = fence12_reached,
   .reached_sync = fence12_reached_sync,
   .arm = fence12_block_arm,
   .name = "d3d12",
};

static HRESULT NPT_STDMETHODCALLTYPE
fence12_SetEventOnCompletion_override(void *self, UINT64 Value, HANDLE hEvent)
{
   struct npt_device *dev = npt_com_self_device(self);

   /* NULL-event form: block guest-side until the fence reaches Value;
    * never park the host ring dispatch thread in the backend's
    * blocking SEOC(NULL). */
   if (!hEvent) {
      npt_event_block_until_value(dev, &fence12_block_ops, self, Value);
      return NPT_S_OK;
   }

   /* Fast path: the host publishes completed values to the feedback
    * slot; if the fence already reached Value, signal the event right
    * here and skip the wire arm entirely, which pacing waits hit
    * often.  A stale-low slot only means we
    * fall through to the normal arm -- conservative.  Skipped for a
    * rewound fence: its snapshot can read stale-high, which would latch
    * the event early with no way to un-signal. */
   struct npt_d3d12_fence_aux *aux = fence12_aux(self);
   struct npt_d3d11_fence_feedback_slot *slot = fence12_slot(aux);
   if (slot && aux->base.registered &&
       !atomic_load_explicit(&aux->rewound, memory_order_acquire) &&
       atomic_load_explicit(&slot->completed_value,
                            memory_order_acquire) >= Value) {
      SetEvent(hEvent);
      return NPT_S_OK;
   }

   /* Event form: arm first so the host's npt_win32_handle_replace sees
    * the proxy when it decodes hEvent; the registration itself then
    * rides async on the same ring -- ordered after the arm, and the
    * host fence worker fires the proxy whenever the value is reached,
    * so nothing needs a reply. */
   uint64_t token = npt_event_arm(dev, (void *)hEvent);
   if (!token)
      return NPT_E_OUTOFMEMORY;
   /* The wire HANDLE slot carries the single-use token; the host
    * resolves it to this arm's proxy. */
   npt_async_ID3D12Fence_SetEventOnCompletion(
      npt_device_method_ring(dev), npt_com_self_id(self), Value,
      (HANDLE)(uintptr_t)token);
   return NPT_S_OK;
}

static HRESULT NPT_STDMETHODCALLTYPE
fence12_Signal_override(void *self, UINT64 Value)
{
   fence12_note_signal(fence12_aux(self), Value);
   return npt_id3d12fence_default_Signal(self, Value);
}

/* Cross-TU (npt_overrides_d3d12_queue.c): a CommandQueue::Signal
 * requests a fence value too, and can rewind it. */
void npt_d3d12_fence_note_signal(void *fence_wrapper, UINT64 value);

void
npt_d3d12_fence_note_signal(void *fence_wrapper, UINT64 value)
{
   fence12_note_signal(fence12_aux(fence_wrapper), value);
}

static HRESULT NPT_STDMETHODCALLTYPE
dev12_CreateFence_override(void *self, UINT64 InitialValue,
                           D3D12_FENCE_FLAGS Flags, const IID *riid,
                           void **ppFence)
{
   HRESULT hr = npt_id3d12device_default_CreateFence(
      self, InitialValue, Flags, riid, ppFence);
   if (NPT_SUCCEEDED(hr) && ppFence && *ppFence) {
      npt_d3d12_fence_finalize_create(npt_com_self_device(self),
                                      *ppFence, InitialValue);
      /* A shared fence is signalled by devices and APIs this wrapper does
       * not see, which may rewind it: its snapshot is never trusted. */
      struct npt_d3d12_fence_aux *aux = ((struct npt_com_base *)*ppFence)->aux;
      if ((Flags & (D3D12_FENCE_FLAG_SHARED |
                    D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER)) && aux)
         atomic_store_explicit(&aux->rewound, true, memory_order_release);
   }
   return hr;
}

/*
 * Cross-TU entry for the D3D12 DDI (tritonQueueKm12.c): arm a GPU-true gate
 * on `fence_wrapper` (an ID3D12Fence npt wrapper -- the per-queue drain
 * fence) reaching `value`.  `submit` sends the fenced submission, the
 * GATE_WAIT as its payload, on the ring it is given, on a hardware queue of
 * the caller; the host answers it when the drain value completes on the GPU
 * (npt_event_gate_arm).
 * `gate_ring` is the caller's own (npt_d3d12_reserve_gate_rings).
 */
BOOL npt_d3d12_ecl_gate_arm(void *fence_wrapper, UINT gate_ring, UINT64 value,
                            bool (*submit)(void *data, uint32_t ring_idx,
                                           const void *cmd, size_t size),
                            void *data);

BOOL
npt_d3d12_ecl_gate_arm(void *fence_wrapper, UINT gate_ring, UINT64 value,
                       bool (*submit)(void *data, uint32_t ring_idx,
                                      const void *cmd, size_t size),
                       void *data)
{
   struct npt_device *dev = npt_com_self_device(fence_wrapper);
   if (!dev)
      return 0;
   return npt_event_gate_arm(dev, gate_ring, npt_com_self_id(fence_wrapper),
                             value, submit, data);
}

/* Cross-TU entry for the D3D12 DDI (tritonAdapter12.c): sets the gate rings of
 * the device behind `device_wrapper` aside, before any arm on it; returns
 * how many there are (0: no gates).  Command queues share them. */
UINT npt_d3d12_reserve_gate_rings(void *device_wrapper);

UINT
npt_d3d12_reserve_gate_rings(void *device_wrapper)
{
   struct npt_device *dev = npt_com_self_device(device_wrapper);
   return dev ? npt_event_reserve_gate_rings(dev) : 0;
}

/* The host knows the fence once this returns: a hardware-queue payload which
 * names it does not travel on its ring. */
void npt_d3d12_fence_roundtrip(void *fence_wrapper);

void
npt_d3d12_fence_roundtrip(void *fence_wrapper)
{
   (void)npt_call_ID3D12Fence_GetCompletedValue(
      npt_com_self_ring(fence_wrapper), npt_com_self_id(fence_wrapper));
}

/* As npt_d3d12_fence_roundtrip, for the serial queue the start commands of
 * npt_d3d12_queue_gate_submit name. */
void npt_d3d12_queue_roundtrip(void *queue_wrapper);

void
npt_d3d12_queue_roundtrip(void *queue_wrapper)
{
   UINT64 frequency;
   (void)npt_call_ID3D12CommandQueue_GetTimestampFrequency(
      npt_com_self_ring(queue_wrapper), npt_com_self_id(queue_wrapper),
      &frequency);
}

/* For Triton: npt_event_gate_submit for a batch of a command queue.
 *
 * What lets a batch start is a signal of its start fence, by the payload
 * itself (serial_queue NULL) or, on a device with a texture made for
 * simultaneous access, by a host queue which does nothing but this for all
 * the device's command queues: it signals the start fence and then waits
 * for the batch's drain value, so the start of the next batch the scheduler
 * lets through, on whichever queue, is behind the end of this one.  Such a
 * device's batches run one at a time, in the scheduler's order, as on a GPU
 * with one engine.  The host backend needs that: it does not give a reader
 * on one queue the texels a writer on another is not touching
 * (D3DConf_12_0_Multiengine::SimultaneousAccessResource fails without
 * it).  It is not for every device because of the wake-up between the
 * links it costs each batch.
 * start_fence NULL: no lists, the gate alone, outside the chain.
 * gate_ring is the queue's (npt_d3d12_reserve_gate_rings). */
BOOL npt_d3d12_queue_gate_submit(UINT gate_ring, void *serial_queue,
                                 void *start_fence,
                                 UINT64 start_value, void *drain_fence,
                                 UINT64 drain_value,
                                 bool (*submit)(void *data, uint32_t ring_idx,
                                                const void *cmd, size_t size),
                                 void *data);

BOOL
npt_d3d12_queue_gate_submit(UINT gate_ring, void *serial_queue,
                            void *start_fence,
                            UINT64 start_value, void *drain_fence,
                            UINT64 drain_value,
                            bool (*submit)(void *data, uint32_t ring_idx,
                                           const void *cmd, size_t size),
                            void *data)
{
   if (!drain_fence)
      return 0;
   struct npt_device *dev = npt_com_self_device(drain_fence);
   if (!dev)
      return 0;

   uint8_t buf[128];
   struct npt_cs_encoder enc = { buf, buf + sizeof(buf) };
   if (start_fence && !serial_queue) {
      npt_encode_ID3D12Fence_Signal(&enc, 0, npt_com_self_id(start_fence),
                                    start_value);
   } else if (start_fence) {
      npt_encode_ID3D12CommandQueue_Signal(&enc, 0,
                                           npt_com_self_id(serial_queue),
                                           (ID3D12Fence *)start_fence,
                                           start_value);
      npt_encode_ID3D12CommandQueue_Wait(&enc, 0,
                                         npt_com_self_id(serial_queue),
                                         (ID3D12Fence *)drain_fence,
                                         drain_value);
   }
   return npt_event_gate_submit(dev, gate_ring, buf, (size_t)(enc.cur - buf),
                                npt_com_self_id(drain_fence), drain_value,
                                submit, data);
}

void
npt_overrides_d3d12_fence_init(void)
{
   NPT_REGISTER_OVERRIDE(id3d12fence, SetEventOnCompletion,
                                     fence12_SetEventOnCompletion_override);
   NPT_REGISTER_OVERRIDE(id3d12fence, GetCompletedValue,
                                     fence12_GetCompletedValue_override);
   NPT_REGISTER_OVERRIDE(id3d12fence, Signal, fence12_Signal_override);
   NPT_REGISTER_OVERRIDE(id3d12device, CreateFence,
                                          dev12_CreateFence_override);
   npt_com_register_family(fence12_tiers,
                           sizeof(struct npt_d3d12_fence_aux),
                           npt_d3d12_fence_aux_init);
}
