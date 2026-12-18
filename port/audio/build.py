#!/usr/bin/env python3
"""Build and run the Enclave audio subsystem.

    python port/audio/build.py              # host test (x86-64 Windows) + build both targets
    python port/audio/build.py --host-only  # just the host test
    python port/audio/build.py --android-only
    python port/audio/build.py --keep       # keep the object files (they are kept anyway)

Host: the NDK's clang targeting x86_64-pc-windows-msvc, freestanding (no CRT:
test/host_crt.c provides memset & friends and the console output), linked with
ld.lld against kernel32.Lib and ucrt.lib (for malloc / sqrt / pow).

Android: every source compiled and linked into build/libenclave_audio.so for
aarch64-linux-android30 against libaaudio/liblog/libm -- exactly what the APK
build needs; a compile-only pass is never enough to prove the JNI-free NDK path
links.

The test writes test/output/*.wav so a human can listen to the decode.
"""
import argparse
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
PORT = os.path.dirname(HERE)                    # port/
NDK = os.environ.get("ENCLAVE_NDK_ROOT") or os.path.join(
    PORT, "toolchain", "sdk", "ndk", "28.2.13676358", "android-ndk-r28c")
NDK_BIN = os.path.join(NDK, "toolchains", "llvm", "prebuilt", "windows-x86_64", "bin")
SYSROOT = os.path.join(NDK, "toolchains", "llvm", "prebuilt", "windows-x86_64",
                       "sysroot")
CLANG = os.path.join(NDK_BIN, "clang.exe")
LLD = os.path.join(NDK_BIN, "ld.lld.exe")
SDK_LIB_UM = os.environ.get(
    "ENCLAVE_SDK_LIB",
    r"C:\Program Files (x86)\Windows Kits\10\Lib\10.0.19041.0\um\x64")
SDK_LIB_UCRT = os.environ.get(
    "ENCLAVE_SDK_LIBCRT",
    r"C:\Program Files (x86)\Windows Kits\10\Lib\10.0.19041.0\ucrt\x64")

BUILD = os.path.join(HERE, "build")
SRC = os.path.join(HERE, "src")
INC_AUDIO = os.path.join(HERE, "include")
TEST = os.path.join(HERE, "test")
HOST_COMPAT = os.path.join(TEST, "host_compat")
SREC_RT = os.path.join(PORT, "srec", "runtime")
WIN32_INC = os.path.join(PORT, "win32", "include")

# --- the library (both targets) --------------------------------------------
LIB_SOURCES = [
    "third_party/stb_vorbis.c",
    "audio_platform.c",
    "xwc_reader.c",
    "audio_core.c",
    "audio_android.c",
    "audio_dsbridge.c",
]
# --- Win32 guest-ABI shims: need the recompiler runtime headers -------------
SHIM_SOURCES = ["win_winmm.c", "win_dsound.c"]

HOST_TEST_SOURCES = ["host_crt.c", "test_audio.c"]
HOST_SHIM_TEST_SOURCES = ["host_crt.c", "test_win_audio.c"]
HOST_DSBRIDGE_TEST_SOURCES = ["host_crt.c", "test_dsbridge.c"]

# ENCLAVE_AUDIO_STANDALONE: these targets have no port/com, so the bridge
# provides win32_dsound_set_backend() itself (a recording stub) instead of
# linking port/com/src/win_dsound_head.c.  The port builds (host harness,
# APK) define nothing and use com's real hook.
COMMON_DEFS = ["-DSTB_VORBIS_NO_STDIO=1", "-DENCLAVE_AUDIO_STANDALONE=1"]

HOST = ["--target=x86_64-pc-windows-msvc", "-DENCLAVE_AUDIO_HOST_BUILD=1"]
HOST_COMMON = HOST + [
    "-std=c11", "-O2", "-g", "-ffreestanding", "-fno-stack-protector",
    "-mno-stack-arg-probe", "-fno-asynchronous-unwind-tables",
    "-fno-builtin",
]

ANDROID = ["--target=aarch64-linux-android30", "--sysroot=" + SYSROOT]
ANDROID_COMMON = ANDROID + [
    "-std=c11", "-O2", "-g", "-fPIC", "-ffunction-sections", "-fdata-sections",
]

WARN = ["-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-unused-function",
        "-Wno-missing-field-initializers", "-Wno-unused-variable"]


def run(cmd, cwd=None):
    if os.environ.get("AUDIO_VERBOSE"):
        print("$ " + " ".join('"%s"' % c if " " in c else c for c in cmd))
    return subprocess.call(cmd, cwd=cwd)


def compile_one(src, obj, flags, extra_inc=()):
    cmd = [CLANG] + flags + WARN + COMMON_DEFS
    cmd += ["-I", INC_AUDIO, "-I", SRC]
    for d in extra_inc:
        cmd += ["-I", d]
    cmd += ["-c", src, "-o", obj]
    rc = run(cmd)
    if rc != 0:
        print("FAILED to compile %s" % os.path.basename(src))
    return rc


