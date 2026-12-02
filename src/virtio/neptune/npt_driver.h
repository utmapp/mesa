/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * What the client offers a driver built on it (Triton) beyond the COM
 * wrappers: calls made on a wrapper from the driver's own code.  The
 * driver declares them again in its own headers, in its own types.
 */

#ifndef NPT_DRIVER_H
#define NPT_DRIVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "neptune-protocol/npt_protocol_directx_types.h"

/* npt_overrides_event_handles.c */

/* Flush1 without an event, as a submission to the kernel which names the
 * allocations of the primaries the stream wrote.  TRUE when it was made:
 * *out_sync then reaches *out_sync_value when the host has read the
 * stream. */
BOOL npt_d3d11_context_flush(void *context_wrapper, D3D11_CONTEXT_TYPE ContextType,
                             const UINT *primaries, UINT primary_count,
                             UINT *out_sync, UINT64 *out_sync_value);
/* The stream's position, which every command recorded on it moves. */
UINT npt_d3d11_context_position(void *context_wrapper);
/* The host back end's own blit, if it has one: the extension interface of
 * an immediate context, or NULL.  One reference, to be released. */
void *npt_d3d11_context_blt_ext(void *context_wrapper);
void npt_d3d11_ext_blt(void *ext, void *dst_resource, UINT dst_subresource,
                       const RECT *dst_rect, void *src_resource,
                       UINT src_subresource, const RECT *src_rect, UINT filter,
                       UINT rotation);
void npt_d3d11_ext_release(void *ext);

/* npt_overrides_d3d11_fence.c: the frame gate of a D3D11 device */

/* Sets the gate rings of the device behind `device_wrapper` aside, before
 * any arm on it; returns how many there are (0: no gates). */
UINT npt_d3d11_reserve_gate_rings(void *device_wrapper);
/* The host knows the fence once this returns: a gate's payload names it
 * and does not travel on the fence's ring. */
void npt_d3d11_fence_roundtrip(void *fence_wrapper);
/* Gate on `fence_wrapper` reaching `value` (npt_event_d3d11_gate). */
BOOL npt_d3d11_fence_gate(void *fence_wrapper, UINT64 value,
                          const UINT *primaries, UINT primary_count,
                          UINT *out_sync, UINT64 *out_sync_value);

/* npt_overrides_d3d12_fence.c: the gates of a D3D12 device's queues */

/* Arm a GPU-true gate on `fence_wrapper` (an ID3D12Fence wrapper, the
 * queue's drain fence) reaching `value`.  `submit` sends the fenced
 * submission, the GATE_WAIT as its payload, on the ring it is given, on a
 * hardware queue of the caller; the host answers it when the drain value
 * completes on the GPU (npt_event_gate_arm).  `gate_ring` is the caller's
 * own (npt_d3d12_reserve_gate_rings). */
BOOL npt_d3d12_ecl_gate_arm(void *fence_wrapper, UINT gate_ring, UINT64 value,
                            bool (*submit)(void *data, uint32_t ring_idx,
                                           const void *cmd, size_t size),
                            void *data);
/* Sets the gate rings of the device behind `device_wrapper` aside, before
 * any arm on it; returns how many there are (0: no gates).  Command queues
 * share them. */
UINT npt_d3d12_reserve_gate_rings(void *device_wrapper);
/* The host knows the fence once this returns: a hardware-queue payload which
 * names it does not travel on its ring. */
void npt_d3d12_fence_roundtrip(void *fence_wrapper);
/* As npt_d3d12_fence_roundtrip, for the serial queue the start commands of
 * npt_d3d12_queue_gate_submit name. */
void npt_d3d12_queue_roundtrip(void *queue_wrapper);
/* npt_event_gate_submit for a batch of a command queue: the start commands
 * and the gate as one submission (FALSE on failure); see its definition. */
BOOL npt_d3d12_queue_gate_submit(UINT gate_ring, void *serial_queue,
                                 void *start_fence,
                                 UINT64 start_value, void *drain_fence,
                                 UINT64 drain_value,
                                 bool (*submit)(void *data, uint32_t ring_idx,
                                                const void *cmd, size_t size),
                                 void *data);

/* npt_overrides_d3d12_list.c */

/* Create*View on the device, sent in the list's stream: the host writes the
 * descriptor when it runs the list's calls, ahead of the call which reads
 * it.  For descriptors which belong to that list alone. */
void npt_d3d12_list_create_rtv(void *list_wrapper, void *device_wrapper,
                               ID3D12Resource *pResource,
                               const D3D12_RENDER_TARGET_VIEW_DESC *pDesc,
                               D3D12_CPU_DESCRIPTOR_HANDLE Dest);
void npt_d3d12_list_create_dsv(void *list_wrapper, void *device_wrapper,
                               ID3D12Resource *pResource,
                               const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc,
                               D3D12_CPU_DESCRIPTOR_HANDLE Dest);
void npt_d3d12_list_create_uav(void *list_wrapper, void *device_wrapper,
                               ID3D12Resource *pResource,
                               ID3D12Resource *pCounterResource,
                               const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc,
                               D3D12_CPU_DESCRIPTOR_HANDLE Dest);

#endif /* NPT_DRIVER_H */
