"""Full host build: recompiled game modules + loader + Win32 shim.

Produces port/srec/out_host/enclave_recomp_x64.exe, which loads the original
game data from disk, maps every module through the real loader, binds imports
and starts Enclave.exe's entry point on native x86-64 code (the same generated C
the APK compiles for aarch64).
"""
import glob
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "toolchain", "pylib"))
import srec  # noqa: E402
from pe import PE  # noqa: E402
from modules_info import BASES, MODULES  # noqa: E402

PORT = os.path.dirname(HERE)
GAME = os.path.dirname(PORT)
NDK_BIN = os.path.join(PORT, "toolchain", "sdk", "ndk", "28.2.13676358",
                       "android-ndk-r28c", "toolchains", "llvm", "prebuilt",
                       "windows-x86_64", "bin")
CLANG = os.path.join(NDK_BIN, "clang.exe")
LLD = os.path.join(NDK_BIN, "ld.lld.exe")
SDK_LIB = r"C:\Program Files (x86)\Windows Kits\10\Lib\10.0.19041.0\um\x64"
WIN32 = os.path.join(PORT, "win32")

TARGET = ["--target=x86_64-pc-windows-msvc", "-O2", "-w", "-fms-extensions",
          "-fno-strict-aliasing"]
# the Win32 shim supplies memcpy & friends, so the runtime must not redefine them
MINI_DEFINE = ["-DSREC_EXTERNAL_LIBC"]


def translate(out):
    hdr = os.path.join(out, "srec_all.h")
    entries = []
    with open(hdr, "w") as h:
        h.write('#include "srec.h"\n#include "mini.h"\n')
        for rel in MODULES:
            pe = PE(os.path.join(GAME, rel))
            short = rel.split("/")[-1].split("\\")[-1]
            base = os.path.splitext(short)[0].lower()
            rc = srec.Recompiler(pe, "f_" + base, base=BASES[short])
            image_base = BASES[short]
            gen = os.path.join(out, base + ".c")
            with open(gen, "w", encoding="utf-8", newline="\n") as c:
                c.write('#include "srec.h"\n#include "mini.h"\n'
                        '#include "srec_all.h"\n')
                for s in rc.func_starts:
                    name, src, _ = rc.gen_function(s)
                    c.write(src + "\n\n")
                    entries.append((s + image_base, name))
                    h.write("void %s(cpu_t *cpu);\n" % name)
            print("  %-20s funcs=%5d insns=%6d unsupported=%4d" % (
                short, len(rc.func_starts), rc.stats["insns"],
                sum(v["count"] for v in rc.stats["unsupported"].values())))
    table = os.path.join(out, "func_table.c")
    entries.sort()
    with open(table, "w", encoding="utf-8", newline="\n") as t:
        t.write('#include "srec.h"\n#include "srec_all.h"\n')
        t.write("const srec_fn_entry g_funcs[] = {\n")
        for addr, name in entries:
            t.write("  {0x%xu, %s},\n" % (addr, name))
        t.write("};\nconst unsigned g_func_count = %d;\n" % len(entries))
    return entries


def main():
    out = os.path.join(HERE, "out_host")
    os.makedirs(out, exist_ok=True)
    print("translating:")
    entries = translate(out)
    print("  total functions: %d" % len(entries))

    rt = os.path.join(HERE, "runtime")
    gen = os.path.join(HERE, "out_gen")
    srcs = [os.path.join(rt, f) for f in (
        "host_main.c", "srec_core.c", "mini.c", "fpu.c", "fpu_sse.c",
        "fpu_ext.c", "loader.c")]
    srcs += [os.path.join(gen, f) for f in ("imports_gen.c", "modules_gen.c",
                                            "win32_missing.c")]
    srcs += sorted(f for f in glob.glob(os.path.join(WIN32, "src", "*.c"))
                   if not os.path.basename(f).startswith("test_"))
    # port/extthunk: run-time guest thunks + the GL extension bridge
    ext = os.path.join(PORT, "extthunk")
    srcs += sorted(glob.glob(os.path.join(ext, "src", "*.c")))
    srcs += [os.path.join(out, "func_table.c")]
    srcs += sorted(glob.glob(os.path.join(out, "*.c")))
    # de-duplicate, keep order
    seen = set()
    uniq = []
    for s in srcs:
        if s in seen:
            continue
        seen.add(s)
        uniq.append(s)

    incs = ["-I", rt, "-I", out, "-I", gen, "-I", os.path.join(WIN32, "include"),
            "-I", os.path.join(PORT, "extthunk", "include"),
            "-I", os.path.join(PORT, "gles", "include")]
    objs = []
    for src in uniq:
        obj = os.path.join(out, os.path.basename(src) + ".obj")
        extra = MINI_DEFINE if src.endswith("mini.c") else []
        subprocess.check_call([CLANG] + TARGET + extra + incs + ["-c", src, "-o", obj])
        objs.append(obj)
    exe = os.path.join(out, "enclave_recomp_x64.exe")
    libs = [os.path.join(SDK_LIB, l) for l in (
        "kernel32.Lib", "user32.Lib", "gdi32.Lib", "advapi32.Lib")]
    subprocess.check_call([LLD, "-m", "i386pep", "--subsystem=console",
                           "--entry=mainCRTStartup", "-o", exe] + objs + libs)
    print("built", exe)


if __name__ == "__main__":
    main()