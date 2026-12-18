"""xw.py -- Enclave world / level files (Sbz1\\Worlds\\*.xw).

A .xw is a MOS DATAFILE2.0 container (see mosdf.py) whose root subtree is

    BSPMODELS                      (container, userData = number of BSP models)
      DIRECTORYHEADER
      BSPMODEL                     (container)
      VERSION                      (size 0; userData may hold a version stamp)
      PLANES VERTICES VERTEXINDICES FACES FACEINDICES BSPNODES MAPPINGS
      SURFACES MEDIUMS PORTALLEAVES2 PORTALS PORTALINDICES PVS ...
      (optional) LIGHTOCTTREE / TREEINFO / NODES / POINTS
    RESOURCES                      (container)
      DIRECTORYHEADER
      RESOURCE                     (variable size records, userData = count)
    OBJECTATTRIBS                  (entity key/value list)

Optional subtrees found in various levels: BITPLANEINDICES, CODEBOOK,
COMPRESSEDBITPLANE, GRIDDESC, EDGES, EDGEINDICES, FACESURFACES, FOGPORTALS,
FOGPORTALFACES, IMAGE, IMAGELIST, LIGHTMAPCLUSTERS, LIGHTMAPINFO2,
LIGHTMAPS2, LIGHTMAPS3, LIGHTNORMALINDX, LIGHTVOLUMES, LIGHTVOLUMEINFO,
NAVIGATIONGRAPH/NAVGRAPH_*, PROPERTIES, PARAMETERS, SPLINEBRUSH(ES), TILES,
TILETILES, TXTPROP_FLAGS, TXTPROP_FILTER.

Usage:
    python xw.py FILE.xw [--sections] [--dump NAME] [--json]
"""

import argparse
import json
import struct
import sys

import mosdf

# ---- element layouts verified against real files (see FORMATS.md) ----
# name -> (struct format, element size, description)
ELEMENTS = {
    'PLANES':         ('<4f', 'vec4 plane (nx,ny,nz,d)'),
    'VERTICES':       ('<3f', 'vec3 position'),
    'VERTEXINDICES':  ('<I',  'u32 index into VERTICES'),
    'FACES':          ('<7I', 'polygon record (surface, firstIndex, count, ...)'),
    'FACEINDICES':    ('<I',  'u32 index'),
    'BSPNODES':       ('<5I', 'BSP node (plane, children, leaf...)'),
    'MAPPINGS':       ('<8f', 'texture-space basis (2x vec4)'),
    'MEDIUMS':        ('<26I', 'lightmap "medium" / surface-lighting record'),
    'PORTALS':        ('<9H', 'portal polygon / binding'),
    'PORTALINDICES':  ('<H',  'u16 index'),
    'PVS':            ('<B',  'potentially-visible-set byte per node'),
    'LIGHTRENDERPOS': ('<B',  'u8'),
    'NODES':          ('<3B', 'light octree node'),
    'POINTS':         ('<2I', 'u32 pair'),
    'TREEINFO':       ('<5I', 'octree info'),
    'EDGES':          ('<2I', 'edge record'),
    'EDGEINDICES':    ('<I',  'u32'),
    'LIGHTVOLUMEINFO': ('<4I', 'light volume header'),
    'LIGHTVOLUMES':   ('<4f', 'light volume vertex'),
    'GRIDDESC':       ('<8I', 'lightmap grid description'),
    'LIGHTNORMALINDX': ('<B', 'u8 normal index'),
    'CODEBOOK':       ('<4B', 'huffman/vect quant codebook entry'),
    'LIGHTMAPCLUSTERS': ('<2I', 'cluster record'),
    'SPLINEBRUSHES':  ('<8I', 'spline brush table'),
}

CONTAINERS = {'BSPMODELS', 'BSPMODEL', 'RESOURCES', 'LIGHTOCTTREE', 'NAVIGATIONGRAPH',
              'NAVIGATIONGRID', 'SPLINEBRUSH', 'IMAGELIST', 'IMAGE', 'MIPMAP',
              'PROPERTIES', 'PARAMETERS', 'TILES', 'TILETILES', 'FOGPORTALS',
              'LIGHTVOLUMES', 'DIRECTORYHEADER', 'EXTENDEDMODEL', 'SURFACES'}


