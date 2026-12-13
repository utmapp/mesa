/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Per-process Neptune device: refcounted singleton owning the
 * renderer, ring, wrapper cache, data shmem pool, and Win32 event
 * emulation.
 */

#ifndef NPT_DEVICE_H
#define NPT_DEVICE_H

#include "npt_common.h"
#include "npt_renderer.h"
#include "npt_ring.h"
#include "npt_object.h"
#include "npt_shmem_pool.h"

/*
 * Wrapper cache: host_id -> guest wrapper, so a host pointer returned
 * twice (e.g. from GetParent) maps to the same wrapper.  Holds a weak
 * reference; the wrapper removes itself in Release.
 */
#define NPT_WRAPPER_CACHE_BUCKETS 1024

struct npt_wrapper_cache_entry {
   uint64_t host_id;
   void *wrapper;
   struct npt_wrapper_cache_entry *next;
};

struct npt_wrapper_cache {
   mtx_t mutex;
   struct npt_wrapper_cache_entry *buckets[NPT_WRAPPER_CACHE_BUCKETS];
   uint32_t count;
};

struct npt_device {
   struct npt_renderer *renderer;
   /* The device's one ring. */
   struct npt_ring *ring;

   struct npt_shmem_pool data_pool;

   /* D3D11 Map shadow-staging pool: every npt_d3d_map_ring slot
    * sub-allocates here instead of creating its own RESOURCE_CREATE_BLOB,
    * since per-resource shmems make qemu's ram_block_add list walk
    * (O(n) in find_ram_offset) the dominant cost.  Pool grows on
    * overflow; old blocks linger via per-slot refs until those slots
    * release. */
   struct npt_shmem_pool map_pool;

   /* Shared-memory feedback slots (D3D11 queries, ID3D11Fence, ...);
    * the host writes status so guest reads stay local.  Bump
    * allocator: grown shmems stay alive via per-wrapper refs taken
    * at allocation, so existing slots remain valid.  Lazily inited
    * so non-feedback workloads pay nothing. */
   mtx_t feedback_pool_init_mutex;
   _Atomic bool feedback_pool_inited;
   struct npt_shmem_pool feedback_pool;
   /* Query feedback slots given back by released queries, oldest first
    * (struct npt_feedback_free_slot).  The pool only bump-allocates, so
    * a title that creates queries as it renders would otherwise consume a
    * fresh pool shmem every 128 queries: a blob create and map, later an
    * unmap, each a host round trip and a KVM memslot change.  A slot is
    * reused only once the host has run its query's unregister (dev->ring
    * head past free_seqno): from then on the host never writes it. */
   /* The memory D3D12 command lists are recorded in (npt_recorder.c): the
    * blobs, the chunks no recording has, and the chunks of recordings which
    * are over, waiting for the ring to read past its references to them,
    * oldest first.  Under recorder_mutex. */
   mtx_t recorder_mutex;
   struct list_head recorder_blobs;
   struct list_head recorder_free;
   struct list_head recorder_retired;
   mtx_t feedback_free_mutex;
   struct list_head feedback_free;
   uint32_t feedback_free_count;

   _Atomic uint64_t next_ring_id;

   struct npt_wrapper_cache wrapper_cache;

   /* Win32 event-HANDLE emulation; opaque, defined in npt_event.c. */
   struct npt_event_state *event;

   /* Set at the start of npt_device_destroy.  See sc_wsi_stop for the
    * one path that consumes it (skip an INFINITE thread join that can
    * stall on a server-side-closed X11 connection). */
   _Atomic bool shutting_down;

   /* Nonzero for a device made by npt_device_create_ddi: it belongs to one
    * D3D runtime device and is counted here, not by the process singleton.
    * See npt_device_ref. */
   atomic_int private_refs;
   /* Set before any thread can see the device, never changed: whether
    * private_refs counts it (npt_device_create_ddi) or the singleton does.
    * A count of zero does not tell the two apart during teardown. */
   bool is_private;
};

/*
 * Ring size: the ring is the whole bus, so 2 MiB to absorb Create and
 * Release bursts.  Keeps the direct/indirect threshold
 * (buffer_size >> 4) at 128 KiB, large enough that most
 * RESOURCE_UPDATE payloads stay on the fast inline path.
 */
