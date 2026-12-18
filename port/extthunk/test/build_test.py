#!/usr/bin/env python3
"""Build and run the port/extthunk tests.

    python port/extthunk/test/build_test.py                 # build + run both
    python port/extthunk/test/build_test.py --keep          # keep the build dir
    python port/extthunk/test/build_test.py --patched-only  # skip the no-patch one

What it does
------------
1. Copies port/srec/runtime/srec.h + srec_core.c into build/patched/ and applies
   the hunks from port/extthunk/tools/srec_patch.py -- the same text the README
   documents.  A hunk that no longer matches fails the build instead of
   producing a test that quietly compiles something else.  (If the live tree is
   already patched the copies come out identical, so this is safe either way.)
2. Builds test/test_extthunk.c against the *patched* copies, the real
   port/gles compatibility layer and the real extthunk/win_gl_ext sources, with
   the NDK clang targeting x86_64-pc-windows-msvc and no CRT, linked by ld.lld
   against the Windows SDK import libraries -- the same recipe as
   port/gles/test/build_test.py and port/win32/src/maketest.py.
3. Builds test/test_extthunk_nopatch.c against the *unpatched* srec.h to prove
   the "patch missing" path is loud, not silent.
4. Runs both and prints their exit codes.

Exit code 0 means every check in both binaries passed.
"""
import argparse
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
EXTTHUNK = os.path.dirname(HERE)                 # port/extthunk
PORT = os.path.dirname(EXTTHUNK)                 # port
GAME = os.path.dirname(PORT)
BUILD = os.path.join(EXTTHUNK, "build")
PATCHED = os.path.join(BUILD, "patched")
PATCHED_WIRING = os.path.join(BUILD, "patched_wiring")
FROM_SOURCE = os.path.join(BUILD, "from_source")

sys.path.insert(0, os.path.join(EXTTHUNK, "tools"))
import srec_patch                                 # noqa: E402

NDK = os.path.join(PORT, "toolchain", "sdk", "ndk", "28.2.13676358",
                   "android-ndk-r28c")
NDK_BIN = os.path.join(NDK, "toolchains", "llvm", "prebuilt", "windows-x86_64",
                       "bin")
CLANG = os.path.join(NDK_BIN, "clang.exe")
LLD = os.path.join(NDK_BIN, "ld.lld.exe")
SDK_LIB = r"C:\Program Files (x86)\Windows Kits\10\Lib\10.0.19041.0\um\x64"
SREC_RT = os.path.join(PORT, "srec", "runtime")
SREC_GEN = os.path.join(PORT, "srec", "out_gen")

COMMON = ["-std=c11", "-O1", "-g", "-Wall", "-Wextra",
          "-Wno-unused-parameter", "-Wno-unused-function",
          "-Wno-missing-field-initializers", "-ffreestanding",
          "-fno-stack-protector", "-mno-stack-arg-probe",
          "-fno-asynchronous-unwind-tables", "-Wframe-larger-than=16000",
          "-DWIN32_HOST_BUILD=1"]
HOST = ["--target=x86_64-pc-windows-msvc"]

INCLUDES = [
    "-I", os.path.join(EXTTHUNK, "include"),
    "-I", os.path.join(PORT, "gles", "include"),
    "-I", os.path.join(PORT, "win32", "include"),
    "-I", SREC_RT,
    "-I", SREC_GEN,
]

# The gles compatibility layer TUs the bridge calls into.  win_opengl32.c is
# not among them: it is the file the *wiring* hunk changes, and the test drives
# the bridge through its own API instead (see README.md).
GLES_SOURCES = [
    "gl_context.c", "gl_state.c", "gl_texture.c", "gl_immediate.c",
    "gl_list.c", "gl_arbvp.c", "gl_shader_compat.c", "gl_device_gles.c",
]

EXTTHUNK_SOURCES = [
    os.path.join(EXTTHUNK, "src", "extthunk.c"),
    os.path.join(EXTTHUNK, "src", "win_gl_ext.c"),
]
def run(cmd, **kw):
    print("$ " + " ".join(cmd))
    return subprocess.call(cmd, **kw)


def compile_one(src, obj, extra=None, includes=None):
    cmd = [CLANG] + HOST + COMMON + (extra or []) + (includes or INCLUDES) + \
          ["-c", src, "-o", obj]
    if run(cmd) != 0:
        print("FAILED to compile %s" % src)
        return 1
    return 0


def link(exe, objs, libs):
    cmd = [LLD, "-m", "i386pep", "--subsystem=console",
           "--entry=mainCRTStartup", "-o", exe] + objs + libs
    return run(cmd)


def lib_paths():
    return [os.path.join(SDK_LIB, l) for l in ("kernel32.Lib", "user32.Lib")]


