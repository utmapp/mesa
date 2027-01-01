/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Cache backend feature responses for adapter queries that precede device
 * creation. The winsys supplies a snapshot of CheckFeatureSupport results.
 * Missing fields remain zero.
 *
 * HOST forwards the host value. FIXED uses a driver-defined value, for
 * example a kernel capability. TODO limits a feature until the guest
 * implements or validates it. The log flags TODO entries when the host
 * reports more support than the guest exposes.
 */

#ifndef TRITON_HOST_CAPS_H
#define TRITON_HOST_CAPS_H

#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>

#include "util/u_atomic.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------- D3D12 ---------- */

enum {
    TRITON_HC12_OPTIONS      = 1u << 0,
    TRITON_HC12_ARCH1        = 1u << 1,
    TRITON_HC12_GPUVA        = 1u << 2,
    TRITON_HC12_SHADER_MODEL = 1u << 3,
    TRITON_HC12_OPTIONS1     = 1u << 4,
    TRITON_HC12_OPTIONS2     = 1u << 5,
    TRITON_HC12_OPTIONS3     = 1u << 6,
    TRITON_HC12_OPTIONS4     = 1u << 7,
    TRITON_HC12_OPTIONS5     = 1u << 8,
    TRITON_HC12_OPTIONS6     = 1u << 9,
    TRITON_HC12_OPTIONS7     = 1u << 10,
    TRITON_HC12_OPTIONS9     = 1u << 11,
    TRITON_HC12_OPTIONS11    = 1u << 12,
    TRITON_HC12_QUEUE_PRIORITY = 1u << 13,
};

/* Feature ids past the SDK the driver is built against are still asked
 * for: the host's ceiling is not the header's. */
#define TRITON_HC12_FEATURE_OPTIONS9  37
#define TRITON_HC12_FEATURE_OPTIONS11 40

struct triton_hc12_options9 {
    BOOL mesh_shader_pipeline_stats_supported;
    BOOL mesh_shader_supports_full_range_render_target_array_index;
    BOOL atomic_int64_on_typed_resource_supported;
    BOOL atomic_int64_on_group_shared_supported;
    BOOL derivatives_in_mesh_and_amplification_shaders_supported;
    UINT wave_mma_tier;
};

struct triton_hc12_options11 {
    BOOL atomic_int64_on_descriptor_heap_resource_supported;
};

struct triton_host_caps12 {
    /* A host device answered; `have` says which features returned S_OK.
     * A feature the host rejects (E_INVALIDARG = no case in its switch)
     * is absent, so the handler keeps its zero fill for that field. */
    BOOL probed;
    UINT have;
    /* The highest feature level the back end's D3D12 device runs at (its
     * FEATURE_LEVELS answer); 0: none, which offers no pipeline. */
    D3D_FEATURE_LEVEL feature_level;
    /* The back end creates a ROW_MAJOR texture on a CPU-visible heap,
     * which is the only layout with a CPU address. */
    BOOL row_major_on_cpu_heap;
    /* It stores a ROW_MAJOR texture with its rows packed, at the size of
     * a row rather than at GetCopyableFootprints' aligned pitch. */
    BOOL row_major_tight_rows;
    D3D12_FEATURE_DATA_D3D12_OPTIONS            options;
    D3D12_FEATURE_DATA_ARCHITECTURE1            arch1;
    D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT gpuva;
    D3D12_FEATURE_DATA_SHADER_MODEL             shader_model;
    D3D12_FEATURE_DATA_D3D12_OPTIONS1           options1;
    D3D12_FEATURE_DATA_D3D12_OPTIONS2           options2;
    D3D12_FEATURE_DATA_D3D12_OPTIONS3           options3;
    D3D12_FEATURE_DATA_D3D12_OPTIONS4           options4;
    D3D12_FEATURE_DATA_D3D12_OPTIONS5           options5;
    D3D12_FEATURE_DATA_D3D12_OPTIONS6           options6;
    D3D12_FEATURE_DATA_D3D12_OPTIONS7           options7;
    struct triton_hc12_options9                 options9;
    struct triton_hc12_options11                options11;
    /* COMMAND_QUEUE_PRIORITY at GLOBAL_REALTIME, one D3D12DDI_COMMAND_QUEUE_FLAG
     * bit per queue type the host accepts (3D, COMPUTE, COPY). */
    UINT                                        global_realtime_queue_flags;
};


/* ---------- D3D11 ---------- */

enum {
    TRITON_HC11_THREADING  = 1u << 0,
    TRITON_HC11_DOUBLES    = 1u << 1,
    TRITON_HC11_D3D10X     = 1u << 2,
    TRITON_HC11_OPTIONS    = 1u << 3,
    TRITON_HC11_ARCH       = 1u << 4,
    TRITON_HC11_MINPREC    = 1u << 5,
    TRITON_HC11_OPTIONS1   = 1u << 6,
    TRITON_HC11_OPTIONS2   = 1u << 7,
    TRITON_HC11_OPTIONS3   = 1u << 8,
    TRITON_HC11_GPUVA      = 1u << 9,
    TRITON_HC11_SHADERCACHE = 1u << 10,
};

/* The D3D11 snapshot of a device the winsys can ask itself: its feature
 * level and its CheckFeatureSupport answers, each feature it answers
 * marked in `have` (triton_host_caps.c). */
