#!/usr/bin/env python3
"""compare_frames.py -- prove the device-side decode matches FFmpeg's decode of
the same shipped .bik frame.

The player decodes a transcode (MJPEG, quality 8), so the comparison is not
expected to be bit-exact: this reports how far the frame the player produces is
from the frame FFmpeg decodes straight out of the shipped Bink stream, which is
the strongest available check short of a Bink decoder in the build.

    python tools/compare_frames.py \
        --bik Sbz1/Videos/BLG.bik --png ../../test/output/frame10.png --frame 10
"""
import argparse
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
VIDEO = os.path.dirname(HERE)
PORT = os.path.dirname(VIDEO)
GAME = os.path.dirname(PORT)
TMP = os.path.join(VIDEO, "work", "tmp")


def find_ffmpeg():
    env = os.environ.get("FFMPEG")
    if env and os.path.isfile(env):
        return env
    import glob
    hits = sorted(glob.glob(os.path.join(VIDEO, "tools", "ffmpeg", "*", "bin",
                                         "ffmpeg.exe")))
    if not hits:
        raise SystemExit("ffmpeg.exe not found; set FFMPEG=...")
    return hits[-1]


def raw(ffmpeg, args, out):
    subprocess.run([ffmpeg, "-hide_banner", "-v", "error", "-y"] + args + [out],
                   check=True)
    with open(out, "rb") as f:
        return f.read()


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bik", default=os.path.join(GAME, "Sbz1", "Videos", "BLG.bik"))
    ap.add_argument("--png", default=os.path.join(VIDEO, "test", "output",
                                                  "frame10.png"))
    ap.add_argument("--frame", type=int, default=10)
    a = ap.parse_args(argv)

    os.makedirs(TMP, exist_ok=True)
    ff = find_ffmpeg()
    ref = raw(ff, ["-i", a.bik, "-vf", "select=eq(n\\,%d)" % a.frame,
                   "-vframes", "1", "-f", "rawvideo", "-pix_fmt", "rgb24"],
              os.path.join(TMP, "ref.raw"))
    mine = raw(ff, ["-i", a.png, "-f", "rawvideo", "-pix_fmt", "rgb24"],
               os.path.join(TMP, "mine.raw"))
    if len(ref) != len(mine):
        print("size mismatch: reference %d bytes, ours %d bytes"
              % (len(ref), len(mine)))
        return 1

    n = len(ref)
    total = 0
    worst = 0
    near = 0
    for i in range(n):
        d = abs(ref[i] - mine[i])
        total += d
        if d > worst:
            worst = d
        if d <= 8:
            near += 1
    print("frame %d of %s" % (a.frame, os.path.basename(a.bik)))
    print("  pixels compared : %d (%d bytes RGB)" % (n // 3, n))
    print("  mean abs diff   : %.3f / 255" % (total / float(n)))
    print("  max abs diff    : %d / 255" % worst)
    print("  channels within +/-8: %.2f%%" % (100.0 * near / n))
    return 0


if __name__ == "__main__":
    sys.exit(main())
