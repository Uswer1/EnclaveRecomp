"""Structural tests for the Enclave asset parsers.

Run either way:

    python tests\\test_formats.py        # plain runner, prints a report
    python -m pytest tests -q           # pytest style

Every test asserts a *structural invariant* that was established while
reverse-engineering, so a regression in a parser (or a change in the game data)
fails loudly instead of silently producing wrong numbers.
"""

import os
import struct
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))

import mosdf           # noqa: E402
import xmd             # noqa: E402
import xrg             # noqa: E402
import xsa             # noqa: E402
import xtc             # noqa: E402
import xtx             # noqa: E402
import xwc             # noqa: E402
import xw              # noqa: E402

ROOT = os.environ.get('ENCLAVE_ROOT', r'Sbz1')

CAMPAIGN = os.path.join(ROOT, 'Worlds', 'Campaign.XW')
WALL = os.path.join(ROOT, 'Worlds', 'the_great_wall.xw')
VATAR = os.path.join(ROOT, 'Models', 'Players', 'Vatar', 'Vatar.xmd')
DRAGONFLY = os.path.join(ROOT, 'Models', 'World', 'Stuff', 'Dragonfly.xmd')
SHIELD = os.path.join(ROOT, 'Models', 'Weapons', 'ZuranasShield.xmd')
WOLF = os.path.join(ROOT, 'Anim', 'Wolf.xsa')
TESTPOSE = os.path.join(ROOT, 'Anim', 'TestPose.xsa')
XTC = os.path.join(ROOT, 'CompiledTextures.xtc')
WAVES0 = os.path.join(ROOT, 'Waves_0.xwc')
WAVES3 = os.path.join(ROOT, 'Waves_3.xwc')
SKY = os.path.join(ROOT, 'skies', 'Surf_Sky_Default.xtx')
SKY_XRG = os.path.join(ROOT, 'skies', 'Sky_Default.xrg')
XRG_TEXT = os.path.join(ROOT, 'registry', 'RpgMisc.xrg')
XRG_UTF16 = os.path.join(ROOT, 'Dialogues', 'DM05.xrg')


def _need(path):
    if not os.path.exists(path):
        raise AssertionError('required test asset missing: %s' % path)


# --------------------------------------------------------------------------
# container
# --------------------------------------------------------------------------
def test_container_directory_is_exact_multiple():
    """The directory is (dataOffset - dirOffset) bytes, a whole number of records."""
    for path in (CAMPAIGN, VATAR, DRAGONFLY, WOLF, SHIELD):
        _need(path)
        df = mosdf.DataFile(path)
        end = df.data_offset if df.data_offset else df.size
        span = end - df.dir_offset
        assert span > 0 and span % mosdf.RECORD_SIZE == 0, path
        assert len(df.entries) == span // mosdf.RECORD_SIZE
        assert df.magic == mosdf.MAGIC


def test_container_dir_last_files():
    """Large streamed files write the directory last; dataOffset is then 0."""
    _need(XTC)
    df = mosdf.DataFile(XTC, header_only=False)
    assert df.data_offset == 0
    assert df.layout == 'dir-last'
    assert len(df.entries) == 2
    assert [e.name for e in df.entries] == ['TEXTURES', 'IMAGEDIRECTORY5']


def test_container_tree_is_reachable():
    """Every entry must be reachable from a root through child/next."""
    _need(CAMPAIGN)
    df = mosdf.DataFile(CAMPAIGN)
    reached = {e.record_offset for e, _d in df.walked}
    assert reached == {e.record_offset for e in df.entries}


def test_container_section_data_inside_file():
    _need(WALL)
    df = mosdf.DataFile(WALL)
    for e in df.entries:
        assert e.offset + e.size <= df.size, (e.name, e.offset, e.size)


# --------------------------------------------------------------------------
# worlds
# --------------------------------------------------------------------------
def test_xw_campaign_counts():
    _need(CAMPAIGN)
    _df, info = xw.parse(CAMPAIGN)
    assert info['planes'] == 124
    assert info['vertices'] == 336
    assert info['vertex_indices'] == 416
    assert info['faces'] == 24 and info['face_indices'] == 24
    assert info['bsp_nodes'] == 68
    assert info['portals'] == 80 and info['portal_indices'] == 160
    assert len(info['entities']) == 7
    assert info['entity_classes'].get('WORLDSPAWN') == 1


