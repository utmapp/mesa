/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * NPT_PERF and NPT_DEBUG accept comma-separated option names. Performance
 * optimizations default to enabled. Flags named no_* disable individual
 * optimizations. Keep the enums here in sync with the option tables in
 * npt_env.c.
 */

#ifndef NPT_ENV_H
#define NPT_ENV_H

#include <stdint.h>

#include "npt_common.h"
#include "util/macros.h"

enum npt_perf {
   NPT_PERF_NO_FENCE_FEEDBACK        = 1ull << 1,
};

enum npt_debug {
   NPT_DEBUG_PROFILE                 = 1ull << 0,

   /* Skip the virtgpu probe in npt_device_create so the guest falls
    * through to the vtest backend even when /dev/dri/renderDxxx is
    * accessible. */
   NPT_DEBUG_FORCE_VTEST             = 1ull << 1,

   /* Per-Present timing breakdown. */
   NPT_DEBUG_PRESENT_TIMING          = 1ull << 2,

   /* Report every connector mode through IDXGIOutput when the guest controls
    * resolution changes. The default exposes only the active scanout. */
   NPT_DEBUG_EXPOSE_ALL_MODES        = 1ull << 3,

};

struct npt_env {
   uint64_t perf;
   uint64_t debug;
   /* Read runtime tuning values once in npt_env_init. */
   uint32_t profile_period_ms;     /* NPT_PROFILE_PERIOD_MS */
   uint32_t stutter_threshold_ms;  /* NPT_STUTTER_MS */
   /* Log slow event completions. queued_us measures time waiting for a worker
    * and wait_us measures time waiting for the fence. Zero disables the
    * trace. */
   uint32_t event_waiter_trace_ms; /* NPT_EVENT_WAITER_TRACE */
};

extern struct npt_env npt_env;

void npt_env_init(void);

/* Performance optimizations are enabled by default. */
#define NPT_PERF(category)  (unlikely(npt_env.perf & NPT_PERF_##category))
#define NPT_DEBUG(category) (unlikely(npt_env.debug & NPT_DEBUG_##category))

#endif /* NPT_ENV_H */