#define NPT_RING_BUFFER_SIZE  (2u * 1024u * 1024u)
/* Power-of-two initial; pool doubles on growth and never recycles
 * slot offsets, so old shmems just stick around. */
#define NPT_FEEDBACK_POOL_INITIAL_SIZE (16u * 1024u)

/* Cache-line align so neighbouring slots don't false-share between
 * the host poll thread and guest readers. */
#define NPT_FEEDBACK_SLOT_ALIGN 64u

#define NPT_DATA_SHMEM_MIN_ALLOC   (64 * 1024)
/* Map-pool starts large enough to hold a fair working set of dynamic
 * CB / vertex-buffer Maps without immediately growing.  Doubles on
 * demand up to whatever the renderer caps us at. */
#define NPT_MAP_POOL_INITIAL_SIZE  (16u * 1024u * 1024u)

struct npt_device *
npt_device_create(void);

struct npt_wddm_runtime;

/* A device of its own for one D3D runtime device (native Windows only): the
 * transport runs on the runtime's kernel device through rt, which must
 * outlive it.  Holds one reference; drop it with npt_device_unref.  Unlike
 * the process singleton, which every D3D device made through the D3D11* /
 * D3D12* entry points shares, each runtime device has its own kernel device
 * and so its own virtio context and rings.  frames as
 * npt_renderer_create_virtgpu_ddi. */
struct npt_device *
npt_device_create_ddi(const struct npt_wddm_runtime *rt, bool frames);

/* Reference counting that works for both kinds of device: a private one is
 * counted itself, the singleton through npt_device_acquire/release. */
void
npt_device_ref(struct npt_device *dev);

void
npt_device_unref(struct npt_device *dev);

/* For a driver on a runtime device (npt_device_create_ddi): a reference to
 * the device behind one of its wrappers, taken when the runtime device is
 * made, and its release when the runtime destroys that device.  Wrappers
 * which still hold the device then are detached from the runtime: what
 * the reaper queued is destroyed while the runtime device exists, and the
 * renderer makes no kernel call afterwards (npt_renderer.runtime_gone). */
struct npt_device *
npt_device_ref_of_wrapper(void *wrapper);

/* Whether the transport lost its host (npt_renderer.lost): the runtime is
 * to remove the device. */
bool
npt_device_lost(struct npt_device *dev);

/* The device is lost from now on: for a caller which found the host or the
 * kernel unable to go on where the transport did not (a frame's gate which
 * could not be submitted).  Every later call fails as on a lost host. */
void
npt_device_set_lost(struct npt_device *dev);

void
npt_device_unref_runtime_destroyed(struct npt_device *dev);

#if defined(_WIN32) && !defined(__WINE__)
struct wddm_device;
struct wddm_paging_queue;
/* The kernel connection of the device's renderer and its paging queue
 * (npt_renderer_virtgpu_wddm, npt_renderer_virtgpu_paging_queue), valid
 * while the caller holds its reference. */
struct wddm_device *
npt_device_wddm(struct npt_device *dev);
struct wddm_paging_queue *
npt_device_paging_queue(struct npt_device *dev);

/* npt_renderer_set_order_context for the device's renderer. */
bool
npt_device_set_order_context(struct npt_device *dev, HANDLE ctx,
                             CRITICAL_SECTION *lock);

/* Put the GPU work of the device's stream behind the waits the runtime
 * queues for it on the kernel (struct npt_ring_order): `context_id` is
 * its immediate context's host id, `fence` a D3D11 fence of the device,
 * kept by the caller until npt_device_order_fini.  False when the host
 * cannot raise the fence, or the device has no frame gate to raise it
 * with: then nothing is held. */
bool
npt_device_order_init(struct npt_device *dev, uint64_t context_id,
                      void *fence);

/* npt_ring_order_fini, _shared, _acquire and _acquired for the device's
 * stream. */
void
npt_device_order_fini(struct npt_device *dev);
void
npt_device_order_shared(struct npt_device *dev);
void
npt_device_order_acquire(struct npt_device *dev);
void
npt_device_order_acquired(struct npt_device *dev);
#endif

