"""dump_tool.py -- survey the whole Enclave install with every parser.

Runs xrg/xw/xtc/xmd/xsa/xtx/xwc over the asset tree, writes survey.json plus a
human-readable summary, and never aborts on a single bad file.

    python dump_tool.py --root D:\\Games\\Enclave\\Sbz1 --out survey.json

survey.json schema (consumed by the port's asset pipeline):

    {
      "root": str,
      "generated_by": "dump_tool.py",
      "counts": {"xw": n, "xmd": n, ...},
      "failures": [{"path":..., "format":..., "error":...}, ...],
      "totals": {"bytes": int, "files": int},
      "formats": {
         "xw":  {"files": n, "bytes": n, "sections": {...}, "geometry": {...},
                 "entities": {...}, "materials": n, ...},
         "xmd": {...}, "xsa": {...}, "xtc": {...}, "xwc": {...},
         "xtx": {...}, "xrg": {...}
      },
      "files": [ {"path":..., "format":..., "size":..., ...per-file summary} ]
    }
"""

import argparse
import json
import os
import sys
import time
import traceback
from collections import Counter, defaultdict

import mosdf
import xmd
import xsa
import xtc
import xtx
import xwc
import xw
import xrg

PARSERS = {
    'xw': xw,
    'xmd': xmd,
    'xsa': xsa,
    'xtx': xtx,
    'xwc': xwc,
    'xrg': xrg,
}
SKIP_DIRS = {'port', 'Videos'}


def classify(path):
    ext = os.path.splitext(path)[1].lower().lstrip('.')
    if ext == 'xtc':
        return 'xtc'
    if ext in PARSERS:
        return ext
    return None


def find_files(root):
    for dirpath, dirnames, filenames in os.walk(root):
        if any(part in SKIP_DIRS for part in dirpath.split(os.sep)):
            continue
        for fn in filenames:
            yield os.path.join(dirpath, fn)


def file_summary(fmt, path, info):
    """Compact per-file record for survey.json."""
    rec = {'path': path, 'format': fmt}
    if fmt == 'xw':
        rec.update({
            'size': info['file_size'],
            'sections': info['entry_count'],
            'planes': info['planes'], 'vertices': info['vertices'],
            'vertex_indices': info['vertex_indices'],
            'faces': info['faces'], 'face_indices': info['face_indices'],
            'bsp_nodes': info['bsp_nodes'], 'portals': info['portals'],
            'bsp_models': info['bsp_models'],
            'surfaces': len(info['surfaces']),
            'texture_refs': info['texture_names'],
            'lightmaps': info['lightmaps'],
            'entities': len(info['entities']),
            'entity_classes': info['entity_classes'],
            'nav_nodes': info['nav_nodes'],
            'warnings': info['warnings'],
        })
    elif fmt == 'xmd':
        rec.update({
            'size': info['file_size'],
            'lods': info['lods'],
            'materials': info['material_names'],
            'bones': info['bone_count'],
            'mesh_mode': info['mesh_mode'],
            'mesh': ({k: v for k, v in info['mesh'].items() if k != 'lods'}
                     if info['mesh_mode'] == 'compressed' else
                     {'lods': [[{'verts': len(c['positions']),
                                 'uvs': len(c['uvs']),
                                 'tris': len(c['triangles']),
                                 'primitives': c.get('primitive_count') or 0}
                                for c in lod['clusters']]
                               for lod in info['mesh'].get('lods', [])]}),
            'keys': info['keys'],
            'warnings': info['warnings'],
        })
    elif fmt == 'xsa':
        a = info['animation_set']
        rec.update({'size': info['file_size'],
                    'decompressed_size': a.get('decompressed_size', 0),
                    'version': a.get('version'),
                    'section_offsets': a.get('section_offsets', []),
                    'warnings': info['warnings']})
    elif fmt == 'xtc':
        rec.update({'size': info['file_size'],
                    'textures': info['texture_count'],
                    'formats': info['format_histogram'],
                    'sizes': info['size_histogram'],
                    'warnings': info['warnings'][:20]})
    elif fmt == 'xwc':
        rec.update({'size': info['file_size'],
                    'samples': info['sample_count'],
                    'sample_bytes': info['total_sample_bytes'],
                    'codec': info['codec_guess'],
                    'names': [s['name'] for s in info['samples']],
                    'warnings': info['warnings']})
    elif fmt == 'xtx':
        rec.update({'size': info['size'],
                    'group': info.get('ogr_name'),
                    'surfaces': [s['name'] for s in info.get('surfaces', [])],
                    'textures': info.get('textures', []),
                    'warnings': info.get('warnings', [])})
    elif fmt == 'xrg':
        rec.update({'size': info['size'],
                    'encoding': info['encoding'],
                    'top_level': [s.name for s in info['statements']][:40],
                    'statement_count': len(list(xrg.walk(info['statements']))),
                    'warnings': info['warnings']})
    return rec


