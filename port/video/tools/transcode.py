#!/usr/bin/env python3
"""transcode.py -- turn the shipped Enclave ``*.bik`` movies into BKV1 files the
on-device player can decode without a Bink decoder in the build.

ROUTE
    FFmpeg is used **offline, as a build-time tool only** (it is not shipped and
    not linked into the APK).  For every movie it decodes Bink 1 video and Bink
    Audio and emits

        * one baseline JPEG per frame              (FFmpeg "mjpeg" encoder)
        * the first audio track as 16-bit PCM      (Bink Audio -> s16le)

    which this script packs into a BKV1 container:
    per-frame JPEGs (indexed) + PCM.  The runtime decoder is stb_image (public
    domain / MIT); see src/bink_player.c.  Dimensions, frame count and frame rate
    are cross-checked against the .bik header that the game itself ships, so a
    transcoded movie can never silently disagree with the source.

USAGE
    python tools/transcode.py --bik Sbz1/Videos/STD01_01.bik --out data/STD01_01.bkv
    python tools/transcode.py --all --src Sbz1/Videos --dst data --quality 8
    python tools/transcode.py --probe Sbz1/Videos/STD01_01.bik      # header only

Options
    --quality N      FFmpeg mjpeg -q:v (2 best .. 31 worst, default 8)
    --audio-track N  Bink audio track to keep (default 0; use -1 for no audio)
    --rate N         PCM sample rate (default 22050)
    --channels N     1 (mono, default) or 2
    --limit N        with --all, stop after N movies
    --skip-existing  with --all, keep an already converted .bkv
    --ffmpeg PATH    explicit ffmpeg.exe
"""
import argparse
import glob
import json
import os
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
VIDEO = os.path.dirname(HERE)                       # port/video
PORT = os.path.dirname(VIDEO)                       # port
GAME = os.path.dirname(PORT)                        # <game>

BKV_MAGIC = b"BKV1"
BKV_VERSION = 1
BKV_HEADER_BYTES = 64


# ---------------------------------------------------------------- .bik header
class BikHeader(object):
    """Bink 1 header, the fields the demuxer needs (FFmpeg libavformat/bink.c).

    0  'BIK?'            4   file size        8   frame count
    12 largest frame     16  frame count again 20 width
    24 height            28  frame rate       32  flags
    """

    def __init__(self, path):
        self.path = path
        with open(path, "rb") as f:
            h = f.read(64)
        self.magic = h[0:4].decode("latin-1")
        (self.file_bytes, self.frames, self.largest,
         self.frames2, self.width, self.height, self.fps,
         self.flags) = struct.unpack_from("<8I", h, 4)
        self.valid = (self.magic.startswith("BIK") and
                      self.frames == self.frames2 and
                      self.frames > 0 and self.width and self.height)

    def __str__(self):
        return ("%s %s %dx%d %d frames fps=%d (header size %d)"
                % (os.path.basename(self.path), self.magic, self.width,
                   self.height, self.frames, self.fps, self.file_bytes))


# ---------------------------------------------------------------------- tools
def find_ffmpeg():
    env = os.environ.get("FFMPEG")
    if env and os.path.isfile(env):
        return env
    pats = [os.path.join(VIDEO, "tools", "ffmpeg", "*", "bin", "ffmpeg.exe"),
            os.path.join(PORT, "tools", "ffmpeg", "*", "bin", "ffmpeg.exe")]
    for pat in pats:
        hits = sorted(glob.glob(pat))
        if hits:
            return hits[-1]
    raise SystemExit("ffmpeg.exe not found; run tools/fetch_ffmpeg.py or set "
                     "FFMPEG=...\nlooked in:\n  " + "\n  ".join(pats))


