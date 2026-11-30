#!/usr/bin/env python3
# Copyright 2026 Turing Software LLC
# SPDX-License-Identifier: MIT
"""check_layers.py <triton source dir>

Follows the #include lines of every source and header in translate/ and
workaround/ through the directories those layers are built with (include/,
translate/, workaround/) and fails when one names a header of the kernel
side (winsys/, the kernel-call library, d3dkmthk.h) or of the Neptune client
(npt_*.h, neptune-protocol/).  The compiler enforces the same through the
include path; this says which line it was.

It also fails when one of them asks the Neptune client what the host is
(triton_npt_workaround_flags, triton_npt_backend, triton_npt_capset_flags):
that code is given a struct triton_wa_config, and a workaround is decided
by triton_wa_enabled() alone.  So it fails when a workaround source reads
the config's flags or capset itself outside the registry
(tritonWaRegistry.c), and when a translation source calls
triton_wa_enabled(): the translation is not linked against the workaround
library's decisions, its caller passes them in.
"""

import os
import re
import sys

FORBIDDEN = re.compile(r"^(npt_.*\.h|neptune-protocol/.*|virtio/.*|wddm\.h|"
                       r"vulkan/util/vk_internal_d3dddi_ext\.h|"
                       r"tritonKm\.h|tritonDevice(12)?\.h|tritonNeptuneKm\.h|"
                       r"tritonSharedBridge\.h|d3dkmthk\.h)$")
HOST_QUERY = re.compile(r"\btriton_npt_(workaround_flags|backend|capset_flags)\s*\(")
CFG_READ = re.compile(r"\b(?:cfg|Wa|pWa->cfg|wa\.cfg)\s*(?:->|\.)\s*(?:flags|capset)\b")
WA_ENABLED = re.compile(r"\btriton_wa_enabled\s*\(")
INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.M)


def main():
    root = sys.argv[1]
    dirs = [os.path.join(root, d) for d in ("include", "translate", "workaround")]
    winsys = set(os.listdir(os.path.join(root, "winsys")))
    todo = [os.path.join(d, f) for d in dirs[1:] for f in sorted(os.listdir(d))
            if f.endswith((".c", ".cpp", ".h"))]
    seen, bad = set(), []
    while todo:
        path = todo.pop()
        if path in seen:
            continue
        seen.add(path)
        with open(path, encoding="utf-8-sig") as f:
            text = f.read()
        rel = os.path.relpath(path, root)
        if not path.endswith(".h"):
            for m in HOST_QUERY.finditer(text):
                bad.append("%s calls %s" % (rel, m.group(0)[:-1].strip()))
            if rel.startswith("translate" + os.sep):
                for m in WA_ENABLED.finditer(text):
                    bad.append("%s calls triton_wa_enabled" % rel)
        if rel.startswith("workaround" + os.sep) and \
                os.path.basename(path) != "tritonWaRegistry.c":
            for line in text.splitlines():
                if CFG_READ.search(line):
                    bad.append("%s reads the host's config: %s" % (rel, line.strip()))
        for name in INCLUDE.findall(text):
            if FORBIDDEN.match(name) or name in winsys:
                bad.append("%s includes %s" % (os.path.relpath(path, root), name))
                continue
            for d in dirs:
                p = os.path.join(d, name)
                if os.path.exists(p):
                    todo.append(p)
                    break
    for line in sorted(bad):
        print("triton-layers: " + line)
    print("triton-layers: %d files of the translation and workaround code, %d outside "
          "their layers" % (len(seen), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
