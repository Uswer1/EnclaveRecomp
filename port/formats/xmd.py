"""xmd.py -- Enclave models (Sbz1\\Models\\**\\*.xmd).

A .xmd is a MOS DATAFILE2.0 container.  Its root subtree is

    EXTENDEDMODEL                 (one per LOD; siblings of each other)
      DIRECTORYHEADER
      VERSION                     u32 stamp0, u32 build   (e.g. 0x0012f540)
      SURFACES                    material table (same record format as .xw)
      COMPRESSEDCLUSTEREDMESH     the geometry, LZ-compressed (see below)
      SOLIDS                      convex collision hulls (variable records)
      SKELETON
        DIRECTORYHEADER
        NODES                     bone records  (size/count = 34 bytes each)
        NODEINDICES               u16 array, one per bone (draw/hierarchy order)
        ATTACHPOINTS              18-byte records
      KEYS                        key/value strings (MODEL, XTXPATH, ...)
      LODBIAS                     4 bytes per LOD entry (3 floats per model)
      BOUND                       28 bytes: bounding box/sphere

Some models (e.g. World\\Stuff\\Dragonfly.xmd) are stored *uncompressed*:
instead of COMPRESSEDCLUSTEREDMESH they carry

    CLUSTERS
      DIRECTORYHEADER
      CLUSTER                     one per cluster
        DIRECTORYHEADER
        MISCELLANEOUS             36 bytes: 3 u32 (0) + vec3 cluster centre
        VERTEXFRAMES              u32 frameCount + 12 bytes/vertex (vec3 pos)
        TVERTEXFRAMES             u32 uvCount   +  8 bytes/vertex (vec2 uv)
        TRIANGLES                 u16 index triples (3 per triangle)
        PRIMITIVES                packed primitive list

These two file families are byte-identical in every other section, which is
what let us name the sections inside the compressed payload.

COMPRESSEDCLUSTEREDMESH header (observed on every compressed model):

    +0x00 u32  decompressedSize
    +0x04 u16  version (0x0101)
    +0x06 u32  directorySize (0x1e)
    +0x0a u32  sectionOffset[4]     decompressed-stream offsets
    +0x1a ...  compressed chunks, each introduced by the dword 0x6003070c
    ...        and, at the end of the block, plain-text section names of the
               embedded compact data file (CLUSTER / MISCELLANEOUS /
               VERTEXFRAMES / TRIANGLES / PRIMITIVES).
The byte-oriented LZSS+Huffman codec (MCCDyn.dll CLZSS::DecompressWithHuffman)
is NOT decoded yet - see FORMATS.md "still unknown".

Usage:
    python xmd.py FILE.xmd [--dump NAME] [--json]
"""

import argparse
import json
import struct
import sys

import mosdf

CHUNK_TAG = b'\x0c\x07\x03\x60'


def decode_surfaces(df, entry):
    """Same material-record format as in .xw (see xw.decode_surfaces)."""
    import xw
    return xw.decode_surfaces(df, entry)


def decode_keys(df, entry):
    """KEYS: u32 count, then count * (u32 keyLen, key, u32 valLen, val)."""
    raw = df.payload(entry)
    out = {}
    if len(raw) < 4:
        return out
    n, = struct.unpack_from('<I', raw, 0)
    p = 4
    for _ in range(n):
        if p + 4 > len(raw):
            break
        kl, = struct.unpack_from('<I', raw, p)
        p += 4
        key = raw[p:p + kl].decode('latin1', 'replace')
        p += kl + 1                     # strings are NUL terminated, not padded
        if p + 4 > len(raw):
            break
        vl, = struct.unpack_from('<I', raw, p)
        p += 4
        val = raw[p:p + vl].decode('latin1', 'replace')
        p += vl + 1
        out[key] = val
    return out


