"""Independent verification of the PNG the framebuffer-capture encoder produces.

The device capture (docs/evidence/fb_capture.md) writes fb_<n>.png through
glc_png_encode(); this decodes port/gles/build/png_check.png - written by
`python port/gles/test/build_test.py --png` - with Python's zlib and Pillow,
i.e. two implementations that share no code with the C encoder, and checks the
pixels against the same 4x3 test image.

    python port/gles/test/build_test.py --png
    python port/gles/tools/png_check.py
"""
import os
import sys
import zlib

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))       # port/gles/tools
GLES = os.path.dirname(HERE)                            # port/gles
PATH = os.path.join(GLES, "build", "png_check.png")

EXPECTED = [
    (0x7F, 0x7F, 0x7F, 0xFF), (0x00, 0x00, 0x00, 0xFF),
    (0xFF, 0x10, 0x20, 0xFF), (0x00, 0xFF, 0x00, 0x80),
    (0x11, 0x22, 0x33, 0xFF), (0x00, 0x00, 0x00, 0x00),
    (0x80, 0x80, 0x80, 0xFF), (0x7F, 0x7F, 0x7F, 0xFF),
    (0x01, 0x02, 0x03, 0x04), (0xFE, 0xFD, 0xFC, 0xFB),
    (0x7F, 0x7F, 0x7F, 0xFF), (0x00, 0x00, 0x00, 0xFF),
]


def main():
    if not os.path.isfile(PATH):
        print("missing %s; run: python port/gles/test/build_test.py --png" % PATH)
        return 2
    raw = open(PATH, "rb").read()
    print("file        : %s (%d bytes)" % (PATH, len(raw)))

    # structure with the standard library only: chunks, lengths, CRCs
    if raw[:8] != b"\x89PNG\r\n\x1a\n":
        print("FAIL: bad signature")
        return 1
    off = 8
    chunks = []
    idat = b""
    while off < len(raw):
        n = int.from_bytes(raw[off:off + 4], "big")
        ctype = raw[off + 4:off + 8]
        body = raw[off + 8:off + 8 + n]
        crc = int.from_bytes(raw[off + 8 + n:off + 12 + n], "big")
        if zlib.crc32(ctype + body) & 0xFFFFFFFF != crc:
            print("FAIL: bad CRC on %r" % ctype)
            return 1
        chunks.append((ctype.decode("ascii"), n))
        if ctype == b"IDAT":
            idat = body
        off += 12 + n
    print("chunks      : %s" % chunks)
    print("IDAT        : %d bytes, inflates to %d bytes"
          % (len(idat), len(zlib.decompress(idat))))

    im = Image.open(PATH)
    im.load()
    print("Pillow      : %s %s %s" % (im.format, im.size, im.mode))
    if im.size != (4, 3) or im.mode != "RGBA":
        print("FAIL: unexpected image (%s %s)" % (im.size, im.mode))
        return 1
    got = list(im.convert("RGBA").getdata())
    bad = [(i, g, e) for i, (g, e) in enumerate(zip(got, EXPECTED)) if g != e]
    if bad:
        print("FAIL: pixel mismatches: %s" % bad)
        return 1
    print("pixels      : all %d RGBA pixels match the C self-test image"
          % len(got))
    print("RESULT: the encoder output is a valid PNG that Pillow decodes exactly")
    return 0


if __name__ == "__main__":
    sys.exit(main())
