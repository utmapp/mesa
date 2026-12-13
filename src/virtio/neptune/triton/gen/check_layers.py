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
"""

import os
import re
import sys

FORBIDDEN = re.compile(r"^(npt_.*\.h|neptune-protocol/.*|virtio/.*|wddm\.h|"
                       r"vulkan/util/vk_internal_d3dddi_ext\.h|"
                       r"tritonKm\.h|tritonDevice(12)?\.h|tritonNeptuneKm\.h|"
                       r"tritonSharedBridge\.h|d3dkmthk\.h)$")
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