def test_xw_element_sizes_match_counts():
    """size == count * element size for the fixed-stride sections.

    BSPNODES is the one section whose record size differs between files
    (16 bytes in the big levels, 20 bytes in Campaign.XW) - the level version
    stamp selects the variant - so it is only checked for a known stride.
    """
    _need(WALL)
    df = mosdf.DataFile(WALL)
    # Two level generations exist: the newer one has EDGES and 88-byte FACES,
    # the older one has 28-byte FACES and no EDGES.  BSPNODES is 16 or 20 bytes.
    expected = {'VERTICES': 12, 'PLANES': 16, 'MAPPINGS': 32,
                'PORTALINDICES': 2, 'VERTEXINDICES': 4, 'FACEINDICES': 4,
                'PORTALLEAVES2': 66, 'MEDIUMS': 104, 'EDGES': 68,
                'NAVGRAPH_NODES': 10, 'TILETILES': 128}
    variable = {'FACES': (28, 88), 'BSPNODES': (16, 20), 'TILES': (3, 18)}
    checked = 0
    for e in df.entries:
        if e.name in expected and e.count:
            assert e.size == e.count * expected[e.name], (e.name, e.size, e.count)
            checked += 1
        if e.name in variable and e.count:
            assert e.size // e.count in variable[e.name], (e.name, e.size, e.count)
            checked += 1
    assert checked > 10


def test_xw_big_level_entity_attributes():
    _need(WALL)
    _df, info = xw.parse(WALL)
    assert len(info['entities']) > 700
    keys = {k for e in info['entities'] for k, _v in e['attrib_order']}
    assert 'CLASSNAME' in keys and 'ORIGIN' in keys
    # every entity must carry a CLASSNAME
    assert all(e['classname'] for e in info['entities'])


def test_xw_texture_references_are_non_empty():
    _need(CAMPAIGN)
    _df, info = xw.parse(CAMPAIGN)
    assert set(info['texture_names']) == {'*NODRAW', '*PHYSICAL'}


# --------------------------------------------------------------------------
# models
# --------------------------------------------------------------------------
def test_xmd_skeleton_and_bounds():
    _need(VATAR)
    _df, info = xmd.parse(VATAR, include_geometry=False)
    assert info['bone_count'] == 32
    assert len(info['material_names']) == 20
    b = info['bound']
    assert all(b['min'][i] <= b['max'][i] for i in range(3))


def test_xmd_plain_mesh_topology():
    """Uncompressed meshes: document what the index buffer really indexes.

    Verified invariant: TRIANGLES and PRIMITIVES indices stay below the
    TVERTEXFRAMES record count (the UV array), NOT below the VERTEXFRAMES
    level count - i.e. the draw index space is the textured-vertex array.
    Which array supplies the matching positions is still unresolved, so this
    test pins the *verified* facts only.
    """
    _need(DRAGONFLY)
    _df, info = xmd.parse(DRAGONFLY)
    assert info['mesh_mode'] == 'plain'
    lods = info['mesh']['lods']
    assert len(lods) == 4
    for lod in lods:
        for c in lod['clusters']:
            assert len(c['positions']) > 0 and len(c['triangles']) > 0
            nuv = len(c['uvs'])
            assert nuv > 0
            for tri in c['triangles']:
                assert max(tri) < nuv, (max(tri), nuv)
            for prim in c.get('primitives', []):
                assert max(prim['indices']) < nuv, (max(prim['indices']), nuv)
    # LOD chain must shrink: 330 -> 264 -> 152 -> 76 VERTEXFRAMES records
    counts = [len(lod['clusters'][0]['positions']) for lod in lods]
    assert counts == sorted(counts, reverse=True)
    assert counts[0] == 330


def test_xmd_compressed_header():
    _need(SHIELD)
    _df, info = xmd.parse(SHIELD)
    assert info['mesh_mode'] == 'compressed'
    m = info['mesh']
    assert m['version'] == '0x0101'
    assert m['decompressed_size'] > m['size']          # it really is compressed
    assert m['chunk_tag_offset'] >= 0
    assert m['directory_size'] == 0x1e
    assert m['decompressed_size'] == 958


# --------------------------------------------------------------------------
# animation
# --------------------------------------------------------------------------
def test_xsa_header_offsets():
    for path, decomp in ((WOLF, 1140), (TESTPOSE, 200)):
        _need(path)
        _df, info = xsa.parse(path)
        a = info['animation_set']
        assert a['version'] == '0x0101'
        assert a['directory_size'] == 0x1e
        assert a['decompressed_size'] == decomp
        offs = a['section_offsets']
        assert all(offs[i] < offs[i + 1] for i in range(3))
        assert offs[0] > a['directory_size'] and offs[-1] < decl_max(a, decomp)
        assert a['chunk_tags'] >= 1
        assert a['chunk_tag_offset'] == a['directory_size']


def decl_max(_a, decomp):
    return decomp


