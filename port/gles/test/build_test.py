#!/usr/bin/env python3
"""Build and run the GL compatibility layer's checks.

    python port/gles/test/build_test.py            # host unit test (x86-64 Win)
    python port/gles/test/build_test.py --android  # + compile every TU for arm64
    python port/gles/test/build_test.py --android-only
    python port/gles/test/build_test.py --inventory-check

Host build: the NDK's clang targeting x86_64-pc-windows-msvc WITHOUT a C
runtime (freestanding entry point mainCRTStartup), linked with ld.lld against
kernel32.Lib.  The GL calls are stubbed behind the glc_backend vtable, so the
test binary links no GL at all -- which is exactly what proves the layer's
"no GL calls headless" contract.

Android build: compile-only (`-c`) for aarch64-linux-android30, the same way the
sources are compiled into the APK.
"""
import argparse
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
GLES = os.path.dirname(HERE)                  # port/gles
PORT = os.path.dirname(GLES)                  # port
BUILD = os.path.join(GLES, "build")

NDK = os.path.join(PORT, "toolchain", "sdk", "ndk", "28.2.13676358",
                   "android-ndk-r28c")
NDK_BIN = os.path.join(NDK, "toolchains", "llvm", "prebuilt", "windows-x86_64",
                       "bin")
SYSROOT = os.path.join(NDK, "toolchains", "llvm", "prebuilt",
                       "windows-x86_64", "sysroot")
CLANG = os.path.join(NDK_BIN, "clang.exe")
LLD = os.path.join(NDK_BIN, "ld.lld.exe")
SREC_RT = os.path.join(PORT, "srec", "runtime")
WIN32_INC = os.path.join(PORT, "win32", "include")
SDK_LIB = r"C:\Program Files (x86)\Windows Kits\10\Lib\10.0.19041.0\um\x64"

# Host test: everything that is portable (the win_*.c shims need the guest CPU
# and are covered by the Android compile pass instead).
HOST_SOURCES = [
    "gl_context.c", "gl_state.c", "gl_texture.c", "gl_immediate.c",
    "gl_list.c", "gl_arbvp.c", "gl_shader_compat.c", "gl_device_gles.c",
    "gl_png.c",
    # the graphics stubs are built too: test_shim.c drives them through the
    # stdcall contract with a fake cpu_t (ported from port/win32's abi check)
    "win_opengl32.c", "win_gdi32.c",
    os.path.join("..", "test", "test_gl.c"),
    os.path.join("..", "test", "test_shim.c"),
]

ANDROID_SOURCES = [
    "gl_context.c", "gl_state.c", "gl_texture.c", "gl_immediate.c",
    "gl_list.c", "gl_arbvp.c", "gl_shader_compat.c", "gl_device_gles.c",
    "gl_png.c",
    "win_opengl32.c", "win_gdi32.c",
]

COMMON = ["-std=c11", "-O1", "-g", "-Wall", "-Wextra",
          "-Wno-unused-parameter", "-ffreestanding",
          "-fno-stack-protector", "-mno-stack-arg-probe",
          "-fno-asynchronous-unwind-tables", "-Wframe-larger-than=8000"]

HOST = ["--target=x86_64-pc-windows-msvc", "-DWIN32_HOST_BUILD=1"]
ANDROID = ["--target=aarch64-linux-android30", "--sysroot=" + SYSROOT,
           "-fPIC", "-ffunction-sections", "-fdata-sections"]


def run(cmd, **kw):
    print("$ " + " ".join(cmd))
    return subprocess.call(cmd, **kw)


def inc_flags():
    return ["-I", os.path.join(GLES, "include"), "-I", WIN32_INC, "-I", SREC_RT]


