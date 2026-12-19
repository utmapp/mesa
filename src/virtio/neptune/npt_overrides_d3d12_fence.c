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

#include "neptune-protocol/npt_protocol_client_id3d12commandqueue.h"
#include "neptune-protocol/npt_protocol_client_id3d12device.h"
#include "neptune-protocol/npt_protocol_client_id3d12fence.h"
#include "neptune-protocol/npt_protocol_defs.h"
#include "neptune-protocol/npt_protocol_guest_id3d12fence.h"

static const GUID *const fence12_tiers[] = {
   &NPT_IID_ID3D12Fence, &NPT_IID_ID3D12Fence1, NULL,
};

enum {
   FENCE12_IDLE,
   FENCE12_SUBMITTING,
   FENCE12_UNORDERED,
};

/* Slot layout shared with D3D11 (npt_d3d11_fence_feedback_slot). */
struct npt_d3d12_fence_aux {
   struct npt_d3d11_feedback_aux base;
   /* Only the thread that claimed IDLE touches the last submission. */
   _Atomic unsigned state;
   uint64_t source;
   uint64_t last_value;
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
   atomic_init(&aux->state, FENCE12_IDLE);
   aux->source = 0;
   com->aux_destroy = npt_d3d12_fence_aux_destroy;
   /* Slot alloc + REGISTER happen post-Create (aux_init has no
    * InitialValue).  A fence opened from a shared handle stays
    * unregistered and takes the sync GetCompletedValue: another device
    * can signal it out of the guest's sight. */
   (void)dev; (void)host_id;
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

   aux->last_value = initial_value;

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
   if (!aux || !aux->base.fb_shmem || !aux->base.registered ||
       atomic_load_explicit(&aux->state, memory_order_acquire) != FENCE12_IDLE)
      return NULL;
   return (struct npt_d3d11_fence_feedback_slot *)
      ((uint8_t *)aux->base.fb_shmem->mmap_ptr + aux->base.fb_offset);
}

static UINT64 NPT_STDMETHODCALLTYPE
fence12_GetCompletedValue_override(void *self)
{
   struct npt_d3d12_fence_aux *aux = fence12_aux(self);
   struct npt_d3d11_fence_feedback_slot *slot = fence12_slot(aux);
   if (!slot)
      return npt_id3d12fence_default_GetCompletedValue(self);
   /* Acquire pairs with the host's release store.  Monotonic fence:
    * the snapshot is a valid lower bound, matching the API contract. */
   return atomic_load_explicit(&slot->completed_value,
                               memory_order_acquire);
}

static bool
fence12_reached(void *self, uint64_t value)
{
   return fence12_GetCompletedValue_override(self) >= value;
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

   /* Only an ordered snapshot can safely latch the event without a host arm. */
   struct npt_d3d12_fence_aux *aux = fence12_aux(self);
   struct npt_d3d11_fence_feedback_slot *slot = fence12_slot(aux);
   if (slot && atomic_load_explicit(&slot->completed_value,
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

static HRESULT
fence12_signal(void *queue, ID3D12Fence *fence, UINT64 value)
{
   struct npt_d3d12_fence_aux *aux = fence12_aux(fence);
   unsigned state = FENCE12_IDLE;
   const bool owner = aux && aux->base.registered &&
      atomic_compare_exchange_strong_explicit(&aux->state, &state,
                                              FENCE12_SUBMITTING,
                                              memory_order_acq_rel,
                                              memory_order_relaxed);
   /* Overlapping calls can reach the ring in either order. Never wait
    * for the other submitter or let it re-enable the slot. */
   if (!owner && state == FENCE12_SUBMITTING)
      atomic_store_explicit(&aux->state, FENCE12_UNORDERED, memory_order_release);

   HRESULT hr = queue ? npt_id3d12commandqueue_default_Signal(queue, fence, value)
                      : npt_id3d12fence_default_Signal(fence, value);
   if (owner) {
      /* Only one producer guarantees completion in submission order.
       * The fence's own id denotes a CPU signal. */
      unsigned next = FENCE12_IDLE;
      if (NPT_SUCCEEDED(hr)) {
         const uint64_t source = npt_com_self_id(queue ? queue : fence);
         if ((aux->source && aux->source != source) || value < aux->last_value)
            next = FENCE12_UNORDERED;
         aux->source = source;
         aux->last_value = value;
      }
      state = FENCE12_SUBMITTING;
      atomic_compare_exchange_strong_explicit(&aux->state, &state, next,
                                              memory_order_release,
                                              memory_order_relaxed);
   }
   return hr;
}

static HRESULT NPT_STDMETHODCALLTYPE
fence12_Signal_override(void *self, UINT64 Value)
{
   return fence12_signal(NULL, self, Value);
}

static HRESULT NPT_STDMETHODCALLTYPE
queue12_Signal_override(void *self, ID3D12Fence *pFence, UINT64 Value)
{
   return fence12_signal(self, pFence, Value);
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
   }
   return hr;
}

/*
 * Cross-TU entry for the D3D12 DDI (tritonQueue12.c): arm a GPU-true gate
 * on `fence_wrapper` (an ID3D12Fence npt wrapper -- the per-queue drain
 * fence) reaching `value`.  Wires up: KMD event-ring fence + token
 * (npt_event_gate_arm) and the host-side SetEventOnCompletion that
 * fires the proxy when the drain value completes on the GPU.  The caller
 * embeds *kmd_token_out in a VIOGPU_CMD_GATE DMA packet on the queue's
 * kernel context so dxgkrnl's monitored-fence packets wait for it.
 */
BOOL npt_d3d12_ecl_gate_arm(void *fence_wrapper, UINT64 value, UINT64 *kmd_token_out);

BOOL
npt_d3d12_ecl_gate_arm(void *fence_wrapper, UINT64 value, UINT64 *kmd_token_out)
{
   struct npt_device *dev = npt_com_self_device(fence_wrapper);
   if (!dev)
      return 0;
   uint64_t kmd = npt_event_gate_arm(dev, npt_com_self_id(fence_wrapper),
                                     value);
   if (!kmd)
      return 0;
   *kmd_token_out = kmd;
   return 1;
}

void
npt_overrides_d3d12_fence_init(void)
{
   NPT_REGISTER_OVERRIDE(id3d12fence, SetEventOnCompletion,
                                     fence12_SetEventOnCompletion_override);
   NPT_REGISTER_OVERRIDE(id3d12fence, GetCompletedValue,
                                     fence12_GetCompletedValue_override);
   NPT_REGISTER_OVERRIDE(id3d12fence, Signal, fence12_Signal_override);
   NPT_REGISTER_OVERRIDE(id3d12commandqueue, Signal, queue12_Signal_override);
   NPT_REGISTER_OVERRIDE(id3d12device, CreateFence,
                                          dev12_CreateFence_override);
   npt_com_register_family(fence12_tiers,
                           sizeof(struct npt_d3d12_fence_aux),
                           npt_d3d12_fence_aux_init);
}
