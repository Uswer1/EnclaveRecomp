"""xtx.py -- Enclave surface descriptions (*.xtx) and sky textures.

Despite the ".xtx" (texture) extension these files are NOT binary: they are
plain-text "XR_PARSE" documents that describe a surface/sky and reference the
actual texture by name (the texture itself lives in CompiledTextures.xtc or in
Sbz1\\surfaces\\CompiledSurfaces.xsu).

Grammar (verified on all 31 files):

    {
        "XR_PARSE"  "0"
        "classname" "surfaces"
        "ogr_name"  "Sky_Default"

        {
            "classname" "surface"
            "name"      "sky_default_clear"
            "flags"     "nocull"
            {
                "classname" "tlayer"
                "flags"     "nozwrite"
                "color"     "0xff000000"
                "texture"   "Z_BLACK"
                ...
            }
            ...
        }
    }

i.e. nested blocks of `"key" "value"` pairs (always quoted, tab-indented).
Every .xtx in this install describes one or more surfaces made of texture
layers; the port only needs (surface name, layer texture names, flags, colors).

This module parses the token tree, extracts surfaces/layers/texture names,
and re-emits them as a summary.  It also accepts the sibling text format used
by Sbz1\\skies\\*.xrg (see xrg.py).

Usage:
    python xtx.py FILE.xtx [...] [--tree] [--json]
"""

import argparse
import json
import sys

import xrg


class Block(object):
    __slots__ = ('pairs', 'children', 'offset')

    def __init__(self):
        self.pairs = {}
        self.children = []
        self.offset = 0

    def to_dict(self):
        return {'pairs': self.pairs,
                'children': [c.to_dict() for c in self.children]}


def tokenize(text):
    toks = []
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        if c in ' \t\r\n':
            i += 1
            continue
        if c == '{' or c == '}':
            toks.append(c)
            i += 1
            continue
        if c == '"':
            j = i + 1
            buf = []
            while j < n and text[j] != '"':
                buf.append(text[j])
                j += 1
            toks.append(''.join(buf))
            i = j + 1
            continue
        # bare token (does not normally occur)
        j = i
        buf = []
        while j < n and text[j] not in ' \t\r\n"{}':
            buf.append(text[j])
            j += 1
        toks.append(''.join(buf))
        i = j
    return toks


def parse_text(blob):
    text = blob.decode('latin1')
    toks = tokenize(text)
    root = Block()
    stack = [root]
    warnings = []
    i = 0
    while i < len(toks):
        t = toks[i]
        if t == '{':
            b = Block()
            stack[-1].children.append(b)
            stack.append(b)
            i += 1
        elif t == '}':
            if len(stack) > 1:
                stack.pop()
            else:
                warnings.append('unbalanced "}"')
            i += 1
        else:
            if i + 1 < len(toks) and toks[i + 1] not in '{}':
                stack[-1].pairs[t] = toks[i + 1]
                i += 2
            else:
                stack[-1].pairs[t] = None
                i += 1
    return root, warnings


def parse(path):
    with open(path, 'rb') as f:
        blob = f.read()
    info = {'path': path, 'size': len(blob), 'warnings': []}
    if not xrg.looks_text(blob):
        info['mode'] = 'not-text'
        info['hex_head'] = blob[:64].hex()
        info['warnings'].append('file is not a text XR_PARSE document')
        return info
    root, warns = parse_text(blob)
    info['warnings'].extend(warns)
    info['mode'] = 'text'
    doc = root
    if not root.pairs and root.children:
        doc = root.children[0]          # the document is one top-level block
    info['root'] = {'pairs': doc.pairs,
                    'children': [c.to_dict() for c in doc.children]}

    # "surface" blocks can be direct children of the document block
    surfaces = []

    def split_tex(v):
        return [t for t in (v or '').split(';') if t]

    def collect(block):
        for ch in block.children:
            if ch.pairs.get('classname') == 'surface':
                layers = []
                for lay in ch.children:
                    layers.append({
                        'classname': lay.pairs.get('classname'),
                        'textures': split_tex(lay.pairs.get('texture')),
                        'flags': lay.pairs.get('flags'),
                        'color': lay.pairs.get('color'),
                        'alpha': lay.pairs.get('alpha'),
                        'mode': lay.pairs.get('mode'),
                    })
                surfaces.append({
                    'name': ch.pairs.get('name'),
                    'flags': ch.pairs.get('flags'),
                    'layers': layers,
                    'pairs': ch.pairs,
                })
            collect(ch)

    collect(root.children[0] if (not root.pairs and root.children) else root)
    info['ogr_name'] = doc.pairs.get('ogr_name')
    info['xr_parse'] = doc.pairs.get('XR_PARSE')
    info['classname'] = doc.pairs.get('classname')
    info['surfaces'] = surfaces
    info['textures'] = sorted({t for s in surfaces for l in s['layers']
                               for t in l['textures']})
    return info


def summary_lines(info):
    L = ['%-32s %6d bytes  XR_PARSE=%s  group=%r  surfaces=%d' %
         (info['path'].split('\\')[-1], info['size'], info.get('xr_parse'),
          info.get('ogr_name'), len(info.get('surfaces', [])))]
    for s in info.get('surfaces', [])[:8]:
        L.append('    surface %-28s flags=%-14s layers=%d  textures=%s' %
                 (s['name'], s['flags'], len(s['layers']),
                  ', '.join(';'.join(l['textures']) for l in s['layers']
                            if l['textures'])))
    if len(info.get('surfaces', [])) > 8:
        L.append('    ... %d more surfaces' % (len(info['surfaces']) - 8))
    L.append('    textures referenced: %d  %s' %
             (len(info.get('textures', [])),
              ', '.join(info.get('textures', [])[:10])))
    for w in info.get('warnings', [])[:4]:
        L.append('    WARN: %s' % w)
    return L


def main(argv=None):
    ap = argparse.ArgumentParser(description='Parse Enclave .xtx surface documents')
    ap.add_argument('files', nargs='+')
    ap.add_argument('--tree', action='store_true')
    ap.add_argument('--json', action='store_true')
    a = ap.parse_args(argv)
    for path in a.files:
        info = parse(path)
        if a.json:
            print(json.dumps(info, indent=1))
            continue
        for line in summary_lines(info):
            print(line)
        if a.tree and info.get('root'):
            def show(b, depth=1):
                for k, v in b['pairs'].items():
                    print('      %s%r = %r' % ('  ' * depth, k, v))
                for ch in b['children']:
                    print('      %s{' % ('  ' * depth))
                    show(ch, depth + 1)
                    print('      %s}' % ('  ' * depth))
            show(info['root'])
        print()
    return 0


if __name__ == '__main__':
    sys.exit(main())