def make_xtc_sample():
    """Extract one real texture from the shipped .xtc bank plus the reference
    decoder's RGBA output (port/formats/xtc.py), into build/xtc_sample.h.

    The unit test then decodes the same blocks with glc_dxt_decode() and
    compares byte for byte: a conformance check against the shipped data and an
    independent implementation, not just against hand-made blocks.
    """
    bank_path = os.path.join(os.path.dirname(PORT), "Sbz1", "CompiledTextures.xtc")
    out = os.path.join(BUILD, "xtc_sample.h")
    os.makedirs(BUILD, exist_ok=True)
    if not os.path.isfile(bank_path):
        with open(out, "w", encoding="utf-8") as f:
            f.write("#define GLC_XTC_SAMPLE 0\n")
        print("xtc sample: %s not found, skipping the real-data check" % bank_path)
        return
    sys.path.insert(0, os.path.join(PORT, "formats"))
    try:
        import xtc  # port/formats/xtc.py
    except Exception as exc:                                # noqa: BLE001
        print("xtc sample: cannot import port/formats/xtc.py (%s)" % exc)
        with open(out, "w", encoding="utf-8") as f:
            f.write("#define GLC_XTC_SAMPLE 0\n")
        return
    bank = xtc.TextureBank(bank_path)
    best = None
    for t in bank.textures:
        if t.format_id not in (0x20, 0x2000, 0x800):
            continue
        if not t.mips:
            continue
        if t.width * t.height < 64 or t.width > 256:
            continue
        if best is None or t.width * t.height < best.width * best.height:
            best = t
    if best is None:
        print("xtc sample: no suitable DXT texture")
        with open(out, "w", encoding="utf-8") as f:
            f.write("#define GLC_XTC_SAMPLE 0\n")
        return
    codec, w, h, rgba = bank.to_rgba(best, 0)
    raw = bank.read_mip(best, 0)
    internal = (0x83F3 if codec == "dxt5" else 0x83F1)
    with open(out, "w", encoding="utf-8") as f:
        f.write("/* generated by test/build_test.py from the shipped "
                "CompiledTextures.xtc: %s %dx%d %s */\n" % (best.name, w, h, codec))
        f.write("#define GLC_XTC_SAMPLE 1\n")
        f.write("#define GLC_XTC_SAMPLE_NAME \"%s\"\n" % best.name)
        f.write("#define GLC_XTC_SAMPLE_W %d\n#define GLC_XTC_SAMPLE_H %d\n"
                % (w, h))
        f.write("#define GLC_XTC_SAMPLE_FMT 0x%Xu\n" % internal)
        f.write("static const unsigned char glc_xtc_sample_dxt[%d] = {" % len(raw))
        for i, b in enumerate(raw):
            f.write(("\n  " if i % 20 == 0 else " ") + "0x%02X," % b)
        f.write("\n};\n")
        f.write("static const unsigned char glc_xtc_sample_rgba[%d] = {" % len(rgba))
        for i, b in enumerate(rgba):
            f.write(("\n  " if i % 20 == 0 else " ") + "0x%02X," % b)
        f.write("\n};\n")
    print("xtc sample: %s %dx%d %s -> build/xtc_sample.h (%d DXT bytes)"
          % (best.name, w, h, codec, len(raw)))


def host_test():
    os.makedirs(BUILD, exist_ok=True)
    make_xtc_sample()
    objs = []
    for s in HOST_SOURCES:
        src = os.path.join(GLES, "src", s) if not s.startswith("..") else \
            os.path.normpath(os.path.join(GLES, "src", s))
        obj = os.path.join(BUILD, os.path.basename(s)[:-2] + ".host.obj")
        if subprocess.call([CLANG] + HOST + COMMON + inc_flags() +
                           ["-I", BUILD, "-c", src, "-o", obj]) != 0:
            print("FAILED to compile %s" % s)
            return 1
        objs.append(obj)
    exe = os.path.join(BUILD, "test_gl.exe")
    libs = [os.path.join(SDK_LIB, l) for l in ("kernel32.Lib", "user32.Lib")]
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
    rc = subprocess.call([exe], cwd=BUILD)
    print("-" * 70)
    print("host test exit code: %d" % rc)
    return rc


def android_check():
    os.makedirs(BUILD, exist_ok=True)
    bad = 0
    for s in ANDROID_SOURCES:
        src = os.path.join(GLES, "src", s)
        obj = os.path.join(BUILD, s[:-2] + ".a64.o")
        if subprocess.call([CLANG] + ANDROID + COMMON + inc_flags() +
                           ["-c", src, "-o", obj]) != 0:
            print("FAILED: %s does not compile for aarch64-linux-android" % s)
            bad += 1
        else:
            print("OK  aarch64-linux-android  %s (%d bytes)" %
                  (s, os.path.getsize(obj)))
    return 1 if bad else 0