# --------------------------------------------------------------------------
# section decoders
# --------------------------------------------------------------------------
def decode_surfaces(df, entry):
    """SURFACES holds `entry.ud` material records.

    Record layout (verified):
      +0x00 u8   0x02    record version
      +0x01 u8   0x02
      +0x02 u16  flags   (0x0021 / 0x0121 / 0x4035 / 0x0001 ... level dependent)
      +0x04 u16  reserved (0)
      +0x06 u16  nameLen
      +0x08 u16  reserved (0)
      +0x0a char name[nameLen]  padded with 0x20 to a 4-byte boundary
      ...  body (material colours, texture references); the exact body layout
           is only partially recovered - it contains floats (0x41f0 = 30.0f),
           colour dwords and small ints.
    Record boundaries are recovered by scanning for the next 02 02 .. header.
    """
    raw = df.payload(entry)
    if not raw:
        return []
    base = entry.offset
    starts = []
    for i in range(0, len(raw) - 12):
        # a plausible record header: 02 02 | u16 flags | 00 00 | u16 nameLen | 00 00
        if raw[i] != 2 or raw[i + 1] != 2 or raw[i + 4] or raw[i + 5]:
            continue
        name_len, = struct.unpack_from('<H', raw, i + 6)
        if name_len > 63 or i + 10 + name_len > len(raw):
            continue
        nm = raw[i + 10:i + 10 + name_len]
        if all(32 <= c < 127 for c in nm):
            starts.append(i)
    out = []
    for k, s in enumerate(starts):
        end = starts[k + 1] if k + 1 < len(starts) else len(raw)
        flags, = struct.unpack_from('<H', raw, s + 2)
        name_len, = struct.unpack_from('<H', raw, s + 6)
        out.append({
            'name': raw[s + 10:s + 10 + name_len].decode('latin1'),
            'flags': flags,
            'file_offset': base + s,
            'size': end - s,
        })
    if entry.count and len(out) != entry.count:
        df.warnings.append('SURFACES: userData=%d but %d records found'
                           % (entry.count, len(out)))
    return out


def decode_objectattribs(df, entry):
    """OBJECTATTRIBS = array of entities, each with key/value string pairs.

    Verified layout:
      entity := u32 0x00000080 | u32 0x00000001 | u32 0 | u32 0 | u16 numAttribs
                numAttribs * attr
      attr   := u32 0x00000080 | u32 0x00000001 | u32 keyLen | key[keyLen] pad4
                u32 valLen | val[valLen] pad4
    Names seen: CLASSNAME, ORIGIN, RESOURCES, BSPMODELINDEX, FLAGS, ...
    """
    raw = df.payload(entry)
    out = []
    n = len(raw)
    if not raw:
        return out

    def rd16(p):
        return struct.unpack_from('<H', raw, p)[0] if p + 2 <= n else -1

    def rd32(p):
        return struct.unpack_from('<I', raw, p)[0] if p + 4 <= n else -1

    # locate object headers: 80 00 01 00 | 0 | 0 | u16 nAttribs
    heads = []
    for i in range(0, n - 14, 2):
        if (raw[i] == 0x80 and raw[i + 1] == 0x00 and raw[i + 2] == 0x01
                and raw[i + 3] == 0x00 and rd32(i + 4) == 0 and rd32(i + 8) == 0):
            heads.append(i)
    heads.append(n)
    for hi in range(len(heads) - 1):
        start, limit = heads[hi], heads[hi + 1]
        count = rd16(start + 12)
        p = start + 14
        order = []
        for _ in range(count):
            if p + 8 > limit or rd16(p) != 0x0080 or rd16(p + 2) != 0x0001:
                break
            key_len = rd32(p + 4)
            if key_len < 0 or p + 8 + key_len > limit:
                break
            key = raw[p + 8:p + 8 + key_len].decode('latin1')
            p += 8 + ((key_len + 3) & ~3)
            if p + 4 > limit:
                break
            val_len = rd32(p)
            if val_len < 0 or p + 4 + val_len > limit:
                break
            val = raw[p + 4:p + 4 + val_len].decode('latin1')
            p += 4 + ((val_len + 3) & ~3)
            if rd16(p) == 0:
                p += 2          # value terminator
            order.append((key, val))
        attrs = dict(order)
        out.append({'classname': attrs.get('CLASSNAME', ''),
                    'attribs': attrs,
                    'attrib_order': order,
                    'file_offset': entry.offset + start})
    return out


