/*
 * Copyright 2026 anonymix007
 * SPDX-License-Identifier: MIT
 */

#ifndef WDDM_H
#define WDDM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct wddm_device;

struct wddm_luid {
   uint32_t low;
   uint32_t high;
};

struct wddm_pci_address {
   uint16_t domain;
   uint8_t bus;
   uint8_t dev;
   uint8_t func;
};

struct wddm_pci_ids {
   uint16_t vendor_id;
   uint16_t device_id;
   uint32_t subsys_id;
   uint32_t revision_id;
};

struct wddm_bo {
   union {
      struct {
         uint32_t local;
         uint32_t global;
      } kmt;
      uintptr_t d3d;
   } resource;

   uint32_t allocation;
   uint32_t keyed_mutex;

   uint32_t legacy_fence;
   uint64_t fence_value;

   uint64_t gpu_va;
};

/* WDDM2 monitored fence */
struct wddm_sync {
   uint32_t handle;
   volatile uint64_t *value_map;
};

struct wddm_exec_context_virtual {
   union {
      uint32_t kmt;
      uintptr_t d3d;
   };
};

struct wddm_paging_queue {
   uint32_t handle;
   struct wddm_sync paging_fence;
};

struct wddm_hw_queue {
   union {
      uint32_t kmt;
      uintptr_t d3d;
   };
   struct wddm_sync progress_fence;
};

struct wddm_bo_open_info {
   struct wddm_bo bo;

   void *runtime_priv;
   uint32_t runtime_priv_size;

   void *res_priv;
   uint32_t res_priv_size;

   void *alloc_priv;
   uint32_t alloc_priv_size;

   /* D3DDDI_OPENALLOCATIONINFO2 for NT handles, D3DDDI_OPENALLOCATIONINFO for KMT handles */
   void *open_alloc_info;
   uint32_t num_allocs;
};

/* D3DDDI: stand-ins for callbacks a D3D12 runtime gives its driver in
 * the core layer's callbacks instead of the device's (d3d12umddi.h).  It
 * leaves pfnAllocateCb and pfnDeallocateCb of the device callbacks NULL,
 * and makes a command queue's context and hardware queue on the queue:
 * those callbacks take the queue's handle (owner) where a device callback
 * takes the device's.  The stand-ins take the D3DDDICB structs, convert
 * where the core layer's arguments differ, and return an HRESULT. */
struct _D3DDDICB_ALLOCATE;
struct _D3DDDICB_DEALLOCATE;
struct _D3DDDICB_CREATECONTEXTVIRTUAL;
struct _D3DDDICB_DESTROYCONTEXT;
struct _D3DDDICB_CREATEHWQUEUE;

struct wddm_d3dddi_hooks {
   void *data;
   long (*allocate)(void *data, struct _D3DDDICB_ALLOCATE *alloc);
   long (*deallocate)(void *data, const struct _D3DDDICB_DEALLOCATE *dealloc);
   long (*create_context_virtual)(void *data, uintptr_t owner,
                                  struct _D3DDDICB_CREATECONTEXTVIRTUAL *create);
   long (*destroy_context)(void *data, uintptr_t owner,
                           const struct _D3DDDICB_DESTROYCONTEXT *destroy);
   long (*create_hw_queue)(void *data, uintptr_t owner,
                           struct _D3DDDICB_CREATEHWQUEUE *create);
};

struct wddm_device *wddm_open_device_by_luid(const struct wddm_luid *luid);
struct wddm_device *wddm_open_device_by_pci_id(uint16_t vendor_id, uint16_t device_id);
struct wddm_device *wddm_open_device_d3dddi(const void *d3dddi);

void wddm_close_device(struct wddm_device *device);

/* For a device of wddm_open_device_d3dddi; the hooks are copied. */
void wddm_device_set_d3dddi_hooks(struct wddm_device *device,
                                  const struct wddm_d3dddi_hooks *hooks);

bool wddm_device_is_d3dddi(const struct wddm_device *device);
uintptr_t wddm_device_get_adapter_handle(const struct wddm_device *device);
uintptr_t wddm_device_get_device_handle(const struct wddm_device *device);
struct wddm_luid wddm_device_get_luid(const struct wddm_device *device);

/* Return value is NTSTATUS */

uint32_t wddm_query_adapter_info(const struct wddm_device *device,
                                 void *priv, uint32_t priv_size);

uint32_t wddm_query_adapter_address(const struct wddm_device *device,
                                    struct wddm_pci_address *addr);

uint32_t wddm_query_adapter_id(const struct wddm_device *device,
                               struct wddm_pci_ids *ids);

uint32_t wddm_escape(struct wddm_device *device,
                     const struct wddm_exec_context_virtual *ctx,
                     void *priv, uint32_t priv_size);

