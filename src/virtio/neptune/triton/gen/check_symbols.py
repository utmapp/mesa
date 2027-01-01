#!/usr/bin/env python3
# Copyright 2026 Turing Software LLC
# SPDX-License-Identifier: MIT
"""check_symbols.py <dumpbin> <library> ...

Check unresolved references across the translation and workaround libraries.
Reject Neptune references and any Triton dependency outside SEAMS, the set
of symbols supplied by the winsys. The stub winsys test also links both
libraries against this interface.
"""

import re
import subprocess
import sys

SYM = re.compile(r"\s(SECT[0-9A-F]+|UNDEF)\s.*\sExternal\s+\|\s+(\S+)")
NEPTUNE = re.compile(r"(^|_)(npt_|triton_npt_)|neptune", re.I)
TRITON = re.compile(r"(triton|t12)", re.I)

# The winsys supplies the logging function. It installs its own DDI entries
# and device callbacks separately.
SEAMS = {"triton_log_raw"}


def name_of(raw):
    """Extract the C name from an x86 decorated or C++ mangled symbol."""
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
    extra = [s for s in ours if s not in SEAMS]
    for s in ours:
        print("triton-generic: required winsys symbol: " + s +
              ("" if s in SEAMS else " (unexpected dependency)"))
    for s in bad:
        print("triton-generic: unresolved Neptune symbol: " + s)
    print("triton-generic: %d unresolved symbols, %d Triton (%d "
          "unexpected), %d Neptune" % (len(left), len(ours), len(extra),
                                              len(bad)))
    return 1 if bad or extra else 0


if __name__ == "__main__":
    sys.exit(main())