def decode_skeleton(df, nodes, nodeindices, attachpoints):
    bones = []
    if nodes is not None and nodes.size and nodes.count:
        raw = df.payload(nodes)
        stride = nodes.size // nodes.count
        for i in range(nodes.count):
            rec = raw[i * stride:(i + 1) * stride]
            if len(rec) < 6:
                break
            parent, = struct.unpack_from('<h', rec, 0)
            bones.append({'index': i, 'parent': parent,
                          'raw': rec.hex()})
    order = []
    if nodeindices is not None and nodeindices.size:
        order = list(struct.unpack('<%dH' % (nodeindices.size // 2),
                                   df.payload(nodeindices)[:nodeindices.size // 2 * 2]))
    points = []
    if attachpoints is not None and attachpoints.size and attachpoints.count:
        raw = df.payload(attachpoints)
        stride = attachpoints.size // attachpoints.count
        for i in range(attachpoints.count):
            rec = raw[i * stride:(i + 1) * stride]
            vals = struct.unpack('<%dI' % (len(rec) // 4), rec[:len(rec) // 4 * 4])
            points.append({'index': i, 'words': vals})
    return {'bones': bones, 'bone_order': order, 'attachpoints': points}


def decode_plain_mesh(df, lod_entry):
    """Parse an *uncompressed* CLUSTERS subtree (Dragonfly-style models)."""
    out = {'clusters': []}
    targets = []
    for cl in df.descendants(lod_entry):
        if cl.name == 'CLUSTERS':
            targets.extend(c for c in df.descendants(cl) if c.name == 'CLUSTER')
    for cluster in targets:
        c = {'misc': None, 'positions': [], 'uvs': [], 'triangles': [],
             'primitive_count': None, 'warnings': [], 'offset': cluster.offset}
        misc = df.find_in(cluster, 'MISCELLANEOUS')
        if misc is not None and misc.size >= 36:
            raw = df.payload(misc)[:36]
            c['misc'] = {'words': struct.unpack_from('<3I', raw, 0),
                         'centre': struct.unpack_from('<3f', raw, 12)}
        vf = df.find_in(cluster, 'VERTEXFRAMES')
        if vf is not None and vf.size >= 4:
            raw = df.payload(vf)
            n, = struct.unpack_from('<I', raw, 0)
            body = raw[4:]
            n = min(n, len(body) // 12) if n else len(body) // 12
            c['vertex_count'] = n
            c['positions'] = [struct.unpack_from('<3f', body, i * 12) for i in range(n)]
        tv = df.find_in(cluster, 'TVERTEXFRAMES')
        if tv is not None and tv.size >= 4:
            raw = df.payload(tv)
            n, = struct.unpack_from('<I', raw, 0)
            body = raw[4:]
            n = min(n, len(body) // 8) if n else len(body) // 8
            c['uv_count'] = n
            c['uvs'] = [struct.unpack_from('<2f', body, i * 8) for i in range(n)]
        tri = df.find_in(cluster, 'TRIANGLES')
        if tri is not None and tri.size >= 6:
            raw = df.payload(tri)
            n = tri.size // 6
            c['triangles'] = [struct.unpack_from('<3H', raw, i * 6) for i in range(n)]
        prim = df.find_in(cluster, 'PRIMITIVES')
        if prim is not None and prim.size:
            raw = df.payload(prim)
            # walk: u8 type, u8 material, u16 count, count * u16 index
            p = 0
            plist = []
            while p + 4 <= len(raw):
                ptype, pmat, cnt = struct.unpack_from('<BBH', raw, p)
                p += 4
                if cnt == 0 or p + 2 * cnt > len(raw) + 2:
                    break
                idx = list(struct.unpack_from('<%dH' % cnt, raw, p))
                p += 2 * cnt
                plist.append({'type': ptype, 'material': pmat, 'indices': idx})
            c['primitive_count'] = len(plist)
            c['primitives'] = plist
            if p != len(raw):
                c['warnings'].append('PRIMITIVES walk consumed %d of %d bytes'
                                     % (p, len(raw)))
        out['clusters'].append(c)
    return out


def decode_compressed_mesh(df, entry):
    """Describe the compressed geometry block without decompressing it."""
    raw = df.payload(entry)
    info = {'size': entry.size, 'decoded': False}
    if len(raw) < 0x1e:
        return info
    decompressed, = struct.unpack_from('<I', raw, 0)
    version, = struct.unpack_from('<H', raw, 4)
    dir_size, = struct.unpack_from('<I', raw, 6)
    sects = struct.unpack_from('<4I', raw, 0x0a)
    tag_pos = raw.find(CHUNK_TAG)
    info.update({
        'decompressed_size': decompressed,
        'version': '0x%04x' % version,
        'directory_size': dir_size,
        'section_offsets': list(sects),
        'chunk_tag_offset': tag_pos,
        'compressed_payload_bytes': entry.size - tag_pos if tag_pos >= 0 else None,
        'compressed_chunk_tags': raw.count(CHUNK_TAG),
    })
    # plain-text section names of the embedded compact data file
    names = []
    for tok in (b'CLUSTERS', b'CLUSTER', b'MISCELLANEOUS', b'VERTEXFRAMES',
                b'TVERTEXFRAMES', b'TRIANGLES', b'PRIMITIVES'):
        if tok in raw:
            names.append(tok.decode())
    info['embedded_section_names'] = names
    info['embedded_datafile_magic'] = b'MOS DATAFILE2.0' in raw
    ratio = (decompressed / float(entry.size)) if entry.size else 0.0
    info['expansion_ratio'] = round(ratio, 3)
    return info


def parse(path, include_geometry=True):
    df = mosdf.DataFile(path)
    entries = {}
    for e in df.entries:
        entries.setdefault(e.name, []).append(e)

    info = {
        'path': path,
        'file_size': df.size,
        'layout': df.layout,
        'entry_count': len(df.entries),
        'lods': len(df.find_all('EXTENDEDMODEL')),
        'sections': [{'name': e.name, 'size': e.size, 'count': e.count,
                      'flags': e.flags, 'offset': e.offset} for e in df.entries],
        'warnings': df.warnings,
    }

    surfaces = []
    for e in df.find_all('SURFACES'):
        surfaces.extend(decode_surfaces(df, e))
    info['materials'] = [{'name': s['name'], 'flags': s['flags'],
                          'size': s['size']} for s in surfaces]
    info['material_names'] = [s['name'] for s in surfaces]

    keys = {}
    for e in df.find_all('KEYS'):
        keys.update(decode_keys(df, e))
    info['keys'] = keys

    ver = df.find('VERSION')
    info['version'] = list(struct.unpack_from('<2I', df.payload(ver), 0)) \
        if ver is not None and ver.size >= 8 else None
    if ver is not None and ver.size < 8:
        info['version_from_count_field'] = ver.count

    bound = df.find('BOUND')
    if bound is not None and bound.size >= 24:
        vals = struct.unpack_from('<6f', df.payload(bound), 0)
        info['bound'] = {'min': vals[:3], 'max': vals[3:6]}
    lod = df.find('LODBIAS')
    if lod is not None and lod.size >= 4:
        info['lod_bias'] = list(struct.unpack('<%df' % (lod.size // 4),
                                             df.payload(lod)[:lod.size // 4 * 4]))

    nodes, nidx, ap = df.find('NODES'), df.find('NODEINDICES'), df.find('ATTACHPOINTS')
    info['skeleton'] = decode_skeleton(df, nodes, nidx, ap)
    info['bone_count'] = len(info['skeleton']['bones'])

    solids = df.find('SOLIDS')
    info['solid_bytes'] = solids.size if solids is not None else 0

    # ---- geometry ----
    comp = None
    for e in df.entries:
        if e.name.startswith('COMPRESSEDCLUSTE'):
            comp = e
            break
    if comp is not None:
        info['mesh_mode'] = 'compressed'
        info['mesh'] = decode_compressed_mesh(df, comp)
    elif df.find('CLUSTERS') is not None:
        info['mesh_mode'] = 'plain'
        info['mesh'] = {'lods': []}
        if include_geometry:
            for lod in df.find_all('EXTENDEDMODEL'):
                info['mesh']['lods'].append(decode_plain_mesh(df, lod))
    else:
        info['mesh_mode'] = 'none'
        info['mesh'] = {}
    return df, info


def summary_lines(info):
    L = ['%-40s %9d bytes  %-9s %d records  LODs=%d' %
         (info['path'].split('\\')[-1], info['file_size'], info['layout'],
          info['entry_count'], info['lods'])]
    L.append('    version  : %s' % (info['version'],))
    L.append('    materials: %d %s' % (len(info['material_names']),
                                      ', '.join(info['material_names'][:6])))
    L.append('    skeleton : %d bones, %d solid bytes' %
             (info['bone_count'], info['solid_bytes']))
    if info.get('bound'):
        b = info['bound']
        L.append('    bound    : min=(%.1f,%.1f,%.1f) max=(%.1f,%.1f,%.1f)'
                 % (b['min'][0], b['min'][1], b['min'][2],
                    b['max'][0], b['max'][1], b['max'][2]))
    m = info['mesh']
    if info['mesh_mode'] == 'compressed':
        L.append('    mesh     : COMPRESSED %d bytes -> %d bytes (x%.2f), '
                 'version %s, %d chunk tags, embedded=%s'
                 % (m['size'], m['decompressed_size'], m['expansion_ratio'],
                    m['version'], m.get('compressed_chunk_tags', 0),
                    ','.join(m.get('embedded_section_names', []))))
        L.append('               CODEC NOT DECODED (see FORMATS.md)')
    elif info['mesh_mode'] == 'plain':
        for li, lod in enumerate(m.get('lods', [])):
            for ci, c in enumerate(lod.get('clusters', [])):
                L.append('    mesh[%d.%d]: %d verts, %d uvs, %d tris, %d primitives'
                         % (li, ci, len(c['positions']), len(c['uvs']),
                            len(c['triangles']), c.get('primitive_count') or 0))
    else:
        L.append('    mesh     : none')
    if info.get('keys'):
        L.append('    keys     : %s' % ', '.join(
            '%s=%s' % (k, v[:40]) for k, v in list(info['keys'].items())[:4]))
    for w in info['warnings'][:4]:
        L.append('    WARN: ' + w)
    return L


def main(argv=None):
    ap = argparse.ArgumentParser(description='Parse Enclave .xmd models')
    ap.add_argument('files', nargs='+')
    ap.add_argument('--dump', metavar='NAME')
    ap.add_argument('--json', action='store_true')
    ap.add_argument('--no-geometry', action='store_true')
    a = ap.parse_args(argv)
    for path in a.files:
        df, info = parse(path, include_geometry=not a.no_geometry)
        if a.json:
            print(json.dumps(info, indent=1, default=str))
            continue
        for line in summary_lines(info):
            print(line)
        if a.dump:
            for e in df.find_all(a.dump):
                print('  -- %s off=0x%x size=0x%x' % (e.name, e.offset, e.size))
                for i in range(0, min(e.size, 192), 16):
                    ch = df.data[e.offset + i:e.offset + i + 16]
                    print('    %08x  %-48s %s' % (e.offset + i,
                          ' '.join('%02x' % b for b in ch),
                          ''.join(chr(b) if 32 <= b < 127 else '.' for b in ch)))
        print()
    return 0


if __name__ == '__main__':
    sys.exit(main())

