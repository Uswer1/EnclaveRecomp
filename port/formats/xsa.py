"""xsa.py -- Enclave skeletal animation sets (Sbz1\\Anim\\**\\*.xsa).

A .xsa is a MOS DATAFILE2.0 container with exactly one entry:

    COMPRESSEDANIMATIONSET

whose payload is a compressed animation set:

    +0x00 u32  field0           185 / 593 / ... (frame or key count - unproven)
    +0x04 u32  decompressedSize
    +0x08 u16  version          0x0101 in every file
    +0x0a u32  directorySize    0x1e (30) in every file
    +0x0e u32  sectionOffset[4] offsets into the *decompressed* stream
    +0x1e ...  compressed chunks; first chunk is introduced by the dword
               0x6003070c ("chunk tag"), the rest of the block is the
               byte-oriented LZSS+Huffman stream produced by
               MCCDyn.dll!CLZSS::DecompressWithHuffman.

The codec is NOT decoded yet (see FORMATS.md); this module nevertheless
parses the container, the header, and every offset/size field, so the port
knows exactly where the payload is and how large it is.

Usage:
    python xsa.py FILE.xsa [...] [--dump]
"""

import argparse
import struct
import sys

import mosdf

ENTRY_NAME = 'COMPRESSEDANIMAT'
CHUNK_TAG = b'\x0c\x07\x03\x60'


def decode_anim_block(df, entry):
    raw = df.payload(entry)
    info = {'offset': entry.offset, 'size': entry.size, 'decoded': False}
    if len(raw) < 0x1e:
        info['error'] = 'block shorter than 0x1e'
        return info
    field0, decompressed = struct.unpack_from('<II', raw, 0)
    version, = struct.unpack_from('<H', raw, 8)
    dir_size, = struct.unpack_from('<I', raw, 0x0a)
    sects = struct.unpack_from('<4I', raw, 0x0e)
    tag = raw.find(CHUNK_TAG)
    info.update({
        'field0': field0,
        'decompressed_size': decompressed,
        'version': '0x%04x' % version,
        'directory_size': dir_size,
        'section_offsets': list(sects),
        'chunk_tag_offset': tag,
        'chunk_tags': raw.count(CHUNK_TAG),
        'payload_bytes': (entry.size - tag) if tag >= 0 else None,
        'expansion_ratio': round(decompressed / float(entry.size), 3) if entry.size else 0,
        'sections_are_monotonic': all(sects[i] < sects[i + 1] for i in range(3)),
    })
    return info


def parse(path):
    df = mosdf.DataFile(path)
    entry = None
    for e in df.entries:
        if e.name.startswith(ENTRY_NAME):
            entry = e
            break
    info = {
        'path': path,
        'file_size': df.size,
        'layout': df.layout,
        'entry_count': len(df.entries),
        'entry_name': entry.name if entry else None,
        'warnings': df.warnings,
    }
    info['animation_set'] = decode_anim_block(df, entry) if entry else None
    if entry is None:
        info['warnings'].append('no COMPRESSEDANIMATIONSET entry')
        info['animation_set'] = {'error': 'missing entry', 'decoded': False,
                                 'size': 0, 'decompressed_size': 0,
                                 'section_offsets': [], 'version': '?'}
    return df, info


def summary_lines(info):
    a = info['animation_set']
    L = ['%-38s %8d bytes  %d record(s)' %
         (info['path'].split('\\')[-1], info['file_size'], info['entry_count'])]
    if a.get('error'):
        L.append('    ERROR: %s' % a['error'])
        return L
    L.append('    anim set : %d bytes -> %d decompressed (x%.2f)  version %s  '
             'field0=%d  chunks=%d'
             % (a['size'], a['decompressed_size'], a['expansion_ratio'],
                a['version'], a['field0'], a['chunk_tags']))
    L.append('    sections : dir=%d  offsets=%s  monotonic=%s'
             % (a['directory_size'], a['section_offsets'],
                a.get('sections_are_monotonic')))
    L.append('               CODEC NOT DECODED (LZSS+Huffman, see FORMATS.md)')
    return L


def main(argv=None):
    ap = argparse.ArgumentParser(description='Parse Enclave .xsa animation sets')
    ap.add_argument('files', nargs='+')
    ap.add_argument('--dump', action='store_true')
    a = ap.parse_args(argv)
    for path in a.files:
        df, info = parse(path)
        for line in summary_lines(info):
            print(line)
        if a.dump:
            df.dump(max_bytes=0)
        print()
    return 0


if __name__ == '__main__':
    sys.exit(main())
