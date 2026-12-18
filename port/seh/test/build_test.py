#!/usr/bin/env python3
"""Build and run the SEH host unit test.

    python port/seh/test/build_test.py            # build + run
    python port/seh/test/build_test.py --keep     # keep the objects

Recipe is the same one port/win32/src/maketest.py and port/srec/build_hostx64.py
use: the NDK's clang targeting x86_64-pc-windows-msvc, freestanding (entry point
mainCRTStartup, no CRT), linked with ld.lld -m i386pep against the Windows SDK's
kernel32.Lib.

Only four translation units of our own are involved:

    ../src/seh.c                        the walker
    ../src/win_seh_stubs.c              the Win32 entry points
    ../src/msvc_cxx.cpp-exceptions.c     the C++ throw contract
    test_seh.c                          this test (dispatch table + guest stubs)

plus the *real* runtime from port/srec/runtime (srec_core.c, mini.c), so the
dispatcher under test is the production one.
"""
import argparse
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SEH = os.path.dirname(HERE)                     # port/seh
PORT = os.path.dirname(SEH)                     # port
SREC_RT = os.path.join(PORT, "srec", "runtime")
SREC_GEN = os.path.join(PORT, "srec", "out_gen")
WIN32_INC = os.path.join(PORT, "win32", "include")
BUILD = os.path.join(SEH, "build")

NDK = os.path.join(PORT, "toolchain", "sdk", "ndk", "28.2.13676358",
                   "android-ndk-r28c")
NDK_BIN = os.path.join(NDK, "toolchains", "llvm", "prebuilt", "windows-x86_64",
                       "bin")
SYSROOT = os.path.join(NDK, "toolchains", "llvm", "prebuilt",
                       "windows-x86_64", "sysroot")
CLANG = os.path.join(NDK_BIN, "clang.exe")
LLD = os.path.join(NDK_BIN, "ld.lld.exe")
SDK_LIB = r"C:\Program Files (x86)\Windows Kits\10\Lib\10.0.19041.0\um\x64"

SOURCES = [
    os.path.join(SEH, "src", "seh.c"),
    os.path.join(SEH, "src", "win_seh_stubs.c"),
    os.path.join(SEH, "src", "msvc_cxx.cpp-exceptions.c"),
    os.path.join(SREC_RT, "srec_core.c"),
    os.path.join(SREC_RT, "mini.c"),
    os.path.join(HERE, "test_seh.c"),
]

TARGET = ["--target=x86_64-pc-windows-msvc"]
COMMON = ["-std=c11", "-O1", "-g", "-Wall", "-Wextra",
          "-Wno-unused-parameter", "-Wno-unused-function",
          "-Wno-missing-field-initializers", "-ffreestanding",
          "-fno-stack-protector", "-mno-stack-arg-probe",
          "-fno-asynchronous-unwind-tables"]
INCS = ["-I", os.path.join(SEH, "include"), "-I", SREC_RT, "-I", SREC_GEN,
        "-I", WIN32_INC]


def run(cmd, **kw):
    print("$ " + " ".join(cmd))
    return subprocess.call(cmd, **kw)


ANDROID_INCS = ["-I", os.path.join(SEH, "include"), "-I", SREC_RT, "-I",
                SREC_GEN, "-I", WIN32_INC]
# same flags port/win32/src/maketest.py uses for the APK target
ANDROID_FLAGS = ["--target=aarch64-linux-android24", "--sysroot=" + SYSROOT,
                 "-std=c11", "-O2", "-ffreestanding", "-fPIC",
                 "-Wall", "-Wextra", "-Wno-unused-parameter",
                 "-Wno-unused-function", "-Wno-missing-field-initializers"]

SEH_OWN_SOURCES = ["seh.c", "win_seh_stubs.c", "msvc_cxx.cpp-exceptions.c"]


def android_check():
    """Compile-only sanity check for the APK target (aarch64-linux-android)."""
    bad = 0
    for name in SEH_OWN_SOURCES:
        src = os.path.join(SEH, "src", name)
        obj = os.path.join(BUILD, name + ".aarch64.o")
        cmd = [CLANG] + ANDROID_FLAGS + ANDROID_INCS + ["-c", src, "-o", obj]
        if run(cmd) != 0:
            print("FAILED: %s does not compile for aarch64-linux-android" % name)
            bad += 1
        else:
            print("OK  aarch64-linux-android  %s (%d bytes)" %
                  (name, os.path.getsize(obj)))
            os.unlink(obj)
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--android", action="store_true",
                    help="also compile the three SEH sources for arm64 Android")
    ap.add_argument("--android-only", action="store_true")
    args = ap.parse_args()
    if not os.path.isfile(CLANG):
        print("NDK clang not found at %s" % CLANG)
        return 2
    os.makedirs(BUILD, exist_ok=True)
    rc = 0
    if not args.android_only:
        rc = host_test(args.keep)
    if args.android or args.android_only:
        rc = android_check() or rc
    return rc


def host_test(keep):
    objs = []
    for src in SOURCES:
        obj = os.path.join(BUILD, os.path.basename(src) + ".obj")
        cmd = [CLANG] + TARGET + COMMON + INCS + ["-c", src, "-o", obj]
        if run(cmd) != 0:
            print("FAILED to compile %s" % src)
            return 1
        objs.append(obj)
    exe = os.path.join(BUILD, "seh_test.exe")
    libs = [os.path.join(SDK_LIB, "kernel32.Lib")]
    for lib in libs:
        if not os.path.isfile(lib):
            print("missing import library: %s" % lib)
            return 1
    if run([LLD, "-m", "i386pep", "--subsystem=console",
            "--entry=mainCRTStartup", "-o", exe] + objs + libs) != 0:
        print("FAILED to link the host test")
        return 1
    print("built %s (%d bytes)" % (exe, os.path.getsize(exe)))
    print("-" * 70)
    rc = subprocess.call([exe], cwd=BUILD)
    print("-" * 70)
    print("seh test exit code: %d" % rc)
    if not keep:
        for f in os.listdir(BUILD):
            if f.endswith(".obj"):
                os.unlink(os.path.join(BUILD, f))
    return rc


if __name__ == "__main__":
    sys.exit(main())
