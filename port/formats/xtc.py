"""xtc.py -- Enclave compiled texture bank (Sbz1\\CompiledTextures.xtc).

The bank is a MOS DATAFILE2.0 container with exactly two entries:

    TEXTURES         the pixel data: per-texture mip tables + mip blocks
    IMAGEDIRECTORY5  fixed-format directory: one record per texture

IMAGEDIRECTORY5 record (variable length because of the name):

    +0x00 i32   -1                 record sentinel
    +0x04 u32    0
    +0x08 u32    nameLen
    +0x0c char   name[nameLen]     padded with 0x20 to a 4-byte boundary
    then 9 dwords:
      [0] u32  0
      [1] u32  mipCount
      [2] u32  0x200               constant
      [3] u32  0x5000              constant
      [4] u32  mip0 blockSize       (0x10 + mip0 pixel bytes)
      [5] u32  width
      [6] u32  height
      [7] u32  formatId             (0x20, 0x800, 0x2000, 0x40 ...)
      [8] u32  mipTableOffset       absolute file offset of the mip table
      [9] u32  0x00130102           constant in this build

Mip table at mipTableOffset: mipCount * u32 absolute file offsets.
The first offset always equals mipTableOffset + 4 * mipCount, i.e. the table
is immediately followed by mip 0.  This was validated on all 4857 textures.

Mip block (0x28-byte header + pixels):

    +0x00 u32 0x200       constant
    +0x04 u32 0x5000      constant
    +0x08 u32 blockSize   0x10 + pixelBytes
    +0x0c u32 width
    +0x10 u32 height
    +0x14 u32 formatId    (0x20 = DXT1, 0x800 = DXT5, ...)
    +0x18 u32 0
    +0x1c u32 pixelBytes
    +0x20 u32 0
    +0x24 u32 16          constant
    +0x28 pixels

Usage:
    python xtc.py [--png NAME] [--formats] [--list N]
"""

import argparse
import struct
import sys
import zlib

import mosdf

SENTINEL = b'\xff\xff\xff\xff\x00\x00\x00\x00'

# format id -> (name, bits per pixel, decoder)
FORMATS = {
    0x20:   ('DXT1', 4, 'dxt1'),
    0x2000: ('DXT1b', 4, 'dxt1'),
    0x800:  ('DXT5', 8, 'dxt5'),
    0x40:   ('RGBA32', 32, 'rgba32'),
}

# Two mip header variants exist.  hdr[1] selects them:
#   A: hdr[1] == 0x5000 -> 0x28-byte header, pixelBytes = blockSize - 0x10
#   B: hdr[1] != 0x5000 -> 0x18-byte header, pixelBytes = blockSize
# Both use the same stride rule: nextMip - thisMip == blockSize + 0x18.
HDR_A_MARKER = 0x5000
HDR_A_SIZE = 0x28
HDR_B_SIZE = 0x18


class Texture(object):
    __slots__ = ('name', 'mip_count', 'width', 'height', 'format_id',
                 'mip_table_offset', 'mips', 'dir_offset', 'block_size')

    def __repr__(self):
        return '<Texture %s %dx%d mips=%d fmt=0x%x>' % (
            self.name, self.width, self.height, self.mip_count, self.format_id)


# --------------------------------------------------------------------------
# DXT decoding
# --------------------------------------------------------------------------
def _rgb565(c):
    r = (c >> 11) & 0x1f
    g = (c >> 5) & 0x3f
    b = c & 0x1f
    return ((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2))