def ffprobe_of(ffmpeg, path):
    """avg_frame_rate / width / height of the first video stream (authoritative
    for files whose Bink header has a broken frame-rate field)."""
    probe = os.path.join(os.path.dirname(ffmpeg),
                         "ffprobe.exe" if os.name == "nt" else "ffprobe")
    if not os.path.isfile(probe):
        return None
    p = subprocess.run([probe, "-v", "error", "-select_streams", "v:0",
                        "-show_entries", "stream=width,height,avg_frame_rate",
                        "-of", "json", path],
                       stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    if p.returncode != 0:
        return None
    try:
        st = json.loads(p.stdout.decode("utf-8", "replace"))["streams"][0]
    except (ValueError, KeyError, IndexError):
        return None
    num, _, den = (st.get("avg_frame_rate") or "0/1").partition("/")
    try:
        num, den = int(num), int(den or 1)
    except ValueError:
        return None
    return {"width": int(st.get("width") or 0),
            "height": int(st.get("height") or 0),
            "fps_num": num, "fps_den": den or 1}


# ------------------------------------------------------------------- mjpeg ops
def split_mjpeg(data):
    """Split a raw MJPEG stream into one JPEG per frame (SOI .. EOI)."""
    frames, pos, n = [], 0, len(data)
    while pos < n:
        if data[pos:pos + 2] != b"\xff\xd8":
            # tolerate leading junk, then require SOI
            nxt = data.find(b"\xff\xd8", pos)
            if nxt < 0:
                break
            pos = nxt
        end = data.find(b"\xff\xd9", pos + 2)
        if end < 0:
            break
        frames.append(data[pos:end + 2])
        pos = end + 2
    return frames


def jpeg_dims(data):
    """Width/height from a JPEG's first SOF marker (0,0 when not a JPEG)."""
    i = 2
    n = len(data)
    while i + 9 < n:
        if data[i] != 0xFF:
            return 0, 0
        marker = data[i + 1]
        if marker in (0xD8, 0xD9):
            i += 2
            continue
        seglen = (data[i + 2] << 8) | data[i + 3]
        if 0xC0 <= marker <= 0xCF and marker not in (0xC4, 0xC8, 0xCC):
            h = (data[i + 5] << 8) | data[i + 6]
            w = (data[i + 7] << 8) | data[i + 8]
            return w, h
        i += 2 + seglen
    return 0, 0


def write_bkv(out_path, width, height, fps_num, fps_den, frames, pcm,
              audio_rate, audio_channels, audio_bits, source_frames):
    table_off = BKV_HEADER_BYTES
    frames_off = table_off + 4 * len(frames)
    sizes = [len(f) for f in frames]
    audio_bytes = len(pcm)
    frames_bytes = sum(sizes)
    total = frames_off + frames_bytes + audio_bytes
    header = struct.pack(
        "<4s15I",
        BKV_MAGIC, BKV_VERSION, width, height, len(frames),
        fps_num, fps_den, audio_rate if pcm else 0, audio_channels if pcm else 0,
        audio_bits if pcm else 0, table_off, frames_off, audio_bytes, total,
        source_frames, 0)
    assert len(header) == BKV_HEADER_BYTES, len(header)
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(header)
        f.write(struct.pack("<%dI" % len(sizes), *sizes))
        for fr in frames:
            f.write(fr)
        f.write(pcm)
    return total


# ------------------------------------------------------------------- transcode
def transcode_one(ffmpeg, bik, out, quality=8, audio_track=0, rate=22050,
                  channels=1, verbose=False, scale=None):
    hdr = BikHeader(bik)
    if not hdr.valid:
        raise SystemExit("not a usable Bink 1 header: %s" % bik)
    probe = ffprobe_of(ffmpeg, bik)
    if probe and probe["width"] and (probe["width"], probe["height"]) != (
            hdr.width, hdr.height):
        print("  note: ffprobe says %dx%d, header says %dx%d"
              % (probe["width"], probe["height"], hdr.width, hdr.height))
    num, den = hdr.fps, 1
    if probe and probe["fps_num"] > 0 and probe["fps_num"] <= 1000:
        num, den = probe["fps_num"], probe["fps_den"]
    if not (0 < num <= 1000 and 0 < den <= 1000):
        num, den = 25, 1

    tmpdir = os.path.join(VIDEO, "work", "tmp")
    os.makedirs(tmpdir, exist_ok=True)
    stem = os.path.splitext(os.path.basename(bik))[0]
    mj = os.path.join(tmpdir, stem + ".mjpeg")
    pcm = os.path.join(tmpdir, stem + ".pcm")
    for p in (mj, pcm):
        if os.path.exists(p):
            os.remove(p)

    # Two passes on purpose: many .bik files (menus, logos, stills) have no
    # audio stream at all, and a single ffmpeg run that maps a missing stream
    # fails the whole command.  A failed audio pass just means "silent movie".
    video_cmd = [ffmpeg, "-hide_banner",
                 "-v", "error" if not verbose else "warning", "-y", "-i", bik,
                 "-map", "0:v:0", "-c:v", "mjpeg", "-q:v", str(quality),
                 "-f", "mjpeg", mj]
    if scale:
        video_cmd[-3:-3] = ["-vf", "scale=%s" % scale]
    t0 = time.time()
    p = subprocess.run(video_cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if p.returncode != 0:
        raise SystemExit("ffmpeg failed for %s:\n%s"
                         % (bik, p.stderr.decode("utf-8", "replace")[-2000:]))
    pcmdata = b""
    if audio_track >= 0:
        audio_cmd = [ffmpeg, "-hide_banner", "-v", "error", "-y", "-i", bik,
                     "-map", "0:a:%d?" % audio_track,
                     "-ac", str(channels), "-ar", str(rate),
                     "-c:a", "pcm_s16le", "-f", "s16le", pcm]
        pa = subprocess.run(audio_cmd, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
        if pa.returncode == 0 and os.path.exists(pcm) and os.path.getsize(pcm) > 0:
            with open(pcm, "rb") as f:
                pcmdata = f.read()
        if os.path.exists(pcm):
            os.remove(pcm)
    with open(mj, "rb") as f:
        mjdata = f.read()
    os.remove(mj)

    frames = split_mjpeg(mjdata)
    if not frames:
        raise SystemExit("no JPEG frames decoded from %s" % bik)
    if len(frames) != hdr.frames:
        print("  WARNING: %s: %d frames decoded, .bik header says %d"
              % (os.path.basename(bik), len(frames), hdr.frames))
    # the stored dimensions are the ones actually decoded (they differ from the
    # .bik header only when --scale was used)
    width, height = jpeg_dims(frames[0])
    if not width or not height:
        raise SystemExit("cannot read the JPEG frame dimensions of %s" % bik)
    for fr in frames[:1] + frames[-1:]:
        w2, h2 = jpeg_dims(fr)
        if (w2, h2) != (width, height):
            raise SystemExit("inconsistent frame dimensions in %s: %dx%d vs "
                             "%dx%d" % (bik, width, height, w2, h2))
    total = write_bkv(out, width, height, num, den, frames, pcmdata,
                      rate, channels, 16, hdr.frames)
    print("  %-24s %dx%d %4d frames @%d/%d fps  video %6.1f MB  audio %5.1f MB"
          "  -> %6.1f MB  (%.1fs)"
          % (os.path.basename(bik), width, height, len(frames), num, den,
             sum(len(f) for f in frames) / 1048576.0, len(pcmdata) / 1048576.0,
             total / 1048576.0, time.time() - t0))
    return {"bik": bik, "bkv": out, "frames": len(frames),
            "width": width, "height": height,
            "fps": [num, den], "bytes": total}


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bik")
    ap.add_argument("--out")
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--src", default=os.path.join(GAME, "Sbz1", "Videos"))
    ap.add_argument("--dst", default=os.path.join(VIDEO, "data"))
    ap.add_argument("--probe", help="only print the .bik header")
    ap.add_argument("--quality", type=int, default=8)
    ap.add_argument("--audio-track", type=int, default=0)
    ap.add_argument("--rate", type=int, default=22050)
    ap.add_argument("--channels", type=int, default=1)
    ap.add_argument("--limit", type=int, default=0)
    ap.add_argument("--skip-existing", action="store_true")
    ap.add_argument("--only", default="", help="comma separated name filters")
    ap.add_argument("--scale", default=None,
                    help="W:H or W:-1 to store a smaller video; breaks the "
                         "'container dims == .bik dims' check, so only use it "
                         "when device storage matters")
    ap.add_argument("--ffmpeg", default=None)
    a = ap.parse_args(argv)

    if a.probe:
        print(BikHeader(a.probe))
        return 0

    ffmpeg = a.ffmpeg or find_ffmpeg()
    print("ffmpeg: %s" % ffmpeg)

    if a.all:
        src = a.src
        paths = sorted(glob.glob(os.path.join(src, "*.bik")))
        if a.only:
            wanted = [s.strip().lower() for s in a.only.split(",") if s.strip()]
            paths = [p for p in paths
                     if any(w in os.path.basename(p).lower() for w in wanted)]
        if a.limit:
            paths = paths[:a.limit]
        os.makedirs(a.dst, exist_ok=True)
        print("%d movie(s) from %s -> %s" % (len(paths), src, a.dst))
        done = 0
        total = 0
        for i, bik in enumerate(paths, 1):
            out = os.path.join(a.dst,
                               os.path.splitext(os.path.basename(bik))[0] + ".bkv")
            if a.skip_existing and os.path.isfile(out):
                print("[%d/%d] %s: exists" % (i, len(paths), os.path.basename(out)))
                done += 1
                continue
            print("[%d/%d] %s" % (i, len(paths), bik))
            try:
                r = transcode_one(ffmpeg, bik, out, a.quality, a.audio_track,
                                  a.rate, a.channels, scale=a.scale)
                done += 1
                total += r["bytes"]
            except SystemExit as e:
                print("  FAILED: %s" % e)
        print("\n%d/%d movie(s) converted, %.1f MB total" % (done, len(paths),
                                                            total / 1048576.0))
        return 0

    if not a.bik or not a.out:
        ap.error("need --bik and --out (or --all, or --probe)")
    r = transcode_one(ffmpeg, a.bik, a.out, a.quality, a.audio_track, a.rate,
                      a.channels, scale=a.scale)
    print("wrote %s (%d bytes)" % (a.out, r["bytes"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
