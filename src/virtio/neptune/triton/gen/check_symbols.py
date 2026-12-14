#!/usr/bin/env python3
# Copyright 2026 Turing Software LLC
# SPDX-License-Identifier: MIT
"""check_symbols.py <dumpbin> <library> ...

The symbols the translation and workaround libraries leave unresolved
between them, from `dumpbin /symbols`: fails when one is the Neptune
client's (npt_*, triton_npt_*, a name with neptune in it), and when one of
Triton's own (triton*, t12*) is not a seam of SEAMS -- what any winsys
linking the two provides, and nothing else of the driver.  The rest are
the C runtime's, Windows' and dxbc-spirv's.
"""

import re
import subprocess
import sys

SYM = re.compile(r"\s(SECT[0-9A-F]+|UNDEF)\s.*\sExternal\s+\|\s+(\S+)")
NEPTUNE = re.compile(r"(^|_)(npt_|triton_npt_)|neptune", re.I)
TRITON = re.compile(r"(triton|t12)", re.I)

# What a winsys supplies the two libraries: where a log line goes.  The
# entry points of its own it fills its table slots with (tritonFill...Winsys)
# and its device cores' callbacks are its business, not the libraries'.
SEAMS = {"triton_log_raw"}

# The fills of the 0022 tables, which the translation still makes whole,
# name these entry points of the winsys; they go with the 0022 interface.
SEAMS_0022 = {"t12CalcPrivateCommandQueueSize",
              "t12CalcPrivateHeapAndResourceSizes",
              "t12CalcPrivateOpenedHeapAndResourceSizes",
              "t12CreateCommandQueue", "t12CreateHeapAndResource",
              "t12OpenHeapAndResource", "t12Present"}


def name_of(raw):
    """The C name of a symbol: x86 decoration and a C++ mangling's name."""
    m = re.match(r"^\?([A-Za-z_]\w*)@", raw)
    if m:
        return m.group(1)
    raw = raw.lstrip("_@")
    return raw.split("@")[0]


def main():
    dumpbin, libs = sys.argv[1], sys.argv[2:]
    defined, undefined = set(), set()
    for lib in libs:
        out = subprocess.run([dumpbin, "/nologo", "/symbols", lib], check=True,
                             capture_output=True, text=True,
                             errors="replace").stdout
        for line in out.splitlines():
            m = SYM.search(line)
            if not m:
                continue
            (undefined if m.group(1) == "UNDEF" else defined).add(name_of(m.group(2)))
    left = sorted(undefined - defined)
    bad = [s for s in left if NEPTUNE.search(s)]
    ours = [s for s in left if TRITON.match(s) and s not in bad]
    extra = [s for s in ours if s not in SEAMS | SEAMS_0022]
    for s in ours:
        print("triton-generic: left to the winsys: " + s +
              ("" if s in SEAMS | SEAMS_0022 else "  <- not a seam"))
    for s in bad:
        print("triton-generic: the Neptune client's, unresolved: " + s)
    print("triton-generic: %d symbols unresolved, %d of them Triton's (%d not a "
          "seam), %d the Neptune client's" % (len(left), len(ours), len(extra),
                                              len(bad)))
    return 1 if bad or extra else 0


if __name__ == "__main__":
    sys.exit(main())
