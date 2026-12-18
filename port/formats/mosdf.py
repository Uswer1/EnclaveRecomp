"""mosdf.py -- reader for the Starbreeze "MOS DATAFILE2.0" container.

Every Enclave asset file (.xw .xmd .xsa .xwc .xfc .xsu, and the compiled
texture bank .xtc) is a single CDataFile archive using this container.
The engine side lives in MCCdyn.dll:

    CDataFile::Open / Create / BeginEntry / BeginSubDir / EndEntry /
    EndSubDir / GetNext / GetParent / HasSubDir / GetDirectory /
    GetEntryPos / GetEntrySize / GetEntryDataFileOffset /
    GetUserData / GetUserData2 / ReadEntry / PushPosition / PopPosition
    CDataFileNode::Read/Write, CDataFileNode2::Read/Write
    CDataFile::DecompressDataFile (CDiskUtil)

Container layout (all little endian, verified on 1,000+ real files):

  0x00  char  magic[16]      "MOS DATAFILE2.0\\0"
  0x10  u64   reserved        always 0
  0x18  u64   dir_offset      byte offset of the directory
  0x20  u64   data_offset     0 => directory was written last (streaming file);
                              otherwise the first entry's data starts here
  0x28  u64   reserved        always 0

  directory: array of 0x30-byte records, each

  0x00  char  name[16]        NUL padded, truncated to 15 chars + NUL
  0x10  u32   userData        CDataFile::GetUserData()   (free use per entry)
  0x14  u32   userData2       CDataFile::GetUserData2()
  0x18  u32   next            file offset of the next sibling record, 0 = end
  0x1c  u32   child           file offset of the first child record, 0 = none
  0x20  u32   data_offset     offset of this entry's data within the file
  0x24  u32   data_size       byte length of this entry's data
  0x28  u32   userData        (same slot pair as above; see note)
  0x2c  u32   userData2

NOTE on 0x28/0x2c: the record is 0x30 bytes and the two trailing dwords are
reported by the API as GetUserData()/GetUserData2(); the layout above lists
them twice to show where they sit relative to next/child.  The record is:

  0x00 name[16] | 0x10 u32 ud | 0x14 u32 ud2 | 0x18 u32 next | 0x1c u32 child
  0x20 u32 dataOff | 0x24 u32 dataSize | 0x28 u32 ud_dup | 0x2c u32 ud2_dup

In every observed file 0x28/0x2c hold the values documented per-format; some
formats use 0x28 as an element count and 0x2c as a stride/flag word.

The directory is a tree: the entry list is addressed from
`roots` (records that nobody points at) and each record chains its
children through `child` then follows `next` for siblings.
"""

import struct

MAGIC = b'MOS DATAFILE2.0\x00'
RECORD_SIZE = 0x30
HEADER_SIZE = 0x30


class MosError(Exception):
    pass


class Entry(object):
    """One directory record."""

    __slots__ = ('index', 'name', 'tag', 'unk14', 'next', 'child', 'offset',
                 'size', 'count', 'flags', 'record_offset', 'parent_index')

    def __init__(self, **kw):
        for k in self.__slots__:
            setattr(self, k, kw.get(k))
        self.parent_index = kw.get('parent_index')

    def __repr__(self):
        return '<Entry %s off=0x%x size=0x%x>' % (self.name, self.offset, self.size)


