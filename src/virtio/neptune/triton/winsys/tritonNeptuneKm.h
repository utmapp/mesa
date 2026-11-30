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
struct npt_ring;
struct npt_wddm_runtime;

/* ---- device creation (npt_entry_d3d11.c, npt_entry_d3d12.c) ---- */

/* A device on a transport of the process's own. */
HRESULT npt_d3d11_create_device_internal(IDXGIAdapter *pAdapter,
                                         D3D_DRIVER_TYPE DriverType,
                                         HMODULE Software,
                                         UINT Flags,
                                         const D3D_FEATURE_LEVEL *pFeatureLevels,
                                         UINT FeatureLevels,
                                         UINT SDKVersion,
                                         ID3D11Device **ppDevice,
                                         D3D_FEATURE_LEVEL *pFeatureLevel,
                                         ID3D11DeviceContext **ppImmediateContext);
HRESULT npt_d3d12_create_device_internal(IUnknown *pAdapter,
                                         D3D_FEATURE_LEVEL MinimumFeatureLevel,
                                         REFIID riid,
                                         void **ppDevice);

/* The same, on a transport of its own that runs on the runtime's kernel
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
void               npt_device_set_lost(struct npt_device *dev);

/* ---- the frame gate of a D3D11 device (npt_overrides_d3d11_fence.c) ---- */

UINT npt_d3d11_reserve_gate_rings(void *device_wrapper);
void npt_d3d11_fence_roundtrip(void *fence_wrapper);
BOOL npt_d3d11_fence_gate(void *fence_wrapper, UINT64 value,
                          const UINT *primaries, UINT primary_count,
                          UINT *out_sync, UINT64 *out_sync_value);

/* ---- D3D12 (npt_overrides_d3d12_*.c) ---- */

BOOL npt_d3d12_host_takes_row_major_texture(void *device_wrapper);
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
/* Arm a GPU-true gate on the queue's drain fence reaching `value`: `submit`
 * sends the fenced submission, the GATE_WAIT as its payload, on the ring it
 * is given (FALSE on failure). */
BOOL npt_d3d12_ecl_gate_arm(void *fence_wrapper, UINT gate_ring,
                            UINT64 value,
                            bool (*submit)(void *data,
                                           uint32_t ring_idx,
                                           const void *cmd,
                                           size_t size),
                            void *data);
/* Return once the host has the object: a payload which names it does not
 * travel on its ring. */
void npt_d3d12_fence_roundtrip(void *fence_wrapper);
void npt_d3d12_queue_roundtrip(void *queue_wrapper);

/* Ring identity and decode position of an object, and the edge which makes
 * a ring's next command wait for another ring to have decoded up to one
 * (the tile-mapping order). */
struct npt_ring *npt_com_object_ring_seqno(void *self, UINT32 *out_seqno);
void npt_ring_order_after_ring(struct npt_ring *ring,
                               const struct npt_ring *target,
                               UINT32 seqno);

#ifdef __cplusplus
}
#endif

#endif /* TRITON_NEPTUNE_KM_H */
