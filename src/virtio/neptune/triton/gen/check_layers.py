#!/usr/bin/env python3
# Copyright 2026 Turing Software LLC
# SPDX-License-Identifier: MIT
"""check_layers.py <triton source dir> [generated source ...]

Check the translation and workaround layers, including generated sources.
Follow local includes and report dependencies on winsys, kernel or Neptune
headers. Check identifiers outside comments and strings for direct access
to client objects, host capabilities and backend IDs.

Both layers receive capabilities, configuration and device callbacks
from the winsys. Only the workaround registry can read the flags directly.
The translation layer receives the selected workarounds from its caller.
"""

import os
import re
import sys

FORBIDDEN = re.compile(r"^(npt_.*\.h|neptune-protocol/.*|virtio/.*|wddm\.h|"
                       r"vulkan/util/vk_internal_d3dddi_ext\.h|"
                       r"triton_km\.h|triton_device(12)?\.h|triton_neptune(_km)?\.h|"
                       r"triton_shared_bridge\.h|d3dkmthk\.h)$")
HOST_QUERY = re.compile(r"\btriton_npt_(workaround_flags|capset_flags)\s*\(")
CFG_READ = re.compile(r"\b(?:cfg|Wa|wa)\s*(?:->|\.)\s*(?:flags|capset)\b")
WA_ENABLED = re.compile(r"\btriton_wa_enabled\s*\(")
NEPTUNE = re.compile(r"\b(npt_\w+|NPT_\w+|TRITON_HOSTCAP_\w+|TRITON_D3DCAPS_\w+|"
                     r"TRITON_BACKEND_\w+|triton_npt_\w+)")


def code_of(text):
    """Blank comments and string literals while preserving line numbers."""
    text = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), text,
                  flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return re.sub(r'"(?:[^"\\\n]|\\.)*"', '""', text)
INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.M)


def main():
    root, generated = sys.argv[1], [os.path.abspath(p) for p in sys.argv[2:]]
    dirs = [os.path.join(root, d) for d in ("include", "translate", "workaround")]
    winsys = set(os.listdir(os.path.join(root, "winsys")))
    todo = [os.path.join(d, f) for d in dirs[1:] for f in sorted(os.listdir(d))
            if f.endswith((".c", ".cpp", ".h"))]
    # Include generated sources and search their directories for generated
    # headers.
    for d in sorted({os.path.dirname(p) for p in generated}):
        dirs.append(d)
    todo += generated

    def layer_of(path):
        name = os.path.basename(path)
        if path in generated:
            return "translate" if "_translate" in name else \
                   "workaround" if "_workaround" in name else "generated"
        return os.path.relpath(path, root).split(os.sep)[0]
    seen, bad = set(), []
    while todo:
        path = todo.pop()
        if path in seen:
            continue
        seen.add(path)
        with open(path, encoding="utf-8-sig") as f:
            text = f.read()
        rel = os.path.basename(path) if path in generated else os.path.relpath(path, root)
        layer = layer_of(path)
        for n, line in enumerate(code_of(text).splitlines(), 1):
            for m in NEPTUNE.finditer(line):
                bad.append("%s:%d names Neptune: %s" % (rel, n, m.group(1)))
        if not path.endswith(".h"):
            for m in HOST_QUERY.finditer(text):
                bad.append("%s calls %s" % (rel, m.group(0)[:-1].strip()))
            if layer == "translate":
                for m in WA_ENABLED.finditer(text):
                    bad.append("%s calls triton_wa_enabled" % rel)
        if layer == "workaround" and \
                os.path.basename(path) != "triton_wa_registry.c":
            for line in text.splitlines():
                if CFG_READ.search(line):
                    bad.append("%s reads the host's config: %s" % (rel, line.strip()))
        for name in INCLUDE.findall(text):
            if FORBIDDEN.match(name) or name in winsys:
                bad.append("%s includes %s" % (rel, name))
                continue
            for d in dirs:
                p = os.path.join(d, name)
                if os.path.exists(p):
                    todo.append(p)
                    break
    for line in sorted(bad):
        print("triton-layers: " + line)
    print("triton-layers: checked %d files, found %d layer "
          "violations" % (len(seen), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
