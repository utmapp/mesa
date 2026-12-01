/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * ID3D12GraphicsCommandList{,1..10} overrides.
 *
 * A device has one ring, so ring FIFO orders a list's creation, Reset,
 * recording, Close and the ExecuteCommandLists which runs it, and an
 * allocator's Reset against all of them: none of it is ordered here.  On a
 * queued renderer the recording itself is kept by the list's recorder
 * (npt_recorder.h) and handed to the ring ahead of the submission.  The
 * bundles a list executes are referenced until its next Reset, since the
 * host replays them at the parent's execution.
 */

#include <stdlib.h>

#include "npt_com.h"
#include "npt_device.h"
#include "npt_overrides.h"
#include "npt_recorder.h"
#include "npt_renderer.h"
#include "npt_ring.h"

/* Close reports device removal when its recording could not reach the
 * host; a genuine host-side recording error still surfaces as a decoder
 * fatal (async model). */
#define NPT_DXGI_ERROR_DEVICE_REMOVED ((HRESULT)0x887A0005L)

#include "neptune-protocol/npt_protocol_client_id3d12device.h"
#include "neptune-protocol/npt_protocol_client_id3d12graphicscommandlist.h"
#include "neptune-protocol/npt_protocol_defs.h"
#include "neptune-protocol/npt_protocol_guest_id3d12device.h"
#include "neptune-protocol/npt_protocol_guest_id3d12graphicscommandlist.h"

static const GUID *const list12_tiers[] = {
   &NPT_IID_ID3D12GraphicsCommandList,
   &NPT_IID_ID3D12GraphicsCommandList1,
   &NPT_IID_ID3D12GraphicsCommandList2,
   &NPT_IID_ID3D12GraphicsCommandList3,
   &NPT_IID_ID3D12GraphicsCommandList4,
   &NPT_IID_ID3D12GraphicsCommandList5,
   &NPT_IID_ID3D12GraphicsCommandList6,
   &NPT_IID_ID3D12GraphicsCommandList7,
   &NPT_IID_ID3D12GraphicsCommandList8,
   &NPT_IID_ID3D12GraphicsCommandList9,
   &NPT_IID_ID3D12GraphicsCommandList10,
   NULL,
};

/* ---------- graphics command list ---------- */

struct npt_d3d12_list_aux {
   /* The bundles the list executes, held by reference: a parent may be
    * executed after the app has dropped its own.  Written while recording
    * (Reset, ExecuteBundle); a list records single-threaded, so no
    * synchronisation is needed. */
   void **bundles;
   uint32_t bundle_count;
   uint32_t bundle_cap;
   /* Where the list's calls are kept from its Reset until it is executed
    * (npt_recorder.h), from the first Reset on a device whose lists are
    * recorded; NULL: they are commands on the ring as they are made.  It is
    * the instance ring of the wrapper the Reset was called on. */
   struct npt_ring *recorder;
   /* A bundle is replayed by its parent's ExecuteBundle, so its recording
    * is handed over when it is closed. */
   bool is_bundle;
};

static void npt_d3d12_list_aux_destroy(void *aux_raw);

static void
npt_d3d12_list_aux_init(struct npt_com_base *com,
                        struct npt_device *dev, uint64_t host_id)
{
   struct npt_d3d12_list_aux *aux = com->aux;
   aux->bundles = NULL;
   aux->bundle_count = 0;
   aux->bundle_cap = 0;
   aux->recorder = NULL;
   aux->is_bundle = false;
   com->aux_destroy = npt_d3d12_list_aux_destroy;
   /* D3D12 lists record single-threaded but may legally migrate threads
    * between calls; order their wire traffic across threads (npt_object.h
    * ring_ordered / npt_com_self_ring). */
   com->base.ring_ordered = true;
   (void)dev; (void)host_id;
}

static void
list12_drop_bundles(struct npt_d3d12_list_aux *aux)
{
   for (uint32_t i = 0; i < aux->bundle_count; i++)
      npt_com_default_release(aux->bundles[i]);
   aux->bundle_count = 0;
}