def strings_in(df, entry, min_len=3):
    """Extract printable ASCII runs from a section (names, resource paths)."""
    raw = df.payload(entry)
    res = []
    cur = bytearray()
    for b in raw:
        if 32 <= b < 127:
            cur.append(b)
        else:
            if len(cur) >= min_len:
                res.append(cur.decode('latin1'))
            cur = bytearray()
    if len(cur) >= min_len:
        res.append(cur.decode('latin1'))
    return res


def decode_generic(df, entry):
    """Return an element-size hint for a section without a bespoke parser."""
    es = df.element_size(entry)
    return es


# --------------------------------------------------------------------------
# file level
# --------------------------------------------------------------------------
def parse(path):
    df = mosdf.DataFile(path)
    info = {
        'path': path,
        'file_size': df.size,
        'layout': df.layout,
        'entry_count': len(df.entries),
        'sections': [],
        'warnings': df.warnings,
    }
    sections = {}
    for e in df.entries:
        rec = {
            'name': e.name,
            'user_data': e.count,
            'user_data2': e.flags,
            'tag': e.tag,
            'offset': e.offset,
            'size': e.size,
            'element_size': df.element_size(e),
        }
        sections.setdefault(e.name, []).append(rec)
        info['sections'].append(rec)

    def total(name):
        return sum(s['size'] for s in sections.get(name, []))

    def count(name):
        return sum(s['user_data'] for s in sections.get(name, []))

    def nrec(name):
        return len(sections.get(name, []))

    # ---- geometry ----
    info['planes'] = count('PLANES')
    info['vertices'] = count('VERTICES')
    info['vertex_indices'] = count('VERTEXINDICES')
    info['faces'] = count('FACES')
    info['face_indices'] = count('FACEINDICES')
    info['bsp_nodes'] = count('BSPNODES')
    info['mappings'] = count('MAPPINGS')
    info['mediums'] = count('MEDIUMS')
    info['portals'] = count('PORTALS')
    info['portal_indices'] = count('PORTALINDICES')
    info['portal_leaves'] = count('PORTALLEAVES2')
    info['pvs_bytes'] = total('PVS')
    info['bsp_models'] = len([s for s in sections.get('BSPMODEL', [])]) or 1

    # ---- materials / textures ----
    surfaces = []
    for e in df.find_all('SURFACES'):
        surfaces.extend(decode_surfaces(df, e))
    info['surfaces'] = surfaces
    info['texture_names'] = sorted({s['name'] for s in surfaces if s['name']})

    # ---- lightmaps ----
    info['lightmaps'] = count('LIGHTMAPS2') + count('LIGHTMAPS3')
    info['lightmap_info'] = count('LIGHTMAPINFO2')
    info['lightmap_clusters'] = count('LIGHTMAPCLUSTERS')
    info['lightmap_compression'] = bool(sections.get('COMPRESSEDBITPLANE'))
    info['embedded_images'] = len(sections.get('IMAGE', []))
    info['embedded_mipmaps'] = len(sections.get('MIPMAP', []))

    # ---- entities ----
    entities = []
    ent_warn = []
    for e in df.find_all('OBJECTATTRIBS'):
        try:
            entities.extend(decode_objectattribs(df, e))
        except Exception as exc:      # noqa: BLE001 - defensive by design
            ent_warn.append(str(exc))
    info['entities'] = entities
    info['entity_classes'] = {}
    for ent in entities:
        cn = ent['classname'] or '<none>'
        info['entity_classes'][cn] = info['entity_classes'].get(cn, 0) + 1
    if ent_warn:
        info['warnings'].extend('OBJECTATTRIBS: ' + w for w in ent_warn)

    # ---- resources (lights / sound emitters / models live here) ----
    info['resources'] = count('RESOURCE')
    res_strings = []
    for e in df.find_all('RESOURCES'):
        res_strings.extend(strings_in(df, e, 4))
    for e in df.find_all('RESOURCE'):
        res_strings.extend(strings_in(df, e, 4))
    info['resource_strings'] = res_strings[:200]
    info['model_refs'] = sorted({s for s in res_strings if s.lower().endswith('.xmd')})

    # ---- navigation / volumes ----
    info['nav_nodes'] = count('NAVGRAPH_NODES')
    info['nav_edges'] = count('NAVGRAPH_EDGES')
    info['light_volumes'] = len(sections.get('LIGHTVOLUMES', []))
    info['spline_brushes'] = count('SPLINEBRUSHES')
    info['tiles'] = count('TILES')
    info['warnings'] = df.warnings
    return df, info


