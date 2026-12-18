#!/usr/bin/env python3
"""fetch_ffmpeg.py -- download a Windows FFmpeg build for the offline transcode.

FFmpeg is a *build-time tool* here: it is used by tools/transcode.py to turn the
shipped .bik movies into BKV1 files (MJPEG + PCM) and is never linked into the
port or shipped on the device.  The archive below is the LGPL "essentials"
build from gyan.dev; using it offline does not put any FFmpeg code into the
product.

    python tools/fetch_ffmpeg.py [--url URL]
"""
import argparse
import os
import sys
import urllib.request
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
VIDEO = os.path.dirname(HERE)
DEFAULT_URL = "https://www.gyan.dev/ffmpeg/builds/ffmpeg-release-essentials.zip"


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--url", default=DEFAULT_URL)
    a = ap.parse_args(argv)

    work = os.path.join(VIDEO, "work")
    tools = os.path.join(VIDEO, "tools", "ffmpeg")
    os.makedirs(work, exist_ok=True)
    zip_path = os.path.join(work, "ffmpeg.zip")

    if not os.path.isfile(zip_path):
        print("downloading %s" % a.url)
        with urllib.request.urlopen(a.url, timeout=120) as r, \
                open(zip_path, "wb") as f:
            total = int(r.headers.get("Content-Length") or 0)
            got = 0
            while True:
                chunk = r.read(1 << 20)
                if not chunk:
                    break
                f.write(chunk)
                got += len(chunk)
                if total:
                    sys.stdout.write("\r  %d/%d MB" % (got >> 20, total >> 20))
                    sys.stdout.flush()
        print()
    print("extracting to %s" % tools)
    os.makedirs(tools, exist_ok=True)
    with zipfile.ZipFile(zip_path) as z:
        z.extractall(tools)
    for root, _dirs, files in os.walk(tools):
        if "ffmpeg.exe" in files:
            print("ffmpeg: %s" % os.path.join(root, "ffmpeg.exe"))
            return 0
    print("ffmpeg.exe not found in the archive", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main())
