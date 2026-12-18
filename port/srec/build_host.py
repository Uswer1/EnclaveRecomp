"""Build the recompiled game as a native aarch64 Windows executable.

Development harness: the NDK clang can emit ARM64 COFF objects and the NDK
ld.lld can link an ARM64 PE image, which lets us run the exact translated code
on a Windows-on-ARM machine (and run it on the real Android runtime later).

    python build_host.py            # builds port/srec/out/enclave_arm64.exe

Every PE binary is translated, the import thunks are generated from the PE
import tables, and `srec_init` maps every image at its preferred base
(rebasing is handled by the loader: images that collide get a new base and
their relocations are applied at startup).
"""
import json
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "toolchain", "pylib"))
from pe import PE  # noqa: E402
import srec  # noqa: E402

GAME = os.path.abspath(os.path.join(HERE, "..", ".."))
NDK = os.path.join(HERE, "..", "toolchain", "sdk", "ndk", "28.2.13676358",
                   "android-ndk-r28c", "toolchains", "llvm", "prebuilt",
                   "windows-x86_64", "bin")
CLANG = os.path.join(NDK, "clang.exe")
LLD = os.path.join(NDK, "ld.lld.exe")

MODULES = ["Enclave.exe", "MSystem.dll", "MCCDyn.dll", "MXR.dll",
           "Sbz1/GameClasses.dll", "Sbz1/GameWorld.dll"]


def translate(outdir):
    headers = []
    sources = []
    registry = []
    for rel in MODULES:
        path = os.path.join(GAME, rel)
        pe = PE(path)
        base = os.path.splitext(os.path.basename(rel))[0].lower()
        # prefix collides for GameClasses vs GameWorld? no, distinct names.
        rc = srec.Recompiler(pe, "f_" + base)
        funcs = []
        for s in rc.func_starts:
            name, src, _ = rc.gen_function(s)
            funcs.append((s, name, src))
        hdr = base + ".h"
        with open(os.path.join(outdir, hdr), "w") as f:
            f.write("/* generated from %s */\n" % rel)
            for s, name, _ in funcs:
                f.write("void %s(cpu_t *cpu);\n" % name)
        with open(os.path.join(outdir, base + ".c"), "w") as f:
            f.write('#include "srec.h"\n#include "%s"\n\n' % hdr)
            for s, name, src in funcs:
                f.write(src + "\n\n")
        headers.append(hdr)
        sources.append(base + ".c")
        registry.append(dict(module=rel, image_base=pe.image_base,
                             entry=pe.entry, funcs=[s for s, _, _ in funcs],
                             names={s: n for s, n, _ in funcs},
                             size_image=pe.size_image,
                             imports=[dict(dll=i["dll"], name=i["name"],
                                           ordinal=i["ordinal"], iat=i["iat_rva"])
                                      for i in pe.imports]))
        print("%-22s funcs=%5d insns=%6d unsupported=%d" % (
            rel, len(funcs), rc.stats["insns"],
            sum(v["count"] for v in rc.stats["unsupported"].values())))
    with open(os.path.join(outdir, "registry.json"), "w") as f:
        json.dump(registry, f, indent=1)
    with open(os.path.join(outdir, "srec_all.h"), "w") as f:
        f.write('#include "srec.h"\n')
        for h in headers:
            f.write('#include "%s"\n' % h)
    return sources


def build(outdir):
    sources = translate(outdir)
    rt = os.path.join(HERE, "runtime")
    objs = []
    for src in [os.path.join(rt, "host_main.c")] + [os.path.join(outdir, s) for s in sources]:
        obj = src + ".obj"
        subprocess.check_call([CLANG, "--target=aarch64-windows-msvc", "-O2",
                               "-ffreestanding", "-fno-builtin", "-c",
                               "-I", rt, "-I", outdir, src, "-o", obj])
        objs.append(obj)
    exe = os.path.join(outdir, "enclave_arm64.exe")
    subprocess.check_call([LLD, "-m", "arm64pe", "--subsystem=console",
                           "--entry=main", "-o", exe] + objs)
    print("built", exe)


if __name__ == "__main__":
    out = os.path.join(HERE, "out")
    os.makedirs(out, exist_ok=True)
    build(out)