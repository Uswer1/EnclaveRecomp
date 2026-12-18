#!/usr/bin/env python3
"""Build and run the guest-COM / DirectInput / DirectSound / D3D8 unit test.

    python port/com/test/build_test.py            # build + run
    python port/com/test/build_test.py --android  # also compile-only check for arm64

The host recipe is the one the rest of the port uses (port/win32/src/maketest.py):
the NDK's clang targeting x86_64-pc-windows-msvc WITHOUT a CRT, linked with
ld.lld against the Windows SDK import libraries.  The test therefore proves the
COM shim needs nothing but kernel32/user32 at run time, and it links the real
recompilation runtime (srec_core.c) so the vtable dispatch runs through
srec_is_thunk()/srec_invoke_thunk() exactly as it does in the APK.
"""
import argparse
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
COM = os.path.dirname(HERE)                  # port/com
PORT = os.path.dirname(COM)                  # port
BUILD = os.path.join(HERE, "build")

NDK = os.path.join(PORT, "toolchain", "sdk", "ndk", "28.2.13676358",
                   "android-ndk-r28c")
NDK_BIN = os.path.join(NDK, "toolchains", "llvm", "prebuilt", "windows-x86_64",
                       "bin")
SYSROOT = os.path.join(NDK, "toolchains", "llvm", "prebuilt",
                       "windows-x86_64", "sysroot")
CLANG = os.path.join(NDK_BIN, "clang.exe")
LLD = os.path.join(NDK_BIN, "ld.lld.exe")
SREC_RT = os.path.join(PORT, "srec", "runtime")
SREC_GEN = os.path.join(PORT, "srec", "out_gen")
WIN32 = os.path.join(PORT, "win32")
SDK_LIB = r"C:\Program Files (x86)\Windows Kits\10\Lib\10.0.19041.0\um\x64"

# (source, extra compile flags)
SOURCES = [
    (os.path.join(COM, "src", "com_guest.c"), []),
    (os.path.join(COM, "src", "win_dinput.c"), []),
    (os.path.join(COM, "src", "win_dsound_head.c"), []),
    (os.path.join(COM, "src", "win_d3d8_head.c"), []),
    (os.path.join(HERE, "test_com.c"), []),
    (os.path.join(SREC_RT, "srec_core.c"), []),
    (os.path.join(SREC_RT, "fpu.c"), []),
    (os.path.join(SREC_RT, "mini.c"), ["-DSREC_EXTERNAL_LIBC"]),
    (os.path.join(WIN32, "src", "kernel32.c"), []),
    (os.path.join(WIN32, "src", "user32.c"), []),
    (os.path.join(WIN32, "src", "os_port.c"), []),
]

INCLUDES = ["-I", os.path.join(COM, "include"),
            "-I", os.path.join(WIN32, "include"),
            "-I", SREC_RT,
            "-I", SREC_GEN]

COMMON = ["-std=c11", "-O1", "-g", "-Wall", "-Wextra",
          "-Wno-unused-parameter", "-Wno-unused-function",
          "-Wno-missing-field-initializers", "-ffreestanding",
          "-fno-stack-protector", "-mno-stack-arg-probe",
          "-fno-asynchronous-unwind-tables", "-DWIN32_HOST_BUILD=1"]

HOST = ["--target=x86_64-pc-windows-msvc"]
ANDROID = ["--target=aarch64-linux-android24", "--sysroot=" + SYSROOT,
           "-fPIC", "-ffunction-sections", "-fdata-sections"]


def run(cmd):
    print("$ " + " ".join(cmd))
    return subprocess.call(cmd)


def host_test():
    os.makedirs(BUILD, exist_ok=True)
    objs = []
    for src, extra in SOURCES:
        obj = os.path.join(BUILD, os.path.basename(src)[:-2] + ".host.obj")
        if run([CLANG] + HOST + COMMON + extra + INCLUDES +
               ["-c", src, "-o", obj]) != 0:
            print("FAILED to compile %s" % src)
            return 1
        objs.append(obj)
    exe = os.path.join(BUILD, "test_com.exe")
    libs = [os.path.join(SDK_LIB, l) for l in
            ("kernel32.Lib", "user32.Lib", "advapi32.Lib")]
    for lib in libs:
        if not os.path.isfile(lib):
            print("missing import library: %s" % lib)
            return 1
    if run([LLD, "-m", "i386pep", "--subsystem=console",
            "--entry=mainCRTStartup", "-o", exe] + objs + libs) != 0:
        print("FAILED to link the test")
        return 1
    print("built %s (%d bytes)" % (exe, os.path.getsize(exe)))
    print("-" * 70)
    rc = subprocess.call([exe], cwd=BUILD)
    print("-" * 70)
    print("test exit code: %d" % rc)
    return rc


def android_check():
    os.makedirs(BUILD, exist_ok=True)
    bad = 0
    for name in ("com_guest.c", "win_dinput.c", "win_dsound_head.c",
                 "win_d3d8_head.c"):
        src = os.path.join(COM, "src", name)
        obj = os.path.join(BUILD, name[:-2] + ".aarch64.o")
        if run([CLANG] + ANDROID + COMMON + INCLUDES +
               ["-c", src, "-o", obj]) != 0:
            print("FAILED: %s does not compile for aarch64-linux-android" % name)
            bad += 1
        else:
            print("OK  aarch64-linux-android  %s (%d bytes)" %
                  (name, os.path.getsize(obj)))
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--android", action="store_true",
                    help="also compile every COM source for arm64 Android")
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
