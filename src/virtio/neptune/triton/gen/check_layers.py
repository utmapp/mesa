#!/usr/bin/env python3
# Copyright 2026 Turing Software LLC
# SPDX-License-Identifier: MIT
"""check_layers.py <triton source dir> [generated source ...]

Follows the #include lines of every source and header in translate/ and
workaround/, and of the generated sources of the two layers given after
the source dir, through the directories those layers are built with
(include/, translate/, workaround/ and the generated sources' own) and
fails when one names a header of the kernel side (winsys/, the
kernel-call library, d3dkmthk.h) or of the Neptune client (npt_*.h,
neptune-protocol/, the winsys's tritonNeptune*.h).  The compiler enforces
the same through the include path; this says which line it was.

It also fails when one of them asks the Neptune client what the host is
(triton_npt_workaround_flags, triton_npt_capset_flags): that code is given
a struct triton_wa_config, and a workaround is decided by
triton_wa_enabled() alone.  So it fails when a workaround source reads the
config's flags itself outside the registry (tritonWaRegistry.c), and when
a translation source calls triton_wa_enabled(): the translation is not
linked against the workaround library's decisions, its caller passes them
in.

And it fails when the code of one of them (comments and strings left out)
names Neptune: npt_* or NPT_*, a capset bit (TRITON_HOSTCAP_*), the host's
caps list (TRITON_D3DCAPS_*), its back-end numbering (TRITON_BACKEND_*) or
the client's glue (triton_npt_*).  The two layers are the generic part of
the driver, which any D3D11/D3D12 implementation underneath can use,
Neptune or not: what a winsys knows of its back end reaches them through
the caps snapshots, the workaround flags and the callbacks of the device
cores alone.
"""

import os
import re
import sys

FORBIDDEN = re.compile(r"^(npt_.*\.h|neptune-protocol/.*|virtio/.*|wddm\.h|"
                       r"vulkan/util/vk_internal_d3dddi_ext\.h|"
                       r"tritonKm\.h|tritonDevice(12)?\.h|tritonNeptune(Km)?\.h|"
                       r"tritonSharedBridge\.h|d3dkmthk\.h)$")
HOST_QUERY = re.compile(r"\btriton_npt_(workaround_flags|capset_flags)\s*\(")
CFG_READ = re.compile(r"\b(?:cfg|Wa|pWa->cfg|wa\.cfg)\s*(?:->|\.)\s*(?:flags|capset)\b")
WA_ENABLED = re.compile(r"\btriton_wa_enabled\s*\(")
NEPTUNE = re.compile(r"\b(npt_\w+|NPT_\w+|TRITON_HOSTCAP_\w+|TRITON_D3DCAPS_\w+|"
                     r"TRITON_BACKEND_\w+|triton_npt_\w+)")


def code_of(text):
    """The text with its comments and string literals blanked, lines kept."""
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
    # The generated sources of the two layers, and their directory for the
    # headers they include (generated alongside them).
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
                os.path.basename(path) != "tritonWaRegistry.c":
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
    print("triton-layers: %d files of the translation and workaround code, %d outside "
          "their layers" % (len(seen), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