# --------------------------------------------------------------------------
# texture bank
# --------------------------------------------------------------------------
def test_xtc_directory_and_mip_tables():
    """Mip tables and the two mip-header variants must be perfectly consistent.

    Verified for all 42,612 mip blocks:
      * the table is immediately followed by mip 0
      * nextMipOffset - thisMipOffset == blockSize + 0x18
      * variant A (hdr[1] == 0x5000): 0x28-byte header, pixels = blockSize-0x10
      * variant B (otherwise):        0x18-byte header, pixels = blockSize
    """
    _need(XTC)
    bank, res = xtc.parse(XTC)
    assert res['texture_count'] == 4857 == res['directory_records']
    mips = 0
    for t in bank.textures:
        assert 1 <= t.mip_count <= 24, t.name
        assert len(t.mips) == t.mip_count, t.name
        assert t.mips[0]['offset'] == t.mip_table_offset + 4 * t.mip_count, t.name
        prev = None
        for i, m in enumerate(t.mips):
            mips += 1
            assert m['width'] >= 1 and m['height'] >= 1
            assert m['variant'] in ('A', 'B')
            assert m['pixel_offset'] + m['pixel_bytes'] <= bank.df.size
            if m['variant'] == 'A':
                assert m['block_size'] == m['pixel_bytes'] + 0x10
                assert m['pixel_offset'] == m['offset'] + 0x28
            else:
                assert m['block_size'] == m['pixel_bytes']
                assert m['pixel_offset'] == m['offset'] + 0x18
            if i + 1 < len(t.mips):
                stride = t.mips[i + 1]['offset'] - m['offset']
                assert stride == m['block_size'] + 0x18, (t.name, i, stride)
            if prev is not None:
                assert m['width'] <= prev['width'] and m['height'] <= prev['height']
            prev = m
    assert mips > 42000


def test_xtc_formats_and_dxt_roundtrip():
    _need(XTC)
    bank, _res = xtc.parse(XTC)
    for t in bank.textures:
        assert t.format_id in (0x20, 0x800, 0x2000, 0x40), hex(t.format_id)
    # DXT1 texture: the 1x1 mip must match the average of mip 0 within 12/255
    tex = [t for t in bank.textures if t.name == 'CONSOLE_BG'][0]
    codec, w, h, rgba = bank.to_rgba(tex, 0)
    assert codec == 'dxt1' and (w, h) == (256, 256)
    avg = [sum(rgba[i + k] for i in range(0, len(rgba), 4)) / (w * h)
           for k in range(3)]
    _c, _w, _h, tiny = bank.to_rgba(tex, len(tex.mips) - 1)
    assert len(tiny) == 4
    for k in range(3):
        assert abs(tiny[k] - avg[k]) < 12, (tiny[k], avg[k])
    # alpha of a DXT5 texture must actually vary on a sprite with a mask
    tex5 = [t for t in bank.textures if t.format_id == 0x800][0]
    _c, _w, _h, rgba5 = bank.to_rgba(tex5, 0)
    alphas = {rgba5[i] for i in range(3, len(rgba5), 4)}
    assert len(alphas) > 1


def test_xtc_png_writer():
    _need(XTC)
    bank, _res = xtc.parse(XTC)
    tex = [t for t in bank.textures if t.name == 'CROSS0'][0]
    codec, w, h, rgba = bank.to_rgba(tex, 0)
    assert codec == 'dxt5' and (w, h) == (32, 32)
    out = os.path.join(tempfile.gettempdir(), 'enclave_test_cross0.png')
    xtc.write_png(out, w, h, rgba)
    blob = open(out, 'rb').read()
    assert blob[:8] == b'\x89PNG\r\n\x1a\n'
    assert b'IHDR' in blob and b'IEND' in blob
    assert len(blob) > 200


# --------------------------------------------------------------------------
# audio
# --------------------------------------------------------------------------
def test_xwc_sample_table_chains():
    for path in (WAVES0, WAVES3):
        _need(path)
        _df, info = xwc.parse(path)
        assert info['format_version'] == 3
        assert info['sample_count'] > 0
        samples = info['samples']
        assert len(samples) == info['sample_count']
        for a, b in zip(samples, samples[1:]):
            assert a['data_offset'] + a['data_size'] == b['data_offset'], \
                (a['name'], b['name'])
        for s in samples:
            # the very last sample overruns the WAVEDATA entry by a constant
            # 48 bytes (the writer excludes a trailing pad); anything larger
            # would mean a table-parse regression
            assert s['data_offset'] + s['data_size'] <= info['wave_data_bytes'] + 64
            assert s['name']


def test_xwc_codec_is_vorbis():
    for path in (WAVES0, WAVES3):
        _need(path)
        _df, info = xwc.parse(path)
        assert 'Vorbis' in info['codec_guess']
        ev = info['codec_evidence']
        assert ev['channels'] in (1, 2)
        assert ev['sample_rate'] in (22050, 44100)
        assert ev['version'] == 0


