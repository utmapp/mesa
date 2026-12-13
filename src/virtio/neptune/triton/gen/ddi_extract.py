#!/usr/bin/env python3
# Copyright 2026 Turing Software LLC
# SPDX-License-Identifier: MIT
"""Describe the D3D DDI and the D3D API in a JSON file, from the headers.

The driver's entry points are slots of tables the DDI headers declare, their
arguments are DDI structures and enumerations, and what they call takes the
API's.  The generator of the translation layer needs all of those: which
slots a table has at the interface versions the driver offers, the prototype
of each, and the members of every enumeration and structure it converts.

The headers cannot be read as text for that.  Tables are declared several
times over under #if (D3DWDDM2_0DDI_DEVICEFUNCS three times), so this reads
them after the preprocessor has, with the defines the driver is built with:

    ddi_extract.py --out ddi.json -- <compiler> <flags to preprocess to stdout>

The compiler is given a translation unit which includes what tritonCore.h,
tritonDevice.h, tritonCore12.h and tritonDevice12.h include, followed by one
line per constant macro of the DDI and API headers, so the preprocessor
evaluates those as well.

    ddi_extract.py --check ddi.json -- <compiler> ...

extracts the same way and fails if the result is not the file's, which is
how a build notices that the kit changed under a checked-in description.

Schema:
  wdk      version of the kit, from its headers
  pfn      {name: {ret, cc, params: [type, ...]}}       entry point types
  tables   {struct: [[slot, pfn], ...]}                 in slot order
  enums    {name: [[member, value], ...]}
  structs  {name: [[field, type, array_len], ...]}      an unnamed struct
           or union member is [field or "", {kind, fields}, array_len]
  consts   {name: value}
A table slot which is declared in place, as the DXGI tables' are, has its
type under the name "<table>.<slot>"; one the DDI declares as a bare pointer
to keep the layout (pfnUnused) has null for its type.
"""

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile

# What the driver includes (tritonCore*.h, tritonDevice*.h), in its order.
TRANSLATION_UNIT = '''\
#define COBJMACROS
#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>
#define __D3D10EFFECT_H__
#include <d3d10umddi.h>
#include <d3d11_3.h>
#include <d3d11_4.h>
#include <dxgiddi.h>
#include <d3d12.h>
#include <d3d12umddi.h>
'''

# The headers whose constant macros are evaluated.
CONST_HEADERS = ('d3d10umddi.h', 'd3d12umddi.h', 'd3dumddi.h', 'dxgiddi.h',
                 'd3d11.h', 'd3d12.h', 'd3dukmdt.h')

# Types the description keeps: the DDI's and the API's.
KEEP = re.compile(r'^(D3D|DXGI|PFND)')

CONST_MARK = '__triton_ddi_const__'

SAL = re.compile(r'\b_[A-Z][A-Za-z0-9]*_(?:opt_|z_|bytecount_|reads_|writes_|'
                 r'out_|in_)*[a-z_]*(\s*\([^()]*(\([^()]*\)[^()]*)*\))?')


def split_top(s, sep):
    """Split on a separator which is not inside parentheses or braces."""
    out, depth, cur = [], 0, ''
    for ch in s:
        if ch in '({[':
            depth += 1
        elif ch in ')}]':
            depth -= 1
        if ch == sep and depth == 0:
            out.append(cur)
            cur = ''
        else:
            cur += ch
    if cur.strip():
        out.append(cur)
    return out


def matching(s, i, open_ch, close_ch):
    depth = 0
    for j in range(i, len(s)):
        if s[j] == open_ch:
            depth += 1
        elif s[j] == close_ch:
            depth -= 1
            if depth == 0:
                return j
    raise ValueError('unbalanced %s at %d' % (open_ch, i))


def norm_type(s):
    """A type as one canonical string: 'const T *', 'T **', 'UINT'."""
    s = SAL.sub(' ', s)
    s = re.sub(r'\bCONST\b', 'const', s)
    stars = s.count('*')
    s = re.sub(r'\s+', ' ', s.replace('*', ' ')).strip()
    return s + (' ' + '*' * stars if stars else '')


def param_type(p):
    """The type of one parameter declaration, with or without a name."""
    p = SAL.sub(' ', p).strip()
    array = ''
    m = re.search(r'\[[^\]]*\]\s*$', p)
    if m:
        array = ' *'
        p = p[:m.start()].strip()
    words = re.findall(r'[A-Za-z_]\w*|\*', p)
    quals = {'const', 'CONST', 'struct', 'enum', 'union', 'unsigned',
             'signed', 'volatile', 'long', 'short', 'int', 'char'}
    idents = [w for w in words if w != '*' and w not in quals]
    # "T name", "T *name": the last identifier is the name when a type
    # identifier comes before it.
    if len(idents) >= 2 and not p.endswith('*'):
        p = p[:p.rindex(idents[-1])]
    elif len(idents) == 1 and len(words) > 1 and not p.endswith('*') and \
            words[-1] == idents[0] and any(w in quals - {'const', 'CONST'}
                                           for w in words[:-1]):
        p = p[:p.rindex(idents[0])]
    return norm_type(p + array)


