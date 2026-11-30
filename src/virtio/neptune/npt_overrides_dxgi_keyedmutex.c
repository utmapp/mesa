/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * IDXGIKeyedMutex, kept in the guest where the guest can pair it.
 *
 * A keyed mutex guards a shared texture between the devices which opened
 * it: AcquireSync(key) waits until the texture was last released with that
 * key, ReleaseSync(key) hands it on.  Nothing of that is rendering, so when
 * every device which takes part is in this process nothing of it goes to
 * the host: the state lives here, one per shared texture, found by the
 * texture's legacy shared handle, which is the same value for every device
 * which opened it.
 *
 * A state is kept per texture object, not per IDXGIKeyedMutex wrapper: a
 * wrapper is dropped and made anew whenever the texture's public count
 * drains while views still hold it, so the holder is the texture object of
 * one device (the wrapper's identity), and it abandons the mutex only when
 * that object is destroyed (npt_keyed_mutex_resource_gone).
 *
 * The guest waits only on a state it can pair: the texture was created in
 * this process and at least one more of its texture objects here has used
 * its keyed mutex.  A state with a single texture object here, or only
 * opened ones (the creator is in another process), may be released by a
 * device the guest never sees; waiting on it could last for ever.  Such a
 * state, and a texture with no legacy handle (shared by an NT handle
 * only), takes the host path: the call goes to the host without a wait and
 * returns S_OK.  The guest still notes who acquired a state it cannot pair
 * yet, so the holder's ReleaseSync is answered once a second device joins.
 * A device in another process which shares a paired texture is not
 * ordered with the ones here.
 *
 * What a release gives the next owner is that the releasing device's
 * rendering has been handed to the host's device: ReleaseSync flushes the
 * owning device's immediate context and waits for the host to have taken
 * the flush in before it hands the key on.  That the GPU runs the next
 * owner's work after it is up to the host, whose two devices may have
 * queues of their own.
 *
 * The D3D runtime on Windows does this itself and never calls a driver for
 * it, so the WDDM driver has no use for this file; it is for the builds in
 * which Neptune is the D3D11 implementation.
 */

#include "npt_com.h"
#include "npt_common.h"
#include "npt_cs.h"
#include "npt_device.h"
#include "npt_overrides.h"
#include "npt_resource.h"

#include "neptune-protocol/npt_protocol_client_idxgikeyedmutex.h"
#include "neptune-protocol/npt_protocol_client_idxgiresource.h"
#include "neptune-protocol/npt_protocol_client_id3d11devicechild.h"
#include "neptune-protocol/npt_protocol_client_id3d11device.h"
#include "neptune-protocol/npt_protocol_client_id3d11devicecontext.h"
#include "neptune-protocol/npt_protocol_defs.h"

#include <stdatomic.h>
#include <stdlib.h>

#define NPT_WAIT_ABANDONED ((HRESULT)0x00000080L)
#define NPT_WAIT_TIMEOUT ((HRESULT)0x00000102L)
#define NPT_WAIT_INFINITE 0xFFFFFFFFu

/* A texture object (a device's own wrapper of the shared texture) whose
 * keyed mutex has been used; it stays a member until it is destroyed. */
struct npt_keyed_mutex_member {
   struct list_head link;
   const void *texture;
};

/* The mutex of one shared texture, shared by every texture object of it in
 * the process.  members, creator and the ownership fields change under
 * mtx; members and creator also under g_keyed_lock. */
struct npt_keyed_mutex {
   struct list_head link;
   /* The texture's legacy shared handle. */
   uintptr_t shared;
   struct list_head member_list;
   unsigned members;
   /* The member made by CreateTexture* in this process, NULL if none is. */
   const void *creator;

   mtx_t mtx;
   cnd_t cnd;
   bool owned;
   /* Its holder was destroyed while the state was paired: the next
    * acquire, whatever its key, gets it with WAIT_ABANDONED. */
   bool abandoned;
   uint64_t key;
   /* The member which acquired it, compared only. */
   const void *owner;
};

struct npt_keyed_mutex_aux {
   struct npt_com_base *com;
   /* Set once, texture first, under g_keyed_lock.  state outlives this
    * wrapper: the wrapper holds its identity (texture), which leaves the
    * state only when it is destroyed. */
   struct npt_keyed_mutex *_Atomic state;
   const void *texture;
   /* The texture can never be paired: every call takes the host path. */
   atomic_bool host;
};

static mtx_t g_keyed_lock;
static struct list_head g_keyed_list;
/* States in g_keyed_list: lets a texture's destruction skip the lock when
 * no keyed mutex is in use. */
static atomic_uint g_keyed_states;

static void npt_keyed_mutex_aux_destroy(void *aux_raw);

static void
npt_keyed_mutex_aux_init(struct npt_com_base *com, struct npt_device *dev,
                         uint64_t host_id)
{
   struct npt_keyed_mutex_aux *aux = com->aux;
   aux->com = com;
   atomic_init(&aux->state, NULL);
   aux->texture = NULL;
   atomic_init(&aux->host, false);
   com->aux_destroy = npt_keyed_mutex_aux_destroy;
   (void)dev; (void)host_id;
}

static void
npt_keyed_mutex_aux_destroy(void *aux_raw)
{
   free(aux_raw);
}

/* Both sides of a hand-over are in this process. */
static bool
npt_keyed_mutex_paired(const struct npt_keyed_mutex *state)
{
   return state->creator && state->members >= 2;
}

void
npt_keyed_mutex_resource_gone(const void *texture)
{
   if (!atomic_load_explicit(&g_keyed_states, memory_order_acquire))
      return;

   struct npt_keyed_mutex *dead = NULL;
   struct npt_keyed_mutex_member *gone = NULL;
   mtx_lock(&g_keyed_lock);
   list_for_each_entry(struct npt_keyed_mutex, state, &g_keyed_list, link) {
      list_for_each_entry(struct npt_keyed_mutex_member, m,
                          &state->member_list, link) {
         if (m->texture == texture) {
            gone = m;
            break;
         }
      }
      if (!gone)
         continue;

      list_del(&gone->link);
      mtx_lock(&state->mtx);
      /* A holder which goes abandons the mutex.  Nobody will release it
       * with the key a waiter waits for, so every waiter is woken and the
       * first one takes it, told so by WAIT_ABANDONED.  A waiter of a
       * state which is no longer paired goes to the host instead. */
      if (state->owned && state->owner == texture) {
         state->owned = false;
         state->owner = NULL;
         state->abandoned = npt_keyed_mutex_paired(state);
      }
      state->members--;
      if (state->creator == texture)
         state->creator = NULL;
      cnd_broadcast(&state->cnd);
      mtx_unlock(&state->mtx);
      if (!state->members) {
         list_del(&state->link);
         atomic_fetch_sub_explicit(&g_keyed_states, 1, memory_order_relaxed);
         dead = state;
      }
      /* A texture object has one shared handle: one state. */
      break;
   }
   mtx_unlock(&g_keyed_lock);

   free(gone);
   if (dead) {
      cnd_destroy(&dead->cnd);
      mtx_destroy(&dead->mtx);
      free(dead);
   }
}

/* The texture's legacy shared handle, or 0: asked of the host. */
static uintptr_t
npt_keyed_mutex_shared_handle(void *self)
{
   const struct npt_idxgikeyedmutex_client_vtbl *kv =
      (const void *)((struct npt_com_base *)self)->lpVtbl;
   void *res = NULL;
   HANDLE handle = NULL;
   if (FAILED(kv->QueryInterface(self, &NPT_IID_IDXGIResource, &res)) || !res)
      return 0;
   const struct npt_idxgiresource_client_vtbl *rv =
      (const void *)((struct npt_com_base *)res)->lpVtbl;
   if (FAILED(rv->GetSharedHandle(res, &handle)))
      handle = NULL;
   rv->Release(res);
   return (uintptr_t)handle;
}

/* The state of the wrapper's texture, joined on its first call, and the
 * texture object which holds it for this wrapper.  NULL: the host path. */
static struct npt_keyed_mutex *
npt_keyed_mutex_state(void *self, const void **out_texture)
{
   struct npt_keyed_mutex_aux *aux =
      npt_com_family_aux(self, npt_keyed_mutex_aux_destroy);
   if (!aux || atomic_load_explicit(&aux->host, memory_order_relaxed))
      return NULL;
   struct npt_keyed_mutex *state =
      atomic_load_explicit(&aux->state, memory_order_acquire);
   if (state) {
      *out_texture = aux->texture;
      return state;
   }

   /* Only a texture object's own destruction takes it out of a state
    * (npt_d3d11_texture_aux_destroy); anything else is never paired. */
   struct npt_com_base *texture = aux->com->identity;
   if (!texture || !npt_d3d11_texture_cast(texture)) {
      atomic_store_explicit(&aux->host, true, memory_order_relaxed);
      return NULL;
   }
   const uintptr_t shared = npt_keyed_mutex_shared_handle(self);
   if (!shared) {
      atomic_store_explicit(&aux->host, true, memory_order_relaxed);
      return NULL;
   }
   /* Only CreateTexture* records a texture's desc; an opened texture has
    * none. */
   const bool created =
      npt_d3d11_texture_has_desc((const struct npt_d3d11_texture *)texture);

   struct npt_keyed_mutex *fresh = calloc(1, sizeof(*fresh));
   struct npt_keyed_mutex_member *member = calloc(1, sizeof(*member));

   mtx_lock(&g_keyed_lock);
   /* Two threads may come here for one wrapper: the first one's stays. */
   state = atomic_load_explicit(&aux->state, memory_order_relaxed);
   if (!state) {
      list_for_each_entry(struct npt_keyed_mutex, it, &g_keyed_list, link) {
         if (it->shared == shared) {
            state = it;
            break;
         }
      }
      bool joined = false;
      if (state) {
         list_for_each_entry(struct npt_keyed_mutex_member, m,
                             &state->member_list, link) {
            if (m->texture == texture) {
               joined = true;
               break;
            }
         }
      } else if (fresh && member) {
         state = fresh;
         fresh = NULL;
         state->shared = shared;
         list_inithead(&state->member_list);
         mtx_init(&state->mtx, mtx_plain);
         cnd_init(&state->cnd);
         list_addtail(&state->link, &g_keyed_list);
         atomic_fetch_add_explicit(&g_keyed_states, 1, memory_order_release);
      }
      if (state && !joined) {
         if (member) {
            member->texture = texture;
            mtx_lock(&state->mtx);
            list_addtail(&member->link, &state->member_list);
            state->members++;
            if (created)
               state->creator = texture;
            mtx_unlock(&state->mtx);
            member = NULL;
         } else {
            state = NULL;
         }
      }
      if (state) {
         aux->texture = texture;
         atomic_store_explicit(&aux->state, state, memory_order_release);
      }
   }
   *out_texture = aux->texture;
   mtx_unlock(&g_keyed_lock);
   free(fresh);
   free(member);
   return state;
}

static HRESULT NPT_STDMETHODCALLTYPE
keyedmutex_AcquireSync_override(void *self, UINT64 Key, DWORD dwMilliseconds)
{
   const void *me = NULL;
   struct npt_keyed_mutex *state = npt_keyed_mutex_state(self, &me);
   if (!state)
      return npt_idxgikeyedmutex_default_AcquireSync(self, Key,
                                                     dwMilliseconds);

   HRESULT hr = S_OK;
   bool host = false;
   const ULONGLONG start = GetTickCount64();
   mtx_lock(&state->mtx);
   if (npt_keyed_mutex_paired(state) && state->owned && state->owner == me) {
      hr = NPT_DXGI_ERROR_INVALID_CALL;
   } else {
      while (npt_keyed_mutex_paired(state) && !state->abandoned &&
             (state->owned || state->key != Key)) {
         if (dwMilliseconds == NPT_WAIT_INFINITE) {
            cnd_wait(&state->cnd, &state->mtx);
            continue;
         }
         const ULONGLONG waited = GetTickCount64() - start;
         if (waited >= dwMilliseconds) {
            hr = NPT_WAIT_TIMEOUT;
            break;
         }
         npt_cnd_wait_ms(&state->cnd, &state->mtx,
                         (unsigned)(dwMilliseconds - waited));
      }
      if (hr == S_OK) {
         if (state->abandoned) {
            state->abandoned = false;
            hr = NPT_WAIT_ABANDONED;
         } else {
            host = !npt_keyed_mutex_paired(state);
         }
         state->owned = true;
         state->owner = me;
      }
   }
   mtx_unlock(&state->mtx);
   if (host) {
      hr = npt_idxgikeyedmutex_default_AcquireSync(self, Key, dwMilliseconds);
      /* Not acquired on the host (a timeout, a wrong key): nor here. */
      if (hr != S_OK && hr != NPT_WAIT_ABANDONED) {
         mtx_lock(&state->mtx);
         if (state->owned && state->owner == me) {
            state->owned = false;
            cnd_broadcast(&state->cnd);
         }
         mtx_unlock(&state->mtx);
      }
   }
   return hr;
}

/* Have the host take in everything the texture's device has recorded: a
 * flush of its immediate context, then a call which returns once the host
 * has answered it, which it does in the order of the device's ring, the
 * one the immediate context and the keyed mutex both submit on. */
static void
npt_keyed_mutex_flush_owner(void *self)
{
   const struct npt_idxgikeyedmutex_client_vtbl *kv =
      (const void *)((struct npt_com_base *)self)->lpVtbl;
   void *child = NULL;
   if (FAILED(kv->QueryInterface(self, &NPT_IID_ID3D11DeviceChild, &child)) ||
       !child)
      return;
   const struct npt_id3d11devicechild_client_vtbl *cv =
      (const void *)((struct npt_com_base *)child)->lpVtbl;
   ID3D11Device *device = NULL;
   cv->GetDevice(child, &device);
   if (device) {
      const struct npt_id3d11device_client_vtbl *dv =
         (const void *)((struct npt_com_base *)device)->lpVtbl;
      ID3D11DeviceContext *dc = NULL;
      dv->GetImmediateContext(device, &dc);
      if (dc) {
         const struct npt_id3d11devicecontext_client_vtbl *dcv =
            (const void *)((struct npt_com_base *)dc)->lpVtbl;
         dcv->Flush(dc);
         dcv->Release(dc);
      }
      dv->Release(device);
   }
   cv->Release(child);

   /* The answer to this comes after the flush on the device's ring. */
   (void)npt_keyed_mutex_shared_handle(self);
}

static HRESULT NPT_STDMETHODCALLTYPE
keyedmutex_ReleaseSync_override(void *self, UINT64 Key)
{
   const void *me = NULL;
   struct npt_keyed_mutex *state = npt_keyed_mutex_state(self, &me);
   if (!state)
      return npt_idxgikeyedmutex_default_ReleaseSync(self, Key);

   mtx_lock(&state->mtx);
   const bool mine = state->owned && state->owner == me;
   const bool paired = npt_keyed_mutex_paired(state);
   if (!paired && mine) {
      state->owned = false;
      state->owner = NULL;
      state->key = Key;
   }
   mtx_unlock(&state->mtx);
   if (!paired)
      return npt_idxgikeyedmutex_default_ReleaseSync(self, Key);
   if (!mine)
      return NPT_E_FAIL;

   /* Still the owner while the host catches up: nobody gets the key
    * before the host has taken in this device's rendering. */
   npt_keyed_mutex_flush_owner(self);

   /* Another release on this device may have handed the key on meanwhile,
    * and another device may hold it since: only the owner releases. */
   HRESULT hr = S_OK;
   mtx_lock(&state->mtx);
   if (state->owned && state->owner == me) {
      state->owned = false;
      state->owner = NULL;
      state->key = Key;
      cnd_broadcast(&state->cnd);
   } else {
      hr = NPT_E_FAIL;
   }
   mtx_unlock(&state->mtx);
   return hr;
}

static const GUID *const keyedmutex_tiers[] = {
   &NPT_IID_IDXGIKeyedMutex, NULL,
};

void
npt_overrides_dxgi_keyedmutex_init(void)
{
   mtx_init(&g_keyed_lock, mtx_plain);
   list_inithead(&g_keyed_list);
   NPT_REGISTER_OVERRIDE(idxgikeyedmutex, AcquireSync,
                         keyedmutex_AcquireSync_override);
   NPT_REGISTER_OVERRIDE(idxgikeyedmutex, ReleaseSync,
                         keyedmutex_ReleaseSync_override);
   npt_com_register_family(keyedmutex_tiers,
                           sizeof(struct npt_keyed_mutex_aux),
                           npt_keyed_mutex_aux_init);
}