def prepare():
    if os.path.isdir(BUILD):
        shutil.rmtree(BUILD)
    os.makedirs(PATCHED, exist_ok=True)
    os.makedirs(FROM_SOURCE, exist_ok=True)
    # patched copies of the srec files (used by the main test)
    made = srec_patch.copy_and_patch(GAME, PATCHED, target="srec")
    for rel, path in sorted(made.items()):
        print("patched copy: %-40s -> %s" % (rel, path))
    # patched copy of the one gles file the wiring hunk changes: compiled and
    # linked into the test so the real wglGetProcAddress entry point is
    # exercised, not a stand-in
    wiring = srec_patch.copy_and_patch(GAME, PATCHED_WIRING, target="wiring")
    for rel, path in sorted(wiring.items()):
        print("wiring copy:  %-40s -> %s" % (rel, path))
    # unpatched copies (used by the no-patch test): only srec.h and its one
    # include are needed, because that build does not link srec_core.c at all
    shutil.copy(os.path.join(SREC_RT, "srec.h"),
                os.path.join(FROM_SOURCE, "srec.h"))
    shutil.copy(os.path.join(SREC_RT, "fpu.h"),
                os.path.join(FROM_SOURCE, "fpu.h"))
    return 0


def build_patched():
    objs = []
    # everything is compiled against the patched srec.h, exactly like the real
    # build tree after the lead applies the hunks
    patched_incs = ["-I", PATCHED] + INCLUDES
    for name in ("srec_core.c",):
        obj = os.path.join(BUILD, "srec_core.patched.obj")
        if compile_one(os.path.join(PATCHED, name), obj,
                       includes=patched_incs) != 0:
            return 1
        objs.append(obj)
    for src in EXTTHUNK_SOURCES:
        obj = os.path.join(BUILD, os.path.basename(src) + ".obj")
        if compile_one(src, obj, includes=patched_incs) != 0:
            return 1
        objs.append(obj)
    for name in GLES_SOURCES:
        obj = os.path.join(BUILD, name + ".obj")
        if compile_one(os.path.join(PORT, "gles", "src", name), obj) != 0:
            return 1
        objs.append(obj)
    # the real, patched win_opengl32.c: the test calls its wglGetProcAddress and
    # glGetString(GL_EXTENSIONS) entry points through the guest stdcall contract
    q = ["-I", PATCHED_WIRING]
    obj = os.path.join(BUILD, "win_opengl32.patched.obj")
    if compile_one(os.path.join(PATCHED_WIRING, "win_opengl32.c"), obj,
                   includes=q + patched_incs) != 0:
        return 1
    objs.append(obj)
    obj = os.path.join(BUILD, "test_extthunk.obj")
    if compile_one(os.path.join(HERE, "test_extthunk.c"), obj,
                   includes=patched_incs) != 0:
        return 1
    objs.append(obj)
    exe = os.path.join(BUILD, "test_extthunk.exe")
    if link(exe, objs, lib_paths()) != 0:
        print("FAILED to link the patched test")
        return 1
    print("built %s (%d bytes)" % (exe, os.path.getsize(exe)))
    print("-" * 70)
    rc = subprocess.call([exe], cwd=BUILD)
    print("-" * 70)
    print("patched test exit code: %d" % rc)
    return rc


def build_nopatch():
    objs = []
    # -I the unpatched srec.h FIRST so extthunk.c sees the real tree's header
    incs = ["-I", FROM_SOURCE] + INCLUDES
    obj = os.path.join(BUILD, "extthunk.nopatch.obj")
    if compile_one(os.path.join(EXTTHUNK, "src", "extthunk.c"), obj,
                   includes=incs) != 0:
        return 1
    objs.append(obj)
    obj = os.path.join(BUILD, "test_extthunk_nopatch.obj")
    if compile_one(os.path.join(HERE, "test_extthunk_nopatch.c"), obj,
                   includes=incs) != 0:
        return 1
    objs.append(obj)
    exe = os.path.join(BUILD, "test_extthunk_nopatch.exe")
    if link(exe, objs, lib_paths()) != 0:
        print("FAILED to link the no-patch test")
        return 1
    print("built %s (%d bytes)" % (exe, os.path.getsize(exe)))
    print("-" * 70)
    rc = subprocess.call([exe], cwd=BUILD)
    print("-" * 70)
    print("no-patch test exit code: %d" % rc)
    return rc


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--patched-only", action="store_true")
    args = ap.parse_args()

    for tool in (CLANG, LLD):
        if not os.path.isfile(tool):
            print("missing toolchain: %s" % tool)
            return 2
    for lib in lib_paths():
        if not os.path.isfile(lib):
            print("missing import library: %s" % lib)
            return 2

    if prepare() != 0:
        return 1
    rc = build_patched()
    if not args.patched_only:
        rc = build_nopatch() or rc
    if not args.keep:
        pass            # keep the objects: they are small and useful to inspect
    print("=" * 70)
    print("overall: %s" % ("PASS" if rc == 0 else "FAIL"))
    return rc


if __name__ == "__main__":
    sys.exit(main())