def parse_params(s):
    params = [p.strip() for p in split_top(s, ',')]
    if len(params) == 1 and params[0] in ('VOID', 'void', ''):
        return []
    return [param_type(p) for p in params]


def parse_pfns(text):
    pfns = {}
    for m in re.finditer(r'typedef\s+([^;{}()]*?)\(\s*([A-Za-z_ ]*?)\*\s*'
                         r'(PFN\w+)\s*\)\s*\(', text):
        start = m.end() - 1
        end = matching(text, start, '(', ')')
        pfns[m.group(3)] = {
            'ret': norm_type(m.group(1)),
            'cc': m.group(2).strip(),
            'params': parse_params(text[start + 1:end]),
        }
    return pfns


def parse_fields(body, table, pfns):
    """The members of a struct or union body.  `table` collects the slots
    of a function table; a slot declared in place gets a type in `pfns`."""
    fields = []
    i = 0
    while i < len(body):
        m = re.compile(r'\s*(struct|union)\s*(\w*)\s*\{').match(body, i)
        if m:
            end = matching(body, m.end() - 1, '{', '}')
            inner = parse_fields(body[m.end():end], None, pfns)
            semi = body.index(';', end)
            decl = body[end + 1:semi].strip()
            alen = None
            am = re.search(r'\[([^\]]*)\]', decl)
            if am:
                alen = am.group(1).strip()
                decl = decl[:am.start()].strip()
            fields.append([decl, {'kind': m.group(1), 'fields': inner}, alen])
            i = semi + 1
            continue
        semi = body.find(';', i)
        if semi < 0:
            break
        decl = body[i:semi].strip()
        i = semi + 1
        if not decl:
            continue
        fm = re.match(r'(.*?)\(\s*([A-Za-z_ ]*?)\*\s*(\w+)\s*\)\s*\((.*)\)$',
                      decl, re.S)
        if fm:
            if table is not None:
                name = '%s.%s' % (table[0], fm.group(3))
                pfns[name] = {'ret': norm_type(fm.group(1)),
                              'cc': fm.group(2).strip(),
                              'params': parse_params(fm.group(4))}
                table[1].append([fm.group(3), name])
            fields.append([fm.group(3), 'function *', None])
            continue
        # T a, *b, c[2]; declares a field of T per declarator.
        parts = split_top(decl, ',')
        base = ''
        if len(parts) > 1:
            dm = re.match(r'(.*?)(\**\s*\w+\s*(?:\[[^\]]*\]\s*)*(?::\s*\d+\s*)?)$',
                          parts[0].strip(), re.S)
            base, parts[0] = dm.group(1), dm.group(2)
        for decl in parts:
            decl = (base + ' ' + decl.strip()).strip()
            bits = None
            bm = re.search(r':\s*(\d+)\s*$', decl)
            if bm:
                bits = int(bm.group(1))
                decl = decl[:bm.start()].strip()
            alen = None
            am = re.search(r'((?:\[[^\]]*\])+)\s*$', decl)
            if am:
                alen = '*'.join(x.strip() for x in
                                re.findall(r'\[([^\]]*)\]', am.group(1)))
                decl = decl[:am.start()].strip()
            nm = re.search(r'(\w+)$', decl)
            if not nm:
                continue
            name = nm.group(1)
            typ = norm_type(decl[:nm.start()])
            if bits is not None:
                typ = '%s:%d' % (typ, bits)
            if table is not None and re.match(r'PFN\w+$', typ):
                table[1].append([name, typ])
            elif table is not None and name.startswith('pfn') and typ == 'void *':
                # A slot the DDI keeps for layout and gives no type.
                table[1].append([name, None])
            fields.append([name, typ, alen])
    return fields


def parse_structs(text, pfns):
    structs, tables = {}, {}
    for m in re.finditer(r'typedef\s+struct\s+(\w*)\s*\{', text):
        try:
            end = matching(text, m.end() - 1, '{', '}')
        except ValueError:
            continue
        tail = re.compile(r'\s*([^;{}]*);').match(text, end + 1)
        if not tail:
            continue
        names = [n.strip() for n in tail.group(1).split(',')]
        name = next((n for n in names if re.match(r'\w+$', n)), m.group(1))
        if not name or not KEEP.match(name) or name in structs:
            continue
        table = (name, [])
        fields = parse_fields(text[m.end():end], table, pfns)
        structs[name] = fields
        if table[1] and len(table[1]) == len(fields):
            tables[name] = table[1]
    return structs, tables


