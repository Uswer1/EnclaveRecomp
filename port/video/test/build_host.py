#!/usr/bin/env python3
"""build_host.py -- build and run the host (x86-64 Windows) Bink video test.

Same freestanding recipe as the rest of the port's host tests: the NDK's clang
targets x86_64-pc-windows-msvc, ld.lld links a console PE with entry point
mainCRTStartup against kernel32.Lib only -- no CRT, no MSVC.

    python test/build_host.py                  # transcode BLG.bik, build, run
    python test/build_host.py --bik PATH       # use another movie
    python test/build_host.py --no-run
"""
import argparse
import glob
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
VIDEO = os.path.dirname(HERE)
PORT = os.path.dirname(VIDEO)
GAME = os.path.dirname(PORT)
BUILD = os.path.join(VIDEO, "build")
OUTPUT = os.path.join(HERE, "output")
DATA = os.path.join(BUILD, "videos")

TOOLCHAIN = os.path.join(PORT, "toolchain")
NDK = os.path.join(TOOLCHAIN, "sdk", "ndk", "28.2.13676358", "android-ndk-r28c")
NDK_BIN = os.path.join(NDK, "toolchains", "llvm", "prebuilt", "windows-x86_64",
                       "bin")
CLANG = os.path.join(NDK_BIN, "clang.exe")
LLD = os.path.join(NDK_BIN, "ld.lld.exe")
SDK_LIB = r"C:\Program Files (x86)\Windows Kits\10\Lib\10.0.19041.0\um\x64"

COMMON = ["-std=c11", "-O2", "-g0", "-Wall", "-Wextra",
          "-Wno-unused-parameter", "-ffreestanding",
          "-fno-stack-protector", "-mno-stack-arg-probe",
          "-fno-asynchronous-unwind-tables"]
HOST = ["--target=x86_64-pc-windows-msvc", "-DBKV_FREESTANDING_WIN=1"]
INCLUDES = ["-I", os.path.join(VIDEO, "include"),
            "-I", os.path.join(VIDEO, "third_party"),
            # no CRT for this target: <stdlib.h>/<string.h> shims declare the
            # handful of functions test/compat_host.c defines
            "-I", os.path.join(HERE, "freestanding")]


def run(cmd, **kw):
    print("$ " + " ".join(cmd))
    return subprocess.call(cmd, **kw)


def compile_one(src, obj, extra=None):
    cmd = [CLANG] + HOST + COMMON + (extra or []) + INCLUDES + ["-c", src, "-o", obj]
    return run(cmd)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bik", default=os.path.join(GAME, "Sbz1", "Videos", "BLG.bik"))
    ap.add_argument("--no-run", action="store_true")
    ap.add_argument("--no-transcode", action="store_true")
    a = ap.parse_args(argv)

    os.makedirs(BUILD, exist_ok=True)
    os.makedirs(OUTPUT, exist_ok=True)
    os.makedirs(DATA, exist_ok=True)
    if not os.path.isfile(CLANG):
        raise SystemExit("clang not found at %s" % CLANG)

    stem = os.path.splitext(os.path.basename(a.bik))[0]
    bkv = os.path.join(DATA, stem + ".bkv")
    if not (a.no_transcode and os.path.isfile(bkv)):
        print("==> transcode %s" % a.bik)
        rc = run([sys.executable, os.path.join(VIDEO, "tools", "transcode.py"),
                  "--bik", a.bik, "--out", bkv])
        if rc != 0:
            raise SystemExit("transcode failed")

    objs = []
    for src, extra in (
            (os.path.join(VIDEO, "third_party", "stb_image.h"), None),
            (os.path.join(VIDEO, "src", "stb_impl.c"), None),
            (os.path.join(VIDEO, "src", "bink_player.c"), None),
            (os.path.join(HERE, "png_write.c"), None),
            # compat_host.c defines memcpy/memset, so it must not see the
            # compiler's builtin versions of them
            (os.path.join(HERE, "compat_host.c"), ["-fno-builtin"]),
            (os.path.join(HERE, "test_bink_player.c"), None)):
        if src.endswith(".h"):
            continue
        obj = os.path.join(BUILD, os.path.basename(src) + ".obj")
        print("==> compile %s" % os.path.basename(src))
        if compile_one(src, obj, extra) != 0:
            raise SystemExit("compile failed: %s" % src)
        objs.append(obj)

    exe = os.path.join(BUILD, "test_bink_player.exe")
    print("==> link %s" % os.path.basename(exe))
    link = ([LLD, "-m", "i386pep", "--subsystem=console",
             "--entry=mainCRTStartup", "-o", exe] + objs +
            [os.path.join(SDK_LIB, "kernel32.Lib")])
    if run(link) != 0:
        raise SystemExit("link failed")

    if a.no_run:
        return 0
    print("\n==> run")
    t0 = time.time()
    rc = subprocess.call([exe, bkv, a.bik,
                          os.path.join(OUTPUT, "frame0.png")], cwd=VIDEO)
    print("\n(%.1f s) exit=%d" % (time.time() - t0, rc))
    return rc


if __name__ == "__main__":
    sys.exit(main())