def inventory_check():
    """Every imported opengl32/glu32/d3d8/gdi32 symbol must have a stub."""
    import json
    import re
    inv = os.path.join(PORT, "win32", "imports.json")
    with open(inv, "r", encoding="utf-8") as f:
        data = json.load(f)
    text = ""
    for fn in os.listdir(os.path.join(GLES, "src")):
        if fn.startswith("win_") and fn.endswith(".c"):
            with open(os.path.join(GLES, "src", fn), "r",
                      encoding="utf-8") as f:
                text += f.read()
    defs = set(re.findall(r"void\s+(win_[A-Za-z0-9_]+)\s*\(\s*struct cpu", text))
    # the opengl32/glu32 stubs are declared through the GLSTUB/GLUSTUB macros
    defs |= set("win_opengl32_" + n
                for n in re.findall(r"GLSTUB\((\w+)\)", text) if n != "name")
    defs |= set("win_glu32_" + n
                for n in re.findall(r"GLUSTUB\((\w+)\)", text) if n != "name")
    bad = 0
    for mod in ("opengl32", "glu32", "d3d8", "gdi32"):
        names = data["modules"][mod]["names"]
        missing = ["win_%s_%s" % (mod, n) for n in names
                   if "win_%s_%s" % (mod, n) not in defs]
        print("%-10s %2d imports, %2d implemented, missing: %s" %
              (mod, len(names), len(names) - len(missing),
               ", ".join(missing) if missing else "-"))
        bad += len(missing)
    # also verify the header declares everything we implement
    hdr = os.path.join(GLES, "include", "win_gles.h")
    with open(hdr, "r", encoding="utf-8") as f:
        htext = f.read()
    undeclared = [d for d in defs
                  if ("WIN32_STUB(%s)" % d) not in htext]
    if undeclared:
        print("implemented but not declared in win_gles.h: %s" %
              ", ".join(sorted(undeclared)))
        bad += len(undeclared)
    return 1 if bad else 0


def doc_check():
    """The README's status tables must name every imported graphics entry point."""
    import json
    inv = os.path.join(PORT, "win32", "imports.json")
    with open(inv, "r", encoding="utf-8") as f:
        data = json.load(f)
    readme_path = os.path.join(GLES, "README.md")
    with open(readme_path, "r", encoding="utf-8") as f:
        text = f.read()
    bad = 0
    for mod in ("opengl32", "glu32", "d3d8", "gdi32"):
        names = data["modules"][mod]["names"]
        missing = [n for n in names if n not in text]
        print("%-10s %2d/%2d entry points documented%s"
              % (mod, len(names) - len(missing), len(names),
                 "" if not missing else ": MISSING " + ", ".join(missing)))
        bad += len(missing)
    return 1 if bad else 0


def png_selftest():
    """Byte-level check of the framebuffer capture's PNG encoder (gl_png.c).

    The device diagnostic (docs/evidence/fb_capture.md) writes fb_<n>.png
    through glc_png_encode(); this builds only that TU plus its own test, so it
    does not need the win_*.c shims or the extthunk bridge, and writes
    build/png_check.png for an external decoder (Python zlib/Pillow).
    """
    os.makedirs(BUILD, exist_ok=True)
    objs = []
    for src, obj in ((os.path.join(GLES, "src", "gl_png.c"),
                      os.path.join(BUILD, "gl_png.host.obj")),
                     (os.path.join(HERE, "png_selftest.c"),
                      os.path.join(BUILD, "png_selftest.host.obj"))):
        if subprocess.call([CLANG] + HOST + COMMON + inc_flags() +
                           ["-c", src, "-o", obj]) != 0:
            print("FAILED to compile %s" % src)
            return 1
        objs.append(obj)
    exe = os.path.join(BUILD, "png_selftest.exe")
    libs = [os.path.join(SDK_LIB, l) for l in ("kernel32.Lib", "user32.Lib")]
    for lib in libs:
        if not os.path.isfile(lib):
            print("missing import library: %s" % lib)
            return 1
    link = [LLD, "-m", "i386pep", "--subsystem=console",
            "--entry=mainCRTStartup", "-o", exe] + objs + libs
    if run(link) != 0:
        print("FAILED to link the PNG self-test")
        return 1
    print("built %s (%d bytes)" % (exe, os.path.getsize(exe)))
    print("-" * 70)
    rc = subprocess.call([exe], cwd=BUILD)
    print("-" * 70)
    print("PNG self-test exit code: %d" % rc)
    return rc


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--android", action="store_true")
    ap.add_argument("--android-only", action="store_true")
    ap.add_argument("--inventory-check", action="store_true")
    ap.add_argument("--doc-check", action="store_true")
    ap.add_argument("--png", action="store_true",
                    help="only run the framebuffer-capture PNG encoder test")
    args = ap.parse_args()
    if not os.path.isfile(CLANG):
        print("NDK clang not found at %s" % CLANG)
        return 2
    rc = 0
    if args.inventory_check:
        return inventory_check()
    if args.doc_check:
        return doc_check()
    if args.png:
        return png_selftest()
    if not args.android_only:
        rc = host_test()
    if args.android or args.android_only:
        rc = android_check() or rc
    return rc


if __name__ == "__main__":
    sys.exit(main())
