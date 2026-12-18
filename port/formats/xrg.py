"""xrg.py -- Enclave registry / configuration files (*.xrg).

Two encodings exist in the install:

1. TEXT (the overwhelming majority, e.g. Sbz1\\registry\\*.xrg, Sbz1\\skies\\*.xrg,
   Sbz1\\Anim\\Anim_*.xrg).  A tiny command language:

       *command arg1 "quoted arg" 1, 2, 3
       *block
       {
           *key value
           *nested
           {
               *duration 20
               *surface "sky_default_clear"
           }
       }

   - a line starting with '*' is a statement; the first whitespace-separated
     token is the command name, the rest are its arguments
   - '\r\n' or '\n' line endings; leading tabs indent
   - '{' opens a child block attached to the previous statement, '}' closes it
   - '"' quotes an argument that contains spaces
   - a statement may own several values on one line
   Values are kept as raw strings plus a parsed int/float when possible.

2. BINARY: a file whose first bytes are not text.  The ones found in this
   install are MOS DATAFILE2.0 containers (see mosdf.py); anything else is
   reported as opaque hex.

Usage:
    python xrg.py FILE.xrg [...] [--tree] [--json]
"""

import argparse
import json
import struct
import sys

import mosdf

PREFIX = '*'


class Statement(object):
    __slots__ = ('name', 'args', 'children', 'line')

    def __init__(self, name, args, line):
        self.name = name
        self.args = args
        self.children = []
        self.line = line

    def to_dict(self):
        d = {'cmd': self.name, 'args': self.args, 'line': self.line}
        if self.children:
            d['children'] = [c.to_dict() for c in self.children]
        return d

    def __repr__(self):
        return '<%s %s>' % (self.name, self.args)


XOR_KEY = 0x2A          # Sbz1\Save\*\gamestate.xrg are XOR-obfuscated text


def looks_text(blob):
    if not blob:
        return False
    if blob[:16] == mosdf.MAGIC:
        return False
    if blob[:2] in (b'\xff\xfe', b'\xfe\xff'):
        return True                       # UTF-16 with a BOM
    sample = blob[:4096]
    printable = sum(1 for b in sample if 9 <= b <= 13 or 32 <= b < 127)
    if printable / float(len(sample)) > 0.95:
        return True
    # obfuscated savegame files: XOR 0x2A turns them into the same grammar
    x = bytes(b ^ XOR_KEY for b in sample)
    printable = sum(1 for b in x if 9 <= b <= 13 or 32 <= b < 127)
    return printable / float(len(x)) > 0.95


def decode_text(blob):
    """Decode a registry text blob.

    Three encodings occur in the install:
      * ASCII / cp1252  (most files)
      * UTF-16LE with a 0xFF 0xFE BOM  (Sbz1\\Dialogues\\*.xrg, 68 files)
      * UTF-16LE without a BOM (detected by the NUL-high-byte pattern)
    """
    if blob[:2] == b'\xff\xfe':
        return blob[2:].decode('utf-16-le', 'replace'), 'utf-16-le'
    if blob[:2] == b'\xfe\xff':
        return blob[2:].decode('utf-16-be', 'replace'), 'utf-16-be'
    if len(blob) >= 4:
        nul = blob[:2000:2].count(0)
        if nul > len(blob[:2000:2]) * 0.5:
            return blob.decode('utf-16-le', 'replace'), 'utf-16-le-nobom'
    sample = blob[:4096]
    printable = sum(1 for b in sample if 9 <= b <= 13 or 32 <= b < 127)
    if printable / float(len(sample)) <= 0.95:
        # obfuscated savegame text (single-byte XOR key 0x2A)
        return (bytes(b ^ XOR_KEY for b in blob).decode('latin1'),
                'xor-0x2a')
    return blob.decode('latin1'), 'latin1'