static void
npt_d3d12_list_aux_destroy(void *aux_raw)
{
   struct npt_d3d12_list_aux *aux = aux_raw;
   list12_drop_bundles(aux);
   free(aux->bundles);
   /* The wrapper which had it as its instance ring is gone, or is going
    * with this. */
   npt_recorder_destroy(aux->recorder);
   free(aux);
}

/* NULL on wrappers outside the graphics-command-list family; QI tier
 * aliases (a higher GraphicsCommandList tier) resolve to the primary's
 * aux. */
static struct npt_d3d12_list_aux *
list12_aux(void *self)
{
   return npt_com_family_aux(self, npt_d3d12_list_aux_destroy);
}

/* Retain `bundle` until the next Reset; a bundle executed several
 * times in one recording is held once. */
static void
list12_track_bundle(struct npt_d3d12_list_aux *aux, void *bundle)
{
   for (uint32_t i = 0; i < aux->bundle_count; i++) {
      if (aux->bundles[i] == bundle)
         return;
   }
   if (aux->bundle_count == aux->bundle_cap) {
      const uint32_t cap = aux->bundle_cap ? aux->bundle_cap * 2 : 4;
      void **grown = realloc(aux->bundles, cap * sizeof(*grown));
      if (!grown)
         return;
      aux->bundles = grown;
      aux->bundle_cap = cap;
   }
   npt_com_default_addref(bundle);
   aux->bundles[aux->bundle_count++] = bundle;
}

/* ExecuteCommandLists is about to be submitted: the host is given what the
 * list recorded, ahead of it on the same ring.  A list which is not
 * recorded, or was handed over already (executed before, or a bundle),
 * has nothing to give. */
void
npt_d3d12_list_hand_over(void *list_wrapper);

void
npt_d3d12_list_hand_over(void *list_wrapper)
{
   struct npt_d3d12_list_aux *aux = list12_aux(list_wrapper);
   if (aux && aux->recorder)
      npt_recorder_hand_over(aux->recorder);
}

/* A new list: whether it is a bundle, which only its creation says. */
static void
list12_note_type(HRESULT hr, void **ppCommandList,
                 D3D12_COMMAND_LIST_TYPE type)
{
   if (NPT_SUCCEEDED(hr) && ppCommandList && *ppCommandList) {
      struct npt_d3d12_list_aux *laux = list12_aux(*ppCommandList);
      if (laux)
         laux->is_bundle = type == D3D12_COMMAND_LIST_TYPE_BUNDLE;
   }
}

static HRESULT NPT_STDMETHODCALLTYPE
dev12_CreateCommandList_override(void *self, UINT nodeMask,
                                 D3D12_COMMAND_LIST_TYPE type,
                                 ID3D12CommandAllocator *pCommandAllocator,
                                 ID3D12PipelineState *pInitialState,
                                 const IID *riid, void **ppCommandList)
{
   HRESULT hr = npt_id3d12device_default_CreateCommandList(
      self, nodeMask, type, pCommandAllocator, pInitialState, riid,
      ppCommandList);
   list12_note_type(hr, ppCommandList, type);
   return hr;
}

static HRESULT NPT_STDMETHODCALLTYPE
dev12_CreateCommandList1_override(void *self, UINT nodeMask,
                                  D3D12_COMMAND_LIST_TYPE type,
                                  D3D12_COMMAND_LIST_FLAGS flags,
                                  const IID *riid, void **ppCommandList)
{
   HRESULT hr = npt_id3d12device4_default_CreateCommandList1(
      self, nodeMask, type, flags, riid, ppCommandList);
   list12_note_type(hr, ppCommandList, type);
   return hr;
}

