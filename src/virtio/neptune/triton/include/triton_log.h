/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Logging and DDI-entry macros.
 *
 *   TR_LOG(fmt, ...)  - a line to triton_log_raw.
 *   TR_LOG_ONCE       - the same, once per place and process.
 *   TR_LOG_HOT        - per-call trace, compiled out unless TRITON_HOT_LOG.
 *   TR_LOG_HR(hr, ..) - logs on failure; on success only as TR_LOG_HOT.
 *   TR_STUB(name)     - logs "Triton: STUB <name>" once per thunk.
 */

#ifndef TRITON_LOG_H_INCLUDED
#define TRITON_LOG_H_INCLUDED

#include <windows.h>
#include <stdio.h>

#include "util/u_atomic.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The winsys selects the log destination. */
void triton_log_raw(const char *line);

#define TR_LOG(fmt, ...) do {                                         \
        char _trbuf[512];                                             \
        _snprintf_s(_trbuf, sizeof(_trbuf), _TRUNCATE,                \
                    "Triton: " fmt "\n", ##__VA_ARGS__);              \
        triton_log_raw(_trbuf);                                       \
    } while (0)


/* Per-DDI-call trace: compiled OUT by default.  OutputDebugStringA is a
 * RaiseException + global DBWIN handshake per call; at draw/list rates it
 * dominates real work: a loading thread can spend minutes parked
 * inside ODS.  Define TRITON_HOT_LOG to re-enable when tracing a
 * specific run. */
#ifdef TRITON_HOT_LOG
#define TR_LOG_HOT TR_LOG
#else
#define TR_LOG_HOT(fmt, ...) do { } while (0)
#endif

/* Object-create trace: a failure always logs, a success only under
 * TRITON_HOT_LOG.  A title creates thousands of resources, shaders and
 * pipelines while loading, and one ODS line per create stalls every
 * loading thread behind a DBWIN reader for minutes. */
#define TR_LOG_HR(hr, fmt, ...) do {                                  \
        if (FAILED(hr))                                               \
            TR_LOG(fmt, ##__VA_ARGS__);                               \
        else                                                          \
            TR_LOG_HOT(fmt, ##__VA_ARGS__);                           \
    } while (0)

/* Log the first occurrence across all threads in the process. */
#define TR_LOG_ONCE(fmt, ...) do {                                    \
        static int _once;                                             \
        if (!p_atomic_xchg(&_once, 1))                                \
            TR_LOG(fmt, ##__VA_ARGS__);                               \
    } while (0)

#define TR_STUB(name) TR_LOG_ONCE("STUB %s", (name))

#ifdef __cplusplus
}
#endif

#endif /* TRITON_LOG_H_INCLUDED */