def test_xwc_ogg_reframing_is_valid():
    """Every sample can be turned into a playable .ogg (all CRCs must check out).

    The engine keeps the Vorbis identification header unframed and then stores
    standard Ogg pages verbatim; synthesising the BOS page must therefore yield
    a stream whose page CRCs all validate.
    """
    _need(WAVES0)
    df, info = xwc.parse(WAVES0)
    data = df.find('WAVEDATA')
    checked = 0
    for s in info['samples'][:5]:
        blob = df.data[data.offset + s['data_offset']:
                       data.offset + s['data_offset'] + s['data_size']]
        ogg, oinfo = xwc.export_ogg(blob)
        assert ogg[:4] == b'OggS'
        assert oinfo['channels'] in (1, 2)
        npages, nbad = xwc.verify_ogg(ogg)
        assert nbad == 0, (s['name'], nbad)
        assert npages >= 2
        assert oinfo['dropped_trailer_bytes'] == 48
        checked += 1
    assert checked == 5


# --------------------------------------------------------------------------
# text formats
# --------------------------------------------------------------------------
def test_xrg_block_structure():
    _need(SKY_XRG)
    info = xrg.parse(SKY_XRG)
    assert info['encoding'] == 'text'
    top = info['statements']
    assert len(top) == 1 and top[0].name == 'skytrack'
    layers = [c for c in top[0].children if c.name == 'skylayer']
    assert len(layers) == 2
    keys = [k for lay in layers for k in lay.children if k.name == 'key']
    assert len(keys) == 2
    surf = [a for k in keys for a in k.children if a.name == 'surface']
    assert [s.args[0] for s in surf] == ['sky_default_clear',
                                         'sky_default_clouds01']


def test_xrg_encodings():
    _need(XRG_TEXT)
    a = xrg.parse(XRG_TEXT)
    assert a['encoding'] == 'text'
    assert a['statements'][0].name == 'item_grappler'
    _need(XRG_UTF16)
    b = xrg.parse(XRG_UTF16)
    assert b['encoding'] == 'text'
    assert b['text_encoding'] == 'utf-16-le'
    assert b['statements'][0].name == 'dialogue'


def test_xtx_surfaces_and_textures():
    _need(SKY)
    info = xtx.parse(SKY)
    assert info['xr_parse'] == '0'
    assert info['ogr_name'] == 'Sky_Default'
    names = [s['name'] for s in info['surfaces']]
    assert 'sky_default_clear' in names
    assert len(info['textures']) >= 5
    box = [s for s in info['surfaces'] if s['name'] == 'sky_default_box'][0]
    # cube-map textures are ';' separated inside a single field
    assert len(box['layers'][0]['textures']) == 6


# --------------------------------------------------------------------------
# whole-install pipeline
# --------------------------------------------------------------------------
def test_dump_tool_survey_has_no_failures():
    _need(CAMPAIGN)
    import json
    import dump_tool
    out = os.path.join(tempfile.gettempdir(), 'enclave_test_survey.json')
    dump_tool.main(['--root', ROOT, '--out', out])
    survey = json.load(open(out, encoding='utf-8'))
    assert survey['failures'] == []
    assert survey['formats']['xw']['files'] >= 148
    assert survey['formats']['xtc']['textures'] == 4857
    assert survey['formats']['xw']['vertices'] > 1000000
    assert survey['totals']['bytes'] > 1000000000


# --------------------------------------------------------------------------
# runner
# --------------------------------------------------------------------------
def main():
    tests = [(name, fn) for name, fn in sorted(globals().items())
             if name.startswith('test_') and callable(fn)]
    passed = failed = skipped = 0
    failures = []
    print('Enclave format tests  (assets: %s)\n' % ROOT)
    for name, fn in tests:
        try:
            fn()
        except AssertionError as exc:
            if 'required test asset missing' in str(exc):
                skipped += 1
                print(' SKIP %-46s %s' % (name[5:], exc))
            else:
                failed += 1
                failures.append((name, exc))
                print(' FAIL %-46s %s' % (name[5:], exc))
        except Exception as exc:                            # noqa: BLE001
            failed += 1
            failures.append((name, exc))
            print(' ERROR %-45s %s: %s' % (name[5:], type(exc).__name__, exc))
        else:
            passed += 1
            print(' ok   %s' % name[5:])
    print('\n%d passed, %d failed, %d skipped' % (passed, failed, skipped))
    if failures:
        print('\nfailures:')
        for name, exc in failures:
            print('  %s: %s' % (name, exc))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