def _mix(a, b, wa, wb, denom):
    return tuple((a[i] * wa + b[i] * wb) // denom for i in range(3))


def decode_dxt(src, level_w, level_h, four_cc):
    """Return RGBA bytes (level_w*level_h*4). Handles DXT1 and DXT5."""
    bw = max(1, (level_w + 3) // 4)
    bh = max(1, (level_h + 3) // 4)
    out = bytearray(level_w * level_h * 4)
    p = 0
    for by in range(bh):
        for bx in range(bw):
            if four_cc == 'dxt5':
                a0, a1 = src[p], src[p + 1]
                abits = int.from_bytes(src[p + 2:p + 8], 'little')
                p += 8
                if a0 > a1:
                    table = [a0, a1] + [((7 - i) * a0 + i * a1) // 7
                                        for i in range(1, 7)]
                else:
                    table = ([a0, a1] + [((5 - i) * a0 + i * a1) // 5
                                         for i in range(1, 5)] + [0, 255])
            else:
                table = None
            c0, c1, bits = struct.unpack_from('<HHI', src, p)
            p += 8
            r0, g0, b0 = _rgb565(c0)
            r1, g1, b1 = _rgb565(c1)
            if four_cc == 'dxt1' and c0 <= c1:
                pal = [(r0, g0, b0, 255), (r1, g1, b1, 255),
                       ((r0 + r1) // 2, (g0 + g1) // 2, (b0 + b1) // 2, 255),
                       (0, 0, 0, 0)]
            else:
                pal = [(r0, g0, b0, 255), (r1, g1, b1, 255),
                       ((2 * r0 + r1) // 3, (2 * g0 + g1) // 3, (2 * b0 + b1) // 3, 255),
                       ((r0 + 2 * r1) // 3, (g0 + 2 * g1) // 3, (b0 + 2 * b1) // 3, 255)]
            for i in range(16):
                px = (bits >> (2 * i)) & 3
                by_i, bx_i = i // 4, i % 4
                x, y = bx * 4 + bx_i, by * 4 + by_i
                if x >= level_w or y >= level_h:
                    continue
                r, g, b, a = pal[px]
                if table is not None:
                    a = table[(abits >> (3 * i)) & 0x7]
                o = (y * level_w + x) * 4
                out[o:o + 4] = bytes((r, g, b, a))
    return bytes(out)


# --------------------------------------------------------------------------
# PNG writing (no external deps)
# --------------------------------------------------------------------------
def write_png(path, width, height, rgba):
    def chunk(tag, data):
        return (struct.pack('>I', len(data)) + tag + data +
                struct.pack('>I', zlib.crc32(tag + data) & 0xffffffff))
    stride = width * 4
    raw = b''.join(b'\x00' + bytes(rgba[y * stride:(y + 1) * stride])
                   for y in range(height))
    png = (b'\x89PNG\r\n\x1a\n' +
           chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 6, 0, 0, 0)) +
           chunk(b'IDAT', zlib.compress(raw, 6)) +
           chunk(b'IEND', b''))
    with open(path, 'wb') as f:
        f.write(png)


# --------------------------------------------------------------------------
# bank parsing
# --------------------------------------------------------------------------
class TextureBank(object):
    def __init__(self, path):
        self.path = path
        self.df = mosdf.DataFile(path)
        self.textures_entry = self.df.find('TEXTURES')
        self.dir_entry = self.df.find('IMAGEDIRECTORY5')
        if self.textures_entry is None or self.dir_entry is None:
            raise ValueError('%s: not a texture bank (missing TEXTURES/'
                             'IMAGEDIRECTORY5)' % path)
        self.textures = []
        self.warnings = self.df.warnings
        self._parse_directory()
        self._reef = None

    # --- directory ---
    def _parse_directory(self):
        blob = self.df.payload(self.dir_entry)
        base = self.dir_entry.offset
        starts = []
        i = 0
        n = len(blob)
        while True:
            j = blob.find(SENTINEL, i)
            if j < 0:
                break
            name_len, = struct.unpack_from('<I', blob, j + 8)
            if 0 < name_len <= 63 and j + 12 + name_len <= n:
                nm = blob[j + 12:j + 12 + name_len]
                if all(32 <= c < 127 for c in nm):
                    starts.append(j)
                    i = j + 12 + name_len
                    continue
            i = j + 4
        for k, s in enumerate(starts):
            limit = starts[k + 1] if k + 1 < len(starts) else n
            t = self._parse_record(blob, s, limit, base)
            if t is not None:
                self.textures.append(t)
        if self.dir_entry.count and len(self.textures) != self.dir_entry.count:
            self.warnings.append('IMAGEDIRECTORY5: header count=%d, parsed %d'
                                 % (self.dir_entry.count, len(self.textures)))

    def _parse_record(self, blob, s, limit, base):
        name_len, = struct.unpack_from('<I', blob, s + 8)
        name = blob[s + 12:s + 12 + name_len].decode('latin1')
        p = s + 12 + ((name_len + 3) & ~3)
        if p + 40 > limit:
            return None
        d = struct.unpack_from('<10I', blob, p)
        t = Texture()
        t.dir_offset = base + s
        t.name = name
        t.mip_count = d[1]
        t.block_size = d[4]
        t.width = d[5]
        t.height = d[6]
        t.format_id = d[7]
        t.mip_table_offset = d[8]
        t.mips = []
        if not (0 < t.mip_count <= 24) or t.mip_table_offset <= 0:
            self.warnings.append('%s: implausible directory record' % name)
            return t
        try:
            table = struct.unpack('<%dI' % t.mip_count,
                                  self._read(t.mip_table_offset, 4 * t.mip_count))
        except Exception:                                    # noqa: BLE001
            self.warnings.append('%s: mip table outside file' % name)
            return t
        if table[0] != t.mip_table_offset + 4 * t.mip_count:
            self.warnings.append('%s: mip table is not followed by mip0' % name)
        for off in table:
            if off + 0x28 > self.df.size:
                self.warnings.append('%s: mip offset 0x%x beyond EOF' % (name, off))
                break
            h = struct.unpack('<10I', self._read(off, 0x28))
            variant = 'A' if h[1] == HDR_A_MARKER else 'B'
            hdr_size = HDR_A_SIZE if variant == 'A' else HDR_B_SIZE
            block_size = h[2]
            pixel_bytes = (block_size - 0x10) if variant == 'A' else block_size
            t.mips.append({'offset': off, 'width': h[3], 'height': h[4],
                           'format_id': h[5], 'pixel_bytes': pixel_bytes,
                           'pixel_offset': off + hdr_size,
                           'block_size': block_size, 'variant': variant})
        return t

    def _read(self, off, n):
        with open(self.path, 'rb') as f:
            f.seek(off)
            return f.read(n)

    # --- pixel access ---
    def read_mip(self, tex, level):
        m = tex.mips[level]
        raw = self._read(m['pixel_offset'], m['pixel_bytes'])
        return raw

    def to_rgba(self, tex, level=0):
        m = tex.mips[level]
        raw = self.read_mip(tex, level)
        codec = FORMATS.get(m['format_id'], ('UNK', None, 'unknown'))[2]
        if codec in ('dxt1', 'dxt5'):
            return codec, m['width'], m['height'], decode_dxt(raw, m['width'],
                                                             m['height'], codec)
        if codec == 'rgba32':
            w, h = m['width'], m['height']
            want = w * h * 4
            if len(raw) < want:
                raise ValueError('%r: RGBA mip too short (%d < %d)'
                                 % (tex.name, len(raw), want))
            return codec, w, h, raw[:want]
        raise ValueError('unsupported texture format 0x%x on %r'
                         % (m['format_id'], tex.name))

    def stats(self):
        fmt = {}
        sizes = {}
        for t in self.textures:
            fmt[t.format_id] = fmt.get(t.format_id, 0) + 1
            key = '%dx%d' % (t.width, t.height)
            sizes[key] = sizes.get(key, 0) + 1
        return fmt, sizes


def parse(path, limit=None):
    bank = TextureBank(path)
    res = {
        'path': path,
        'file_size': bank.df.size,
        'texture_count': len(bank.textures),
        'directory_records': bank.dir_entry.count,
        'texture_bytes': bank.textures_entry.size,
        'directory_bytes': bank.dir_entry.size,
        'warnings': bank.warnings,
        'textures': bank.textures if limit is None else bank.textures[:limit],
    }
    fmt, sizes = bank.stats()
    res['format_histogram'] = fmt
    res['size_histogram'] = sizes
    return bank, res


def format_name(fid):
    return FORMATS.get(fid, ('UNK_0x%x' % fid, None, 'unknown'))[0]


def main(argv=None):
    ap = argparse.ArgumentParser(description='Parse the Enclave texture bank')
    ap.add_argument('path', nargs='?', default=r'Sbz1\CompiledTextures.xtc')
    ap.add_argument('--png', metavar='NAME', help='decode this texture to PNG')
    ap.add_argument('--out', default='texture.png')
    ap.add_argument('--level', type=int, default=0, help='mip level for --png')
    ap.add_argument('--list', type=int, default=0, help='list first N textures')
    a = ap.parse_args(argv)

    bank, res = parse(a.path)
    print('%s  %d bytes' % (res['path'], res['file_size']))
    print('  TEXTURES        %10d bytes' % res['texture_bytes'])
    print('  IMAGEDIRECTORY5 %10d bytes  header count=%d' %
          (res['directory_bytes'], res['directory_records']))
    print('  textures parsed : %d' % res['texture_count'])
    print('  formats         : %s' % ', '.join(
        '%s=0x%x:%d' % (format_name(k), k, v)
        for k, v in sorted(res['format_histogram'].items(), key=lambda kv: -kv[1])))
    print('  top sizes       : %s' % ', '.join(
        '%s=%d' % kv for kv in sorted(res['size_histogram'].items(),
                                      key=lambda kv: -kv[1])[:10]))
    if res['warnings']:
        print('  warnings        : %d (first: %s)' %
              (len(res['warnings']), res['warnings'][0]))
    if a.list:
        for t in bank.textures[:a.list]:
            print('    %-28s %4dx%-4d mips=%-2d fmt=0x%-5x off=0x%x' %
                  (t.name, t.width, t.height, t.mip_count, t.format_id,
                   t.mip_table_offset))
    if a.png:
        want = a.png.upper()
        cand = [t for t in bank.textures if t.name.upper() == want]
        if not cand:
            cand = [t for t in bank.textures if want in t.name.upper()]
        if not cand:
            print('no texture matching %r' % a.png)
            return 1
        tex = cand[0]
        codec, w, h, rgba = bank.to_rgba(tex, a.level)
        write_png(a.out, w, h, rgba)
        print('  wrote %s (%s %dx%d, %s, mip %d)' %
              (a.out, tex.name, w, h, codec, a.level))
    return 0


if __name__ == '__main__':
    sys.exit(main())
