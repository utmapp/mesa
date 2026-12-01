/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Each override family exposes an init() that patches vtbls and/or
 * registers with npt_com_register_family.  All inits run once from
 * npt_com_init_impl after the default-ctor populator.
 */

#ifndef NPT_OVERRIDES_H
#define NPT_OVERRIDES_H

#include <stdbool.h>
#include <stdint.h>

void npt_overrides_d3d11_device_init(void);
void npt_overrides_d3d11_context_init(void);
void npt_overrides_d3d11_buffer_init(void);
void npt_overrides_d3d11_texture_init(void);
void npt_overrides_d3d11_fence_init(void);
void npt_overrides_d3d11_query_init(void);
void npt_overrides_dxgi_output_init(void);
void npt_overrides_dxgi_factory_init(void);
void npt_overrides_dxgi_factorymedia_init(void);
void npt_overrides_dxgi_adapter_init(void);
void npt_overrides_d3d12_device_init(void);
void npt_overrides_d3d12_resource_init(void);
void npt_overrides_d3d12_fence_init(void);
void npt_overrides_d3d12_queue_init(void);
void npt_overrides_d3d12_list_init(void);
void npt_overrides_dxgi_keyedmutex_init(void);
void npt_overrides_event_handles_init(void);
void npt_overrides_dxgi_events_init(void);

struct npt_ring;
/* The ring a call on `self` which names an event token rides, ordered
 * after the method ring which carried the token's registration
 * (npt_overrides_event_handles.c). */
struct npt_ring *npt_event_call_ring(void *self);

/* npt_overrides_d3d12_device.c: before a command that reads the CPU
 * descriptor at `handle` at decode time, publish the stage holding the
 * last write of it.  See "descriptor heap ordering" there. */
struct npt_ring;
void npt_d3d12_desc_order_read(struct npt_ring *ring, uint64_t handle,
                               uint32_t count);
void npt_d3d12_heap_overrides_init(void);

struct npt_com_base;
struct npt_output_info;

/* Stamp an output wrapper's aux from connector data; idempotent.
 * Called by IDXGIAdapter::EnumOutputs after npt_com_get_or_wrap. */
void
npt_output_aux_populate(struct npt_com_base *out_com,
                        uint32_t connector_index,
                        const struct npt_output_info *info);

#endif /* NPT_OVERRIDES_H */