def eval_int(expr, known):
    """A constant integer expression of C, or None."""
    e = expr.strip()
    if not e:
        return None
    e = re.sub(r'\(\s*(?:const\s+)?(?:unsigned\s+|signed\s+)?[A-Za-z_]\w*'
               r'(?:\s+[A-Za-z_]\w*)?\s*\)\s*(?=[\w(~\-+])',
               lambda m: m.group(0) if re.match(
                   r'\(\s*\w+\s*\)$', m.group(0)) and
               m.group(0).strip('() ') in known else '', e)
    e = re.sub(r'\b(0[xX][0-9a-fA-F]+|\d+)[uUlL]*\b', r'\1', e)
    e = re.sub(r'\b0+(\d)', r'\1', e) if not re.search(r'0[xX]', e) else e

    def sub(m):
        w = m.group(0)
        if w in known:
            return str(known[w])
        return w
    e = re.sub(r'\b[A-Za-z_]\w*\b', sub, e)
    if not re.match(r'^[\s0-9a-fA-FxX()+\-*/%|&^~<>]*$', e) or \
            re.search(r'[A-Za-z_]\w*', re.sub(r'0[xX][0-9a-fA-F]+', '', e)):
        return None
    try:
        v = eval(e.replace('/', '//'), {'__builtins__': {}}, {})
    except Exception:
        return None
    return v if isinstance(v, int) else None


def parse_enums(text):
    enums, values = {}, {}
    for m in re.finditer(r'\benum\s+(\w*)\s*\{([^{}]*)\}\s*(\w*)', text):
        name = m.group(3) or m.group(1)
        members, last = [], -1
        for item in split_top(m.group(2), ','):
            item = item.strip()
            if not item:
                continue
            if '=' in item:
                mem, expr = item.split('=', 1)
                v = eval_int(expr, values)
                if v is None:
                    members = None
                    break
            else:
                mem, v = item, last + 1
            mem = mem.strip()
            values[mem] = v
            last = v
            members.append([mem, v])
        if members and name and KEEP.match(name) and name not in enums:
            enums[name] = members
    return enums, values


def const_names(include_dirs):
    """The object-like macros of the DDI and API headers."""
    names = []
    for d in include_dirs:
        for h in CONST_HEADERS:
            path = os.path.join(d, h)
            if not os.path.exists(path):
                continue
            for m in re.finditer(r'^[ \t]*#[ \t]*define[ \t]+((?:D3D|DXGI)\w+)'
                                 r'[ \t]+\S',
                                 open(path, encoding='latin-1').read(), re.M):
                if m.group(1) not in names:
                    names.append(m.group(1))
    return names


def parse_consts(text, enum_values):
    consts = {}
    for m in re.finditer(r'%s\s+"(\w+)"\s*=(.*?);;' % CONST_MARK, text, re.S):
        name, expr = m.group(1), m.group(2).strip()
        if expr == name:
            continue
        v = eval_int(expr, {**enum_values, **consts})
        if v is not None:
            consts[name] = v
    return consts


def preprocess(command, include_dirs):
    tu = TRANSLATION_UNIT
    for name in const_names(include_dirs):
        tu += '%s "%s" = %s ;;\n' % (CONST_MARK, name, name)
    with tempfile.TemporaryDirectory() as tmp:
        src = os.path.join(tmp, 'triton_ddi_tu.c')
        open(src, 'w').write(tu)
        r = subprocess.run(command + [src], stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE)
    if r.returncode:
        sys.stderr.write(r.stderr.decode('latin-1')[-4000:])
        raise SystemExit('ddi_extract: the preprocessor failed')
    return r.stdout.decode('latin-1')


def header_dirs(text, command):
    """Where the kit's headers are: from the preprocessor's line markers,
    else from the command's include directories and INCLUDE."""
    dirs = []
    for m in re.finditer(r'^#(?:line)?\s*\d+\s+"([^"]*d3d10umddi\.h)"', text,
                         re.M | re.I):
        d = os.path.dirname(m.group(1).replace('\\\\', '\\'))
        if d not in dirs:
            dirs.append(d)
    for a in command:
        if a[:2] in ('-I', '/I') and len(a) > 2:
            dirs.append(a[2:])
    dirs += [d for d in os.environ.get('INCLUDE', '').split(os.pathsep) if d]
    return dirs