uint32_t wddm_create_context_virtual(const struct wddm_device *device,
                                     uint32_t node, bool hw_queue, bool sync_only,
                                     struct wddm_exec_context_virtual *ctx);

uint32_t wddm_destroy_context_virtual(const struct wddm_device *device,
                                      struct wddm_exec_context_virtual *ctx);

/* A context, and the hardware queue of one, made on an owner other than the
 * device through the hooks (wddm_d3dddi_hooks): a D3D12 command queue's.
 * The owner destroys the hardware queue with itself.  STATUS_NOT_SUPPORTED
 * without the hooks. */
uint32_t wddm_create_context_virtual_on(const struct wddm_device *device,
                                        uintptr_t owner, uint32_t node,
                                        bool hw_queue,
                                        struct wddm_exec_context_virtual *ctx);

uint32_t wddm_destroy_context_virtual_on(const struct wddm_device *device,
                                         uintptr_t owner,
                                         struct wddm_exec_context_virtual *ctx);

uint32_t wddm_create_hw_queue_on(const struct wddm_device *device,
                                 uintptr_t owner,
                                 const struct wddm_exec_context_virtual *ctx,
                                 bool disable_gpu_timeout,
                                 struct wddm_hw_queue *hw_queue);

/* A context with DMA buffers on a node, as the D3D runtime's own are
 * (D3DDDICB_CREATECONTEXT): a present submitted on one has its blt written
 * into its buffer by the kernel driver.  D3DDDI only.  It is destroyed by
 * wddm_destroy_context_virtual. */
uint32_t wddm_create_context(const struct wddm_device *device, uint32_t node,
                             struct wddm_exec_context_virtual *ctx);

/* disable_gpu_timeout: the scheduler declares a node hung when it has
 * pending submissions and none completes for two seconds; a queue whose
 * submissions may take longer is made without that timeout, and while only
 * such queues are pending the scheduler asks the kernel driver whether the
 * engine is responsive instead (D3DDDI_CREATEHWQUEUEFLAGS). */
uint32_t wddm_create_hw_queue(const struct wddm_device *device,
                              const struct wddm_exec_context_virtual *ctx,
                              bool disable_gpu_timeout,
                              struct wddm_hw_queue *hw_queue);

uint32_t wddm_destroy_hw_queue(const struct wddm_device *device,
                               const struct wddm_exec_context_virtual *ctx,
                               struct wddm_hw_queue *hw_queue);

uint32_t wddm_create_paging_queue(const struct wddm_device *device,
                                  struct wddm_paging_queue *queue);

uint32_t wddm_destroy_paging_queue(const struct wddm_device *device,
                                   struct wddm_paging_queue *queue);

uint32_t wddm_create_sync(const struct wddm_device *device,
                          uint64_t initial_value, bool shared,
                          struct wddm_sync *sync);

uint32_t wddm_open_sync_from_nt_handle(const struct wddm_device *device,
                                       uintptr_t nt_handle,
                                       struct wddm_sync *sync);

uint32_t wddm_destroy_sync(const struct wddm_device *device,
                           struct wddm_sync *sync);

uint32_t wddm_signal_syncs_from_cpu(const struct wddm_device *device,
                                    uint32_t num_syncs,
                                    const uint32_t *sync_handles,
                                    const uint64_t *values,
                                    bool allow_fence_rewind);

uint32_t wddm_wait_syncs_from_cpu(const struct wddm_device *device,
                                  uint32_t num_syncs,
                                  const uint32_t *sync_handles,
                                  const uint64_t *values,
                                  bool wait_any, uintptr_t async_event);

uint32_t wddm_submit_signal_syncs_to_hw_queue(const struct wddm_device *device,
                                              const struct wddm_hw_queue *hw_queue,
                                              uint32_t num_syncs,
                                              const uint32_t *sync_handles,
                                              const uint64_t *values,
                                              bool allow_fence_rewind,
                                              bool signal_at_submission);

uint32_t wddm_submit_wait_syncs_to_hw_queue(const struct wddm_device *device,
                                            const struct wddm_hw_queue *hw_queue,
                                            uint32_t num_syncs,
                                            const uint32_t *sync_handles,
                                            const uint64_t *values);

uint32_t wddm_submit_broadcast_signal_syncs_to_hw_queue(
                                            const struct wddm_device *device,
                                            uint32_t num_hw_queues,
                                            const uint32_t *hw_queue_handles,
                                            uint32_t num_syncs,
                                            const uint32_t *sync_handles,
                                            const uint64_t *values);