def summary_lines(info):
    L = []
    L.append('%-42s %10d bytes  %-9s %3d sections' %
             (info['path'].split('\\')[-1], info['file_size'], info['layout'],
              info['entry_count']))
    L.append('    geometry : %d planes, %d verts, %d vidx, %d faces, %d fidx, '
             '%d BSP nodes, %d portals (%d pidx), %d models'
             % (info['planes'], info['vertices'], info['vertex_indices'],
                info['faces'], info['face_indices'], info['bsp_nodes'],
                info['portals'], info['portal_indices'], info['bsp_models']))
    L.append('    surfaces : %d materials, %d unique texture refs  %s' %
             (len(info['surfaces']), len(info['texture_names']),
              ', '.join(info['texture_names'][:6])))
    L.append('    lighting : %d mediums, %d lightmap recs, %d lightmap info, '
             '%d clusters, compressed=%s'
             % (info['mediums'], info['lightmaps'], info['lightmap_info'],
                info['lightmap_clusters'], info['lightmap_compression']))
    L.append('    entities : %d  %s' % (len(info['entities']),
             ', '.join('%s=%d' % kv for kv in sorted(info['entity_classes'].items())[:8])))
    L.append('    resources: %d records, %d model refs, %d nav nodes, %d light volumes'
             % (info['resources'], len(info['model_refs']), info['nav_nodes'],
                info['light_volumes']))
    if info['warnings']:
        for w in info['warnings'][:6]:
            L.append('    WARN: ' + w)
    return L


def main(argv=None):
    ap = argparse.ArgumentParser(description='Parse Enclave .xw world files')
    ap.add_argument('files', nargs='+')
    ap.add_argument('--sections', action='store_true', help='list every section')
    ap.add_argument('--dump', metavar='NAME', help='hex dump one section')
    ap.add_argument('--json', action='store_true')
    a = ap.parse_args(argv)
    for path in a.files:
        df, info = parse(path)
        if a.json:
            print(json.dumps(info, indent=1, default=str))
            continue
        for line in summary_lines(info):
            print(line)
        if a.sections:
            df.dump(max_bytes=0)
        if a.dump:
            for e in df.find_all(a.dump):
                print('  -- %s off=0x%x size=0x%x' % (e.name, e.offset, e.size))
                for i in range(0, min(e.size, 256), 16):
                    ch = df.data[e.offset + i:e.offset + i + 16]
                    print('    %08x  %-48s %s' % (e.offset + i,
                          ' '.join('%02x' % b for b in ch),
                          ''.join(chr(b) if 32 <= b < 127 else '.' for b in ch)))
        print()
    return 0


if __name__ == '__main__':
    sys.exit(main())