/* The host back end's workaround flags (NPT_WA_*, without
 * NPT_WA_FLAGS_PRESENT) as the host wrote them in dev's primary ring; 0
 * when it wrote none. */
uint32_t
npt_device_workaround_flags(struct npt_device *dev);

struct npt_renderer_shmem *
npt_device_alloc_data(struct npt_device *dev, size_t size, size_t *out_offset);

/*
 * Allocate a feedback slot (rounded to NPT_FEEDBACK_SLOT_ALIGN).
 * Caller takes a ref on the returned shmem and passes it through
 * npt_ring_ensure_shmem_visible before naming its res_id.  NULL return
 * => caller falls back to the sync wire path.
 */
struct npt_renderer_shmem *
npt_device_alloc_feedback_slot(struct npt_device *dev,
                               uint32_t slot_size,
                               uint32_t *out_offset);

/*
 * Give a query's feedback slot back for reuse, transferring the caller's
 * shmem ref.  free_seqno is the dev->ring position returned by the
 * query's unregister; the slot is not handed out again before the host
 * head passes it.
 */
void
npt_device_free_feedback_slot(struct npt_device *dev,
                              struct npt_renderer_shmem *shmem,
                              uint32_t offset, uint32_t slot_size,
                              uint32_t free_seqno);

/*
 * Ring for handwritten paths that touch DC state (Map/Unmap, fence
 * arming, CreateBuffer initial data, ...): the device's ring.
 */
struct npt_ring *
npt_device_method_ring(struct npt_device *dev);

/* Hit returns the wrapper with refcount bumped (caller owns the new
 * ref), miss returns NULL. */
void *
npt_device_wrapper_cache_lookup(struct npt_device *dev, uint64_t host_id);

/* What npt_device_wrapper_cache_insert_if_absent did with new_wrapper. */
enum npt_wrapper_cache_insert {
   /* It is the cache's wrapper for host_id. */
   NPT_WRAPPER_CACHE_PUBLISHED,
   /* Another live wrapper is: returned with its pub_ref bumped, and the
    * caller frees its own. */
   NPT_WRAPPER_CACHE_TAKEN,
   /* A wrapper being destroyed still is: the caller frees its own, yields
    * and looks up again. */
   NPT_WRAPPER_CACHE_RETRY,
   /* Out of memory: nothing was published, and trying again would only
    * fail again, so the caller frees its own and fails. */
   NPT_WRAPPER_CACHE_FAILED,
};

/* Insert if absent, else bump the existing wrapper's pub_ref and return it
 * (NPT_WRAPPER_CACHE_TAKEN); NULL for every other outcome. */
void *
npt_device_wrapper_cache_insert_if_absent(struct npt_device *dev,
                                          uint64_t host_id,
                                          void *new_wrapper,
                                          enum npt_wrapper_cache_insert
                                             *outcome);

void
npt_device_wrapper_cache_remove(struct npt_device *dev, uint64_t host_id);

/* Liveness check: true iff (host_id -> wrapper) is still mapped in the
 * device cache.  Used by per-wrapper sibling caches (e.g. swapchain's
 * buffer_cache) to verify a cached wrapper pointer is still valid
 * before dropping its ref -- npt_com_destroy's first step is cache_
 * remove, so any wrapper still in the cache is alive. */
bool
npt_device_wrapper_cache_is_live(struct npt_device *dev,
                                 uint64_t host_id, const void *wrapper);

/* `cb` may call cache_remove on its own entry but must not otherwise
 * mutate the cache.  Used at device teardown to drain leaked
 * wrappers' COM refs. */
typedef void (*npt_wrapper_cache_iter_fn)(uint64_t host_id, void *wrapper,
                                          void *user_data);
void
npt_device_wrapper_cache_foreach(struct npt_device *dev,
                                 npt_wrapper_cache_iter_fn cb,
                                 void *user_data);

/*
 * Refcounted singleton.  Each top-level COM wrapper holds one
 * acquire-ref (children ride parent-priv_ref coupling instead).
 * Last release tears down the device.  NULL return = creation
 * failure; subsequent acquires cannot fail.
 */
struct npt_device *
npt_device_acquire(void);

void
npt_device_release(void);

bool
npt_device_is_shutting_down(const struct npt_device *dev);

#endif /* NPT_DEVICE_H */
