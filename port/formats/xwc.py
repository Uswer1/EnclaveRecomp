"""xwc.py -- Enclave audio banks (Sbz1\\Waves_*.xwc).

A .xwc is a MOS DATAFILE2.0 container (directory written last) with 5 entries:

    VERSION    size 0, count field = format version (3 in every bank)
    WAVEDATA   the raw sample bytes (starts with 2048 bytes of '1234567890...'
               filler, i.e. an unwritten/placeholder region)
    WAVEINFO   count * 24-byte records
    WAVEDESC   count *  8-byte records (purpose not yet proven)
    SFXDESC    variable-size sound descriptors (name, symbol, volume, priority)

WAVEINFO record (24 bytes, verified: offsets chain exactly through WAVEDATA):

    +0x00 u32  dataOffset   relative to the start of WAVEDATA
    +0x04 u32  dataSize     bytes of sample data
    +0x08 u32  nameLen
    +0x0c char name[12]     nameLen bytes, space padded

    record[k].dataOffset + record[k].dataSize == record[k+1].dataOffset

SFXDESC record (variable, verified on 13-entry banks):

    +0x00 u16  0x0102        record tag
    +0x02 u32  nameLen
    +0x06 char name[nameLen] space padded to a 4-byte boundary
    +??   u16  0x0001        second tag
    +??   u32  symLen
    +??   char symbol[symLen] (usually identical to name)
    ...        u16 volume, u32 flags, u16 priority, ...

Usage:
    python xwc.py FILE.xwc [--samples N] [--dump-sample N --out s.raw]
"""

import argparse
import struct
import sys

import mosdf

VERSION_ENTRY = 'VERSION'
DATA_ENTRY = 'WAVEDATA'
INFO_ENTRY = 'WAVEINFO'
DESC_ENTRY = 'WAVEDESC'
SFX_ENTRY = 'SFXDESC'

# classification of the first bytes of a sample
CODEC_HINTS = (
    (b'\xff\xfb', 'MPEG-1 Layer III (frame sync)'),
    (b'\xff\xf3', 'MPEG-2 Layer III (frame sync)'),
    (b'\xff\xf2', 'MPEG-2 Layer III (frame sync)'),
    (b'RIFF', 'RIFF/WAVE'),
    (b'OggS', 'Ogg Vorbis'),
    (b'\x00\x00\x00\x00', 'silence / raw PCM (leading zeros)'),
)


def decode_waveinfo(df, entry):
    """WAVEINFO: variable-length records (name is padded to 4, so stride varies).

        +0x00 u32 dataOffset (relative to WAVEDATA)
        +0x04 u32 dataSize
        +0x08 u32 nameLen
        +0x0c char name[nameLen] space padded to a 4-byte boundary
    """
    raw = df.payload(entry)
    out = []
    p = 0
    n = len(raw)
    while p + 12 <= n and len(out) < entry.count:
        off, size, nlen = struct.unpack_from('<III', raw, p)
        if off > 1 << 32 or p + 12 + nlen > n:
            break
        name = raw[p + 12:p + 12 + nlen].decode('latin1', 'replace')
        out.append({'index': len(out), 'data_offset': off, 'data_size': size,
                    'name': name})
        p += 12 + ((nlen + 3) & ~3)
    if len(out) != entry.count:
        df.warnings.append('WAVEINFO: parsed %d of %d records'
                           % (len(out), entry.count))
    return out


def decode_wavedesc(df, entry):
    raw = df.payload(entry)
    stride = entry.size // entry.count if entry.count else 8
    out = []
    for i in range(entry.count):
        rec = raw[i * stride:(i + 1) * stride]
        if len(rec) < 8:
            break
        a, b = struct.unpack_from('<II', rec, 0)
        out.append({'index': i, 'word0': a, 'word1': b})
    return out