static HRESULT NPT_STDMETHODCALLTYPE
list12_Reset_override(void *self, ID3D12CommandAllocator *pAllocator,
                      ID3D12PipelineState *pInitialState)
{
   struct npt_d3d12_list_aux *aux = list12_aux(self);
   /* From its first Reset a list is recorded, where the device's lists are
    * (until then the host list holds what its creation left it with, and
    * its calls are commands on the ring).  The recorder goes with the
    * wrapper Reset is called on, which is the one the list is driven
    * through. */
   if (aux && !aux->recorder && !((struct npt_com_base *)self)->base.instance_ring) {
      aux->recorder = npt_recorder_create(npt_com_self_device(self));
      if (aux->recorder)
         ((struct npt_com_base *)self)->base.instance_ring = aux->recorder;
   }
   if (aux) {
      /* What the host has not been given of the last recording may execute
       * the bundles: it goes out ahead of their releases. */
      if (aux->recorder)
         npt_recorder_begin(aux->recorder);
      list12_drop_bundles(aux);
   }
   return npt_id3d12graphicscommandlist_default_Reset(self, pAllocator,
                                                      pInitialState);
}

static void NPT_STDMETHODCALLTYPE
list12_ExecuteBundle_override(void *self, ID3D12GraphicsCommandList *pBundle)
{
   struct npt_d3d12_list_aux *aux = list12_aux(self);
   if (aux && pBundle)
      list12_track_bundle(aux, pBundle);
   npt_id3d12graphicscommandlist_default_ExecuteBundle(self, pBundle);
}

static HRESULT NPT_STDMETHODCALLTYPE
list12_Close_override(void *self)
{
   struct npt_ring *ring = npt_com_self_ring(self);
   struct npt_ring_submit_command submit;
   npt_submit_ID3D12GraphicsCommandList_Close(ring, 0, npt_com_self_id(self),
                                              &submit);

   /* A lost ring dropped the recording on the floor; the app must not
    * ExecuteCommandLists a list the host never saw closed.  MSDN:
    * ID3D12GraphicsCommandList::Close returns the recording error and
    * the list must not be submitted when it fails. */
   if (ring->renderer && npt_renderer_is_lost(ring->renderer))
      return NPT_DXGI_ERROR_DEVICE_REMOVED;

   struct npt_d3d12_list_aux *aux = list12_aux(self);
   if (aux && aux->recorder) {
      /* The recording could not be kept: the list is not to be
       * submitted. */
      if (npt_recorder_failed(aux->recorder))
         return NPT_E_OUTOFMEMORY;
      /* A parent's ExecuteBundle is replayed when the parent is executed;
       * the bundle's own recording has to be with the host by then. */
      if (aux->is_bundle)
         npt_recorder_hand_over(aux->recorder);
   }
   return NPT_S_OK;
}

/* ---------- decode-time CPU descriptor reads ---------- */

/* These read the descriptor when the host records them; publish the
 * stage holding the last write of each descriptor first
 * (npt_d3d12_desc_order_read).  A recorded list is run by the host when it
 * is executed, long after: its driver gives these calls descriptors of the
 * list's own, written in the list's stream (npt_d3d12_list_create_*), and
 * there is nothing on a ring to order. */
static struct npt_ring *
list12_order_ring(void *self)
{
   struct npt_ring *ring = npt_com_self_ring(self);
   return ring && ring->recorder ? NULL : ring;
}

static void NPT_STDMETHODCALLTYPE
list12_OMSetRenderTargets_override(
   void *self, UINT NumRenderTargetDescriptors,
   const D3D12_CPU_DESCRIPTOR_HANDLE *pRenderTargetDescriptors,
   BOOL RTsSingleHandleToDescriptorRange,
   const D3D12_CPU_DESCRIPTOR_HANDLE *pDepthStencilDescriptor)
{
   struct npt_ring *ring = list12_order_ring(self);
   if (pRenderTargetDescriptors) {
      if (RTsSingleHandleToDescriptorRange) {
         npt_d3d12_desc_order_read(ring, pRenderTargetDescriptors[0].ptr,
                                   NumRenderTargetDescriptors);
      } else {
         for (UINT i = 0; i < NumRenderTargetDescriptors; i++)
            npt_d3d12_desc_order_read(ring, pRenderTargetDescriptors[i].ptr,
                                      1);
      }
   }
   if (pDepthStencilDescriptor)
      npt_d3d12_desc_order_read(ring, pDepthStencilDescriptor->ptr, 1);
   npt_id3d12graphicscommandlist_default_OMSetRenderTargets(
      self, NumRenderTargetDescriptors, pRenderTargetDescriptors,
      RTsSingleHandleToDescriptorRange, pDepthStencilDescriptor);
}

