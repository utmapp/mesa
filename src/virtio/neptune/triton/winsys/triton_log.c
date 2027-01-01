/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Send Triton diagnostics to the Windows debugger.
 */

#include "triton_log.h"

void
triton_log_raw(const char *line)
{
    OutputDebugStringA(line);
}
