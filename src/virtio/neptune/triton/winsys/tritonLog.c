/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Where the driver's log lines go (triton_log.h): to the debugger.
 */

#include "triton_log.h"

void
triton_log_raw(const char *line)
{
    OutputDebugStringA(line);
}