def aggregate(records):
    agg = defaultdict(lambda: {'files': 0, 'bytes': 0})
    for r in records:
        a = agg[r['format']]
        a['files'] += 1
        a['bytes'] += r.get('size', 0)
    return dict(agg)


def main(argv=None):
    ap = argparse.ArgumentParser(description='Survey an Enclave install')
    ap.add_argument('--root', default=r'Sbz1')
    ap.add_argument('--out', default='survey.json')
    ap.add_argument('--summary', default=None, help='also write a text summary')
    ap.add_argument('--limit', type=int, default=0, help='max files per format')
    a = ap.parse_args(argv)

    t0 = time.time()
    files = list(find_files(a.root))
    buckets = defaultdict(list)
    for p in files:
        fmt = classify(p)
        if fmt:
            buckets[fmt].append(p)

    survey = {'root': a.root, 'generated_by': 'dump_tool.py',
              'counts': {}, 'totals': {'files': 0, 'bytes': 0},
              'failures': [], 'formats': {}, 'files': [],
              'mos_files': 0, 'mos_entries': 0}
    per_format = defaultdict(list)
    notes = []

    for fmt, paths in sorted(buckets.items()):
        paths.sort(key=os.path.getsize)
        if a.limit:
            paths = paths[:a.limit]
        survey['counts'][fmt] = len(paths)
        for p in paths:
            try:
                if fmt == 'xtc':
                    _bank, info = xtc.parse(p)
                elif fmt in ('xrg', 'xtx'):
                    info = PARSERS[fmt].parse(p)      # these return a plain dict
                else:
                    _obj, info = PARSERS[fmt].parse(p)
                rec = file_summary(fmt, p, info)
                per_format[fmt].append(rec)
                survey['files'].append(rec)
            except Exception as exc:                        # noqa: BLE001
                survey['failures'].append({
                    'path': p, 'format': fmt,
                    'error': '%s: %s' % (type(exc).__name__, exc),
                    'traceback': traceback.format_exc().splitlines()[-3:],
                })

    # aggregate
    for fmt, recs in per_format.items():
        agg = {'files': len(recs), 'bytes': sum(r.get('size', 0) for r in recs)}
        if fmt == 'xw':
            for key in ('planes', 'vertices', 'vertex_indices', 'faces',
                        'face_indices', 'bsp_nodes', 'portals', 'bsp_models',
                        'lightmaps', 'nav_nodes'):
                agg[key] = sum(r.get(key, 0) for r in recs)
            agg['entities'] = sum(r.get('entities', 0) for r in recs)
            agg['materials'] = sum(r.get('surfaces', 0) for r in recs)
            agg['texture_refs'] = len({t for r in recs for t in r.get('texture_refs', [])})
            ec = Counter()
            for r in recs:
                ec.update(r.get('entity_classes', {}))
            agg['entity_classes'] = dict(ec.most_common(40))
            agg['warning_count'] = sum(len(r.get('warnings', [])) for r in recs)
        elif fmt == 'xmd':
            agg['lods'] = sum(r.get('lods', 0) for r in recs)
            agg['bones'] = sum(r.get('bones', 0) for r in recs)
            agg['compressed_models'] = sum(1 for r in recs
                                           if r.get('mesh_mode') == 'compressed')
            agg['plain_models'] = sum(1 for r in recs
                                      if r.get('mesh_mode') == 'plain')
            agg['materials'] = len({m for r in recs for m in r.get('materials', [])})
            agg['warning_count'] = sum(len(r.get('warnings', [])) for r in recs)
        elif fmt == 'xtc':
            fmt_hist = Counter()
            size_hist = Counter()
            for r in recs:
                fmt_hist.update({int(k): v for k, v in r.get('formats', {}).items()})
                size_hist.update(r.get('sizes', {}))
            agg['textures'] = sum(r.get('textures', 0) for r in recs)
            agg['format_histogram'] = {hex(k): v for k, v in fmt_hist.items()}
            agg['size_histogram'] = dict(size_hist.most_common(20))
        elif fmt == 'xsa':
            agg['decompressed_bytes'] = sum(r.get('decompressed_size', 0) for r in recs)
        elif fmt == 'xwc':
            agg['samples'] = sum(r.get('samples', 0) for r in recs)
            agg['sample_bytes'] = sum(r.get('sample_bytes', 0) for r in recs)
            codecs = Counter(r.get('codec', '?').split(',')[0] for r in recs)
            agg['codecs'] = dict(codecs)
        elif fmt == 'xtx':
            agg['surfaces'] = sum(len(r.get('surfaces', [])) for r in recs)
            agg['textures'] = len({t for r in recs for t in r.get('textures', [])})
        elif fmt == 'xrg':
            enc = Counter(r.get('encoding') for r in recs)
            agg['encodings'] = dict(enc)
            agg['statement_count'] = sum(r.get('statement_count', 0) for r in recs)
        survey['formats'][fmt] = agg

    survey['totals']['files'] = len(survey['files'])
    survey['totals']['bytes'] = sum(r.get('size', 0) for r in survey['files'])
    survey['elapsed_seconds'] = round(time.time() - t0, 1)

    os.makedirs(os.path.dirname(os.path.abspath(a.out)) or '.', exist_ok=True)
    with open(a.out, 'w', encoding='utf-8') as f:
        json.dump(survey, f, indent=1, default=str)

    # ---- human summary ----
    L = []
    L.append('Enclave asset survey  (%s)' % a.root)
    L.append('=' * 78)
    L.append('%-6s %7s %14s  %s' % ('fmt', 'files', 'bytes', 'notes'))
    for fmt in sorted(survey['formats']):
        agg = survey['formats'][fmt]
        note = ''
        if fmt == 'xw':
            note = ('%d verts, %d faces, %d BSP nodes, %d entities, %d materials'
                    % (agg['vertices'], agg['faces'], agg['bsp_nodes'],
                       agg['entities'], agg['materials']))
        elif fmt == 'xmd':
            note = ('%d LODs, %d bones, %d compressed / %d plain meshes'
                    % (agg['lods'], agg['bones'],
                       agg['compressed_models'], agg['plain_models']))
        elif fmt == 'xtc':
            note = ('%d textures  %s' % (agg['textures'], agg['format_histogram']))
        elif fmt == 'xsa':
            note = '%d bytes decompressed target' % agg['decompressed_bytes']
        elif fmt == 'xwc':
            note = ('%d samples, %d bytes, %s'
                    % (agg['samples'], agg['sample_bytes'], agg['codecs']))
        elif fmt == 'xtx':
            note = '%d surfaces, %d textures' % (agg['surfaces'], agg['textures'])
        elif fmt == 'xrg':
            note = '%s, %d statements' % (agg['encodings'], agg['statement_count'])
        L.append('%-6s %7d %14d  %s' % (fmt, agg['files'], agg['bytes'], note))
    L.append('-' * 78)
    L.append('parsed %d files, %d bytes, %d failures, %.1fs' %
             (survey['totals']['files'], survey['totals']['bytes'],
              len(survey['failures']), survey['elapsed_seconds']))
    if survey['failures']:
        L.append('failures:')
        for f in survey['failures'][:15]:
            L.append('  %-8s %s  %s' % (f['format'], f['path'], f['error']))
    if survey['formats'].get('xw', {}).get('entity_classes'):
        L.append('top entity classes: %s' % ', '.join(
            '%s=%d' % kv for kv in
            list(survey['formats']['xw']['entity_classes'].items())[:12]))
    text = '\n'.join(L)
    print(text)
    if a.summary:
        with open(a.summary, 'w', encoding='utf-8') as f:
            f.write(text + '\n')
    print('\nwrote %s' % a.out)
    return 0


if __name__ == '__main__':
    sys.exit(main())