def parse_text(blob):
    """Return (statements, warnings). Handles quoting, blocks and line endings."""
    text, encoding = decode_text(blob)
    statements = []
    warnings = []
    stack = [[]]
    if encoding != 'latin1':
        warnings.append('text encoded as %s' % encoding)
    i = 0
    n = len(text)
    line = 1
    while i < n:
        c = text[i]
        if c == '\n':
            line += 1
            i += 1
            continue
        if c in ' \t\r':
            i += 1
            continue
        if c == '{':
            stack.append([])
            i += 1
            continue
        if c == '}':
            if len(stack) > 1:
                block = stack.pop()
                # attach collected statements to the previous statement, if any
                parent_scope = stack[-1]
                if parent_scope:
                    parent_scope[-1].children.extend(block)
                else:
                    statements.extend(block)
            else:
                warnings.append('unbalanced "}" at line %d' % line)
            i += 1
            continue
        if c == PREFIX:
            # read one statement up to end of line, honouring quotes
            j = i + 1
            tokens = []
            cur = []
            in_q = False
            while j < n:
                ch = text[j]
                if ch == '"':
                    in_q = not in_q
                    if not in_q:
                        tokens.append(''.join(cur))
                        cur = []
                    j += 1
                    continue
                if in_q:
                    cur.append(ch)
                    j += 1
                    continue
                if ch == '\r':
                    j += 1
                    continue
                if ch == '\n':
                    break
                if ch in ' \t':
                    if cur:
                        tokens.append(''.join(cur))
                        cur = []
                    j += 1
                    continue
                if ch == '{':          # block brace straight after the statement
                    break
                cur.append(ch)
                j += 1
            if cur:
                tokens.append(''.join(cur))
            if tokens:
                st = Statement(tokens[0], [_coerce(t) for t in tokens[1:]], line)
                stack[-1].append(st)
            i = j
            continue
        # stray character outside a statement
        warnings.append('unexpected %r at line %d' % (c, line))
        i += 1
    while len(stack) > 1:
        block = stack.pop()
        stack[-1].extend(block)
        warnings.append('unterminated block')
    statements.extend(stack[0])
    return statements, warnings


def _coerce(tok):
    try:
        return int(tok, 10)
    except ValueError:
        pass
    try:
        return float(tok)
    except ValueError:
        return tok


def parse(path):
    with open(path, 'rb') as f:
        blob = f.read()
    info = {'path': path, 'size': len(blob), 'encoding': None,
            'statements': [], 'warnings': []}
    if looks_text(blob):
        info['encoding'] = 'text'
        info['text_encoding'] = decode_text(blob)[1]
        st, warns = parse_text(blob)
        info['statements'] = st
        info['warnings'] = warns
    elif blob[:16] == mosdf.MAGIC:
        info['encoding'] = 'binary-mos'
        df = mosdf.DataFile(path)
        info['mos_entries'] = [
            {'name': e.name, 'size': e.size, 'offset': e.offset, 'count': e.count}
            for e in df.entries]
        info['warnings'] = df.warnings
    else:
        info['encoding'] = 'binary-opaque'
        info['hex_head'] = blob[:64].hex()
    return info


def walk(stmts):
    for s in stmts:
        yield s
        for c in walk(s.children):
            yield c


def top_level_names(info):
    return [s.name for s in info['statements']]


def main(argv=None):
    ap = argparse.ArgumentParser(description='Parse Enclave .xrg registry files')
    ap.add_argument('files', nargs='+')
    ap.add_argument('--tree', action='store_true')
    ap.add_argument('--json', action='store_true')
    a = ap.parse_args(argv)
    for path in a.files:
        info = parse(path)
        if a.json:
            print(json.dumps({'path': info['path'], 'encoding': info['encoding'],
                              'statements': [s.to_dict() for s in info['statements']],
                              'warnings': info['warnings']}, indent=1))
            continue
        print('%s  %d bytes  encoding=%s  top-level statements=%d  total=%d' %
              (path.split('\\')[-1], info['size'], info['encoding'],
               len(info['statements']), len(list(walk(info['statements'])))))
        if info['encoding'] == 'binary-mos':
            for e in info['mos_entries']:
                print('    entry %-16s size=%-8d count=%d' % (e['name'], e['size'],
                                                              e['count']))
        elif info['encoding'] == 'binary-opaque':
            print('    hex: %s' % info['hex_head'])
        else:
            names = top_level_names(info)
            print('    commands: %s' % ', '.join(names[:12]) +
                  (' ...' if len(names) > 12 else ''))
            if a.tree:
                def show(stmts, depth=1):
                    for s in stmts:
                        print('      %s*%s %s' % ('  ' * depth, s.name, s.args))
                        show(s.children, depth + 1)
                show(info['statements'])
        for w in info['warnings'][:5]:
            print('    WARN: %s' % w)
        print()
    return 0


if __name__ == '__main__':
    sys.exit(main())