class DataFile(object):
    """Parsed MOS DATAFILE2.0 container."""

    def __init__(self, path, header_only=False):
        self.path = path
        with open(path, 'rb') as f:
            self.data = f.read()
        self.size = len(self.data)
        self.warnings = []
        self._parse_header()
        if not header_only:
            self._parse_directory()
            self._build_tree()

    # ---------------- header ----------------
    def _parse_header(self):
        d = self.data
        if len(d) < HEADER_SIZE:
            raise MosError('file shorter than 0x30-byte header (%d bytes)' % len(d))
        self.magic = d[:16]
        if self.magic != MAGIC:
            raise MosError('bad magic %r' % self.magic)
        self.zero10, = struct.unpack_from('<Q', d, 0x10)
        self.dir_offset, self.data_offset = struct.unpack_from('<QQ', d, 0x18)
        self.zero28, = struct.unpack_from('<Q', d, 0x28)
        for field, val in (('reserved@0x10', self.zero10), ('reserved@0x28', self.zero28)):
            if val != 0:
                self.warnings.append('%s = 0x%x (expected 0)' % (field, val))
        if self.dir_offset > self.size:
            raise MosError('dir_offset 0x%x beyond EOF 0x%x' % (self.dir_offset, self.size))
        self.layout = 'dir-first' if self.data_offset else 'dir-last'

    # ---------------- directory ----------------
    def _parse_directory(self):
        end = self.data_offset if self.data_offset else self.size
        span = end - self.dir_offset
        if span < 0 or span % RECORD_SIZE:
            raise MosError('directory span 0x%x is not a multiple of 0x30' % span)
        n = span // RECORD_SIZE
        self.entries = []
        self.by_record_offset = {}
        for i in range(n):
            o = self.dir_offset + i * RECORD_SIZE
            name = self.data[o:o + 16].split(b'\x00')[0].decode('latin1')
            tag, unk14, nxt, ch, off, sz, cnt, flags = struct.unpack_from(
                '<8I', self.data, o + 0x10)
            e = Entry(index=i, name=name, tag=tag, unk14=unk14, next=nxt, child=ch,
                      offset=off, size=sz, count=cnt, flags=flags, record_offset=o)
            self.entries.append(e)
            self.by_record_offset[o] = e
        self.directory_end = end
        # sanity: every record pointer must land on a record boundary
        for e in self.entries:
            for label, ptr in (('next', e.next), ('child', e.child)):
                if ptr and ptr not in self.by_record_offset:
                    self.warnings.append('%s.%s -> 0x%x is not a directory record'
                                         % (e.name, label, ptr))
            if e.size and (e.offset < HEADER_SIZE or e.offset + e.size > self.size):
                self.warnings.append('%s data 0x%x+0x%x outside file' % (e.name, e.offset, e.size))

    def _build_tree(self):
        pointed = set()
        for e in self.entries:
            if e.next and e.next in self.by_record_offset:
                pointed.add(e.next)
            if e.child and e.child in self.by_record_offset:
                pointed.add(e.child)
        self.roots = [e for e in self.entries if e.record_offset not in pointed]
        # depth-first walk, remembering parents
        self.walked = []
        seen = set()

        def walk(rec_offset, depth):
            while rec_offset:
                e = self.by_record_offset.get(rec_offset)
                if e is None or e.record_offset in seen:
                    return
                seen.add(e.record_offset)
                self.walked.append((e, depth))
                if e.child:
                    walk(e.child, depth + 1)
                rec_offset = e.next

        for r in self.roots:
            walk(r.record_offset, 0)
        # anything unreachable (cycle damage) is appended flat
        for e in self.entries:
            if e.record_offset not in seen:
                self.walked.append((e, 0))
                self.warnings.append('entry %r unreachable from any root' % e.name)

    # ---------------- access ----------------
    def payload(self, entry):
        """Return the raw bytes of an entry's data (empty for size 0)."""
        if not entry.size:
            return b''
        return self.data[entry.offset:entry.offset + entry.size]

    def find(self, name):
        for e in self.entries:
            if e.name == name:
                return e
        return None

    def find_all(self, name):
        return [e for e in self.entries if e.name == name]

    def descendants(self, entry):
        """Entries below `entry` in the directory tree (depth first)."""
        out = []
        seen = set()

        def walk(rec_offset):
            while rec_offset:
                e = self.by_record_offset.get(rec_offset)
                if e is None or e.record_offset in seen:
                    return
                seen.add(e.record_offset)
                out.append(e)
                if e.child:
                    walk(e.child)
                rec_offset = e.next
        if entry.child:
            walk(entry.child)
        return out

    def find_in(self, entry, name):
        for e in self.descendants(entry):
            if e.name == name:
                return e
        return None

    def names(self):
        return [e.name for e in self.entries]

    def element_size(self, entry):
        """size/count when the ratio is an exact positive integer, else None."""
        if entry.size and entry.count:
            q, r = divmod(entry.size, entry.count)
            if r == 0 and q:
                return q
        return None

    # ---------------- reporting ----------------
    def header_summary(self):
        return {
            'path': self.path,
            'size': self.size,
            'layout': self.layout,
            'dir_offset': self.dir_offset,
            'data_offset': self.data_offset,
            'entry_count': len(self.entries),
            'roots': [e.name for e in self.roots],
            'warnings': self.warnings,
        }

    def dump(self, out=print, max_bytes=0, only=None):
        out('%s  (%d bytes, %s, %d directory records)' %
            (self.path, self.size, self.layout, len(self.entries)))
        out('  dir_offset=0x%-8x data_offset=0x%-8x roots=%s' %
            (self.dir_offset, self.data_offset, [e.name for e in self.roots]))
        for e, depth in self.walked:
            if only and e.name not in only:
                continue
            es = self.element_size(e)
            extra = ''
            if e.count or e.flags:
                extra = ' count=%d flags=0x%x' % (e.count, e.flags)
                if es:
                    extra += ' elem=%d' % es
            out('  %s%-16s off=0x%08x size=0x%08x%s' %
                ('  ' * depth, e.name, e.offset, e.size, extra))
            if max_bytes and e.size:
                n = min(e.size, max_bytes)
                for i in range(0, n, 16):
                    chunk = self.data[e.offset + i:e.offset + i + 16]
                    out('      %08x  %-48s %s' % (e.offset + i,
                        ' '.join('%02x' % b for b in chunk),
                        ''.join(chr(b) if 32 <= b < 127 else '.' for b in chunk)))


def open_datafile(path, header_only=False):
    return DataFile(path, header_only=header_only)


def sniff_magic(path):
    with open(path, 'rb') as f:
        return f.read(16)


if __name__ == '__main__':
    import sys
    for p in sys.argv[1:]:
        df = DataFile(p)
        df.dump()
        print()
