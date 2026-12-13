/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The Neptune client's entry points which Triton's kernel-side code calls:
 * device creation on the runtime's kernel device, the transport device
 * behind a wrapper, and the D3D12 gates and ring ordering.  They are
 * declared here, once, because the client's own headers (npt_com.h,
 * npt_ring.h, npt_device.h) carry the wire protocol's DirectX type
 * declarations, which collide with the SDK's d3d11.h and d3d12.h that
 * Triton is written against.  Include after those.
 */

#ifndef TRITON_NEPTUNE_KM_H
#define TRITON_NEPTUNE_KM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct npt_device;
struct npt_wddm_runtime;
struct wddm_device;
struct wddm_paging_queue;

/* ---- device creation (npt_entry_d3d11.c, npt_entry_d3d12.c) ---- */

/* A device on a transport of its own that runs on the runtime's kernel
 * device.  *ppNptDevice is that transport's device. */
HRESULT npt_d3d11_create_device_ddi(const struct npt_wddm_runtime *rt,
                                    UINT Flags,
                                    const D3D_FEATURE_LEVEL *pFeatureLevels,
                                    UINT FeatureLevels,
                                    UINT SDKVersion,
                                    ID3D11Device **ppDevice,
                                    D3D_FEATURE_LEVEL *pFeatureLevel,
                                    ID3D11DeviceContext **ppImmediateContext,
                                    struct npt_device **ppNptDevice);
HRESULT npt_d3d12_create_device_ddi(const struct npt_wddm_runtime *rt,
                                    D3D_FEATURE_LEVEL MinimumFeatureLevel,
                                    REFIID riid,
                                    void **ppDevice);


/* ---- the transport device behind a wrapper (npt_device.c) ---- */

/* Referenced for the runtime device's lifetime. */
struct npt_device *npt_device_ref_of_wrapper(void *wrapper);
void               npt_device_unref_runtime_destroyed(struct npt_device *dev);
bool               npt_device_lost(struct npt_device *dev);
/* The workaround flags (NPT_WA_*) the host wrote in the device's ring. */
uint32_t           npt_device_workaround_flags(struct npt_device *dev);
void               npt_device_set_lost(struct npt_device *dev);
/* The transport's kernel connection on the runtime device and the device's
 * paging queue: the driver's kernel calls are made on them, so the device
 * has one.  Valid while the reference is held. */
struct wddm_device *npt_device_wddm(struct npt_device *dev);
struct wddm_paging_queue *npt_device_paging_queue(struct npt_device *dev);
/* The kernel context the runtime queues its own waits for the driver on,
 * and the lock of that context's kernel calls: the raise which lets the
 * GPU run what the device records after an acquire goes to the host
 * behind a signal there (npt_renderer_order_point).  NULL before the
 * context goes.  False: the device cannot be ordered so. */
bool               npt_device_set_order_context(struct npt_device *dev,
                                                HANDLE ctx,
                                                CRITICAL_SECTION *lock);
/* The device's GPU work runs behind the runtime's waits (npt_ring.h,
 * struct npt_ring_order).  _fini before the order fence goes; _shared once
 * the device shares a resource (a keyed mutex holds its kernel queues);
 * _acquire before and _acquired after the runtime's sync token. */
void               npt_device_order_fini(struct npt_device *dev);
void               npt_device_order_shared(struct npt_device *dev);
void               npt_device_order_acquire(struct npt_device *dev);
void               npt_device_order_acquired(struct npt_device *dev);

/* ---- the frame gate of a D3D11 device (npt_overrides_d3d11_fence.c) ---- */

UINT npt_d3d11_reserve_gate_rings(void *device_wrapper);
void npt_d3d11_fence_roundtrip(void *fence_wrapper);
/* The context's Flush before its frame gate, which raises what the order
 * holds (npt_d3d11_flush_for_gate). */
void npt_d3d11_flush_for_gate(void *context_wrapper);
BOOL npt_d3d11_fence_gate(void *fence_wrapper, UINT64 value,
                          const UINT *primaries, UINT primary_count,
                          UINT *out_sync, UINT64 *out_sync_value);
/* Put the device's GPU work behind the runtime's waits, with
 * `fence_wrapper` (a fence of the device the host can raise) as its order
 * fence: npt_device_order_init.  FALSE when the host cannot. */
BOOL npt_d3d11_order_init(void *context_wrapper, void *fence_wrapper);

/* ---- the flush of a D3D11 device (npt_overrides_event_handles.c) ---- */

/* Flush1 without an event, as a submission to the kernel which names the
 * allocations of the primaries the stream wrote.  TRUE when it was made:
 * *out_sync then reaches *out_sync_value when the host has read the stream. */
BOOL npt_d3d11_context_flush(void *context_wrapper,
                             D3D11_CONTEXT_TYPE ContextType,
                             const UINT *primaries, UINT primary_count,
                             UINT *out_sync, UINT64 *out_sync_value);
/* The stream's position, which every command recorded on it moves. */
UINT npt_d3d11_context_position(void *context_wrapper);

/* ---- the host back end's own blit (npt_overrides_event_handles.c) ---- */

/* The extension interface of the immediate context, one reference, or NULL
 * when the host's back end has no blit of its own. */
void *npt_d3d11_context_blt_ext(void *context_wrapper);
/* One subresource rectangle onto another through it, scaled, converted and
 * turned (rotation: a DXGI_MODE_ROTATION; filter: 0 point, 1 linear); NULL
 * rectangles are whole subresources.  The context's state is untouched. */
void npt_d3d11_ext_blt(void *ext, void *dst_resource, UINT dst_subresource,
                       const RECT *dst_rect, void *src_resource,
                       UINT src_subresource, const RECT *src_rect, UINT filter,
                       UINT rotation);
void npt_d3d11_ext_release(void *ext);

/* ---- D3D12 (npt_overrides_d3d12_*.c) ---- */

UINT npt_d3d12_reserve_gate_rings(void *device_wrapper);

/* A batch of a hardware queue: the start commands and the gate as one
 * submission (FALSE on failure). */
BOOL npt_d3d12_queue_gate_submit(UINT gate_ring, void *serial_queue,
                                 void *start_fence,
                                 UINT64 start_value, void *drain_fence,
                                 UINT64 drain_value,
                                 bool (*submit)(void *data,
                                                uint32_t ring_idx,
                                                const void *cmd,
                                                size_t size),
                                 void *data);
/* Return once the host has the object: a payload which names it does not
 * travel on its ring. */
void npt_d3d12_fence_roundtrip(void *fence_wrapper);
void npt_d3d12_queue_roundtrip(void *queue_wrapper);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_NEPTUNE_KM_H */