static void NPT_STDMETHODCALLTYPE
list12_ClearRenderTargetView_override(
   void *self, D3D12_CPU_DESCRIPTOR_HANDLE RenderTargetView,
   const FLOAT *ColorRGBA, UINT NumRects, const D3D12_RECT *pRects)
{
   npt_d3d12_desc_order_read(list12_order_ring(self), RenderTargetView.ptr, 1);
   npt_id3d12graphicscommandlist_default_ClearRenderTargetView(
      self, RenderTargetView, ColorRGBA, NumRects, pRects);
}

static void NPT_STDMETHODCALLTYPE
list12_ClearDepthStencilView_override(
   void *self, D3D12_CPU_DESCRIPTOR_HANDLE DepthStencilView,
   D3D12_CLEAR_FLAGS ClearFlags, FLOAT Depth, UINT8 Stencil, UINT NumRects,
   const D3D12_RECT *pRects)
{
   npt_d3d12_desc_order_read(list12_order_ring(self), DepthStencilView.ptr, 1);
   npt_id3d12graphicscommandlist_default_ClearDepthStencilView(
      self, DepthStencilView, ClearFlags, Depth, Stencil, NumRects, pRects);
}

static void NPT_STDMETHODCALLTYPE
list12_ClearUnorderedAccessViewUint_override(
   void *self, D3D12_GPU_DESCRIPTOR_HANDLE ViewGPUHandleInCurrentHeap,
   D3D12_CPU_DESCRIPTOR_HANDLE ViewCPUHandle, ID3D12Resource *pResource,
   const UINT *Values, UINT NumRects, const D3D12_RECT *pRects)
{
   npt_d3d12_desc_order_read(list12_order_ring(self), ViewCPUHandle.ptr, 1);
   npt_id3d12graphicscommandlist_default_ClearUnorderedAccessViewUint(
      self, ViewGPUHandleInCurrentHeap, ViewCPUHandle, pResource, Values,
      NumRects, pRects);
}

static void NPT_STDMETHODCALLTYPE
list12_ClearUnorderedAccessViewFloat_override(
   void *self, D3D12_GPU_DESCRIPTOR_HANDLE ViewGPUHandleInCurrentHeap,
   D3D12_CPU_DESCRIPTOR_HANDLE ViewCPUHandle, ID3D12Resource *pResource,
   const FLOAT *Values, UINT NumRects, const D3D12_RECT *pRects)
{
   npt_d3d12_desc_order_read(list12_order_ring(self), ViewCPUHandle.ptr, 1);
   npt_id3d12graphicscommandlist_default_ClearUnorderedAccessViewFloat(
      self, ViewGPUHandleInCurrentHeap, ViewCPUHandle, pResource, Values,
      NumRects, pRects);
}

static void NPT_STDMETHODCALLTYPE
list12_BeginRenderPass_override(
   void *self, UINT NumRenderTargets,
   const D3D12_RENDER_PASS_RENDER_TARGET_DESC *pRenderTargets,
   const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *pDepthStencil,
   D3D12_RENDER_PASS_FLAGS Flags)
{
   struct npt_ring *ring = list12_order_ring(self);
   for (UINT i = 0; i < NumRenderTargets && pRenderTargets; i++)
      npt_d3d12_desc_order_read(ring, pRenderTargets[i].cpuDescriptor.ptr, 1);
   if (pDepthStencil)
      npt_d3d12_desc_order_read(ring, pDepthStencil->cpuDescriptor.ptr, 1);
   npt_id3d12graphicscommandlist4_default_BeginRenderPass(
      self, NumRenderTargets, pRenderTargets, pDepthStencil, Flags);
}

/* ---------- a list's own descriptors ---------- */

/* A view written into a descriptor which belongs to one list, in the
 * list's stream: the host writes it when it runs the list's calls, just
 * ahead of the call which reads it.  A device call in all but where it is
 * sent; the descriptor is no other thread's, so nothing is noted for it. */
