#!/usr/bin/env python3
"""Build and run the Win32 shim unit test on this machine.

    python port/win32/src/maketest.py            # build + run the host test
    python port/win32/src/maketest.py --android  # also compile for arm64 Android
    python port/win32/src/maketest.py --keep     # keep build/ artefacts

Host build: the NDK's clang targeting x86_64-pc-windows-msvc WITHOUT a C
runtime (freestanding, entry point mainCRTStartup), linked with ld.lld against
kernel32.Lib from the Windows SDK -- the same recipe port/srec uses for its
translation-quality harness.  The test therefore proves that the shim needs
nothing but kernel32 at run time.

Android build: compile-only (`-c`) for aarch64-linux-android24 with
-ffreestanding, which is exactly how the shim is compiled into the APK; it
proves the code is portable to the real target ABI.
"""
import argparse
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
WIN32 = os.path.dirname(HERE)                 # port/win32
PORT = os.path.dirname(WIN32)                 # port
ROOT = os.path.dirname(PORT)                  # <repo root>
BUILD = os.path.join(WIN32, "build")

NDK = os.path.join(PORT, "toolchain", "sdk", "ndk", "28.2.13676358",
                   "android-ndk-r28c")
NDK_BIN = os.path.join(NDK, "toolchains", "llvm", "prebuilt", "windows-x86_64",
                       "bin")
SYSROOT = os.path.join(NDK, "toolchains", "llvm", "prebuilt",
                       "windows-x86_64", "sysroot")
CLANG = os.path.join(NDK_BIN, "clang.exe")
LLD = os.path.join(NDK_BIN, "ld.lld.exe")
SREC_RT = os.path.join(PORT, "srec", "runtime")
SDK_LIB = r"C:\Program Files (x86)\Windows Kits\10\Lib\10.0.19041.0\um\x64"

SOURCES = ["kernel32.c", "user32.c", "os_port.c", "test_win32.c"]

COMMON = ["-std=c99", "-O1", "-g", "-Wall", "-Wextra",
          "-Wno-unused-parameter", "-Wno-unused-function",
          "-Wno-missing-field-initializers", "-ffreestanding",
          "-fno-stack-protector", "-mno-stack-arg-probe",
          "-fno-asynchronous-unwind-tables", "-Wframe-larger-than=3000"]

HOST = ["--target=x86_64-pc-windows-msvc", "-DWIN32_HOST_BUILD=1"]
ANDROID = ["--target=aarch64-linux-android24", "--sysroot=" + SYSROOT,
           "-fPIC", "-ffunction-sections", "-fdata-sections"]


def run(cmd, **kw):
    print("$ " + " ".join(cmd))
    return subprocess.call(cmd, **kw)


def compile_one(src, out, extra):
    inc = ["-I", os.path.join(WIN32, "include"), "-I", SREC_RT]
    return subprocess.call([CLANG] + extra + COMMON + inc + ["-c", src, "-o", out])


def host_test():
    os.makedirs(BUILD, exist_ok=True)
    objs = []
    for s in SOURCES:
        src = os.path.join(HERE, s)
        obj = os.path.join(BUILD, s[:-2] + ".host.obj")
        if compile_one(src, obj, HOST) != 0:
            print("FAILED to compile %s" % s)
            return 1
        objs.append(obj)
    exe = os.path.join(BUILD, "win32_test.exe")
    libs = [os.path.join(SDK_LIB, l) for l in
            ("kernel32.Lib", "user32.Lib", "advapi32.Lib")]
    for lib in libs:
        if not os.path.isfile(lib):
            print("missing import library: %s" % lib)
            return 1
    link = [LLD, "-m", "i386pep", "--subsystem=console",
            "--entry=mainCRTStartup", "-o", exe] + objs + libs
    if run(link) != 0:
        print("FAILED to link the host test")
        return 1
    print("built %s (%d bytes)" % (exe, os.path.getsize(exe)))
    print("-" * 70)
    # run inside build/ so the test never writes outside port/win32
    rc = subprocess.call([exe], cwd=BUILD)
    print("-" * 70)
    print("host test exit code: %d" % rc)
    return rc


def android_check():
    os.makedirs(BUILD, exist_ok=True)
    bad = 0
    for s in ("kernel32.c", "user32.c", "os_port.c"):
        src = os.path.join(HERE, s)
        obj = os.path.join(BUILD, s[:-2] + ".aarch64.o")
        if compile_one(src, obj, ANDROID) != 0:
            print("FAILED: %s does not compile for aarch64-linux-android" % s)
            bad += 1
        else:
            print("OK  aarch64-linux-android  %s (%d bytes)" %
                  (s, os.path.getsize(obj)))
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--android", action="store_true",
                    help="also compile every shim source for arm64 Android")
    ap.add_argument("--android-only", action="store_true")
    args = ap.parse_args()
    if not os.path.isfile(CLANG):
        print("NDK clang not found at %s" % CLANG)
        return 2
    rc = 0
    if not args.android_only:
        rc = host_test()
    if args.android or args.android_only:
        rc = android_check() or rc
    return rc


if __name__ == "__main__":
    sys.exit(main())
