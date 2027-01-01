# Copyright 2026 Turing Software LLC
# SPDX-License-Identifier: MIT
"""Read Direct3D API and DDI declarations from the SDK headers with clang.

read(clang, target, depfile) uses the driver's compiler flags and returns

  pfn      {name: {ret, params: [type, ...]}}       entry point types
  tables   {struct: [[slot, pfn], ...]}             function tables in slot order
  enums    {name: [[member, value], ...]}
  structs  {name: [[field, type, array_len], ...]}

An anonymous struct or union member is ["", {kind, fields}, None].
Inline function types use the key "<table>.<slot>". Untyped pointers
such as pfnUnused have type None.
"""

import json
import os
import re
import subprocess
import sys

# The headers the driver includes.
SOURCE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "ddi_headers.c")

SPACE = re.compile(r"\s*")
FUNCTION = re.compile(r"^(.+?)\s*\(\*\)\((.*)\)$")


def declarations(clang, target, depfile):
    """Return top-level D3D and DXGI declarations from the clang AST.
    Write header dependencies for target to depfile."""
    deps = ["-dependency-file", depfile, "-MT", target, "-sys-header-deps"] if depfile else []
    for names in ("D3D", "DXGI"):
        cmd = list(clang) + ["-w", "-fsyntax-only"]
        for arg in ["-ast-dump=json", "-ast-dump-filter=" + names] + deps:
            cmd += ["-Xclang", arg]
        r = subprocess.run(cmd + ["--", SOURCE], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if r.returncode:
            sys.exit("ddi_headers: %s\n%s" % (cmd[0], r.stderr.decode(errors="replace")[-4000:]))
        text, pos, decoder = r.stdout.decode().strip(), 0, json.JSONDecoder()
        while pos < len(text):
            decl, pos = decoder.raw_decode(text, pos)
            pos = SPACE.match(text, pos).end()
            yield decl


def split_params(text):
    params, depth, start = [], 0, 0
    for i, c in enumerate(text + ","):
        depth += (c == "(") - (c == ")")
        if c == "," and depth == 0:
            params.append(text[start:i].strip())
            start = i + 1
    return [] if params in ([""], ["void"]) else params


def function_type(desugared):
    m = FUNCTION.match(re.sub(r"\s*__attribute__\(\(\w+\)\)", "", desugared))
    return {"ret": m.group(1), "params": split_params(m.group(2))} if m else None


def fields_of(record):
    fields, unnamed = [], None
    for d in record.get("inner", []):
        if d["kind"] == "RecordDecl":
            unnamed = d
        if d["kind"] != "FieldDecl":
            continue
        typ = d["type"]["qualType"]
        array = re.search(r"((?:\[\d+\])+)$", typ)
        length = "*".join(re.findall(r"\d+", array.group(1))) if array else None
        if "(unnamed" in typ or "(anonymous" in typ:
            what = {"kind": unnamed["tagUsed"], "fields": fields_of(unnamed)}
        else:
            what = typ[:array.start()].strip() if array else typ
            if d.get("isBitfield"):
                what += ":" + d["inner"][0]["value"]
        fields.append([d.get("name", ""), what, int(length) if length and "*" not in length
                       else length])
    return fields


def constant_of(decl):
    """Return the explicit value of an enum member."""
    for d in decl.get("inner", []):
        if "value" in d:
            return int(d["value"])
        value = constant_of(d)
        if value is not None:
            return value
    return None


def read(clang, target=None, depfile=None):
    pfns, tables, enums, structs = {}, {}, {}, {}
    for d in declarations(clang, target, depfile):
        name = d.get("name")
        if d["kind"] == "EnumDecl" and d.get("inner"):
            members, last = [], -1
            for m in d["inner"]:
                if m["kind"] != "EnumConstantDecl":
                    continue
                value = constant_of(m)
                last = last + 1 if value is None else value
                members.append([m["name"], last])
            enums[name] = members
        elif d["kind"] == "RecordDecl" and d.get("completeDefinition"):
            structs[name] = fields_of(d)
            slots = []
            for f in d.get("inner", []):
                if f["kind"] != "FieldDecl":
                    continue
                typ = f["type"]["qualType"]
                func = function_type(f["type"].get("desugaredQualType", typ))
                if func:
                    pfn = typ if typ.startswith("PFN") else "%s.%s" % (name, f["name"])
                    pfns[pfn] = func
                    slots.append([f["name"], pfn])
                elif typ == "void *" and f.get("name", "").startswith("pfn"):
                    slots.append([f["name"], None])
            if slots and len(slots) == len(structs[name]):
                tables[name] = slots
    return {"pfn": pfns, "tables": tables, "enums": enums, "structs": structs}