def included(text):
    """The files the preprocessor read, from its line markers."""
    files = []
    for m in re.finditer(r'^#(?:line)?\s*\d+\s+"([^"]+)"', text, re.M):
        f = m.group(1).replace('\\\\', '\\')
        if f not in files and os.path.isfile(f):
            files.append(f)
    return files


def write_depfile(path, target, files):
    """A Makefile-style depfile, so that the build checks again when a
    header changes (a kit update)."""
    def esc(f):
        return (f.replace('\\', '/').replace('$', '$$').replace('#', '\\#')
                .replace(' ', '\\ '))
    open(path, 'w').write('%s: %s\n' % (esc(target), ' \\\n '.join(esc(f) for f in files)))


def extract(command, headers=None):
    # Once to learn where the headers are, once with their constants asked.
    first = preprocess(command, [])
    dirs = header_dirs(first, command)
    text = preprocess(command, dirs)
    if headers is not None:
        headers += included(text)

    wdk = ''
    for d in dirs:
        m = re.search(r'(10\.0\.\d+)\.\d+', d)
        if m and os.path.exists(os.path.join(d, 'd3d10umddi.h')):
            wdk = m.group(1)
            break

    text = re.sub(r'^#.*$', '', text, flags=re.M)
    text = re.sub(r'__declspec\s*\([^()]*(\([^()]*\))?[^()]*\)', ' ', text)
    text = re.sub(r'\b__pragma\s*\([^()]*(\([^()]*\))?[^()]*\)', ' ', text)

    pfns = parse_pfns(text)
    structs, tables = parse_structs(text, pfns)
    enums, enum_values = parse_enums(text)
    consts = parse_consts(text, enum_values)

    # An array length is a number where it can be worked out; either way it
    # must not depend on how a preprocessor spaces its output.
    known = {**enum_values, **consts}

    def lengths(fields):
        for f in fields:
            if isinstance(f[1], dict):
                lengths(f[1]['fields'])
            if f[2] is not None:
                v = eval_int(f[2], known)
                f[2] = v if v is not None else re.sub(r'\s+', '', f[2])
    for fields in structs.values():
        lengths(fields)

    used = {p for slots in tables.values() for _, p in slots if p}
    return {
        'wdk': wdk,
        'pfn': {k: pfns[k] for k in sorted(pfns)
                if k in used or KEEP.match(k)},
        'tables': {k: tables[k] for k in sorted(tables)},
        'enums': {k: enums[k] for k in sorted(enums)},
        'structs': {k: structs[k] for k in sorted(structs)
                    if k not in tables},
        'consts': {k: consts[k] for k in sorted(consts)},
    }


def dump(desc):
    """One line per type, so a change of the kit reads as a diff."""
    out = ['{', ' "wdk": %s,' % json.dumps(desc['wdk'])]
    sections = [k for k in desc if k != 'wdk']
    for k in sections:
        out.append(' %s: {' % json.dumps(k))
        items = list(desc[k].items())
        for i, (name, value) in enumerate(items):
            out.append('  %s: %s%s' % (json.dumps(name), json.dumps(value),
                                       ',' if i + 1 < len(items) else ''))
        out.append(' }%s' % (',' if k != sections[-1] else ''))
    out.append('}')
    return '\n'.join(out) + '\n'


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--out', help='write the description here')
    ap.add_argument('--check', help='fail unless the description is this file')
    ap.add_argument('--stamp', help='with --check: touch this file on success')
    ap.add_argument('--depfile', help='with --stamp: name the headers read here')
    ap.add_argument('command', nargs=argparse.REMAINDER,
                    help='-- <compiler and flags to preprocess to stdout>')
    args = ap.parse_args()
    command = args.command[1:] if args.command[:1] == ['--'] else args.command
    if not command or not (args.out or args.check):
        ap.error('need --out or --check, and a preprocessor command')

    headers = []
    text = dump(extract(command, headers))
    if args.out:
        open(args.out, 'w', newline='\n').write(text)
    if args.check:
        have = open(args.check, newline='').read().replace('\r\n', '\n')
        if have != text:
            a, b = have.split('\n'), text.split('\n')
            for i, (x, y) in enumerate(zip(a, b)):
                if x != y:
                    sys.stderr.write('ddi_extract: %s:%d differs from the '
                                     'headers:\n  file:    %s\n  headers: %s\n'
                                     % (args.check, i + 1, x, y))
                    break
            raise SystemExit('ddi_extract: %s is not what the kit\'s headers '
                             'give; regenerate it with --out' % args.check)
        if args.stamp:
            open(args.stamp, 'w').write('ok\n')
            if args.depfile:
                write_depfile(args.depfile, args.stamp, headers)


if __name__ == '__main__':
    main()