uint32_t wddm_signal_syncs_from_gpu(const struct wddm_device *device,
                                    const struct wddm_exec_context_virtual *ctx,
                                    uint32_t num_syncs,
                                    const uint32_t *sync_handles,
                                    const uint64_t *values,
                                    bool allow_fence_rewind,
                                    bool signal_at_submission);

uint32_t wddm_wait_syncs_from_gpu(const struct wddm_device *device,
                                  const struct wddm_exec_context_virtual *ctx,
                                  uint32_t num_syncs,
                                  const uint32_t *sync_handles,
                                  const uint64_t *values);

uint32_t wddm_acquire_keyed_mutex(const struct wddm_device *device,
                                  struct wddm_bo *bo, uint64_t key,
                                  uint32_t timeout_ms);

uint32_t wddm_release_keyed_mutex(const struct wddm_device *device,
                                  struct wddm_bo *bo, uint64_t key);

/* The sync token the runtime hands a D3D10/11 driver's AcquireResource and
 * ReleaseResource for a resource shared between devices, given back on
 * contexts of this device (at most WDDM_SYNC_TOKEN_MAX_CONTEXTS):
 * acquiring it queues a wait on each for what the other devices rendered
 * before they released it, releasing it tells them how far these
 * contexts' rendering has to get.  D3DDDI only; STATUS_NOT_SUPPORTED where
 * the runtime has no such callback. */
#define WDDM_SYNC_TOKEN_MAX_CONTEXTS 4

uint32_t wddm_acquire_sync_token(const struct wddm_device *device,
                                 uintptr_t token, uint32_t num_contexts,
                                 const struct wddm_exec_context_virtual *ctxs);

uint32_t wddm_release_sync_token(const struct wddm_device *device,
                                 uintptr_t token, uint32_t num_contexts,
                                 const struct wddm_exec_context_virtual *ctxs);

uint32_t wddm_submit_command_to_hw_queue(const struct wddm_device *device,
                                         const struct wddm_hw_queue *hw_queue,
                                         uint64_t progress_fence_value,
                                         uint64_t cmd_buf, uint32_t cmd_length,
                                         const void *priv, uint32_t priv_size,
                                         uint32_t num_primaries,
                                         uint32_t *written_primaries);

/* A submission to a context without hardware queues (a virtual context
 * made without HwQueueSupported), through the scheduler's software queue
 * of the context: SubmitCommand.  At most D3DDDI_MAX_WRITTEN_PRIMARIES
 * written primaries. */
uint32_t wddm_submit_command(const struct wddm_device *device,
                             const struct wddm_exec_context_virtual *ctx,
                             uint64_t cmd_buf, uint32_t cmd_length,
                             const void *priv, uint32_t priv_size,
                             uint32_t num_primaries,
                             const uint32_t *written_primaries);

uint32_t wddm_allocate_bo(const struct wddm_device *device,
                          void *res_priv, uint32_t res_priv_size,
                          void *alloc_priv, uint32_t alloc_priv_size,
                          const void *d3d_ext, bool shared, bool nt_shared,
                          struct wddm_bo *bo);

uint32_t wddm_destroy_bo(const struct wddm_device *device, struct wddm_bo *bo);

uint32_t wddm_map_gpu_va(const struct wddm_device *device,
                         const struct wddm_paging_queue *queue,
                         struct wddm_bo *bo, uint64_t size,
                         uint64_t *paging_fence_value);

/* Asked with CantTrimFurther: the request may go over the current budget,
 * and one over the maximum fails (d3dukmdt.h).  must_succeed: such a failure
 * puts the whole device in error instead of failing the request alone
 * (D3DDDI_MAKERESIDENT_FLAGS.MustSucceed, which is only valid together
 * with CantTrimFurther). */
uint32_t wddm_make_resident(const struct wddm_device *device,
                            const struct wddm_paging_queue *queue,
                            const struct wddm_bo *bo, bool must_succeed,
                            uint64_t *paging_fence_value);

/* Caller is supposed to free(*open_info) */

uint32_t wddm_bo_open(const struct wddm_device *device, uint32_t kmt_handle,
                      struct wddm_bo_open_info **open_info);

uint32_t wddm_bo_open_nt_handle(const struct wddm_device *device, uintptr_t nt_handle,
                                struct wddm_bo_open_info **open_info);

uint32_t wddm_lock(struct wddm_device *device,
                   const struct wddm_bo *bo, void **ptr);

uint32_t wddm_unlock(struct wddm_device *device,
                     const struct wddm_bo *bo);

uint32_t wddm_share_objects(const struct wddm_device *device,
                            uint32_t access,
                            uint32_t num_handles,
                            const uint32_t *handles,
                            uintptr_t *nt_handle);

uint32_t wddm_get_device_state(const struct wddm_device *device);

#endif /* WDDM_H */