def host_build_and_run():
    os.makedirs(BUILD, exist_ok=True)
    for lib in ("kernel32.Lib", "user32.Lib"):
        if not os.path.isfile(os.path.join(SDK_LIB_UM, lib)):
            print("missing import library: %s" % lib)
            return 2
    ucrt = os.path.join(SDK_LIB_UCRT, "ucrt.lib")
    if not os.path.isfile(ucrt):
        print("missing ucrt.lib at %s" % ucrt)
        return 2
    libs = [os.path.join(SDK_LIB_UM, "kernel32.Lib"), ucrt]

    # --- 1. the audio library objects for the host ---
    objs = []
    for s in LIB_SOURCES:
        obj = os.path.join(BUILD, os.path.basename(s) + ".host.obj")
        if compile_one(os.path.join(SRC, s), obj, HOST_COMMON,
                       extra_inc=[HOST_COMPAT]) != 0:
            return 1
        objs.append(obj)

    # --- 2. test_audio.exe ---
    test_objs = list(objs)
    for s in HOST_TEST_SOURCES:
        obj = os.path.join(BUILD, s + ".host.obj")
        if compile_one(os.path.join(TEST, s), obj, HOST_COMMON,
                       extra_inc=[HOST_COMPAT]) != 0:
            return 1
        test_objs.append(obj)
    exe = os.path.join(BUILD, "test_audio.exe")
    rc = run([LLD, "-m", "i386pep", "--subsystem=console",
              "--entry=mainCRTStartup", "-o", exe] + test_objs + libs)
    if rc != 0:
        print("FAILED to link test_audio.exe")
        return 1
    print("built %s (%d bytes)" % (exe, os.path.getsize(exe)))
    print("-" * 72)
    rc = run([exe], cwd=HERE)
    print("-" * 72)
    print("test_audio.exe exit code: %d" % rc)
    if rc != 0:
        return 1

    # --- 3. test_win_audio.exe (Win32 guest-ABI shims) ---
    shim_objs = list(objs)          # the engine the stubs drive
    ok = True
    for s in SHIM_SOURCES:
        obj = os.path.join(BUILD, s + ".host.obj")
        if compile_one(os.path.join(SRC, s), obj, HOST_COMMON,
                       extra_inc=[WIN32_INC, SREC_RT]) != 0:
            ok = False
            break
        shim_objs.append(obj)
    # the stubs call win32_logf/win32_trace/…: the test provides a small stub
    for s in HOST_SHIM_TEST_SOURCES:
        obj = os.path.join(BUILD, s + ".host.obj")
        if compile_one(os.path.join(TEST, s), obj, HOST_COMMON,
                       extra_inc=[HOST_COMPAT, WIN32_INC, SREC_RT]) != 0:
            ok = False
            break
        shim_objs.append(obj)
    if not ok:
        return 1
    exe2 = os.path.join(BUILD, "test_win_audio.exe")
    rc = run([LLD, "-m", "i386pep", "--subsystem=console",
              "--entry=mainCRTStartup", "-o", exe2] + shim_objs + libs)
    if rc != 0:
        print("FAILED to link test_win_audio.exe")
        return 1
    print("built %s (%d bytes)" % (exe2, os.path.getsize(exe2)))
    print("-" * 72)
    rc2 = run([exe2], cwd=HERE)
    print("-" * 72)
    print("test_win_audio.exe exit code: %d" % rc2)
    if rc2 != 0:
        return 1

    # --- 4. test_dsbridge.exe (the engine's DirectSound buffers -> mixer) ---
    ds_objs = list(objs)            # the audio library, audio_dsbridge.c included
    ok = True
    for s in HOST_DSBRIDGE_TEST_SOURCES:
        obj = os.path.join(BUILD, s + ".host.obj")
        if compile_one(os.path.join(TEST, s), obj, HOST_COMMON,
                       extra_inc=[HOST_COMPAT]) != 0:
            ok = False
            break
        ds_objs.append(obj)
    if not ok:
        return 1
    exe3 = os.path.join(BUILD, "test_dsbridge.exe")
    rc = run([LLD, "-m", "i386pep", "--subsystem=console",
              "--entry=mainCRTStartup", "-o", exe3] + ds_objs + libs)
    if rc != 0:
        print("FAILED to link test_dsbridge.exe")
        return 1
    print("built %s (%d bytes)" % (exe3, os.path.getsize(exe3)))
    print("-" * 72)
    rc3 = run([exe3], cwd=HERE)
    print("-" * 72)
    print("test_dsbridge.exe exit code: %d" % rc3)
    return 0 if rc3 == 0 else 1


def android_build():
    os.makedirs(BUILD, exist_ok=True)
    objs = []
    for s in LIB_SOURCES + SHIM_SOURCES:
        obj = os.path.join(BUILD, os.path.basename(s) + ".aarch64.o")
        extra = [WIN32_INC, SREC_RT] if s in SHIM_SOURCES else []
        if compile_one(os.path.join(SRC, s), obj, ANDROID_COMMON,
                       extra_inc=extra) != 0:
            return 1
        print("OK  aarch64-linux-android30  %-24s %7d bytes" %
              (os.path.basename(s), os.path.getsize(obj)))
        if s in LIB_SOURCES:
            objs.append(obj)
    so = os.path.join(BUILD, "libenclave_audio.so")
    rc = run([CLANG] + ANDROID + ["-shared", "-o", so] + objs +
             ["-laaudio", "-llog", "-lm", "-lc"])
    if rc != 0:
        print("FAILED to link libenclave_audio.so")
        return 1
    print("linked %s (%d bytes)" % (so, os.path.getsize(so)))
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host-only", action="store_true")
    ap.add_argument("--android-only", action="store_true")
    args = ap.parse_args()
    if not os.path.isfile(CLANG):
        print("NDK clang not found at %s" % CLANG)
        return 2
    rc = 0
    if not args.android_only:
        rc = host_build_and_run()
        if rc:
            return rc
    if not args.host_only:
        rc = android_build() or rc
    return rc


if __name__ == "__main__":
    sys.exit(main())