def decode_sfxdesc(df, entry):
    """Walk the SFXDESC records.

    Record head (verified):
        +0x00 u16 0x0102   tag
        +0x02 u16 0
        +0x04 u32 nameLen
        +0x08 char name[nameLen] space padded to a 4-byte boundary
        +??   u16 0x0001   second tag
        +??   u32 symLen
        +??   char symbol[symLen]  (usually == name)
        +??   u16 volume, u32 flags, ... (tail fields not fully mapped)
    """
    raw = df.payload(entry)
    out = []
    p = 0
    n = len(raw)
    while p + 8 <= n:
        j = raw.find(b'\x02\x01\x00\x00', p)
        if j < 0 or j + 8 > n:
            break
        nlen, = struct.unpack_from('<I', raw, j + 4)
        if 0 < nlen <= 64 and j + 8 + nlen <= n:
            name = raw[j + 8:j + 8 + nlen].decode('latin1', 'replace')
            p = j + 8 + ((nlen + 3) & ~3)
            out.append({'index': len(out), 'offset': j, 'name': name})
        else:
            p = j + 2
    return out


def _autocorr(samples, lag=1):
    n = len(samples) - lag
    if n < 32:
        return 0.0
    mean = sum(samples) / float(len(samples))
    num = den1 = den2 = 0.0
    for i in range(n):
        a = samples[i] - mean
        b = samples[i + lag] - mean
        num += a * b
        den1 += a * a
        den2 += b * b
    if den1 <= 0 or den2 <= 0:
        return 0.0
    return num / (den1 ** 0.5 * den2 ** 0.5)


def parse_vorbis_id(blob):
    """Find and decode a Vorbis identification header inside a sample blob."""
    j = blob.find(b'\x01vorbis')
    if j < 0 or j + 30 > len(blob):
        return None
    h = blob[j:j + 30]
    version, = struct.unpack_from('<I', h, 7)
    channels = h[11]
    rate, = struct.unpack_from('<I', h, 12)
    br_max, br_nom, br_min = struct.unpack_from('<iii', h, 16)
    return {'id_offset': j, 'version': version, 'channels': channels,
            'sample_rate': rate, 'bitrate_nominal': br_nom,
            'prefix': blob[:j].hex(),
            'ogg_pages': blob.count(b'OggS')}