void triton_host_caps11_from_device(struct triton_host_caps11 *s, ID3D11Device *dev);

struct triton_host_caps11 {
    BOOL probed;
    UINT have;
    D3D_FEATURE_LEVEL feature_level;
    D3D11_FEATURE_DATA_THREADING                threading;
    D3D11_FEATURE_DATA_DOUBLES                  doubles;
    D3D11_FEATURE_DATA_D3D10_X_HARDWARE_OPTIONS d3d10x;
    D3D11_FEATURE_DATA_D3D11_OPTIONS            options;
    D3D11_FEATURE_DATA_ARCHITECTURE_INFO        arch;
    D3D11_FEATURE_DATA_SHADER_MIN_PRECISION_SUPPORT min_prec;
    D3D11_FEATURE_DATA_D3D11_OPTIONS1           options1;
    D3D11_FEATURE_DATA_D3D11_OPTIONS2           options2;
    D3D11_FEATURE_DATA_D3D11_OPTIONS3           options3;
    D3D11_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT gpuva;
    D3D11_FEATURE_DATA_SHADER_CACHE             shader_cache;
};


/* ---------- policy ledger ---------- */

enum triton_cap_policy {
    TRITON_CAP_POLICY_HOST,
    TRITON_CAP_POLICY_FIXED,
    TRITON_CAP_POLICY_TODO,
};

void triton_host_caps_note(const char *api, const char *name, BOOL host_known,
                           UINT64 host_value, UINT64 reported,
                           enum triton_cap_policy policy, const char *reason);

/* A cap the host reports but this DDI revision has no field for. */
void triton_host_caps_note_unreachable(const char *api, const char *name,
                                       BOOL host_known, UINT64 host_value,
                                       const char *reason);

#define TRITON_CAP_NOTE_ONCE(api, name, known, hostval, reported, policy, reason) \
    do {                                                                       \
        static int _tr_cap_once;                                               \
        if (!p_atomic_xchg(&_tr_cap_once, 1))                                  \
            triton_host_caps_note(api, name, known, (UINT64)(hostval),         \
                                  (UINT64)(reported), policy, reason);            \
    } while (0)

/* lvalue = host value when the host answered; otherwise untouched
 * (the handler's zero fill). */
#define TRITON_CAP_HOST(api, name, lvalue, known, hostval)                     \
    do {                                                                       \
        BOOL _k = (known);                                                     \
        if (_k)                                                                \
            (lvalue) = (hostval);                                              \
        TRITON_CAP_NOTE_ONCE(api, name, _k, _k ? (UINT64)(hostval) : 0,        \
                             (lvalue), TRITON_CAP_POLICY_HOST, NULL);          \
    } while (0)

/* Report the fixed value and retain the host result for diagnostics only. */
#define TRITON_CAP_FIXED(api, name, lvalue, known, hostval, value, reason)     \
    do {                                                                       \
        BOOL _k = (known);                                                     \
        (lvalue) = (value);                                                    \
        TRITON_CAP_NOTE_ONCE(api, name, _k, _k ? (UINT64)(hostval) : 0,        \
                             (lvalue), TRITON_CAP_POLICY_FIXED, reason);       \
    } while (0)

#define TRITON_CAP_TODO(api, name, lvalue, known, hostval, value, reason)      \
    do {                                                                       \
        BOOL _k = (known);                                                     \
        (lvalue) = (value);                                                    \
        TRITON_CAP_NOTE_ONCE(api, name, _k, _k ? (UINT64)(hostval) : 0,        \
                             (lvalue), TRITON_CAP_POLICY_TODO, reason);        \
    } while (0)

#define TRITON_CAP_UNREACHABLE(api, name, known, hostval, reason)              \
    do {                                                                       \
        static int _tr_cap_once;                                               \
        BOOL _k = (known);                                                     \
        if (!p_atomic_xchg(&_tr_cap_once, 1))                                  \
            triton_host_caps_note_unreachable(api, name, _k,                   \
                                              _k ? (UINT64)(hostval) : 0, reason); \
    } while (0)

/* The same for a D3D11 capability, of the snapshot `hc`. */
#define HC11(bit) ((hc->have & TRITON_HC11_##bit) != 0)
#define CAP11_HOST(name, lv, bit, hv) \
    TRITON_CAP_HOST("d3d11", name, lv, HC11(bit), hv)
#define CAP11_FIXED(name, lv, bit, hv, v, why) \
    TRITON_CAP_FIXED("d3d11", name, lv, HC11(bit), hv, v, why)
#define CAP11_TODO(name, lv, bit, hv, v, why) \
    TRITON_CAP_TODO("d3d11", name, lv, HC11(bit), hv, v, why)

/* The same for a D3D12 capability. */
#define HC12(bit) ((hc->have & TRITON_HC12_##bit) != 0)
#define CAP12_HOST(name, lv, bit, hv) \
    TRITON_CAP_HOST("d3d12", name, lv, HC12(bit), hv)
#define CAP12_FIXED(name, lv, bit, hv, v, why) \
    TRITON_CAP_FIXED("d3d12", name, lv, HC12(bit), hv, v, why)
#define CAP12_TODO(name, lv, bit, hv, v, why) \
    TRITON_CAP_TODO("d3d12", name, lv, HC12(bit), hv, v, why)

#ifdef __cplusplus
}
#endif

#endif /* TRITON_HOST_CAPS_H */