void
npt_d3d12_list_create_rtv(void *list_wrapper, void *device_wrapper,
                          ID3D12Resource *pResource,
                          const D3D12_RENDER_TARGET_VIEW_DESC *pDesc,
                          D3D12_CPU_DESCRIPTOR_HANDLE Dest);

void
npt_d3d12_list_create_rtv(void *list_wrapper, void *device_wrapper,
                          ID3D12Resource *pResource,
                          const D3D12_RENDER_TARGET_VIEW_DESC *pDesc,
                          D3D12_CPU_DESCRIPTOR_HANDLE Dest)
{
   npt_async_ID3D12Device_CreateRenderTargetView(
      npt_com_self_ring(list_wrapper), npt_com_self_id(device_wrapper),
      pResource, pDesc, Dest);
}

void
npt_d3d12_list_create_dsv(void *list_wrapper, void *device_wrapper,
                          ID3D12Resource *pResource,
                          const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc,
                          D3D12_CPU_DESCRIPTOR_HANDLE Dest);

void
npt_d3d12_list_create_dsv(void *list_wrapper, void *device_wrapper,
                          ID3D12Resource *pResource,
                          const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc,
                          D3D12_CPU_DESCRIPTOR_HANDLE Dest)
{
   npt_async_ID3D12Device_CreateDepthStencilView(
      npt_com_self_ring(list_wrapper), npt_com_self_id(device_wrapper),
      pResource, pDesc, Dest);
}

void
npt_d3d12_list_create_uav(void *list_wrapper, void *device_wrapper,
                          ID3D12Resource *pResource,
                          ID3D12Resource *pCounterResource,
                          const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc,
                          D3D12_CPU_DESCRIPTOR_HANDLE Dest);

void
npt_d3d12_list_create_uav(void *list_wrapper, void *device_wrapper,
                          ID3D12Resource *pResource,
                          ID3D12Resource *pCounterResource,
                          const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc,
                          D3D12_CPU_DESCRIPTOR_HANDLE Dest)
{
   npt_async_ID3D12Device_CreateUnorderedAccessView(
      npt_com_self_ring(list_wrapper), npt_com_self_id(device_wrapper),
      pResource, pCounterResource, pDesc, Dest);
}

void
npt_overrides_d3d12_list_init(void)
{
   NPT_REGISTER_OVERRIDE(id3d12graphicscommandlist, OMSetRenderTargets,
                                        list12_OMSetRenderTargets_override);
   NPT_REGISTER_OVERRIDE(id3d12graphicscommandlist, ClearRenderTargetView,
                                        list12_ClearRenderTargetView_override);
   NPT_REGISTER_OVERRIDE(id3d12graphicscommandlist, ClearDepthStencilView,
                                        list12_ClearDepthStencilView_override);
   NPT_REGISTER_OVERRIDE(id3d12graphicscommandlist, 
      ClearUnorderedAccessViewUint,
      list12_ClearUnorderedAccessViewUint_override);
   NPT_REGISTER_OVERRIDE(id3d12graphicscommandlist, 
      ClearUnorderedAccessViewFloat,
      list12_ClearUnorderedAccessViewFloat_override);
   NPT_REGISTER_OVERRIDE(id3d12graphicscommandlist4, BeginRenderPass,
                                        list12_BeginRenderPass_override);
   NPT_REGISTER_OVERRIDE(id3d12graphicscommandlist, Close, list12_Close_override);
   NPT_REGISTER_OVERRIDE(id3d12graphicscommandlist, Reset, list12_Reset_override);
   NPT_REGISTER_OVERRIDE(id3d12graphicscommandlist, ExecuteBundle,
                                        list12_ExecuteBundle_override);
   NPT_REGISTER_OVERRIDE(id3d12device, CreateCommandList,
                                          dev12_CreateCommandList_override);
   NPT_REGISTER_OVERRIDE(id3d12device4, CreateCommandList1,
                         dev12_CreateCommandList1_override);
   npt_com_register_family(list12_tiers,
                           sizeof(struct npt_d3d12_list_aux),
                           npt_d3d12_list_aux_init);
}