def guess_codec(blob):
    """Classify sample bytes.  Returns (label, evidence dict).

    The Enclave banks store **Ogg Vorbis** audio: every sample begins with a
    16-byte engine header followed by a standard Vorbis identification header
    ('\\x01vorbis').  The Ogg page layer is partially rewritten by the engine,
    so the packet payload is Vorbis but the container is not a plain .ogg.
    """
    v = parse_vorbis_id(blob)
    if v is not None:
        return ('Vorbis (ch=%d, %d Hz, ~%d bps), engine-reframed'
                % (v['channels'], v['sample_rate'], v['bitrate_nominal'])), v
    for pat, label in CODEC_HINTS:
        if blob.startswith(pat):
            return label, {}
    ev = {}
    if len(blob) >= 256:
        n = min(len(blob) // 2, 4096)
        s16 = struct.unpack('<%dh' % n, blob[:2 * n])
        a16 = _autocorr(s16)
        a8 = _autocorr(list(blob[:min(len(blob), 4096)]))
        ev = {'autocorr_int16': round(a16, 3), 'autocorr_uint8': round(a8, 3)}
        if a16 > 0.5:
            return 'raw PCM 16-bit LE (autocorr %.2f)' % a16, ev
        if a8 > 0.85:
            return 'raw PCM 8-bit unsigned (autocorr %.2f)' % a8, ev
        return ('compressed or non-PCM (autocorr int16=%.2f, u8=%.2f)'
                % (a16, a8), ev)
    for i in range(0, min(len(blob) - 1, 64)):
        if blob[i] == 0xFF and (blob[i + 1] & 0xE0) == 0xE0:
            return 'MPEG audio frame sync at +%d' % i, ev
    return 'unknown (sample too short)', ev


# --------------------------------------------------------------------------
# Vorbis -> .ogg re-framing
# --------------------------------------------------------------------------
_OGG_CRC_TABLE = None


def _ogg_crc_table():
    global _OGG_CRC_TABLE
    if _OGG_CRC_TABLE is None:
        tab = []
        for i in range(256):
            r = i << 24
            for _ in range(8):
                r = (((r << 1) ^ 0x04C11DB7) if (r & 0x80000000) else (r << 1)) & 0xffffffff
            tab.append(r)
        _OGG_CRC_TABLE = tab
    return _OGG_CRC_TABLE


def ogg_crc(buf):
    """Ogg page CRC: poly 0x04C11DB7, non-reflected, init 0, no final xor."""
    tab = _ogg_crc_table()
    c = 0
    for b in buf:
        c = ((c << 8) & 0xffffffff) ^ tab[((c >> 24) & 0xff) ^ b]
    return c


def _ogg_pages(blob, start):
    """Walk complete Ogg pages from `start`; returns (list_of_slices, end_offset)."""
    pages = []
    p = start
    while p + 27 <= len(blob) and blob[p:p + 4] == b'OggS':
        nseg = blob[p + 26]
        if p + 27 + nseg > len(blob):
            break
        body = sum(blob[p + 27:p + 27 + nseg])
        total = 27 + nseg + body
        if p + total > len(blob):
            break
        pages.append(blob[p:p + total])
        p += total
    return pages, p


def export_ogg(blob):
    """Rebuild a playable .ogg from one engine sample.

    The engine stores the Vorbis **identification header unframed** and then the
    remaining Ogg pages verbatim (their CRCs are valid - verified).  So we only
    have to synthesise page 0 (BOS page carrying the 30-byte ID header) with the
    same stream serial as the following pages.

    Returns (ogg_bytes, info dict).
    """
    v = parse_vorbis_id(blob)
    if v is None:
        raise ValueError('sample is not Vorbis')
    id_off = v['id_offset']
    id_header = blob[id_off:id_off + 30]
    pages, end = _ogg_pages(blob, id_off + 30)
    if not pages:
        raise ValueError('no Ogg pages after the identification header')
    serial = struct.unpack_from('<I', pages[0], 14)[0]
    # page 0: BOS page with one 30-byte packet
    page0 = bytearray(b'OggS' + bytes((0, 0x02)) + struct.pack('<q', 0) +
                      struct.pack('<I', serial) + struct.pack('<I', 0) +
                      b'\x00\x00\x00\x00' + bytes((1, 30)) + id_header)
    struct.pack_into('<I', page0, 22, ogg_crc(bytes(page0)))
    out = bytes(page0) + b''.join(pages)
    info = {'id_header_bytes': 30, 'pages': len(pages) + 1,
            'page_body_bytes': len(out), 'serial': serial,
            'dropped_trailer_bytes': len(blob) - end,
            'channels': v['channels'], 'sample_rate': v['sample_rate']}
    return out, info


def verify_ogg(ogg):
    """Recompute every page CRC; returns (n_pages, n_bad)."""
    pages, end = _ogg_pages(ogg, 0)
    bad = 0
    for pg in pages:
        stored = struct.unpack_from('<I', pg, 22)[0]
        tmp = bytearray(pg)
        tmp[22:26] = b'\x00\x00\x00\x00'
        if ogg_crc(bytes(tmp)) != stored:
            bad += 1
    return len(pages), bad


def parse(path):
    df = mosdf.DataFile(path)
    vex = df.find(VERSION_ENTRY)
    data = df.find(DATA_ENTRY)
    info_entry = df.find(INFO_ENTRY)
    desc = df.find(DESC_ENTRY)
    sfx = df.find(SFX_ENTRY)
    info = {
        'path': path,
        'file_size': df.size,
        'layout': df.layout,
        'entry_count': len(df.entries),
        'format_version': vex.count if vex else None,
        'wave_data_bytes': data.size if data else 0,
        'sample_count': info_entry.count if info_entry else 0,
        'warnings': df.warnings,
    }
    samples = decode_waveinfo(df, info_entry) if info_entry else []
    info['samples'] = samples
    info['descs'] = decode_wavedesc(df, desc) if desc else []
    info['sfx'] = decode_sfxdesc(df, sfx) if sfx else []

    # integrity: offsets must chain inside WAVEDATA
    prev_end = None
    problems = 0
    for s in samples:
        if s['data_offset'] + s['data_size'] > info['wave_data_bytes']:
            problems += 1
        if prev_end is not None and s['data_offset'] != prev_end:
            problems += 1
        prev_end = s['data_offset'] + s['data_size']
    info['chain_problems'] = problems

    if data is not None and samples:
        s = samples[0]
        blob = df.data[data.offset + s['data_offset']:
                       data.offset + s['data_offset'] + min(4096, s['data_size'])]
        info['first_sample_head'] = blob[:16].hex()
        codec, ev = guess_codec(blob); info['codec_guess'] = codec; info['codec_evidence'] = ev
    else:
        info['first_sample_head'] = ''
        info['codec_guess'] = 'n/a'
    info['total_sample_bytes'] = sum(s['data_size'] for s in samples)
    return df, info


def summary_lines(info):
    L = ['%-30s %10d bytes  version=%s  %d samples (%d bytes)' %
         (info['path'].split('\\')[-1], info['file_size'],
          info['format_version'], info['sample_count'], info['total_sample_bytes'])]
    L.append('    wavedata : %d bytes   first sample head %s' %
             (info['wave_data_bytes'], info['first_sample_head']))
    L.append('    codec    : %s' % info['codec_guess'])
    L.append('    sfx      : %d descriptors  %s' % (len(info['sfx']),
             ', '.join(s['name'] for s in info['sfx'][:6])))
    L.append('    samples  : %s' % ', '.join(
        '%s(%d)' % (s['name'], s['data_size']) for s in info['samples'][:6]))
    if info['chain_problems']:
        L.append('    WARN: %d WAVEINFO offset/size chain problems' %
                 info['chain_problems'])
    return L


def main(argv=None):
    ap = argparse.ArgumentParser(description='Parse Enclave .xwc audio banks')
    ap.add_argument('files', nargs='+')
    ap.add_argument('--samples', type=int, default=0, help='list N samples')
    ap.add_argument('--dump-sample', type=int, default=None, metavar='N')
    ap.add_argument('--ogg', type=int, default=None, metavar='N',
                    help='rebuild sample N as a playable .ogg')
    ap.add_argument('--out', default='sample.raw')
    a = ap.parse_args(argv)
    for path in a.files:
        df, info = parse(path)
        for line in summary_lines(info):
            print(line)
        if a.samples:
            for s in info['samples'][:a.samples]:
                print('      %-4d %-16s off=%-9d size=%-8d' %
                      (s['index'], s['name'], s['data_offset'], s['data_size']))
        if a.ogg is not None:
            s = info['samples'][a.ogg]
            data = df.find(DATA_ENTRY)
            blob = df.data[data.offset + s['data_offset']:
                           data.offset + s['data_offset'] + s['data_size']]
            ogg, oinfo = export_ogg(blob)
            with open(a.out, 'wb') as f:
                f.write(ogg)
            npages, nbad = verify_ogg(ogg)
            print('      wrote %s (%d bytes, %r): %s ch=%d %d Hz, '
                  '%d pages, %d bad CRC, dropped %d trailer bytes' %
                  (a.out, len(ogg), s['name'], 'vorbis', oinfo['channels'],
                   oinfo['sample_rate'], npages, nbad,
                   oinfo['dropped_trailer_bytes']))
        if a.dump_sample is not None:
            s = info['samples'][a.dump_sample]
            data = df.find(DATA_ENTRY)
            blob = df.data[data.offset + s['data_offset']:
                           data.offset + s['data_offset'] + s['data_size']]
            with open(a.out, 'wb') as f:
                f.write(blob)
            print('      wrote %s (%d bytes, sample %r)' %
                  (a.out, len(blob), s['name']))
        print()
    return 0


if __name__ == '__main__':
    sys.exit(main())


